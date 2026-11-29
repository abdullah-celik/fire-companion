#!/bin/bash
# Cross-compile llama.cpp (llama-server) and whisper.cpp (whisper-cli) for the
# Jetson Nano on an x86-64 Linux PC.
#
# Why: the Nano runs JetPack 4 (Ubuntu 18.04, glibc 2.27, gcc 7, cmake 3.10),
# which is too old for current llama.cpp/whisper.cpp and for their prebuilt
# binaries. Zig's clang can target aarch64 + musl and link fully static
# binaries that run on any arm64 Linux, tuned for the Nano's Cortex-A57.
# CPU only (no CUDA): JetPack 4's CUDA 10.2 is too old for current ggml.
#
# Usage: tools/cross-build.sh [build-dir]     (default: ./build-jetson)
# Output: <build-dir>/out/llama-server and <build-dir>/out/whisper-cli
set -euo pipefail

B=$(realpath -m "${1:-build-jetson}")
mkdir -p "$B/out" "$B/bin"

# 1. Zig (as the C/C++ cross-compiler) plus a recent cmake/ninja, via pip.
if [ ! -x "$B/venv/bin/python" ]; then
  python3 -m venv "$B/venv"
  "$B/venv/bin/pip" -q install ziglang cmake ninja
fi
Z="$B/venv/bin/python -m ziglang"
for tool in cc c++; do
  name=$([ "$tool" = cc ] && echo zcc || echo zcxx)
  printf '#!/bin/sh\nexec %s %s -target aarch64-linux-musl -mcpu=cortex_a57 "$@"\n' "$Z" "$tool" > "$B/bin/$name"
done
printf '#!/bin/sh\nexec %s ar "$@"\n' "$Z" > "$B/bin/zar"
printf '#!/bin/sh\nexec %s ranlib "$@"\n' "$Z" > "$B/bin/zranlib"
chmod +x "$B/bin/"*
export PATH="$B/venv/bin:$PATH"

COMMON=(-G Ninja -DCMAKE_SYSTEM_NAME=Linux -DCMAKE_SYSTEM_PROCESSOR=aarch64
  -DCMAKE_C_COMPILER="$B/bin/zcc" -DCMAKE_CXX_COMPILER="$B/bin/zcxx"
  -DCMAKE_AR="$B/bin/zar" -DCMAKE_RANLIB="$B/bin/zranlib"
  -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF
  -DGGML_NATIVE=OFF -DGGML_OPENMP=OFF -DCMAKE_EXE_LINKER_FLAGS=-static)

# 2. llama.cpp -> llama-server
[ -d "$B/llama.cpp" ] || git clone --depth 1 https://github.com/ggml-org/llama.cpp "$B/llama.cpp"
cmake -S "$B/llama.cpp" -B "$B/llama.cpp/build" "${COMMON[@]}" \
  -DLLAMA_CURL=OFF -DLLAMA_OPENSSL=OFF -DLLAMA_BUILD_TESTS=OFF -DLLAMA_BUILD_EXAMPLES=OFF
cmake --build "$B/llama.cpp/build" --target llama-server -j"$(nproc)"
cp "$B/llama.cpp/build/bin/llama-server" "$B/out/"

# 3. whisper.cpp -> whisper-cli
[ -d "$B/whisper.cpp" ] || git clone --depth 1 https://github.com/ggml-org/whisper.cpp "$B/whisper.cpp"
cmake -S "$B/whisper.cpp" -B "$B/whisper.cpp/build" "${COMMON[@]}" \
  -DWHISPER_BUILD_TESTS=OFF -DWHISPER_SDL2=OFF -DWHISPER_CURL=OFF
cmake --build "$B/whisper.cpp/build" --target whisper-cli -j"$(nproc)"
cp "$B/whisper.cpp/build/bin/whisper-cli" "$B/out/"

echo
echo "Built (static aarch64):"
ls -la "$B/out"
echo "Copy to the Jetson and strip there (binutils on the Jetson handles arm64):"
echo "  scp $B/out/* <user>@<jetson>:/tmp/ && ssh <user>@<jetson> 'mkdir -p ~/.local/bin && for f in llama-server whisper-cli; do strip -o ~/.local/bin/\$f /tmp/\$f; done'"
