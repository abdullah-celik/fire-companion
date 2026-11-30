# fire-companion

A pocket voice remote built from an **M5Stack Fire** and a **Jetson Nano 4GB**,
running entirely on your own network with no cloud services.

- **Hold A** on the Fire and speak a note. The Jetson transcribes it and files it
  as a **note**, a **task** or a **reminder** ("remind me at 3 to call the bank").
- **Hold C** and ask a question. The answer appears on the Fire's screen a few
  seconds later.
- **Press B** to see your open tasks or dismiss a message.
- **Reminders** go off on the Fire at the right time: it flashes amber and shows
  the text, waking itself from deep sleep to do it.
- **Alerts:** any script on your network can push a message to the Fire
  ("backup finished").
- **Notes** end up as Markdown files, one per day, and on a small web page.

> Status: a working prototype. Recording, transcription, filing, questions,
> alerts, the web page, sleeping and waking on battery, and reminders waking
> the Fire from sleep are all tested on real hardware. Battery life with this
> firmware hasn't been measured yet.

## How it works

```mermaid
flowchart LR
  subgraph Fire["M5Stack Fire (ESP32)"]
    MIC[analog mic] --> REC[record + ADPCM 4:1]
    REC --> Q[(flash queue)]
    Q -->|Wi-Fi, HTTP| UP
  end
  subgraph Jetson["Jetson Nano 4GB"]
    UP[fire_server.py :8765] --> W[whisper.cpp base.en]
    W -->|note| C[classify: rules + LLM] --> DB[(SQLite + daily .md)]
    W -->|question| ZC[ZeroClaw agent] --> R[prompt_relay.py :8082] --> L[llama-server :8080<br/>Qwen3-1.7B]
    DB --> WEB[web page]
    N[scripts: /api/notify] --> UP
  end
  UP -->|sync: reminders, alerts, tasks| Fire
```

1. **Recording on the Fire.** The Fire samples its built-in mic, compresses the
   audio 4:1 with IMA ADPCM, and saves it to flash *before* uploading. A
   recording is deleted only after the Jetson confirms it, so nothing is lost
   when Wi-Fi is down.
2. **Transcription.** The Jetson converts the audio to 16 kHz WAV and
   transcribes it with **whisper.cpp** (`base.en`).
3. **Filing notes.** Reminder times come from plain rules ("in 10 minutes",
   "at 3 pm", "tomorrow at 9"), because a small model is unreliable at date
   arithmetic. The local LLM only decides *note* or *task* and writes a short
   title.
4. **Answering questions.** Questions go to a **ZeroClaw** agent backed by a
   local **Qwen3-1.7B** in llama.cpp. A small relay sits in between and
   replaces ZeroClaw's large built-in prompt with a short one (see
   [Performance notes](#performance-notes)).
5. **Syncing.** Every sync, the Fire fetches upcoming reminders, alerts and the
   task list. It sets its own wake-up timers for reminders, so nothing has to
   stay connected.

## Measured on the hardware

| | |
|---|---|
| 11 s of speech, transcribed (whisper base.en, 4 threads) | **~3–7 s** |
| Spoken question, released button → answer on screen | **~6–15 s** |
| Note filed after upload (in the background) | **~5–10 s** |
| Local LLM speed (Qwen3-1.7B Q4_0, CPU) | ~13 tokens/s in, ~5 tokens/s out |
| Jetson RAM used by everything | ~1.5 GB of 4 GB |

## What the local model can and can't do

Qwen3-1.7B on the Nano's CPU is a quick-answer helper with a few tools.

**It's good at:** general facts up to its training data (~2024), simple maths and
time arithmetic, cleaning up rambling speech into a to-do, small creative tasks
(names, ideas), short explanations and advice.

**Tools it can use** (through ZeroClaw): `memory_store` / `memory_recall`
("remember that…", "what was…?"), `web_fetch` (read a URL), `glob_search` /
`file_read` (files in ZeroClaw's workspace). Shell, file writing and git are
off.

**It can't:** know recent events or do multi-step reasoning reliably. It is
usually right on facts but sometimes confidently wrong. Translation works best
phrased as *"How do you say … in Italian?"*. For harder questions, say
**"Ask Claude …"** (needs an API key, see below).

## The agent on a 4 GB Nano

The Nano reads prompt tokens at ~13/s (~77 ms each), so **prompt length is the
bottleneck**, not KV-cache memory (see
[the research report](reports/Edge%20LLM%20agents%20on%20Jetson%20Nano.md)).
ZeroClaw's own prompt with tools is ~4,600 tokens, about 6–8 minutes per message.
`server/prompt_relay.py` sits between ZeroClaw and llama-server and fixes that:

| | |
|---|---|
| **Fixed, compact prefix** | A short system prompt + 5 allow-listed tools with one-line descriptions and no parameter prose, sorted, byte-identical every time: ~660 tokens instead of ~4,600. |
| **Prefix cached in RAM and on disk** | llama-server reuses the cached prefix for every request, including brand-new conversations. The relay saves it with `--slot-save-path` and restores it on start (0.1 s), and re-saves automatically when the tool set changes. |
| **Validation in code** | Every tool call is checked (known tool, JSON arguments, required fields, types). Invalid → one retry at temperature 0 → Claude if configured → otherwise an honest "couldn't". Loose prompting plus code checks beats hard JSON grammars on small models. |
| **Loop and size limits** | At most 3 tool rounds per question; tool results truncated to 1,200 characters. |
| **Cleanup** | Qwen3 thinking off, ZeroClaw's timestamp prefix stripped, replies capped. |

Before the model runs at all, `fire_server.py` has a **rules fast path**: "what
time is it", "what's the date", "what are my tasks", "any reminders?" are answered
from the clock or the database in ~1 ms, and "remind me…", "add…", "make a note…"
spoken as a question are filed as notes.

Measured on the Nano (Qwen3-1.7B Q4_0, CPU):

| | Before | After |
|---|---|---|
| ZeroClaw with tools, per message | ~8–10 min | **8–10 s** (e.g. recall a saved fact via `memory_recall`) |
| After restarting the model server | full prefix re-read | prefix restored from disk in **0.1 s** |
| Time / tasks / reminders questions | 3–15 s via the model | **~1 ms** |

**Optional: Claude for hard questions.** Put `ANTHROPIC_API_KEY=...` (and
optionally `CLAUDE_MODEL=...`) in `~/fire-companion/local.env` on the Jetson and
restart the relay. Then "Ask Claude …" goes to Claude, and tool calls the small
model can't get right are escalated. Only the text of the question is sent;
audio and notes stay local. (Raw HTTP, because the Nano's Python 3.6 can't run
the Anthropic SDK. Not yet tested with a real key.)

## Hardware

- **M5Stack Fire** (ESP32, 16 MB flash, PSRAM). The CoreS3 or another
  ESP32-S3 board would work better; see below.
- **Jetson Nano 4GB** on JetPack 4.6 (L4T R32.7). Any arm64 or x86 Linux box
  works for the server.
- Both on the same Wi-Fi/LAN.

**Battery.** The Fire's stock ~500 mAh battery is small, and a worn one may last
under an hour under load (measure yours with `tools/battery-test`). The firmware
light-sleeps between uses and keeps Wi-Fi off except to upload and sync, so real
use should last far longer than continuous load. A 1500 mAh+ battery base is the
biggest improvement you can make.

**Microphone.** The built-in analog mic works but is noisy. An I²S digital mic
on a Grove port would give cleaner transcripts; not yet supported in the
firmware.

## Repository layout

```
firmware/              M5Stack Fire firmware (PlatformIO, Arduino)
  src/main.cpp           UI loop, background network task, light sleep, event log
  src/adpcm.h            IMA ADPCM encoder (bit-identical to Python's audioop)
server/                runs on the Jetson (Python 3.6+, standard library only)
  fire_server.py         HTTP API, transcription, filing, Markdown, web page
  prompt_relay.py        compact cached tool prefix, validation, retry, Claude escalation
  ensure-running.sh      starts llama-server, relay and server (cron, every 5 min)
  install-on-jetson.sh   copies everything and installs the cron entries
  test_classify.py       sample transcripts through the note classifier
  test-agent.sh          times questions through ZeroClaw
  compare-models.sh      tries another model on a side port
tools/
  fire-setup.py          configures the Fire over USB (Wi-Fi, server, token)
  cross-build.sh         builds llama.cpp + whisper.cpp for the Nano
  battery-test/          firmware that measures the Fire's battery runtime
docs/
  zeroclaw-config.toml   the ZeroClaw config used (local model, 5 tools)
reports/
  Edge LLM agents on Jetson Nano.md   research: KV cache, small models, runtimes, harness design
```

## Setup

### 1. Build the binaries for the Jetson (on an x86-64 Linux PC)

JetPack 4 is too old to build or run current llama.cpp and whisper.cpp, so
cross-compile static binaries with Zig:

```bash
tools/cross-build.sh
scp build-jetson/out/* <user>@<jetson>:/tmp/
ssh <user>@<jetson> 'mkdir -p ~/.local/bin && for f in llama-server whisper-cli; do strip -o ~/.local/bin/$f /tmp/$f; done'
```

### 2. Install ZeroClaw on the Jetson

Use the static `aarch64-unknown-linux-musl` build from
[zeroclaw-labs/zeroclaw releases](https://github.com/zeroclaw-labs/zeroclaw/releases)
(the glibc build needs a newer system than JetPack 4), unpack it to `~/zeroclaw`,
and copy [`docs/zeroclaw-config.toml`](docs/zeroclaw-config.toml) to
`~/.zeroclaw/config.toml`.

### 3. Install the server

```bash
server/install-on-jetson.sh <user>@<jetson-ip> Europe/Rome   # your time zone
```

This downloads Qwen3-1.7B (~1.1 GB) and whisper `base.en` (~148 MB), starts
everything, and adds cron entries that start it at boot and restart anything
that stops. A random access token is created at `~/fire-companion/token`.

### 4. Flash and configure the Fire

```bash
cd firmware && pio run -t upload
cd .. && printf '{"server": "http://<jetson-ip>:8765", "jetson": "<user>@<jetson-ip>"}\n' > config.local.json
python3 tools/fire-setup.py    # asks for your Wi-Fi name and password (hidden)
```

The Wi-Fi password goes straight to the Fire over USB and is stored only in the
Fire's flash. The setup tool reads the token from the Jetson over SSH.

### 5. Use it

- Notes page: open `http://<jetson-ip>:8765/?t=<token>` once; a cookie keeps you
  signed in.
- Daily Markdown: `~/fire-notes/YYYY-MM-DD.md` on the Jetson (works with
  Obsidian or Git sync).
- Send an alert from any machine:

```bash
curl -H "X-Token: <token>" -d "Backup finished" http://<jetson-ip>:8765/api/notify
```

## How the Fire behaves

| | On battery | On USB |
|---|---|---|
| Between uses | light sleep; **any** button wakes it instantly (no reboot) | stays awake, screen off after 30 s |
| Sync | every 30 min, 25 s after each note upload, and at each reminder's time | every 2 min |
| After the last button | sleeps after 12 s | — |
| Red power button | single press: restart; double press: power off | same |

The UI never waits on the network. Uploads, questions and syncs run in a
background task on the ESP32's other core and report back through a queue,
so buttons respond in a fraction of a second even while uploading.

LEDs: red recording a note, purple asking, blue network busy, green sent,
blinking amber for a reminder, amber when offline.

**Event log.** The Fire keeps a log in its flash (`/log.txt`, newest ~12 KB):
every boot with its reset reason (power-on, crash, watchdog, brownout), USB
plug/unplug with battery level, sleep and wake, reminders, and Wi-Fi or upload
failures. After a crash or brownout restart it also shows the reason on screen.
A watchdog restarts the firmware if it ever hangs.

Serial commands (115200 baud): `ssid`, `pass`, `server`, `token`, `show`,
`sync`, `mic` (4 s test recording, uploaded as a note), `nap <secs>` (light-sleep
test), `log`, `clearlog`, `reboot`.

## Server API

All `/api/*` calls need `X-Token: <token>`.

| Method | Path | |
|---|---|---|
| POST | `/api/notes?kind=note\|ask&id=<id>&recorded=<epoch>` | body: `audio/x-ima-adpcm` (with `X-Sample-Rate`), `audio/wav`, or raw 16-bit PCM. `note` → 202, filed in the background. `ask` → 200 `{question, answer}` |
| GET | `/api/sync` | `{now, utc_offset, reminders, messages, tasks}` |
| POST | `/api/ack` | `{"messages": [ids], "reminders": [ids], "done": [ids]}` |
| POST | `/api/notify` | plain-text body → alert for the Fire |
| GET | `/health` | no token needed |

Uploads are idempotent by `id`, so a retried upload isn't filed twice.

## Performance notes

Lessons from getting this to run well on a 2019 Jetson Nano:

- **The agent's prompt was the bottleneck, not the model.** ZeroClaw sends
  about 4,600 tokens of built-in prompt and tool definitions with every message.
  The Nano reads about 10 tokens/s, so a single "hi" took **10.5 minutes**.
  Turning off tools and adding `prompt_relay.py` (which swaps in a ~100-token
  system prompt) brought it to **2–4 s**.
- **Turn off Qwen3's thinking** (`enable_thinking: false`). Otherwise it spends
  100–200 hidden tokens per reply.
- **Strip ZeroClaw's timestamp prefix.** Small models answer worse with
  `[2026-11-29 22:05:00 +00:00]` in front of the question.
- **Whisper on 4 ARM cores:** greedy decoding (`-bs 1 -bo 1`) and an audio
  context sized to the clip (`-ac`) are ~2.5× faster than the defaults, with
  similar accuracy for short notes. Run one transcription at a time.
- **0.6B vs 1.7B:** Qwen3-0.6B is faster but mostly echoes the question back and
  gets basic facts wrong. 1.7B is the smallest that's useful.
- **ESP32 I2S-ADC quirk:** in `I2S_MODE_ADC_BUILT_IN` the classic ESP32 really
  samples at **~88 kHz**, whatever rate you ask for. The firmware averages every
  5 samples (~17.6 kHz) and sends the measured rate; the server resamples to
  16 kHz.
- **IP5306 power chip:** set its "boost keep-on" bit, or the Fire switches
  itself off at the low current of sleep and the buttons can't wake it.
- **Light sleep beats deep sleep on the Fire.** The board's other parts (power
  chip, LCD, LEDs) draw far more than the ESP32 itself, so deep sleep barely
  saves power, while light sleep keeps everything in RAM and wakes in
  milliseconds on any button. (On the classic ESP32, deep sleep can only wake
  on one button, or on all of them pressed together.)
- **A worn battery can lock up the flash chip.** Twice the Fire stopped booting
  with `flash read err, 1000` in a loop, and only removing the battery base for
  a full power-off fixed it. Unplugging USB from a weak battery can also reset
  the board. Use a healthy battery.

## Ideas / next steps

- Measure real battery life with this firmware (the event log has the data).
- I²S digital microphone support.
- Optional cloud model for questions, with ZeroClaw's tools re-enabled.
- Desk mode dashboard on the Fire's screen when it's on USB.
- Port to an ESP32-S3 board (faster neural-net code, better mic options).
