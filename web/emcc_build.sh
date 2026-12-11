#!/bin/bash
# The emcc command line, kept in its own file so the flags need no quoting
# through docker run.  Executed inside emscripten/emsdk from /src.
set -euo pipefail

mkdir -p web-dist

emcc \
    -O3 \
    -std=c99 \
    -Wall -Wextra -Wno-unused-parameter \
    -DMINIGB_APU_AUDIO_FORMAT_S16SYS \
    -Ibridge -Irom/include -Iweb \
    -Ithird_party/peanut_gb \
    -Ithird_party/peanut_gb/examples/sdl2/minigb_apu \
    -o web-dist/openui_gb.js \
    web/gb_wasm.c \
    bridge/openui_gb_compiler.c \
    third_party/peanut_gb/examples/sdl2/minigb_apu/minigb_apu.c \
    -sWASM=1 \
    -sMODULARIZE=0 \
    -sENVIRONMENT=web \
    -sFILESYSTEM=0 \
    -sALLOW_MEMORY_GROWTH=0 \
    -sNO_EXIT_RUNTIME=1 \
    -sSTACK_SIZE=131072 \
    -sEXPORTED_RUNTIME_METHODS='["ccall","cwrap","UTF8ToString","stringToUTF8","lengthBytesUTF8","HEAPU8","HEAPF32"]' \
    -sEXPORTED_FUNCTIONS='["_malloc","_free","_gbw_init","_gbw_reset","_gbw_step_frame","_gbw_fb_ptr","_gbw_audio_ptr","_gbw_audio_samples","_gbw_set_joypad","_gbw_set_palette","_gbw_compile_and_stream","_gbw_feed_chunk","_gbw_drain_events_json","_gbw_get_stats_json","_gbw_rom_ptr","_gbw_rom_len","_gbw_frame","_gbw_framebuffer_ptr","_gbw_audio_len","_gbw_feed_openui","_gbw_compile_openui","_gbw_finish_openui","_gbw_get_link_stats_json"]'

echo "emcc: web-dist/openui_gb.js + web-dist/openui_gb.wasm"
