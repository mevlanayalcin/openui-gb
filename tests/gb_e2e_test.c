/* gb_e2e_test.c -- end to end: OpenUI Lang -> C99 compiler -> Link Cable ->
 * emulated DMG-01 (peanut_gb) -> VRAM -> 640x576 PNG.
 *
 * For every page the test streams the OpenUI source byte by byte through
 * openui_gb_feed(), clocks the resulting 0xA5 packets down the emulated serial
 * port, runs the real rom/openui.gb, and inspects what the cartridge actually
 * drew in VRAM before saving an authentic DMG screenshot.
 *
 *   tests/gb_e2e_test [rom/openui.gb] [artifacts_dir]
 *
 * Artifacts written:
 *   <artifacts>/gb_screenshots/01_gb_title.png ... 05_gb_incident_controls.png
 *   <artifacts>/gb_test_report.txt
 *
 * Build: cc -O2 -std=c99 -Wall -Wextra -I rom/include -I rom/src \
 *           -I third_party/peanut_gb -I bridge \
 *           -o tests/gb_e2e_test tests/gb_e2e_test.c bridge/openui_gb_compiler.c
 */

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#ifndef _WIN32
#include <sys/stat.h>
#include <sys/types.h>
#endif

#include "peanut_gb.h"
#include "protocol.h"
#include "tiles.h"
#include "openui_gb_compiler.h"

#define ROM_BYTES 32768
#define SCALE 4
#define SHOT_W (160 * SCALE)
#define SHOT_H (144 * SCALE)

/* ---- cartridge + emulator ---------------------------------------------- */

static uint8_t rom[ROM_BYTES];
static size_t rom_len;
static struct gb_s gb;
static uint8_t fb[144][160];
static int frame_no;
static int fails;
static FILE *report;

/* ---- host <-> cartridge cable ------------------------------------------ */

static openui_gb *ctx;
static uint8_t cable[8192];
static size_t cable_len, cable_pos;
static uint8_t txlog[8192];
static size_t txlen;
static int tx_count;
static int tx_op[64], tx_a0[64], tx_a1[64];

/* ---- reporting --------------------------------------------------------- */

static void say(const char *fmt, ...)
{
    va_list ap;
    char line[1024];

    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    printf("%s\n", line);
    if (report)
        fprintf(report, "%s\n", line);
    fflush(stdout);
}

static int check(int cond, const char *fmt, ...)
{
    va_list ap;
    char line[1024];
    char mark[8];

    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    snprintf(mark, sizeof(mark), cond ? "ok  " : "FAIL");
    say("  %s %s", mark, line);
    if (!cond)
        fails++;
    return cond;
}

/* ---- peanut_gb callbacks ----------------------------------------------- */

static uint8_t cb_rom(struct gb_s *g, const uint_fast32_t addr)
{
    (void)g;
    return rom[addr % rom_len];
}

static uint8_t cb_ram_read(struct gb_s *g, const uint_fast32_t addr)
{
    (void)g;
    (void)addr;
    return 0;
}

static void cb_ram_write(struct gb_s *g, const uint_fast32_t addr, const uint8_t v)
{
    (void)g;
    (void)addr;
    (void)v;
}

static void cb_error(struct gb_s *g, const enum gb_error_e e, const uint16_t addr)
{
    (void)g;
    say("  FATAL emulator error %d at 0x%04X", (int)e, addr);
    exit(2);
}

static void cb_lcd(struct gb_s *g, const uint8_t *pixels, const uint_fast8_t line)
{
    (void)g;
    if (line < 144)
        memcpy(fb[line], pixels, 160);
}

static void cb_tx(struct gb_s *g, const uint8_t b)
{
    (void)g;
    if (txlen < sizeof(txlog))
        txlog[txlen++] = b;
}

/* The cartridge listens with an external clock; every time it opens a
 * transfer window the host answers with the next byte of the OpenUI stream,
 * pulling a fresh batch out of the compiler when the local buffer runs dry. */
static enum gb_serial_rx_ret_e cb_rx(struct gb_s *g, uint8_t *out)
{
    (void)g;
    if (cable_pos < cable_len) {
        *out = cable[cable_pos++];
        return GB_SERIAL_RX_SUCCESS;
    }
    cable_len = openui_gb_read(ctx, cable, sizeof(cable));
    cable_pos = 0;
    if (cable_len) {
        *out = cable[cable_pos++];
        return GB_SERIAL_RX_SUCCESS;
    }
    return GB_SERIAL_RX_NO_CONNECTION;
}

/* ---- helpers ----------------------------------------------------------- */

static void run(int frames)
{
    int i;

    for (i = 0; i < frames; i++) {
        gb_run_frame(&gb);
        frame_no++;
    }
}

static int nonblank(void)
{
    int x, y, n = 0;

    for (y = 0; y < 144; y++)
        for (x = 0; x < 160; x++)
            if (fb[y][x] & 3)
                n++;
    return n;
}

static uint32_t fb_hash(void)
{
    uint32_t h = 2166136261u;
    int x, y;

    for (y = 0; y < 144; y++)
        for (x = 0; x < 160; x++)
            h = (h ^ fb[y][x]) * 16777619u;
    return h;
}

/* Same mapping tiles.c uploads: glyphs 0..94, inverse video at 95..189. */
static uint8_t t_norm(char c) { return (uint8_t)(TILE_FONT + (uint8_t)(c - 32)); }
static uint8_t t_inv(char c)  { return (uint8_t)(TILE_FONT_INV + (uint8_t)(c - 32)); }

static uint8_t bg_tile(int row, int col)
{
    return gb.vram[0x1800 + (row * 32) + col];
}

static uint8_t win_tile(int row, int col)
{
    return gb.vram[0x1C00 + (row * 32) + col];
}

/* peanut joypad bits: 0 = pressed */
#define PAD_A      0x01
#define PAD_B      0x02
#define PAD_SELECT 0x04
#define PAD_START  0x08
#define PAD_RIGHT  0x10
#define PAD_LEFT   0x20
#define PAD_UP     0x40
#define PAD_DOWN   0x80

static void press(uint8_t mask, int frames)
{
    gb.direct.joypad = (uint8_t)~mask;
    run(frames);
    gb.direct.joypad = 0xFF;
    run(3);
}

/* Decode 0x5A frames from the serial log, checking the xor, and hand each one
 * to the compiler exactly as a desktop host would.  peanut_gb reports a byte
 * for every shifter cycle, so resync on the magic just like boot_test. */
static void tx_decode(void)
{
    size_t i = 0, keep;

    while (i + UI_TX_FRAME_LEN <= txlen) {
        if (txlog[i] == UI_TX_MAGIC) {
            uint8_t op = txlog[i + 1];
            uint8_t a0 = txlog[i + 2];
            uint8_t a1 = txlog[i + 3];
            uint8_t x = txlog[i + 4];
            size_t k;

            if (UI_TX_XOR(op, a0, a1) == x) {
                if (tx_count < 64) {
                    tx_op[tx_count] = op;
                    tx_a0[tx_count] = a0;
                    tx_a1[tx_count] = a1;
                    tx_count++;
                }
                for (k = 0; k < UI_TX_FRAME_LEN; k++)
                    openui_gb_rx_byte(ctx, txlog[i + k]);
                i += UI_TX_FRAME_LEN;
                continue;
            }
        }
        i++;
    }
    /* peanut_gb reports one byte per shifter cycle, so a frame can straddle a
     * frame boundary.  Keep the tail (a possible prefix) for the next pass. */
    keep = txlen - i;
    if (keep > 4)
        keep = 4;
    memmove(txlog, txlog + txlen - keep, keep);
    txlen = keep;
}

static void tx_reset(void)
{
    txlen = 0;
    tx_count = 0;
}

static int tx_has(int op, int a0, int a1)
{
    int i;

    for (i = 0; i < tx_count; i++)
        if (tx_op[i] == op && tx_a0[i] == a0 && tx_a1[i] == a1)
            return 1;
    return 0;
}

/* The cartridge's RX counter lives in the window status bar; it is the only
 * view we have of its internal 256 byte ring.  A page is settled when that
 * counter has stopped moving, the compiler queue is empty and the cable is
 * dry for a full second of emulated frames (chart tiles upload four per
 * VBlank, so drawing outlives parsing). */
static int rx_counter(void)
{
    int v = 0, i;

    /* The bar prints the RX byte counter in hex (see status_frame). */
    for (i = 4; i <= 7; i++) {
        int t = (int)win_tile(0, i);
        int d;

        if (t >= (int)t_norm('0') && t <= (int)t_norm('9'))
            d = t - (int)t_norm('0');
        else if (t >= (int)t_norm('A') && t <= (int)t_norm('F'))
            d = 10 + t - (int)t_norm('A');
        else
            return -1;
        v = v * 16 + d;
    }
    return v;
}

/* The status bar shows LINK once OP_STREAM_DONE has been parsed, which is the
 * cartridge's own "page complete" flag.  Waiting on it instead of on the byte
 * counter matters: reception finishes long before the SM83 has drawn the
 * table rows and uploaded the chart tiles. */
static int page_complete(void)
{
    static const char want[4] = { 'L', 'I', 'N', 'K' };
    int i;

    for (i = 0; i < 4; i++) {
        int t = (int)win_tile(0, 14 + i);

        if (t != (int)t_norm(want[i]))
            return 0;
    }
    return 1;
}

static void drain(int max_frames)
{
    int settle = 0, i;

    for (i = 0; i < max_frames && settle < 45; i++) {
        gb_run_frame(&gb);
        frame_no++;
        tx_decode();
        if (page_complete() && openui_gb_pending(ctx) == 0 &&
            cable_pos >= cable_len)
            settle++;
        else
            settle = 0;
    }
    /* A page can legitimately never reach LINK (e.g. a probe with no
     * OP_STREAM_DONE yet); give the LCD a moment either way. */
    if (settle < 45) {
        int counter = rx_counter();
        (void)counter;
        run(45);
        tx_decode();
    }
}

static void status_row(char *out, size_t cap);

/* Stream an OpenUI program one character at a time, running the cartridge
 * between characters so packets really do travel mid-program. */
static void stream_source(const char *src, int frames_per_char)
{
    size_t i, n = strlen(src);

    openui_gb_reset(ctx);
    cable_len = cable_pos = 0;
    tx_reset();
    for (i = 0; i < n; i++) {
        openui_gb_feed(ctx, src + i, 1);
        run(frames_per_char);
        tx_decode();
    }
    openui_gb_finish(ctx);
    drain(600);
    {
        char st[32];

        status_row(st, sizeof(st));
        say("  status bar: [%s]", st);
        say("  status raw: %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X "
            "%02X %02X %02X %02X %02X %02X %02X %02X %02X %02X",
            win_tile(0, 0), win_tile(0, 1), win_tile(0, 2), win_tile(0, 3),
            win_tile(0, 4), win_tile(0, 5), win_tile(0, 6), win_tile(0, 7),
            win_tile(0, 8), win_tile(0, 9), win_tile(0, 10), win_tile(0, 11),
            win_tile(0, 12), win_tile(0, 13), win_tile(0, 14), win_tile(0, 15),
            win_tile(0, 16), win_tile(0, 17), win_tile(0, 18), win_tile(0, 19));
    }
}

/* ======================================================================== */
/* PNG writer: stored deflate blocks, CRC32, Adler32. No dependencies.      */
/* ======================================================================== */

static uint32_t crc_table[256];
static int crc_ready;

static void crc_init(void)
{
    uint32_t c;
    int n, k;

    for (n = 0; n < 256; n++) {
        c = (uint32_t)n;
        for (k = 0; k < 8; k++)
            c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        crc_table[n] = c;
    }
    crc_ready = 1;
}

static uint32_t crc32_buf(const uint8_t *buf, size_t len)
{
    uint32_t c = 0xFFFFFFFFu;
    size_t i;

    if (!crc_ready)
        crc_init();
    for (i = 0; i < len; i++)
        c = crc_table[(c ^ buf[i]) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static uint32_t adler32_buf(const uint8_t *buf, size_t len)
{
    uint32_t a = 1, b = 0;
    size_t i;

    for (i = 0; i < len; i++) {
        a = (a + buf[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    return (b << 16) | a;
}

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

static int write_chunk(FILE *f, const char *type, const uint8_t *data,
                       size_t len)
{
    uint8_t hdr[8];
    uint8_t crcbuf[4];
    uint8_t *tmp;
    uint32_t crc;

    put_be32(hdr, (uint32_t)len);
    memcpy(hdr + 4, type, 4);
    if (fwrite(hdr, 1, 8, f) != 8)
        return 0;
    if (len && fwrite(data, 1, len, f) != len)
        return 0;
    tmp = (uint8_t *)malloc(len + 4);
    if (!tmp)
        return 0;
    memcpy(tmp, type, 4);
    if (len)
        memcpy(tmp + 4, data, len);
    crc = crc32_buf(tmp, len + 4);
    free(tmp);
    put_be32(crcbuf, crc);
    return fwrite(crcbuf, 1, 4, f) == 4;
}

/* zlib stream made of stored (uncompressed) blocks: 5 bytes of framing per
 * 65535 bytes, plus the two byte zlib header and the Adler32 trailer. */
static size_t zlib_store(const uint8_t *raw, size_t rawlen, uint8_t *out)
{
    size_t o = 0, pos = 0;

    out[o++] = 0x78;            /* CM=deflate, CINFO=7, no dict */
    out[o++] = 0x01;            /* FCHECK so the header is a multiple of 31 */
    while (pos < rawlen) {
        size_t n = rawlen - pos;
        int final;

        if (n > 65535)
            n = 65535;
        final = (pos + n >= rawlen);
        out[o++] = (uint8_t)(final ? 1 : 0);
        out[o++] = (uint8_t)(n & 0xFF);
        out[o++] = (uint8_t)((n >> 8) & 0xFF);
        out[o++] = (uint8_t)(~n & 0xFF);
        out[o++] = (uint8_t)((~n >> 8) & 0xFF);
        memcpy(out + o, raw + pos, n);
        o += n;
        pos += n;
    }
    put_be32(out + o, adler32_buf(raw, rawlen));
    o += 4;
    return o;
}

static int write_png(const char *path, const uint8_t *rgb, int w, int h)
{
    FILE *f;
    static const uint8_t sig[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n' };
    uint8_t ihdr[13];
    uint8_t *raw;
    uint8_t *z;
    size_t rawlen = (size_t)h * (1 + (size_t)w * 3);
    size_t zcap, zlen;
    int y, ok;

    raw = (uint8_t *)malloc(rawlen);
    if (!raw)
        return 0;
    for (y = 0; y < h; y++) {
        raw[(size_t)y * (1 + (size_t)w * 3)] = 0;      /* filter: none */
        memcpy(raw + (size_t)y * (1 + (size_t)w * 3) + 1,
               rgb + (size_t)y * (size_t)w * 3, (size_t)w * 3);
    }
    zcap = rawlen + (rawlen / 65535 + 1) * 5 + 8;
    z = (uint8_t *)malloc(zcap);
    if (!z) {
        free(raw);
        return 0;
    }
    zlen = zlib_store(raw, rawlen, z);
    free(raw);

    f = fopen(path, "wb");
    if (!f) {
        free(z);
        return 0;
    }
    put_be32(ihdr, (uint32_t)w);
    put_be32(ihdr + 4, (uint32_t)h);
    ihdr[8] = 8;                    /* bit depth */
    ihdr[9] = 2;                    /* colour type: truecolour RGB */
    ihdr[10] = 0;                   /* deflate */
    ihdr[11] = 0;                   /* adaptive filtering */
    ihdr[12] = 0;                   /* no interlace */

    ok = fwrite(sig, 1, 8, f) == 8;
    ok = ok && write_chunk(f, "IHDR", ihdr, sizeof(ihdr));
    ok = ok && write_chunk(f, "IDAT", z, zlen);
    ok = ok && write_chunk(f, "IEND", NULL, 0);
    if (fclose(f) != 0)
        ok = 0;
    free(z);
    return ok;
}

/* Authentic DMG-01 LCD: the four olive-green shades, 4x nearest neighbour,
 * and the faint dot matrix gap between the LCD's 8x8 pixel cells. */
static const uint8_t dmg_shade[4][3] = {
    { 0x9B, 0xBC, 0x0F },   /* 0 lightest */
    { 0x8B, 0xAC, 0x0F },   /* 1 */
    { 0x30, 0x62, 0x30 },   /* 2 */
    { 0x0F, 0x38, 0x0F }    /* 3 darkest */
};

static void render_dmg(uint8_t *rgb)
{
    int x, y;

    for (y = 0; y < SHOT_H; y++) {
        int sy = y / SCALE;
        int gy = y % SCALE;

        for (x = 0; x < SHOT_W; x++) {
            int sx = x / SCALE;
            int gx = x % SCALE;
            uint8_t shade = (uint8_t)(fb[sy][sx] & 3);
            int r = dmg_shade[shade][0];
            int g = dmg_shade[shade][1];
            int b = dmg_shade[shade][2];

            if (gx == SCALE - 1 || gy == SCALE - 1) {
                r = (r * 232) / 256;
                g = (g * 232) / 256;
                b = (b * 232) / 256;
            }
            rgb[((size_t)y * SHOT_W + (size_t)x) * 3 + 0] = (uint8_t)r;
            rgb[((size_t)y * SHOT_W + (size_t)x) * 3 + 1] = (uint8_t)g;
            rgb[((size_t)y * SHOT_W + (size_t)x) * 3 + 2] = (uint8_t)b;
        }
    }
}

static const char *shot_dir;

static int screenshot(const char *name, const char *label)
{
    uint8_t *rgb = (uint8_t *)malloc((size_t)SHOT_W * SHOT_H * 3);
    char path[1024];
    int ok;

    if (!rgb)
        return 0;
    render_dmg(rgb);
    snprintf(path, sizeof(path), "%s/%s", shot_dir, name);
    ok = write_png(path, rgb, SHOT_W, SHOT_H);
    free(rgb);
    say("  shot %s (%dx%d) %s -- %s", path, SHOT_W, SHOT_H,
        ok ? "written" : "FAILED", label);
    if (!ok)
        fails++;
    return ok;
}

/* Decode the window status bar: link icon, RX byte count, mode word. */
static void status_row(char *out, size_t cap)
{
    static const char *box = "+++||+++";
    size_t n = 0;
    int i;

    for (i = 0; i < 20 && n + 1 < cap; i++) {
        uint8_t t = win_tile(0, i);
        char c = '.';

        if (t < TILE_FONT_COUNT)
            c = (char)(32 + t);
        else if (t >= TILE_FONT_INV && t < (uint8_t)(TILE_FONT_INV + TILE_FONT_COUNT))
            c = (char)(32 + (t - TILE_FONT_INV));
        else if (t == TILE_LINK)
            c = '@';
        else if (t >= TILE_BOX && t <= TILE_BOX_BR)
            c = box[t - TILE_BOX];
        else if (t == TILE_CURSOR)
            c = '>';
        else if (t == TILE_CHECK_ON)
            c = 'X';
        else if (t == TILE_CHECK_OFF)
            c = 'o';
        else if (t == TILE_BADGE)
            c = '!';
        out[n++] = c;
    }
    out[n] = 0;
}

/* ------------------------------------------------------------------------
 * VRAM text decoding
 *
 * The BG map is a ring where map row m always holds content row m (mod 32), so
 * a content row can be decoded straight from VRAM without touching SCY.  These
 * helpers are how the tests prove what the cartridge actually put on the LCD:
 * a page either contains a complete string or it does not, and a copy that got
 * clipped mid-word shows up as a mismatch instead of a passing screenshot.
 * ------------------------------------------------------------------------ */

static void decode_bg_row(int row, char *out, size_t cap)
{
    size_t n = 0;
    int i;

    for (i = 0; i < 20 && n + 1 < cap; i++) {
        uint8_t t = bg_tile(row, i);
        char c = '.';

        if (t < TILE_FONT_COUNT)
            c = (char)(32 + t);
        else if (t >= TILE_FONT_INV &&
                 t < (uint8_t)(TILE_FONT_INV + TILE_FONT_COUNT))
            c = (char)(32 + (t - TILE_FONT_INV));
        else if (t == TILE_BOX_TL || t == TILE_BOX_TR ||
                 t == TILE_BOX_BL || t == TILE_BOX_BR)
            c = '+';
        else if (t >= TILE_BOX_T && t <= TILE_BOX_B)
            c = (t == TILE_BOX_T || t == TILE_BOX_B) ? '-' : '|';
        else if (t == TILE_BADGE)
            c = '!';
        else if (t == TILE_CURSOR)
            c = '>';
        else if (t == TILE_CHECK_ON)
            c = 'X';
        else if (t == TILE_CHECK_OFF)
            c = 'o';
        else if (t == TILE_ARROW_UP)
            c = '^';
        else if (t == TILE_ARROW_DOWN)
            c = 'v';
        else if (t == TILE_HATCH)
            c = '~';
        out[n++] = c;
    }
    out[n] = 0;
}

/* First content row whose text contains `want`, or -1. */
static int page_row(const char *want, char *row_out, size_t cap)
{
    char line[24];
    int r;

    for (r = 0; r < 28; r++) {
        decode_bg_row(r, line, sizeof(line));
        if (strstr(line, want)) {
            if (row_out)
                snprintf(row_out, cap, "%s", line);
            return r;
        }
    }
    return -1;
}

static int page_has(const char *want)
{
    return page_row(want, NULL, 0) >= 0;
}

static int row_has_tile(int row, uint8_t tile)
{
    int c;

    for (c = 0; c < 20; c++)
        if (bg_tile(row, c) == tile)
            return 1;
    return 0;
}

static int row_has_spark(int row)
{
    int c;

    for (c = 0; c < 20; c++) {
        uint8_t t = bg_tile(row, c);

        if (t >= TILE_SPARK && t < (uint8_t)(TILE_SPARK + TILE_SPARK_COUNT))
            return 1;
    }
    return 0;
}

/* Every cell of the row is a blank glyph: nothing drawn there at all. */
static int row_is_blank(int row)
{
    int c;

    for (c = 0; c < 20; c++)
        if (bg_tile(row, c) != TILE_FONT)
            return 0;
    return 1;
}

/* A bar chart callout sits one clear row below the sparkline: the row above
 * the alert is empty, the row above that still carries chart tiles. */
static int chart_gap_ok(const char *callout)
{
    int r = page_row(callout, NULL, 0);

    if (r < 2)
        return 0;
    return row_is_blank(r - 1) && row_has_spark(r - 2);
}

static int count_tiles(uint8_t first, uint8_t last)
{
    int row, col, n = 0;

    for (row = 0; row < 32; row++) {
        for (col = 0; col < 32; col++) {
            uint8_t t = gb.vram[0x1800 + row * 32 + col];
            if (t >= first && t <= last)
                n++;
        }
    }
    return n;
}

static int spark_tiles_drawn(void)
{
    int t, y, n = 0;

    for (t = 0; t < TILE_SPARK_COUNT; t++) {
        for (y = 0; y < 16; y++) {
            if (gb.vram[TILE_SPARK * 16 + t * 16 + y]) {
                n++;
                break;
            }
        }
    }
    return n;
}
/* ======================================================================== */
/* OpenUI Lang programs                                                     */
/* ======================================================================== */

/* Tokyo Weekend: top level statements, no root, so the compiler appends each
 * component as its statement completes -- real streaming, not one batch. */
static const char *prog_tokyo =
    "// Tokyo Weekend -- streamed statement by statement\n"
    "$umbrella = false\n"
    "header = CardHeader(\"Tokyo Weekend\", \"Sat 09:00 / Shibuya\")\n"
    "alert = Callout(\"info\", \"Rain ends by noon\", \"carry a light jacket\")\n"
    "tabs = Tabs([planTab, mapTab])\n"
    "planTab = TabItem(\"plan\", \"Plan\", [summary, trip])\n"
    "summary = TextContent(\"Two days, three districts, one Suica card.\")\n"
    "trip = Table([placeCol, timeCol])\n"
    "placeCol = Col(\"PLACE\", [\"HOTEL\", \"DINNER\", \"TRAIN\"])\n"
    "timeCol = Col(\"WHEN\", [\"SHINJUKU\", \"21:30 EBISU\", \"YAMANOTE\"])\n"
    "metric = MetricIndicatorInline(\"Steps\", \"18.4K\", \"up\")\n"
    "alerts = SwitchGroup(\"Alerts\", [pack], \"card\", $umbrella)\n"
    "pack = SwitchItem(\"Pack umbrella\", \"Rain later\", \"umbrella\", false)\n"
    "timeline = Button(\"Open timeline\", Action([@ToAssistant(\"Open the Tokyo weekend timeline\")]), \"primary\")\n"
    "mapTab = TabItem(\"map\", \"Map\", [area])\n"
    "area = TextContent(\"Shibuya -> Shinjuku -> Ebisu\")\n";

/* SaaS revenue: bar chart (five bars, TILE_FILL) plus a sparkline. */
static const char *prog_saas =
    "// SaaS revenue board\n"
    "header = CardHeader(\"SaaS Revenue\", \"MRR / Last 5 qtrs\")\n"
    "metric = MetricIndicatorInline(\"MRR\", \"$48.2K\", \"up\")\n"
    "bars = BarChart([\"Q1\", \"Q2\", \"Q3\", \"Q4\", \"Q5\"], [revenue], \"grouped\", \"Quarterly\")\n"
    "revenue = Series(\"Revenue\", [4, 7, 9, 12, 15])\n"
    "trend = LineChart([\"W1\", \"W2\", \"W3\", \"W4\", \"W5\", \"W6\", \"W7\", \"W8\"], [signups], \"linear\", \"Signups\")\n"
    "signups = Series(\"Signups\", [4, 5, 6, 7, 8, 10, 11, 12])\n"
    "note = Callout(\"warning\", \"Churn 1.8% up\", \"watch SMB\")\n"
    "table = Table([kpiCol, valueCol])\n"
    "kpiCol = Col(\"KPI\", [\"NRR\", \"CAC PAYBACK\"])\n"
    "valueCol = Col(\"VALUE\", [\"118%\", \"11 MO\"])\n";

/* Live burn: 16 point sparkline, the full width of the LCD. */
static const char *prog_burn =
    "// Live burn rate\n"
    "header = CardHeader(\"Live Burn\", \"Cash / 16 weeks\")\n"
    "metric = MetricIndicatorWithStrikethrough(\"Runway\", \"11 mo\", \"down\")\n"
    "chart = LineChart([\"1\", \"2\", \"3\", \"4\", \"5\", \"6\", \"7\", \"8\", \"9\", \"10\", \"11\", \"12\", \"13\", \"14\", \"15\", \"16\"], [burn], \"linear\", \"Cash remaining\")\n"
    "burn = Series(\"Cash\", [15, 14, 15, 13, 12, 13, 11, 10, 11, 9, 8, 9, 7, 6, 5, 4])\n"
    "note = Callout(\"error\", \"Burn +18% WoW\", \"cut infra spend\")\n"
    "rows = Table([lineCol, moneyCol])\n"
    "lineCol = Col(\"LINE\", [\"PAYROLL\", \"INFRA\"])\n"
    "moneyCol = Col(\"MONTHLY\", [\"$61K\", \"$9K\"])\n"
    "cta = Button(\"Send board deck\", Action([@OpenUrl(\"https://example.com/deck\")]), \"primary\")\n";

/* Incident war-room: Card + Button + SwitchGroup + Callout, interactive. */
static const char *prog_incident =
    "// Incident war-room\n"
    "$mute = false\n"
    "root = Card([head, crit, chart, facts, note, muteGroup, ack])\n"
    "head = CardHeader(\"Incident War-Room\", \"SEV-1 Payments API\")\n"
    "crit = Callout(\"error\", \"P99>4.2s on API\", \"mitigating\")\n"
    "chart = LineChart([\"1\", \"2\", \"3\", \"4\", \"5\", \"6\", \"7\", \"8\", \"9\", \"10\", \"11\", \"12\", \"13\", \"14\", \"15\", \"16\"], [latency], \"linear\", \"P99 latency 16m\")\n"
    "latency = Series(\"Latency\", [15, 14, 15, 13, 12, 13, 11, 10, 11, 9, 8, 9, 7, 6, 5, 4])\n"
    "facts = Table([fieldCol, valueCol])\n"
    "fieldCol = Col(\"FIELD\", [\"STATUS\", \"ONCALL\", \"REGION\"])\n"
    "valueCol = Col(\"VALUE\", [\"MITIGATING\", \"R. TANAKA\", \"AP-NE-1\"])\n"
    "note = TextContent(\"Failover done. Rollback of build 9931 in flight.\")\n"
    "muteGroup = SwitchGroup(\"Alerts\", [muteItem], \"card\", $mute)\n"
    "muteItem = SwitchItem(\"Mute pager\", \"Silence P1\", \"pager\", false)\n"
    "ack = Button(\"Acknowledge\", Action([@Set($mute, false), @ToAssistant(\"Acknowledge incident 4821\")]), \"primary\")\n";

/* A tiny program used to prove streaming: the first packet must exist long
 * before the last character arrives. */
static const char *prog_probe =
    "header = CardHeader(\"Streaming Probe\", \"packets mid-stream\")\n"
    "metric = MetricIndicatorInline(\"RX\", \"OK\", \"up\")\n";

/* ======================================================================== */
/* Artifact paths                                                           */
/* ======================================================================== */

static int mkdir_p(const char *path)
{
#ifdef _WIN32
    (void)path;
    return 1;
#else
    char tmp[1024];
    size_t i, n;

    snprintf(tmp, sizeof(tmp), "%s", path);
    n = strlen(tmp);
    for (i = 1; i < n; i++) {
        if (tmp[i] == '/') {
            tmp[i] = 0;
            if (mkdir(tmp, 0777) != 0 && errno != EEXIST)
                return 0;
            tmp[i] = '/';
        }
    }
    if (mkdir(tmp, 0777) != 0 && errno != EEXIST)
        return 0;
    return 1;
#endif
}

/* ======================================================================== */
/* main                                                                     */
/* ======================================================================== */

int main(int argc, char **argv)
{
    const char *rom_path = argc > 1 ? argv[1] : "rom/openui.gb";
    const char *artifacts = argc > 2 ? argv[2] : "../artifacts";
    char dir[1024];
    char rep_path[1024];
    FILE *f;
    uint32_t hash_before;
    int state = -1;

    snprintf(dir, sizeof(dir), "%s/gb_screenshots", artifacts);
    if (!mkdir_p(dir)) {
        fprintf(stderr, "cannot create %s\n", dir);
        return 2;
    }
    shot_dir = dir;
    snprintf(rep_path, sizeof(rep_path), "%s/gb_test_report.txt", artifacts);
    report = fopen(rep_path, "wb");

    say("== openui-gb end-to-end: OpenUI Lang -> Link Cable -> DMG-01 ==");

    f = fopen(rom_path, "rb");
    if (!f) {
        say("cannot open %s", rom_path);
        return 2;
    }
    rom_len = fread(rom, 1, sizeof(rom), f);
    fclose(f);
    say("ROM %s (%zu bytes)", rom_path, rom_len);
    check(rom_len == ROM_BYTES, "cartridge is 32768 bytes");

    if (gb_init(&gb, cb_rom, cb_ram_read, cb_ram_write, cb_error, NULL) !=
        GB_INIT_NO_ERROR) {
        say("gb_init rejected the cartridge");
        return 2;
    }
    gb_init_lcd(&gb, cb_lcd);
    gb_init_serial(&gb, cb_tx, cb_rx);

    ctx = openui_gb_new();
    if (!ctx) {
        say("out of memory");
        return 2;
    }

    /* ---- test 1: cold boot ------------------------------------------ */
    say("");
    say("-- test 1: DMG boot screen, no cable --");
    run(200);
    check(nonblank() > 2000, "title screen renders (%d px inked)", nonblank());
    check(bg_tile(0, 1) == t_inv('B'),
          "banner reads BURN THE CARTRIDGE (tile %02X)", bg_tile(0, 1));
    screenshot("01_gb_title.png", "cold boot / link listening");

    /* ---- test 2: streaming, before the program ends ------------------ */
    say("");
    say("-- test 2: incremental streaming probe --");
    {
        size_t n = strlen(prog_probe), i;
        size_t first = 0, packets_early = 0;

        openui_gb_reset(ctx);
        cable_len = cable_pos = 0;
        tx_reset();
        for (i = 0; i < n; i++) {
            openui_gb_feed(ctx, prog_probe + i, 1);
            if (!first && openui_gb_pending(ctx) > 0) {
                first = i + 1;
                packets_early = openui_gb_pending(ctx);
            }
            run(1);
            tx_decode();
        }
        openui_gb_finish(ctx);
        drain(600);
        check(first > 0 && first < n * 6 / 10,
              "first Link Cable packet after %lu/%lu bytes (%lu bytes queued)",
              (unsigned long)first, (unsigned long)n,
              (unsigned long)packets_early);
        check(nonblank() > 1200, "probe page rendered (%d px inked)", nonblank());
        check(page_has("packets mid-stream"),
              "probe subtitle not clipped: \"packets mid-stream\"");
    }

    /* ---- test 3: Tokyo Weekend -------------------------------------- */
    say("");
    say("-- test 3: Tokyo Weekend streamed byte by byte --");
    stream_source(prog_tokyo, 1);
    check(nonblank() > 2500, "Tokyo page rendered (%d px inked)", nonblank());
    check(bg_tile(0, 3) == t_inv('T'),
          "banner row reads TOKYO (tile %02X)", bg_tile(0, 3));
    check(bg_tile(1, 0) == t_norm('S'),
          "subtitle row reads Sat 09:00 (tile %02X)", bg_tile(1, 0));
    check(openui_gb_packet_count(ctx) >= 12,
          "compiler emitted %lu Link Cable packets",
          (unsigned long)openui_gb_packet_count(ctx));
    check(openui_gb_queue_dropped(ctx) == 0, "no packet was dropped");
    check(page_has("Sat 09:00 / Shibuya"),
          "subtitle complete, all 19 cols: \"Sat 09:00 / Shibuya\"");
    check(page_has("Rain ends by noon"),
          "alert text complete inside the 18 col field: \"Rain ends by noon\"");
    {
        int br = page_row("Open timeline", NULL, 0);

        check(br >= 0 && row_has_tile(br, (uint8_t)t_norm('[')) &&
              row_has_tile(br, (uint8_t)t_norm(']')),
              "unfocused button keeps plain brackets at row %d", br);
    }
    screenshot("02_gb_tokyo.png", "Tokyo Weekend: CardHeader + Tabs + Table");

    /* ---- test 4: SaaS Revenue --------------------------------------- */
    say("");
    say("-- test 4: SaaS Revenue bar chart --");
    stream_source(prog_saas, 1);
    check(nonblank() > 2500, "SaaS page rendered (%d px inked)", nonblank());
    check(count_tiles((uint8_t)(TILE_FILL + 1), (uint8_t)(TILE_FILL + 8)) >= 5,
          "bar chart VRAM: %d filled bar tiles",
          count_tiles((uint8_t)(TILE_FILL + 1), (uint8_t)(TILE_FILL + 8)));
    check(bg_tile(0, 4) == t_inv('S'),
          "banner row reads SAAS (tile %02X)", bg_tile(0, 4));
    check(spark_tiles_drawn() >= 8,
          "sparkline tiles plotted: %d/32", spark_tiles_drawn());
    check(page_has("MRR / Last 5 qtrs"),
          "subtitle complete, all 18 cols: \"MRR / Last 5 qtrs\"");
    check(page_has("Churn 1.8% up"),
          "alert shows copy, not the severity word: \"Churn 1.8%% up\"");
    check(chart_gap_ok("Churn 1.8% up"),
          "1 blank row between sparkline and the inverted alert bar");
    screenshot("03_gb_saas_bars.png", "SaaS Revenue: 5 bar chart + sparkline");

    /* ---- test 5: Live Burn ------------------------------------------ */
    say("");
    say("-- test 5: Live Burn 16 point line chart --");
    stream_source(prog_burn, 1);
    check(nonblank() > 2500, "burn page rendered (%d px inked)", nonblank());
    check(spark_tiles_drawn() >= 14,
          "full width sparkline tiles plotted: %d/32", spark_tiles_drawn());
    check(count_tiles(TILE_SPARK, (uint8_t)(TILE_SPARK + TILE_SPARK_COUNT - 1)) >= 16,
          "BG map references %d sparkline tiles",
          count_tiles(TILE_SPARK, (uint8_t)(TILE_SPARK + TILE_SPARK_COUNT - 1)));
    check(page_has("Cash / 16 weeks"),
          "subtitle complete: \"Cash / 16 weeks\"");
    check(page_has("Runway") && page_has("11 mo"),
          "strikethrough metric row survives the statement limit");
    check(page_has("Burn +18% WoW"),
          "alert text complete: \"Burn +18%% WoW\"");
    check(chart_gap_ok("Burn +18% WoW"),
          "1 blank row between sparkline and the inverted alert bar");
    {
        int br = page_row("Send board deck", NULL, 0);

        check(br >= 0 && row_has_tile(br, (uint8_t)t_inv('[')) &&
              row_has_tile(br, (uint8_t)t_inv(']')),
              "focused button inverts its brackets too at row %d", br);
    }
    screenshot("04_gb_burn_line.png", "Live Burn: 16 point sparkline + callout");

    /* ---- test 6: interactive controls ------------------------------- */
    say("");
    say("-- test 6: Incident War-Room, D-Pad + A over the Link Cable --");
    stream_source(prog_incident, 1);
    check(openui_gb_toggle_count(ctx) == 1, "compiler bound %d toggle(s)",
          openui_gb_toggle_count(ctx));
    check(openui_gb_action_count(ctx) == 1, "compiler bound %d action(s)",
          openui_gb_action_count(ctx));
    check(nonblank() > 2000, "incident page rendered (%d px inked)", nonblank());
    check(page_has("SEV-1 Payments API"),
          "subtitle complete, all 18 cols: \"SEV-1 Payments API\"");
    check(page_has("P99>4.2s on API"),
          "critical alert complete inside the card's 15 col field");
    check(page_has("P99 latency 16m"),
          "chart title complete inside the card: \"P99 latency 16m\"");

    hash_before = fb_hash();
    tx_reset();

    /* Focus starts on the SwitchGroup (first widget the compiler emits). */
    press(PAD_A, 4);
    drain(500);
    check(tx_count > 0, "cartridge clocked %d TX frame(s) back over 0xFF01", tx_count);
    check(tx_has(TX_TOGGLE, 1, 1), "A on the switch echoed TX_TOGGLE(1,1)");
    state = -1;
    {
        int ok = openui_gb_state_int(ctx, "mute.pager", &state) && state == 1;
        check(ok, "$mute.pager became %d from the GB packet", state);
    }
    check(fb_hash() != hash_before, "LCD re-rendered after the toggle (0x%08X)",
          fb_hash());
    screenshot("05_gb_incident_controls.png", "Incident War-Room after TX_TOGGLE");

    /* DOWN moves focus to the Card's Button, A fires the action. */
    hash_before = fb_hash();
    tx_reset();
    press(PAD_DOWN, 4);
    press(PAD_A, 4);
    drain(500);
    check(tx_has(TX_ACTION, 1, 0), "A on the button echoed TX_ACTION(1,0)");
    state = -1;
    {
        int ok = openui_gb_state_int(ctx, "mute", &state) && state == 0;
        check(ok, "@Set($mute, false) applied: $mute = %d", state);
    }
    {
        const char *events = openui_gb_events_json(ctx);

        check(strstr(events, "Acknowledge incident 4821") != NULL,
              "@ToAssistant callback recorded");
        check(strstr(events, "open_url") != NULL ||
              strstr(events, "action") != NULL,
              "action event recorded: %s",
              strstr(events, "action") ? "action" : "open_url");
    }
    check(fb_hash() != hash_before, "LCD re-rendered after the action (0x%08X)",
          fb_hash());

    /* ---- summary ---------------------------------------------------- */
    say("");
    say("compiler: %s", openui_gb_stats_json(ctx));
    say("frames emulated: %d", frame_no);
    say("");
    say("%s (%d failure%s)", fails ? "RESULT: FAIL" : "RESULT: PASS",
        fails, fails == 1 ? "" : "s");

    if (report) {
        fprintf(report, "\ncompiler: %s\n", openui_gb_stats_json(ctx));
        fprintf(report, "frames emulated: %d\n", frame_no);
        fprintf(report, "screenshots: %s\n", dir);
        fclose(report);
    }
    openui_gb_free(ctx);
    return fails ? 1 : 0;
}
