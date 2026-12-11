/* gb_wasm.c -- the OpenUI Lang DMG-01 cartridge running in WebAssembly.
 *
 * One emulated Game Boy (peanut_gb, header only) with minigb_apu for sound and
 * the C99 OpenUI Lang -> Link Cable compiler attached to the serial port.  The
 * JavaScript console only sees the small ABI exported at the bottom: it pushes
 * joypad bits, streams OpenUI Lang text, reads a 160x144 RGBA framebuffer and
 * a float audio block, and asks for JSON counters.
 *
 * Everything is synchronous and allocation free after gbw_init().  No
 * pthreads, no SharedArrayBuffer, no filesystem.
 */

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "minigb_apu.h"
#include "openui_gb_compiler.h"
#include "protocol.h"
#include "embedded_rom.h"

#if defined(__EMSCRIPTEN__)
#include <emscripten/emscripten.h>
#define GBW_EXPORT EMSCRIPTEN_KEEPALIVE
#else
#define GBW_EXPORT
#endif

/* minigb_apu is wired into peanut_gb through these two functions. */
uint8_t audio_read(uint16_t addr);
void audio_write(uint16_t addr, uint8_t val);

#define ENABLE_RTC   0
#define ENABLE_SOUND 1
#define ENABLE_LCD   1
#include "peanut_gb.h"

#define GBW_W 160
#define GBW_H 144
#define GBW_HEX_SHOWN 5U

static struct gb_s gb;
static struct minigb_apu_ctx apu;
static int initialised;

static uint8_t framebuffer[GBW_W * GBW_H * 4];

/* minigb_apu sizes its block from a floating point clock ratio, so the buffers
 * are fixed and generous (1096 samples at 32 kHz) and every copy is clamped. */
#define GBW_AUDIO_MAX 2048U
static audio_sample_t audio_s16[GBW_AUDIO_MAX];
static float audio_f32[GBW_AUDIO_MAX];

/* ---- Link Cable state --------------------------------------------------- */

static openui_gb *ctx;

/* Host -> cartridge byte queue: exactly what a real host shifts down SB. */
static uint8_t cable[4096];
static size_t cable_len, cable_pos;

/* Cartridge -> host trace, most recent bytes only. */
static uint8_t tx_tail[64];
static unsigned tx_written;
static unsigned tx_frames;

static unsigned rx_bytes;
static uint8_t rx_head_bytes[GBW_HEX_SHOWN];
static unsigned rx_written;

/* A 0x5A frame is five bytes; the host resyncs on the magic because peanut_gb
 * reports the idle 0x00 of an empty shifter cycle as a byte. */
static uint8_t frame[UI_TX_FRAME_LEN];
static unsigned frame_pos;
static int finished;

static char stats_json[1024];

/* Four display ramps, matching the cartridge's own palette table. */
static const uint8_t ramps[4][4][3] = {
    { /* 0: DMG olive */
        { 0x9B, 0xBC, 0x0F }, { 0x8B, 0xAC, 0x0F },
        { 0x30, 0x62, 0x30 }, { 0x0F, 0x38, 0x0F }
    },
    { /* 1: Pocket grey */
        { 0xFF, 0xFF, 0xFF }, { 0xA9, 0xA9, 0xA9 },
        { 0x54, 0x54, 0x54 }, { 0x00, 0x00, 0x00 }
    },
    { /* 2: Burnt ember */
        { 0xFF, 0xC8, 0x80 }, { 0xD0, 0x78, 0x38 },
        { 0x78, 0x28, 0x10 }, { 0x18, 0x08, 0x08 }
    },
    { /* 3: Night cyan */
        { 0xC8, 0xF8, 0xFF }, { 0x58, 0xB8, 0xD8 },
        { 0x18, 0x50, 0x78 }, { 0x04, 0x10, 0x20 }
    }
};
static int ramp_idx;

/* ---- peanut_gb callbacks ------------------------------------------------ */

static uint8_t cb_rom(struct gb_s *g, const uint_fast32_t addr)
{
    (void)g;
    return kOpenUiRom[addr & (OPENUI_ROM_BYTES - 1U)];
}

static uint8_t cb_ram_read(struct gb_s *g, const uint_fast32_t addr)
{
    (void)g;
    (void)addr;
    return 0;
}

static void cb_ram_write(struct gb_s *g, const uint_fast32_t addr,
                         const uint8_t v)
{
    (void)g;
    (void)addr;
    (void)v;
}

static void cb_error(struct gb_s *g, const enum gb_error_e e,
                     const uint16_t addr)
{
    (void)g;
    (void)e;
    (void)addr;
}

static void cb_lcd(struct gb_s *g, const uint8_t *pixels,
                   const uint_fast8_t line)
{
    unsigned x;

    (void)g;
    if (line >= GBW_H)
        return;
    for (x = 0; x < GBW_W; x++) {
        const uint8_t *c = ramps[ramp_idx][pixels[x] & 3U];
        uint8_t *p = &framebuffer[((size_t)line * GBW_W + x) * 4];

        p[0] = c[0];
        p[1] = c[1];
        p[2] = c[2];
        p[3] = 0xFF;
    }
}

/* Every byte the cartridge clocks out, including the disposable wake byte and
 * the idle level of a listening shifter, exactly like a logic analyser on the
 * cable.  The compiler's parser resynchronises on the 0x5A magic. */
static void cb_tx(struct gb_s *g, const uint8_t b)
{
    (void)g;
    tx_tail[tx_written++ & 63U] = b;

    if (frame_pos == 0U && b != UI_TX_MAGIC)
        return;
    frame[frame_pos++] = b;
    if (frame_pos < UI_TX_FRAME_LEN)
        return;
    frame_pos = 0;
    openui_gb_rx_byte(ctx, frame[0]);
    openui_gb_rx_byte(ctx, frame[1]);
    openui_gb_rx_byte(ctx, frame[2]);
    openui_gb_rx_byte(ctx, frame[3]);
    if (openui_gb_rx_byte(ctx, frame[4]) == 1)
        tx_frames++;
}

static enum gb_serial_rx_ret_e cb_rx(struct gb_s *g, uint8_t *out)
{
    (void)g;
    if (cable_pos >= cable_len) {
        cable_len = openui_gb_read(ctx, cable, sizeof(cable));
        cable_pos = 0;
        if (cable_len == 0)
            return GB_SERIAL_RX_NO_CONNECTION;
    }
    *out = cable[cable_pos++];
    rx_head_bytes[rx_written++ % GBW_HEX_SHOWN] = *out;
    rx_bytes++;
    return GB_SERIAL_RX_SUCCESS;
}

uint8_t audio_read(uint16_t addr)
{
    return minigb_apu_audio_read(&apu, addr);
}

void audio_write(uint16_t addr, uint8_t val)
{
    minigb_apu_audio_write(&apu, addr, val);
}

/* ---- helpers ------------------------------------------------------------ */

static void hex_tail(char *dst, size_t cap, const uint8_t *ring, unsigned n,
                     unsigned written, unsigned shown)
{
    unsigned i, count = written < shown ? written : shown;

    if (cap == 0)
        return;
    dst[0] = 0;
    for (i = 0; i < count; i++) {
        unsigned idx = (written - count + i) % n;
        size_t at = strlen(dst);

        if (at + 3U >= cap)
            break;
        snprintf(dst + at, cap - at, i ? " %02X" : "%02X", ring[idx]);
    }
}

static void state_json(char *dst, size_t cap)
{
    int i, n;
    size_t used = 0;

    if (cap == 0)
        return;
    dst[0] = 0;
    used = (size_t)snprintf(dst, cap, "{");
    n = openui_gb_state_count(ctx);
    for (i = 0; i < n && used + 32U < cap; i++) {
        int value = 0;
        const char *name = openui_gb_state_name(ctx, i, &value);

        if (!name)
            continue;
        used += (size_t)snprintf(dst + used, cap - used, "%s\"%s\":%d",
                                 used > 1U ? "," : "", name, value);
    }
    snprintf(dst + used, cap - used, "}");
}

/* ---- lifecycle ---------------------------------------------------------- */

GBW_EXPORT int gbw_init(void)
{
    if (initialised)
        return 0;
    ctx = openui_gb_new();
    if (!ctx)
        return -1;
    minigb_apu_audio_init(&apu);
    if (gb_init(&gb, cb_rom, cb_ram_read, cb_ram_write, cb_error, NULL) !=
        GB_INIT_NO_ERROR)
        return -2;
    gb_init_lcd(&gb, cb_lcd);
    gb_init_serial(&gb, cb_tx, cb_rx);
    memset(framebuffer, 0xFF, sizeof(framebuffer));
    initialised = 1;
    return 0;
}

GBW_EXPORT void gbw_reset(void)
{
    if (!initialised)
        return;
    gb_reset(&gb);
    openui_gb_reset(ctx);
    cable_len = cable_pos = 0;
    tx_written = rx_written = 0;
    tx_frames = 0;
    rx_bytes = 0;
    frame_pos = 0;
    finished = 0;
    memset(framebuffer, 0xFF, sizeof(framebuffer));
}

/* One 16.743 ms frame: 70224 SM83 cycles, one LCD frame, one APU block. */
GBW_EXPORT void gbw_step_frame(void)
{
    int i, n;

    if (!initialised)
        return;
    gb_run_frame(&gb);
    minigb_apu_audio_callback(&apu, audio_s16);
    n = (int)AUDIO_SAMPLES_TOTAL;
    if (n > (int)GBW_AUDIO_MAX)
        n = (int)GBW_AUDIO_MAX;
    for (i = 0; i < n; i++)
        audio_f32[i] = (float)audio_s16[i] / 32768.0f;
}

/* ---- surfaces ----------------------------------------------------------- */

GBW_EXPORT uint8_t *gbw_fb_ptr(void)
{
    return framebuffer;
}

GBW_EXPORT float *gbw_audio_ptr(void)
{
    return audio_f32;
}

GBW_EXPORT int gbw_audio_samples(void)
{
    return (int)AUDIO_SAMPLES_TOTAL;
}

/* Bit order matches the DMG joypad register: 1 = held down. */
GBW_EXPORT void gbw_set_joypad(int mask)
{
    if (!initialised)
        return;
    gb.direct.joypad = (uint8_t)~((uint8_t)mask & 0xFFU);
}

GBW_EXPORT void gbw_set_palette(int idx)
{
    if (idx < 0 || idx > 3)
        idx = 0;
    ramp_idx = idx;
}

/* ---- OpenUI Lang -------------------------------------------------------- */

GBW_EXPORT int gbw_compile_and_stream(const char *src)
{
    if (!ctx || !src)
        return -1;
    cable_len = cable_pos = 0;
    finished = 1;
    return openui_gb_compile(ctx, src);
}

GBW_EXPORT int gbw_feed_chunk(const char *chunk, int is_last)
{
    int n = 0;

    if (!ctx || !chunk)
        return -1;
    n = openui_gb_feed(ctx, chunk, strlen(chunk));
    if (n < 0)
        return -1;
    if (is_last) {
        int done = openui_gb_finish(ctx);

        finished = 1;
        if (done > 0)
            n += done;
    } else {
        finished = 0;
    }
    return n;
}

GBW_EXPORT const char *gbw_drain_events_json(void)
{
    return ctx ? openui_gb_events_json(ctx) : "[]";
}

GBW_EXPORT const char *gbw_get_stats_json(void)
{
    char txhex[3 * GBW_HEX_SHOWN + 1];
    char rxhex[3 * GBW_HEX_SHOWN + 1];
    char states[384];
    int ready;

    if (!ctx)
        return "{\"ready\":false}";

    ready = finished && openui_gb_pending(ctx) == 0 && cable_pos >= cable_len;

    hex_tail(txhex, sizeof(txhex), tx_tail, 64U, tx_written, GBW_HEX_SHOWN);
    hex_tail(rxhex, sizeof(rxhex), rx_head_bytes, GBW_HEX_SHOWN, rx_written,
             GBW_HEX_SHOWN);
    state_json(states, sizeof(states));

    snprintf(stats_json, sizeof(stats_json),
             "{\"rxBytes\":%u,\"tx_bytes\":%u,\"txFrames\":%u,\"lastTxHex\":\"%s\","
             "\"lastRxHex\":\"%s\",\"stateJson\":%s,\"wramUsed\":%u,"
             "\"activeTab\":%d,\"ready\":%s,\"packets\":%lu,\"pending\":%lu,"
             "\"drops\":%lu,\"toggles\":%d,\"actions\":%d,\"states\":%d,"
             "\"bytesEmitted\":%lu,\"sb\":%u,\"sc\":%u}",
             rx_bytes, tx_written, tx_frames, txhex, rxhex, states,
             (unsigned)OPENUI_WRAM_USED, openui_gb_active_tab(ctx),
             ready ? "true" : "false",
             (unsigned long)openui_gb_packet_count(ctx),
             (unsigned long)openui_gb_pending(ctx),
             (unsigned long)openui_gb_queue_dropped(ctx),
             openui_gb_toggle_count(ctx), openui_gb_action_count(ctx),
             openui_gb_state_count(ctx),
             (unsigned long)openui_gb_bytes_emitted(ctx),
             (unsigned)gb.hram_io[IO_SB], (unsigned)gb.hram_io[IO_SC]);
    return stats_json;
}

/* ---- canonical ABI names used by web-dist/index.html ------------------- */

GBW_EXPORT void gbw_frame(void)
{
    gbw_step_frame();
}

GBW_EXPORT uint8_t *gbw_framebuffer_ptr(void)
{
    return gbw_fb_ptr();
}

GBW_EXPORT int gbw_audio_len(void)
{
    return gbw_audio_samples();
}

GBW_EXPORT int gbw_feed_openui(const char *text, int len)
{
    if (!ctx || !text || len < 0)
        return -1;
    return openui_gb_feed(ctx, text, (size_t)len);
}

GBW_EXPORT int gbw_compile_openui(const char *text)
{
    return gbw_compile_and_stream(text);
}

GBW_EXPORT int gbw_finish_openui(void)
{
    int n;

    if (!ctx)
        return -1;
    n = openui_gb_finish(ctx);
    finished = 1;
    return n;
}

GBW_EXPORT const char *gbw_get_link_stats_json(void)
{
    return gbw_get_stats_json();
}

/* ---- cartridge download ------------------------------------------------- */

GBW_EXPORT const uint8_t *gbw_rom_ptr(void)
{
    return kOpenUiRom;
}

GBW_EXPORT int gbw_rom_len(void)
{
    return (int)kOpenUiRomLen;
}
