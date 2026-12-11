#!/bin/sh
# Build the WebAssembly DMG-01 console into web-dist/.
#
#   sh web/build_wasm.sh .        (or: make wasm)
#
# The host only needs Docker: the compile itself runs inside the stock
# emscripten/emsdk image.  Single threaded on purpose -- no -pthread, no
# SharedArrayBuffer, no COOP/COEP headers -- so the page also loads from a
# plain `python3 -m http.server`.
set -eu

ROOT=${1:-.}
cd "$ROOT"

DOCKER=${DOCKER:-sudo -n docker}
IMAGE=${EMSDK_IMAGE:-emscripten/emsdk:latest}

# 1. rom/openui.gb -> web/embedded_rom.h (plus the linker's WRAM figure).
python3 tools/embed_rom.py rom/openui.gb rom/openui.map web/embedded_rom.h

# 2. Compile the emulator, the compiler and the ROM into one .wasm.
$DOCKER run --rm -v "$(pwd)":/src -w /src "$IMAGE" bash web/emcc_build.sh

# 3. Docker writes as root; hand the artifacts back to the caller.
$DOCKER run --rm -v "$(pwd)":/src -w /src "$IMAGE" \
    chown -R "$(id -u):$(id -g)" web-dist

# 4. The console page and the genuine 32 KiB cartridge, so web-dist/ is the
#    whole site and nothing else has to be copied by hand.
cp web/index.html web-dist/index.html
cp rom/openui.gb web-dist/openui.gb

echo "built:"
ls -l web-dist/index.html web-dist/openui_gb.js web-dist/openui_gb.wasm web-dist/openui.gb
