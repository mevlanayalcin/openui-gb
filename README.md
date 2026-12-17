# Burn the Cartridge · OpenUI on a Game Boy

**[Press A in the live demo](https://mevlanayalcin.github.io/openui-gb/)** · [Watch the browser-emulator capture](demo/openui_gb_demo.mp4) · [Download the ROM](rom/openui.gb)

The video uses the earlier demo’s chiptune soundtrack, not synchronized live audio.

A payments API is down. Your pager is a Game Boy. Can you silence it from a 32 KiB cartridge?

[![The emulator running Incident War-Room alongside its OpenUI source and return counter](demo/console.png)](https://mevlanayalcin.github.io/openui-gb/)

### Try the round trip

1. Open the console. The incident is simulated; the ROM is running in a browser emulator. No login, API key or model call is needed.
2. **Press A**. Watch the LCD checkbox and the `0x5A` counter. The cartridge replies with a five-byte frame. The host updates `$mute.pager` and sends the updated page back.
3. Press A again to reverse it. Or change `Payments API` in the OpenUI source and choose **Compile instantly** to put your own service name on the LCD.

The host parses OpenUI Lang. The Game Boy draws the interface in four shades at 160 × 144 and handles input. The browser demo emulates the serial link; this is not footage of a physical console. Presets are authored examples; live model streaming is optional.

## Architecture

```
OpenUI Lang 1.0 source                    bridge/openui_gb_compiler.c
widgets, charts, $state, @Set             C99, fixed buffers, no deps
        |                                          |
        +------------- compile / feed --------------+
                           |
                0xA5 packets, xor8 checked
                           |
       Link Cable   8192 baud   SB=0xFF01   SC=0xFF02
                           |
        +------------------+------------------+
        |                                     |
   SM83 @ 4.19 MHz                     160x144 LCD, 4 shades
   8 KiB WRAM: 1024 B ISR RX ring       250 tiles: font 0..189,
   32 B TX queue, 48x20 cell grid       fill 190..198, box 199..206,
   8 KiB VRAM: BG ring map (32 rows),   sparkline bank 216..247
   SCY scroll                          4-ch APU: pulse x2, wave, noise
        |                                     |
        +------------- 0x5A frames -----------+
              TX_ACTION / TX_TOGGLE / TX_TAB
                           |
     openui_gb_tx_frame() -> $state -> re-stream the page
```

The cartridge is a dumb terminal with a real renderer: the ISR feeds a ring buffer, the parser writes a 48x20 WRAM cell grid, and only the row just outside the viewport is rewritten per VBlank, so a 48-row page scrolls one tile row per frame without tearing. With no cable attached it boots into its own demos.

## Link Cable wire format

Host -> Game Boy:

```
0xA5  opcode  len  payload[len]  xor8
xor8 = opcode ^ len ^ payload[0] ^ ... ^ payload[len-1]
```

- `0xA5` is the resync marker and is not covered by `xor8`; after a bad checksum the receiver hunts for the next `0xA5`.
- `len == 0` is legal for opcodes that carry no payload.
- `0xFF` is the idle byte on an unattached line and never appears inside a frame.

Game Boy -> host:

```
0x5A  tx_op  arg0  arg1  xor8
xor8 = tx_op ^ arg0 ^ arg1
```

- Fixed five bytes: no length byte, the host drains on `0x5A` and takes exactly five.
- A DMG shifter caught mid-cycle swallows the byte written with the start bit, so the ROM may emit one disposable `0x00` wake byte first. Hosts skip everything until `0x5A`.

Link parameters: 8 data bits, no parity, 8,192 baud, external clock to listen (`SC = 0x80`), internal clock to transmit (`SC = 0x81`). RX ring 1,024 bytes, TX queue 32 bytes with a power-of-two mask.

### Host -> GB opcodes

| Opcode | Name | Payload |
| --- | --- | --- |
| `0x01` | `OP_CLEAR` | none |
| `0x02` | `OP_HEADER` | `[tlen][title][slen][subtitle]` |
| `0x03` | `OP_TEXT` | `[flags][len][text]` |
| `0x04` | `OP_METRIC` | `[trend][llen][label][vlen][value]` |
| `0x05` | `OP_BAR_CHART` | `[count][tlen][title][count x (label3, height1)]` |
| `0x06` | `OP_LINE_CHART` | `[count][tlen][title][count x point]` |
| `0x07` | `OP_CARD_BEGIN` | none |
| `0x08` | `OP_CARD_END` | none |
| `0x09` | `OP_TABS` | `[active][count][len][label\|label\|...]` |
| `0x0A` | `OP_BUTTON` | `[action_id][len][label]` |
| `0x0B` | `OP_TOGGLE` | `[state_id][value][len][label]` |
| `0x0C` | `OP_CALLOUT` | `[kind][len][text]` |
| `0x0D` | `OP_TABLE_ROW` | `[llen][left][rlen][right]` |
| `0x0E` | `OP_STREAM_DONE` | none |

### GB -> host frames

| Opcode | Name | Args | Fired by |
| --- | --- | --- | --- |
| `0x01` | `TX_ACTION` | `(action_id, 0)` | A on a `Button` |
| `0x02` | `TX_TOGGLE` | `(state_id, new_value)` | A on a `SwitchGroup` / `CheckBoxGroup` item |
| `0x03` | `TX_TAB` | `(new_active, 0)` | A or D-Pad left/right on `Tabs` |

OpenUI components map to those opcodes in `bridge/openui_gb_compiler.h`: `CardHeader` / `InlineHeader` to `OP_HEADER`; `Text` / `BoldText` / `MarkDownRenderer` to `OP_TEXT`; `MetricIndicatorInline` to `OP_METRIC`; `BarChart` to `OP_BAR_CHART`; `LineChart` / `AreaChart` to `OP_LINE_CHART`; `Card` to `OP_CARD_BEGIN`..`OP_CARD_END`; `Tabs` + `TabItem` to `OP_TABS`; `Button` to `OP_BUTTON` plus an action table; `SwitchGroup` / `CheckBoxGroup` to `OP_TOGGLE` bound to `$state`; `Callout` to `OP_CALLOUT`; `Table` / `Col` / `EntityList` / `Steps` / `List` to `OP_TABLE_ROW`. Syntax the DMG has no widget for (member access, `@Count` / `@Sort`, custom functions) evaluates to null or zero instead of aborting the page.

## Verified results

| Artifact | Measured |
| --- | --- |
| `rom/openui.gb` | 32,768 bytes, header checksum `0x83`, global checksum `0x5E63`, SHA-256 `5a73d15a…a2630ce`, title `OPENUI`, cart/ROM/RAM type `00/00/00`, no CGB flag |
| `tools/boot_test` | `RESULT: PASS (0 failures, 1221 frames emulated)` |
| `tests/gb_e2e_test` | `RESULT: PASS (0 failures)`, 3,838 frames, 42 packets / 843 bytes, 0 dropped, 5 screenshots at 640x576 |
| `web-dist/openui_gb.wasm` | 130,073 bytes, magic `0061736d01000000`, 0 pthread and 0 SharedArrayBuffer references |

What the two harnesses actually assert, from `artifacts/gb_test_report.txt` and `artifacts/gb_wasm_verify.txt`:

- Streaming: the first packet leaves the compiler after 61 of 110 bytes are fed (43 bytes queued); the Tokyo page arrives as 13 packets with none dropped; `OP_STREAM_DONE` flips the status bar to `[@RX:0142 A:OK LINK]`.
- Charts: the SaaS page fills 8 bar tiles and plots 17/32 sparkline tiles; the Live Burn page has the BG map reference 32 sparkline tiles.
- Interaction: A on the switch emits `TX_TOGGLE(1,1)`, `$mute.pager` becomes 1, and the LCD hash changes (`0x92C49E27`); A on the button emits `TX_ACTION(1,0)`, applies `@Set($mute, false)` and records the `@ToAssistant` callback (`0x0B8D9DFC`).
- Palettes: SELECT walks BGP `0xE4` -> `0xC9` -> `0x1B` -> `0x93` -> `0xE4`.
- Offline demos: START streams 13 / 9 / 13 ops, wraps 3 -> 1, and B returns to the title.
- Web delivery: all four files served HTTP 200 with disk-matching SHA-256 from `python3 -m http.server`.

Reproduce:

```sh
python3 tools/verify_rom.py rom/openui.gb   # header, logo, checksums, size
make check                                  # verify_rom + boot_test, 1221 frames
make e2e                                    # 3838 frames, screenshots, report
```

## Run it

### Browser console

```sh
git clone --branch gh-pages --single-branch https://github.com/mevlanayalcin/openui-gb.git web-dist
cd web-dist
python3 -m http.server 8000
# http://127.0.0.1:8000/
```

Serve over HTTP; `file://` breaks the wasm fetch. The build is single-threaded on purpose: no `-pthread`, no `SharedArrayBuffer`, no COOP/COEP headers needed.

- Five presets (Tokyo Weekend, SaaS Revenue, Live Burn, Incident War-Room, Launch Checklist), an editor, and `Stream to DMG` / `Compile instantly` / `Reset`.
- Optional live source: paste a Nebius Token Factory API key in the page and the host streams the model reply into the cable statement by statement. The key stays in the tab, is never stored, and is never sent to the cartridge; only the browser talks to `https://api.studio.nebius.ai/v1/chat/completions` (endpoint and model are editable).
- Live link monitor: host->GB hex, GB->host hex, RX/TX byte counters, `0x5A` frame count, queue depth, ROM and WRAM gauges, plus a `Download 32 KB ROM` link.
- Keyboard: arrows, `Z` = A, `X` = B, `Enter` = START, `Shift` = SELECT.

### Standalone cartridge

`rom/openui.gb` is committed. Open it in a DMG-compatible emulator such as mGBA or SameBoy. This release was tested in emulation only.

- `START` cycles three offline demos, `SELECT` cycles the four palettes, `B` returns to the title.
- Desktop emulators link two running cartridges to each other; they do not hand a host process raw bytes on `SB` / `SC`. The streaming path is exercised by the in-repo `peanut_gb` harness (`tools/boot_test`, `tests/gb_e2e_test`) and by the browser console, both of which drive the serial registers directly.

### Build from source

Needs GBDK-2020 for the cartridge, a C99 host compiler, `python3`, and Docker with the `emscripten/emsdk` image for the wasm build. `third_party/` is ignored by git, so fetch the reference emulator once (the bundled copy is Peanut-GB `d0bcca7`):

```sh
git clone https://github.com/deltabeard/Peanut-GB.git third_party/peanut_gb
export GBDK_HOME=/path/to/gbdk-2020   # default: ../tools/gbdk
make -C rom                           # -> rom/openui.gb
make -C rom check                     # size, logo, header/global checksum
make                                  # ROM + tools/boot_test
make check                            # verify_rom + boot_test
make e2e                              # screenshots + ../artifacts/gb_test_report.txt
sh web/build_wasm.sh .                # -> web-dist/
```

`web/build_wasm.sh` embeds `rom/openui.gb` (plus the linker's WRAM figure) into `web/embedded_rom.h`, compiles `web/gb_wasm.c` + the compiler + `minigb_apu` with `emcc -O3`, then copies `rom/openui.gb` and `web/index.html` into `web-dist/` so the directory is the whole site. The audited delivery measured 130,073 bytes; rebuilds sit in the same 127 KiB range, with the byte count moving by a few hundred across emcc revisions and source edits.

## Controls

| Input | Cartridge | Browser |
| --- | --- | --- |
| D-Pad up / down | scroll 1 row per VBlank, move focus | arrows |
| D-Pad left / right | switch tab | arrows |
| A | activate focused button / toggle / tab, emit `0x5A` frame | `Z` |
| B | back to title | `X` |
| START | cycle offline demos | `Enter` |
| SELECT | cycle the 4 DMG palettes | `Shift` |

## Repository map

```
bridge/   openui_gb_compiler.[ch]   OpenUI Lang 1.0 -> 0xA5 packets, C99
rom/      Makefile, include/protocol.h
          src/main.c (renderer, link, demos), src/tiles.c, src/audio.c
          openui.gb (the committed 32 KiB cartridge)
tools/    boot_test.c, verify_rom.py, embed_rom.py, gen_font.py
tests/    gb_e2e_test.c             byte-streamed end-to-end + PNG screenshots
web/      gb_wasm.c, index.html, build_wasm.sh, emcc_build.sh
```

## Budget

| Constraint | Value |
| --- | --- |
| Packet payload | 240 bytes |
| Virtual screen | 20 x 48 tiles, 17 rows visible (136 px) above the status bar |
| Widgets per page | 12 |
| Label | 22 characters |
| Bar chart | 5 bars, up to 16 px tall |
| Line chart | 2..16 points, one shared 32-tile bank per page |
| Tabs | 6 tabs, 12-character labels |
| Compiler window | 4,096 bytes of source, 40 statements |
| Static WRAM | 3,135 of 8,192 bytes (linker heap at `0xCC3F`) |

## License

MIT, see `LICENSE`. Copyright (c) 2026 Mevlana Yalcin / BedirAI.
