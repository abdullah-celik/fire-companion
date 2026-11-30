# Shrink the prompt, not the cache

The most important improvement for a tool-using agent on an original Jetson Nano is to make the prompt smaller and keep it cached. Better KV-cache compression matters much less. At about 13 tok/s prompt processing, every token in front of the model costs about 77 ms. ZeroClaw's 4,600-token prompt is therefore about 6 minutes of compute per uncached turn. It is also larger than the current `-c 4096` context window, so it cannot fit as configured. You can have tools back without losing speed if three things are true:

1. A small, fixed tool block (a few hundred tokens) sits in a byte-identical, cached prefix.
2. That prefix is saved to disk with llama-server's slot save/restore.
3. The harness, not the 1.7B model, carries the multi-step logic.

With that design, a tool turn should take about 15–25 s, compared with about 8 minutes now. This is an estimate from your measured rates, not a measurement.

On memory, Google's TurboQuant work matters only in a reduced form. Upstream llama.cpp merged its cheap Hadamard-rotation idea, which makes `q8_0` KV essentially lossless and frees about 210 MiB at 4K context. The 3-bit TurboQuant KV types exist only in forks and add nothing useful here.

On speed, I checked the source of your build (commit f6d944f). It already contains PR #32142, the new ARMv8.0 Q4_0/Q8_0 repack kernels. The remaining easy gains are:

- requantizing to a *pure* Q4_0 file (roughly +10% prompt speed);
- possibly moving to a conv-attention hybrid such as LFM2.5-1.2B, with an extrapolated ~1.8x on both prompt and generation speed;
- harness-level routing that sends hard requests to Claude.

Most of the rest is hype for this specific board: CUDA 10.2 GPU offload, eviction methods, ik_llama.cpp, MLC and TensorRT, 4B models, and 3-bit KV.

## Prompt tokens cost 77 ms each; KV memory is secondary

The economics of this board decide every recommendation below. Each generated token reads roughly 1.1 GB of Q4_0 weights at about 5 tok/s, so generation runs at about 5.5 GB/s. That is near the about 6.7 GB/s that sysbench measured for the Nano's CPU ([kreier](https://kreier.github.io/llama.cpp-jetson)). Generation is therefore close to its bandwidth ceiling. Prompt processing at 13 tok/s is compute-bound on four A57 cores that have no `sdot` and no fp16 FMA.

In contrast, the KV cache is a manageable cost. Qwen3-1.7B has 28 full-attention layers with 8 KV heads of dimension 128 ([config](https://huggingface.co/Qwen/Qwen3-1.7B/blob/main/config.json)). That is **112 KiB per token in f16**: about 448 MiB at 4,096 tokens and about 896 MiB at 8,192. It is real pressure on a 4 GB board that also runs whisper.cpp, but it is not what makes replies slow.

Three consequences follow, and they reframe the whole question.

1. The 4,600-token ZeroClaw prompt cannot work as configured. It exceeds `-c 4096`. Even with a bigger context, it would cost about 503 MiB of f16 KV. Any byte that changes in it (a timestamp, a reordered tool) forces another 6–8 minute prefill.
2. Anything that cuts prompt tokens or avoids recomputing them beats anything that compresses memory.
3. Bigger models are out. A ~4B model would run at roughly 2–2.5 tok/s generation and ~5 tok/s prefill by linear scaling. That is impractical for an agent loop.

## Prefix caching plus a 300–500-token tool block restores tools

llama-server already reuses the KV cache for any unchanged prefix (`cache_prompt` is on by default). Its slot endpoints can write that cache to disk and restore it in tens of milliseconds (`--slot-save-path`, then `POST /slots/0?action=save|restore`) ([server README](https://github.com/ggml-org/llama.cpp/blob/master/tools/server/README.md)). Appending a tool result does not break the prefix. Changing anything earlier does: the rendered system prompt, the tool declarations, the template output or earlier messages ([Schmalbach](https://www.vincentschmalbach.com/why-llamacpp-reprocesses-the-whole-prompt-after-every-tool-call-and-how-to-keep-the-kv-cache-warm/)).

The design that follows is to stop stripping tools in your relay and translate them instead. The relay should:

- Take ZeroClaw's tool list, keep a fixed whitelist of about 5–10 tools, and sort it deterministically.
- Render those tools once into a static system block placed first.
- Put volatile content (current time, retrieved notes) after the conversation, just before the user turn.
- Map the model's output back to OpenAI `tool_calls`, so ZeroClaw still executes the tools.

The evidence for keeping the tool count low is strong. Tool retrieval let a fine-tuned 1.1B model reach 80% on a 16-tool assistant task, above GPT-4-Turbo's 79% ([TinyAgent](https://huggingface.co/squeeze-ai-lab/TinyAgent-1.1B)). On a Jetson AGX Orin, cutting tools from 46 to 19 turned a failure into a success while halving context. Qwen2-1.5B managed only ~10% success with 46 tools ([Less is More](https://arxiv.org/html/2411.15399v1)). Home Assistant tells users of small models to expose fewer than 25 entities ([HA docs](https://home-assistant.io/integrations/ollama)).

Compact one-line signatures cut tool tokens by 36–43% and raised accuracy from 62–67% to 83–84%. That result came only from 32B-and-larger models ([Nasiko PR #257](https://github.com/Nasiko-Labs/nasiko/pull/257)). A practitioner saw one 8B model score zero in a compact format that a 3B model handled well ([Sawyer Cutler](https://sawyercutler.com/blog/tool-reduce-compact-tool-calling/)).

My recommendation is therefore to start with Qwen3's native Hermes-style tool block. Use trimmed descriptions and flat argument types, since that is the format the model was trained on. A/B it against one-line signatures on 20–50 of your own utterances, and switch only if the native block exceeds about 600 tokens or scores worse.

With a cached static block, the estimated time per turn is:

| Step | Tokens | Estimated time |
|---|---|---|
| Prefill the new user message | ~30–40 | ~3 s |
| Generate the call | ~25 | ~5 s |
| Prefill a truncated tool result | ~50 | ~4 s |
| Generate the reply | ~40 | ~8 s |

That totals roughly 20 s for a tool turn. Plain chat stays at today's 3–15 s.

If a slot was saved to disk, a reboot costs one restore instead of a re-prefill. A 400-token prefix is about 23 MiB at q8_0 (my arithmetic).

One failure mode to design around: if per-request tool retrieval puts *different* tools into the prefix each time, it destroys caching. Either keep all whitelisted tools static, or append the retrieved signatures after the cached block, where only those 50–150 tokens are re-prefilled.

ZeroClaw itself is moving the same way, but slowly. It has `agent.compact_context`, which cuts per-file bootstrap from 20,000 to 6,000 characters ([wiki](https://github.com/zeroclaw-labs/zeroclaw/wiki/07.4-System-Prompt-Construction)). A `local_small` runtime profile with prompt budgets and `strict_tool_parsing` is still in progress. On 2026-11-27 a maintainer said they assume a 32k context for small local models ([issue #5287](https://github.com/zeroclaw-labs/zeroclaw/issues/5287)). That assumption is untenable at 13 tok/s, so the relay should keep owning prompt construction.

## Reliability comes from the harness, not from hard grammars

Tiny models fail in predictable ways: wrong or hallucinated tools, missing calls, over-filled optional arguments, relative dates, and loops ([arXiv 2604.04269](https://arxiv.org/html/2604.04269); [Nasiko PR #257](https://github.com/Nasiko-Labs/nasiko/pull/257)). The tempting fix, a hard JSON-schema grammar from the first token, backfires at this scale. In "The Constraint Tax", Qwen2.5-1.5B achieved **91.5% executable accuracy with prompt-only JSON but only 48.0% with a hard tool-call schema**, even though both were 100% schema-valid ([arXiv 2605.26128](https://arxiv.org/abs/2605.26128)). The speed cost of grammars is not the issue: llguidance masks cost about 50 µs per token, against about 200 ms per generated token on the Nano ([llguidance docs](https://sources.debian.org/src/llama.cpp/8461%2Bdfsg-1/docs/llguidance.md)).

The robust pattern is "reason free, constrain late," backed by checks in code:

- Constrain only the tool *name* to an enum of the allowed tools.
- Validate arguments and entity IDs in the relay.
- Resolve "tomorrow 9am" with a date library rather than the model.
- Truncate tool results before they are fed back.
- Retry once with a short error message, then escalate to Claude.
- Cap local tool iterations at one or two, and confirm destructive actions.

Disable Qwen3 thinking for tool turns. At 5 tok/s, hidden reasoning tokens are pure latency.

Avoid `q4_0` KV here too. The llama.cpp docs warn that aggressive KV quantization "can substantially degrade tool calling" ([function-calling docs](https://github.com/ggml-org/llama.cpp/blob/master/docs/function-calling.md)).

Routing should also happen before any LLM prefill, because using the 1.7B model as its own router costs a full prefill:

1. A regex or keyword fast path for fixed commands.
2. A keyword or small-embedding intent step that chooses the local model with a few tools.
3. Escalation to Claude for open-ended reasoning or after a second validation failure.

Learned routers such as RouteLLM reached 95% of GPT-4 quality with 14–26% strong-model calls, but their "weak" model was Mixtral 8x7B, far stronger than a 1.7B model ([LMSYS](https://lmsys.org/blog/2024-07-01-routellm/)). The ratios will not transfer, but the architecture does. Let Claude call the same tools through the relay so that execution stays on the Jetson.

The medium-term lever is a LoRA fine-tune on your own tool set. Funcdex-1.7B, a LoRA on Qwen3-1.7B, raised multi-turn exact match from 0.27 to 0.43 (vendor benchmark) ([Funcdex](https://huggingface.co/prem-research/Funcdex-1.7B)). A fine-tune also lets you drop most tool documentation from the prompt. Expect strong single-turn gains and weak multi-turn ones: one fine-tuned 8B model stayed at 10–22% multi-turn despite ~95% single-turn ([NVIDIA forums](https://forums.developer.nvidia.com/t/help-fine-tuned-qwen3-8b-for-tool-calling-single-turn-is-95-but-multi-turn-bfcl-is-stuck-at-10-22-out-of-ideas/373441)). Keep multi-step logic in the harness or the cloud.

## Your build already has the repack kernels; the model file does not fully use them

PR #32142, merged 2026-11-24, added Q4_0 and Q8_0 repack kernels for ARMv8.0 CPUs without dotprod. On a Raspberry Pi 4 (A72, no dotprod), Gemma-3-1B Q4_0 prompt speed went from 12.96 to 29.70 tok/s, while 4-thread generation barely moved ([PR #32142](https://github.com/ggml-org/llama.cpp/pull/32142)).

I inspected a checkout of your exact commit, f6d944f (2026-11-29). It contains the new `!ggml_cpu_has_dotprod()` branches in `ggml/src/ggml-cpu/repack.cpp`, which select `q4_0_4x8_q8_0` and `q8_0_4x8_q8_0`. `ggml_cpu_has_dotprod()` is a compile-time check of `__ARM_FEATURE_DOTPROD`, so your `-mcpu=cortex-a57`, `GGML_NATIVE=OFF` Zig build takes the new path. **Your measured 13 tok/s therefore probably already includes most of the ~2x**, assuming it was measured on this build. Confirm with `llama-bench --repack 0` versus `--repack 1`. If the 13 tok/s came from an older binary, expect roughly 25 tok/s now.

What the build cannot fix is the model file. The unsloth "Q4_0" is mixed, and non-Q4_0 tensors are not repacked. On the Pi 4, an all-Q4_0 Qwen3.5-0.8B reached 33.8 tok/s prompt speed against 30.3 for unsloth's mixed Q4_0, about 11% faster ([PR #32142](https://github.com/ggml-org/llama.cpp/pull/32142)). Requantize Qwen3-1.7B from BF16 with `llama-quantize --pure` to Q4_0. K-quants and IQ4_NL get no repack on non-dotprod ARM, so stay on Q4_0.

The same source inspection settles two flag questions:

- **Hadamard rotation.** It applies only when the KV type is quantized (`ggml_is_quantized(type_k)` in `src/llama-kv-cache.cpp`), so f16 KV pays nothing for it.
- **`--cache-ram`.** Its default is still **8192 MiB**, twice the board's RAM. Cap it explicitly.

A concrete server line for the current model:

```
-c 4096 -np 1 -t 4 --jinja -fa on -ctk q8_0 -ctv q8_0 --cache-ram 0 --slot-save-path <dir> -ub 256
```

Here `--cache-ram 0` is fine because the disk slot replaces the host-RAM cache. Then tune `-ub` 128/256/512 with llama-bench.

Run 10 W MAXN (`nvpmodel -m 0`) with `jetson_clocks` and a fan. The 5 W mode takes two cores offline, and CPU+GPU stress throttles the stock heatsink at about 97 °C ([CNX Software](https://www.cnx-software.com/2019/12/09/testing-nvidia-jetson-nano-developer-kit-with-and-without-fan/)).

### TurboQuant on a Nano is a rotation, not a revolution

Google's TurboQuant (ICLR 2026) works in two stages. PolarQuant (random rotation plus polar-coordinate quantization) removes per-block scale overhead, and a 1-bit QJL residual fixes the rest. The authors report quality neutrality at 3.5 bits per channel and up to 8x faster attention logits on H100s ([Google Research](https://research.google/blog/turboquant-redefining-ai-efficiency-with-extreme-compression/)). The "zero loss" headline needs care: degradation appears at 2.5 bits, and the 6x figure leans on needle-in-a-haystack tests ([InfoQ](https://infoq.com/news/2026/04/turboquant-compression-kv-cache)). Google released no code.

Upstream llama.cpp took only the rotation idea. PR #21038 Hadamard-rotates Q, K and V before caching, and PR #22631 added a NEON fast Walsh–Hadamard transform. Both are in your build. The proper TurboQuant KV types (`tbq3_0`, `TQ4_0`) were closed unmerged ([PR #21038](https://github.com/ggml-org/llama.cpp/pull/21038); [PR #21089](https://github.com/ggml-org/llama.cpp/pull/21089)). Fork reports are mixed: one tester found turbo3/turbo4 "much worse than q4_0" ([discussion #20969](https://github.com/ggml-org/llama.cpp/discussions/20969)).

The rotation numbers matter more than TurboQuant's. On Qwen3-0.6B, q8_0 KV with rotation exactly matched f16 perplexity (13.671), q5_0 rose to 14.22, and q4_0 jumped to 46.25 ([PR #21038](https://github.com/ggml-org/llama.cpp/pull/21038)). Small dense Qwen3 models are fragile under 4-bit KV. For Qwen3-1.7B, **q8_0 is the safe setting** and saves 448 → 238 MiB at 4K context. Its effect on A57 decode speed is unmeasured, so benchmark generation with and without it.

Eviction methods (H2O, SnapKV, PyramidKV and their 2025–26 successors) remain PyTorch research code, and none is in llama.cpp ([arXiv 2512.12008](https://arxiv.org/abs/2512.12008)). They would also degrade exactly the system prompt an agent depends on.

## Hybrid 1–2B models are the next real step; GPU offload is a trap

Architecture shrinks KV more than any quantizer. Measured as f16 KV in the global attention layers:

| Model | KV per token |
|---|---|
| Qwen3-1.7B | 112 KiB |
| LFM2.5-1.2B | ~12 KiB |
| Qwen3.5-2B | ~12 KiB |
| Granite-4.0-H-1B | ~8 KiB |

Sources are the respective configs ([LFM2.5](https://huggingface.co/LiquidAI/LFM2.5-1.2B-Instruct/blob/main/config.json); [Qwen3.5-2B](https://huggingface.co/Qwen/Qwen3.5-2B/blob/main/config.json)). Short-conv layers are also cheaper per token than attention.

On the same Snapdragon CPU with llama.cpp Q4_0, LFM2.5-1.2B ran **335 tok/s prefill and 70 tok/s decode in 719 MB, against 181 and 40 tok/s in 1,306 MB for Qwen3-1.7B**. On Liquid's own tool-calling benchmark run, it scored BFCLv3 49.1 against 46.3 ([LFM2.5 card](https://huggingface.co/LiquidAI/LFM2.5-1.2B-Instruct)). Scaled to your baseline, that suggests roughly 24 tok/s prompt and 9 tok/s generation on the Nano. That is an extrapolation, not a measurement.

LFM3-1.7B claims BFCL V4 71.4, above Qwen3.5-4B's 55.1 in Liquid's table ([LFM3 card](https://huggingface.co/LiquidAI/LFM3-1.7B)). That is a self-reported, weeks-old number under a non-Apache license. Your build does register the `lfm3` architecture and template. Qwen3.5-2B scores lower (BFCL-V4 43.6) and carries a vision tower plus a less mature DeltaNet CPU kernel ([Qwen3.5-2B card](https://huggingface.co/Qwen/Qwen3.5-2B)).

The catch for agents is caching. Hybrid recurrent models cannot roll state back, and llama-server has repeatedly fallen back to "forcing full prompt re-processing" after tool calls ([issue #22384](https://github.com/ggml-org/llama.cpp/issues/22384)). On this board, that is the difference between 3 s and 3 minutes. Keep the conversation append-only in one slot, and watch the logs before you commit to a hybrid.

The Maxwell GPU looks like free speed, but it is not a good deal. CUDA works only on frozen, patched llama.cpp builds between b5050 and b5773 (mid-2025), built with gcc 8.5 and nvcc 10.2. Current CMake assumes CUDA ≥ 11 ([kreier gist](https://gist.github.com/kreier/6871691130ec3ab907dd2815f9313c5d)). The measured gain was prompt speed 23.3 vs 7.5 tok/s and generation 5.26 vs 4.22. That comparison used an old CPU build that predates the repack kernels. It also cost about 4 W more, partial offload was *slower* than CPU ([kreier](https://kreier.github.io/llama.cpp-jetson)), and those builds cannot load LFM2.5 or LFM3. Vulkan and OpenCL have no working path on L4T 32.

The table below summarizes the ranking.

| Rank | Action on this Nano | Expected gain | Verdict |
|---|---|---|---|
| 1 | Relay translates a whitelisted 5–10 tools into a static, byte-identical cached prefix; volatile data last; thinking off | Tools back at ~15–25 s per tool turn instead of ~8 min (estimate) | Real, decisive |
| 2 | `--slot-save-path` warm-up save/restore; `--cache-ram 0`; `-np 1` | Prefix survives restarts; avoids a cache sized at 8 GB on a 4 GB board | Real |
| 3 | Validation, enum tool name, one retry, Claude escalation, regex fast path | Fewer wrong calls; hard cases routed out | Real |
| 4 | `-fa on -ctk q8_0 -ctv q8_0` | −210 MiB at 4K, near-lossless with rotation; speed unmeasured | Real |
| 5 | Requantize with `--pure` Q4_0; confirm repack via llama-bench | ~+10% prompt speed (Pi 4 proxy) | Real, small |
| 6 | Trial LFM2.5-1.2B (then LFM3-1.7B) against your own tool tests | ~1.8x prompt/generation and −45% RAM (extrapolated), if cache reuse holds | Promising, test |
| 7 | LoRA fine-tune on your tools in your exact format | Higher call accuracy, shorter prompt | Real, effortful |
| 8 | `--spec-type ngram-mod` | Unknown; near-free to try | Unproven |
| — | TurboQuant forks, q4_0 KV, eviction, ik_llama.cpp, MLC/TensorRT, 4B models, CUDA 10.2 fork, BitNet | Little or negative on A57/Maxwell | Hype here |

## Conclusion

The real advances of 2026 for this hardware class are mostly small, unglamorous changes that compound:

- a 3-line kernel selection change that doubled non-dotprod ARM prompt speed;
- a Hadamard rotation that made 8-bit KV free;
- conv-attention hybrids that cut KV tenfold.

The headline research (TurboQuant's 3-bit caches, H100 attention speedups, eviction schemes) targets memory-rich GPUs and long contexts. Neither describes an agent whose binding constraint is 77 ms per prompt token.

The practical implication is a change in architecture. On a Nano, the harness is the inference engine's most important optimization. Treat the local model as a fast, narrow tool caller behind a cached prompt of a few hundred tokens, and let the relay and Claude handle breadth. The open questions to measure next on the board itself are:

- whether your 13 tok/s already reflects the repack;
- the cost of q8_0 KV on A57 decode;
- whether LFM-family hybrids keep their cache across tool turns in llama-server.
