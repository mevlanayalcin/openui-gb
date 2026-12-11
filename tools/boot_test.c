/* boot_test.c -- boots rom/openui.gb inside peanut_gb (the reference DMG
 * emulator) and asserts that the cartridge really works:
 *
 *   1. 180 frames with no cable: LCD is non-blank, boot banner is in VRAM.
 *   2. host page over the serial link: parser, framing, widgets, charts.
 *   3. interaction echo: A -> TX_ACTION, A -> TX_TOGGLE, RIGHT -> TX_TAB,
 *      verified byte for byte (magic + xor) from the emulated link cable.
 *   4. SELECT cycles BGP through the four DMG palettes.
 *   5. START cycles all three offline demo pages (each must stream to the end
 *      and render rich content), wraps 3 -> 1, and B returns to the title.
 *   6. writes PPM screenshots for eyeballing.
 *
 * Build: cc -O2 -std=c99 -Wall -Wextra -I third_party/peanut_gb \
 *           -o tools/boot_test tools/boot_test.c
 * Run:   tools/boot_test rom/openui.gb [screenshot.ppm]
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#include "peanut_gb.h"
#include "protocol.h"
#include "tiles.h"

#define ROM_BYTES 32768

static uint8_t rom[ROM_BYTES];
static size_t rom_len;
static uint8_t fb[144][160];

static uint8_t txlog[8192];
static size_t txlen;

static const uint8_t *host;
static size_t host_len, host_pos;

static int fails;
static int frame_no;

#define CHECK(cond, ...)                                          \
    do {                                                          \
        if (cond) {                                               \
            printf("  ok   ");                                    \
        } else {                                                  \
            printf("  FAIL ");                                    \
            fails++;                                              \
        }                                                         \
        printf(__VA_ARGS__);                                      \
        printf("\n");                                             \
    } while (0)

/* ---- peanut_gb callbacks ---------------------------------------------- */

static uint8_t cb_rom(struct gb_s *gb, const uint_fast32_t addr)
{
    (void)gb;
    return rom[addr % rom_len];
}

static uint8_t cb_ram_read(struct gb_s *gb, const uint_fast32_t addr)
{
    (void)gb;
    (void)addr;
    return 0;
}

static void cb_ram_write(struct gb_s *gb, const uint_fast32_t addr, const uint8_t v)
{
    (void)gb;
    (void)addr;
    (void)v;
}

static void cb_error(struct gb_s *gb, const enum gb_error_e e, const uint16_t addr)
{
    (void)gb;
    printf("  FATAL emulator error %d at 0x%04X\n", (int)e, addr);
    exit(2);
}

static void cb_lcd(struct gb_s *gb, const uint8_t *pixels, const uint_fast8_t line)
{
    (void)gb;
    if (line < 144)
        memcpy(fb[line], pixels, 160);
}

static void cb_tx(struct gb_s *gb, const uint8_t b)
{
    (void)gb;
    if (txlen < sizeof(txlog))
        txlog[txlen++] = b;
}

static enum gb_serial_rx_ret_e cb_rx(struct gb_s *gb, uint8_t *out)
{
    (void)gb;
    if (host_pos < host_len) {
        *out = host[host_pos++];
        return GB_SERIAL_RX_SUCCESS;
    }
    return GB_SERIAL_RX_NO_CONNECTION;
}

/* ---- helpers ---------------------------------------------------------- */

static struct gb_s gb;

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

static void press(uint8_t peanut_mask, int frames)
{
    gb.direct.joypad = (uint8_t)~peanut_mask;
    run(frames);
    gb.direct.joypad = 0xFF;
    run(3);
}

/* The status bar carries the demo op counter in its last two columns, so the
 * test waits for a page to finish streaming instead of guessing a frame
 * budget: drawing a 16 point sparkline costs several frames per opcode. */
static int demo_ops(void)
{
    int hi = (int)win_tile(0, 18) - (int)t_norm('0');
    int lo = (int)win_tile(0, 19) - (int)t_norm('0');
    if (hi < 0 || hi > 9 || lo < 0 || lo > 9)
        return -1;
    return hi * 10 + lo;
}

/* Run until the op counter has been unchanged for 24 frames (a full second on
 * real hardware).  Returns the settled counter, or -1 on a garbage status. */
static int settle(int max_frames)
{
    int last = -2, stable = 0, i, ops = -1;

    for (i = 0; i < max_frames; i++) {
        run(1);
        ops = demo_ops();
        if (ops == last) {
            if (++stable >= 24)
                return ops;
        } else {
            stable = 0;
            last = ops;
        }
    }
    return ops;
}

/* peanut_gb joypad bits: 0 = pressed */
#define PAD_A      0x01
#define PAD_B      0x02
#define PAD_SELECT 0x04
#define PAD_START  0x08
#define PAD_RIGHT  0x10
#define PAD_LEFT   0x20
#define PAD_UP     0x40
#define PAD_DOWN   0x80

/* ---- host -> GB packet builder ---------------------------------------- */

static uint8_t out[4096];
static size_t out_n;

static void h_reset(void) { out_n = 0; }

static void emit(uint8_t op, const uint8_t *pl, size_t n, uint8_t *dst, size_t *dn)
{
    uint8_t x = UI_XOR_SEED(op, (uint8_t)n);
    size_t i;
    dst[(*dn)++] = UI_RX_MAGIC;
    dst[(*dn)++] = op;
    dst[(*dn)++] = (uint8_t)n;
    for (i = 0; i < n; i++) {
        dst[(*dn)++] = pl[i];
        x = (uint8_t)(x ^ pl[i]);
    }
    dst[(*dn)++] = x;
}

static void op0(uint8_t op) { emit(op, 0, 0, out, &out_n); }

static void op_s1(uint8_t op, uint8_t a, const char *s)
{
    uint8_t pl[64];
    size_t n = 0, i;
    pl[n++] = a;
    pl[n++] = (uint8_t)strlen(s);
    for (i = 0; s[i]; i++) pl[n++] = (uint8_t)s[i];
    emit(op, pl, n, out, &out_n);
}

static void op_header(const char *t, const char *s)
{
    uint8_t pl[128];
    size_t n = 0, i;
    pl[n++] = (uint8_t)strlen(t);
    for (i = 0; t[i]; i++) pl[n++] = (uint8_t)t[i];
    pl[n++] = (uint8_t)strlen(s);
    for (i = 0; s[i]; i++) pl[n++] = (uint8_t)s[i];
    emit(OP_HEADER, pl, n, out, &out_n);
}

static void op_tabs(uint8_t active, uint8_t count, const char **labels)
{
    uint8_t pl[128];
    size_t n = 0, i;
    uint8_t k;
    pl[n++] = active;
    pl[n++] = count;
    for (k = 0; k < count; k++) {
        pl[n++] = (uint8_t)strlen(labels[k]);
        for (i = 0; labels[k][i]; i++) pl[n++] = (uint8_t)labels[k][i];
    }
    emit(OP_TABS, pl, n, out, &out_n);
}

static void op_button(uint8_t id, const char *l)
{
    uint8_t pl[64];
    size_t n = 0, i;
    pl[n++] = id;
    pl[n++] = (uint8_t)strlen(l);
    for (i = 0; l[i]; i++) pl[n++] = (uint8_t)l[i];
    emit(OP_BUTTON, pl, n, out, &out_n);
}

static void op_toggle(uint8_t id, uint8_t val, const char *l)
{
    uint8_t pl[64];
    size_t n = 0, i;
    pl[n++] = id;
    pl[n++] = val;
    pl[n++] = (uint8_t)strlen(l);
    for (i = 0; l[i]; i++) pl[n++] = (uint8_t)l[i];
    emit(OP_TOGGLE, pl, n, out, &out_n);
}

static void op_metric(uint8_t trend, const char *l, const char *v)
{
    uint8_t pl[96];
    size_t n = 0, i;
    pl[n++] = trend;
    pl[n++] = (uint8_t)strlen(l);
    for (i = 0; l[i]; i++) pl[n++] = (uint8_t)l[i];
    pl[n++] = (uint8_t)strlen(v);
    for (i = 0; v[i]; i++) pl[n++] = (uint8_t)v[i];
    emit(OP_METRIC, pl, n, out, &out_n);
}

static void op_table(const char *l, const char *r)
{
    uint8_t pl[128];
    size_t n = 0, i;
    pl[n++] = (uint8_t)strlen(l);
    for (i = 0; l[i]; i++) pl[n++] = (uint8_t)l[i];
    pl[n++] = (uint8_t)strlen(r);
    for (i = 0; r[i]; i++) pl[n++] = (uint8_t)r[i];
    emit(OP_TABLE_ROW, pl, n, out, &out_n);
}

static void op_bars(uint8_t count)
{
    uint8_t pl[128];
    size_t n = 0, i;
    pl[n++] = count;
    pl[n++] = (uint8_t)strlen("BARS");
    for (i = 0; "BARS"[i]; i++) pl[n++] = (uint8_t)"BARS"[i];
    for (i = 0; i < count; i++) {
        pl[n++] = (uint8_t)'A' + (uint8_t)i;
        pl[n++] = (uint8_t)'0' + (uint8_t)i;
        pl[n++] = (uint8_t)' ';
        pl[n++] = (uint8_t)(3 + i * 3);
    }
    emit(OP_BAR_CHART, pl, n, out, &out_n);
}

static void op_line(uint8_t count)
{
    uint8_t pl[64];
    size_t n = 0, i;
    pl[n++] = count;
    pl[n++] = (uint8_t)strlen("LINE");
    for (i = 0; "LINE"[i]; i++) pl[n++] = (uint8_t)"LINE"[i];
    for (i = 0; i < count; i++)
        pl[n++] = (uint8_t)(i & 0x0F);
    emit(OP_LINE_CHART, pl, n, out, &out_n);
}

/* Decode the interaction frames the cartridge clocked out.  peanut_gb reports
 * every external-clock listen cycle through gb_serial_tx as an idle 0x00, and
 * an already-busy shifter can absorb the cartridge's disposable wake byte, so
 * a host resynchronises on UI_TX_MAGIC just like real link-cable software. */
static int tx_frames[32][4];
static int tx_count;

static void decode_tx(void)
{
    size_t i = 0;
    tx_count = 0;
    while (i + UI_TX_FRAME_LEN <= txlen && tx_count < 32) {
        if (txlog[i] == UI_TX_MAGIC) {
            uint8_t op = txlog[i + 1], a0 = txlog[i + 2], a1 = txlog[i + 3];
            uint8_t x = txlog[i + 4];
            if (UI_TX_XOR(op, a0, a1) == x) {
                tx_frames[tx_count][0] = op;
                tx_frames[tx_count][1] = a0;
                tx_frames[tx_count][2] = a1;
                tx_frames[tx_count][3] = x;
                tx_count++;
                i += UI_TX_FRAME_LEN;
                continue;
            }
        }
        i++;
    }
}

static int tx_has(uint8_t op, uint8_t a0, uint8_t a1)
{
    int i;
    for (i = 0; i < tx_count; i++)
        if (tx_frames[i][0] == op && tx_frames[i][1] == a0 && tx_frames[i][2] == a1)
            return 1;
    return 0;
}

static const char *shot_base;
static void dump_ppm(const char *path);
static void dump_map(const char *label);

static void shot(int n)
{
    char path[512];
    char label[32];
    if (!shot_base)
        return;
    snprintf(label, sizeof(label), "screen %d", n);
    snprintf(path, sizeof(path), "%s-%d.ppm", shot_base, n);
    dump_ppm(path);
    dump_map(label);
}

static void dump_ppm(const char *path)
{
    FILE *f = fopen(path, "wb");
    int x, y;
    if (!f)
        return;
    fprintf(f, "P6\n160 144\n255\n");
    for (y = 0; y < 144; y++)
        for (x = 0; x < 160; x++) {
            static const uint8_t shade[4] = { 0xE0, 0xA8, 0x58, 0x18 };
            uint8_t v = shade[fb[y][x] & 3];
            fputc(v, f);
            fputc(v, f);
            fputc((uint8_t)(v - 0x10), f);
        }
    fclose(f);
    printf("  wrote %s\n", path);
}

/* Decode the tilemap back into characters: exactly what a human sees, at the
 * tile level, independent of the LCD renderer. */
static char tile_char(uint8_t t)
{
    if (t < TILE_FONT_COUNT)
        return (char)(32 + t);
    if (t >= TILE_FONT_INV && t < (uint8_t)(TILE_FONT_INV + TILE_FONT_COUNT))
        return (char)(32 + (t - TILE_FONT_INV));
    if (t >= TILE_FILL && t < (uint8_t)(TILE_FILL + TILE_FILL_LEVELS))
        return (char)('0' + (t - TILE_FILL));
    if (t >= TILE_BOX && t <= TILE_BOX_BR) {
        static const char box[8] = { '+', '-', '+', '|', '|', '+', '-', '+' };
        return box[t - TILE_BOX];
    }
    switch (t) {
    case TILE_CURSOR: return '>';
    case TILE_CHECK_OFF: return 'o';
    case TILE_CHECK_ON: return 'X';
    case TILE_ARROW_UP: return '^';
    case TILE_ARROW_DOWN: return 'v';
    case TILE_BADGE: return '!';
    case TILE_LINK: return '@';
    case TILE_HATCH: return '~';
    case TILE_BLOCK: return 0xB0;
    case TILE_GRID: return '.';
    case TILE_BULLET: return ',';
    default: break;
    }
    if (t >= TILE_SPARK && t < (uint8_t)(TILE_SPARK + TILE_SPARK_COUNT))
        return '/';
    return '?';
}

static void dump_map(const char *label)
{
    int row, col;
    int base = (gb.hram_io[0x42] >> 3) & 31;   /* SCY / 8 */
    if (!getenv("BOOT_TEST_ASCII"))
        return;
    printf("    ---- %s (SCY=%d row %d) ----\n", label, gb.hram_io[0x42], base);
    for (row = 0; row < 17; row++) {
        printf("    |");
        for (col = 0; col < 20; col++)
            putchar(tile_char(bg_tile((base + row) & 31, col)));
        printf("|\n");
    }
    if (getenv("BOOT_TEST_RAW")) {
        for (row = 0; row < 17; row++) {
            printf("    raw %2d:", row);
            for (col = 0; col < 20; col++)
                printf(" %02X", bg_tile((base + row) & 31, col));
            printf("\n");
        }
    }
    printf("    |");
    for (col = 0; col < 20; col++)
        putchar(tile_char(win_tile(0, col)));
    printf("| <- window status bar\n");
}

static void dump_ascii(int rows)
{
    int x, y;
    for (y = 0; y < rows * 8; y++) {
        for (x = 0; x < 160; x += 2)
            putchar(" .oO"[fb[y][x] & 3]);
        putchar('\n');
    }
}

/* ---- main ------------------------------------------------------------- */

int main(int argc, char **argv)
{
    FILE *f;
    int blank_boot, blank_page;
    int ops;
    uint8_t bgp0;

    if (argc < 2) {
        printf("usage: %s rom/openui.gb [screenshot.ppm]\n", argv[0]);
        return 2;
    }

    shot_base = (argc > 2) ? argv[2] : NULL;
    f = fopen(argv[1], "rb");
    if (!f) {
        printf("cannot open %s\n", argv[1]);
        return 2;
    }
    rom_len = fread(rom, 1, sizeof(rom), f);
    fclose(f);

    printf("== boot_test: %s (%zu bytes) ==\n", argv[1], rom_len);
    CHECK(rom_len == ROM_BYTES, "ROM is exactly 32768 bytes (32 KiB)");

    if (gb_init(&gb, cb_rom, cb_ram_read, cb_ram_write, cb_error, NULL) != GB_INIT_NO_ERROR) {
        printf("  FAIL gb_init rejected the cartridge header\n");
        return 1;
    }
    printf("  ok   header checksum 0x%02X accepted by gb_init\n", rom[0x14D]);
    gb_init_lcd(&gb, cb_lcd);
    gb_init_serial(&gb, cb_tx, cb_rx);

    /* --- phase 1: offline boot ------------------------------------- */
    printf("\n-- phase 1: 180 frames, no link cable --\n");
    run(180);
    blank_boot = nonblank();
    CHECK(blank_boot > 2000, "LCD non-blank after 180 frames (%d pixels inked)", blank_boot);

    CHECK(bg_tile(0, 1) == t_inv('B'), "boot banner tile 0,1 is inverted 'B' (0x%02X)",
          bg_tile(0, 1));
    CHECK(bg_tile(0, 18) == t_inv('E'), "boot banner tile 0,18 is inverted 'E' (0x%02X)",
          bg_tile(0, 18));
    CHECK(bg_tile(1, 0) == t_norm('O') && bg_tile(1, 1) == t_norm('P'),
          "subtitle row reads 'OP...' from VRAM tiles");
    CHECK(win_tile(0, 1) == t_norm('R') && win_tile(0, 2) == t_norm('X'),
          "status bar window shows RX");
    CHECK(win_tile(0, 0) == TILE_LINK, "status bar leads with the link icon");
    CHECK(win_tile(0, 9) == t_norm('A') && win_tile(0, 10) == t_norm(':') &&
          win_tile(0, 11) == t_norm('O') && win_tile(0, 12) == t_norm('K'),
          "status bar shows A:OK");
    CHECK(win_tile(0, 14) == t_norm('L') && win_tile(0, 17) == t_norm('N'),
          "status bar shows the LISTENING/LINK state");
    CHECK(gb.vram[TILE_BOX_TL * 16] == 0x7F, "tile 199 is the box corner (row0 0x%02X)",
          gb.vram[TILE_BOX_TL * 16]);
    CHECK(gb.vram[TILE_FONT_INV * 16 + 7] == 0xFF,
          "inverted space tile is solid ink (0x%02X)", gb.vram[TILE_FONT_INV * 16 + 7]);
    CHECK(gb.hram_io[0x4A] == UI_STATUS_ROW_Y,
          "window layer is pinned at Y=%d (0x%02X)", UI_STATUS_ROW_Y, gb.hram_io[0x4A]);
    CHECK((gb.hram_io[0x26] & 0x80) != 0 && gb.hram_io[0x25] == 0xFF &&
          gb.hram_io[0x24] == 0x77,
          "APU is on, all four channels routed, full volume");
    CHECK(gb.hram_io[0x30] == 0x01 && gb.hram_io[0x3F] == 0x10,
          "channel-3 wave RAM holds the 32-sample triangle");
    CHECK(bg_tile(3, 2) == t_norm('L') && bg_tile(3, 3) == t_norm('I') &&
          bg_tile(3, 4) == t_norm('N') && bg_tile(3, 5) == t_norm('K'),
          "title page shows LINK: LISTENING...");
    CHECK(bg_tile(7, 1) == t_inv('[') && bg_tile(7, 2) == t_inv('S') &&
          bg_tile(7, 6) == t_inv('T') && bg_tile(7, 9) == t_norm('O') &&
          bg_tile(8, 9) == t_norm('D'),
          "title page offers [START] OFFLINE DEMOS");

    /* --- phase 2: host page over the cable -------------------------- */
    shot(1);
    printf("\n-- phase 2: host page streamed over the Link Cable --\n");
    h_reset();
    op0(OP_CLEAR);
    op_header("LINK TEST", "OPENUI LANG 1.0");
    {
        static const char *tabs[2] = { "ONE", "TWO" };
        op_tabs(0, 2, tabs);
    }
    op_metric(UI_TREND_UP, "MRR", "48.2K");
    op_s1(OP_CALLOUT, UI_ALERT_CRIT, "P99 4.2S");
    op_s1(OP_TEXT, UI_TEXT_INVERT, "WRAPPED TEXT OVERFLOWS THE CARD WIDTH NICELY");
    op_bars(5);
    op_line(16);
    op_table("STATUS", "OK");
    op_button(0x42, "FIRE");
    op_toggle(0x07, 1, "ARMED");
    {
        char row[8];
        int i;
        /* 43 rows total: deep enough to force the 32-row ring to spill and
         * prove that scrolling repaints content rows 32..47. */
        for (i = 0; i < 24; i++) {
            snprintf(row, sizeof(row), "R%02d", i);
            op_table(row, "OK");
        }
    }
    op0(OP_STREAM_DONE);

    host = out;
    host_len = out_n;
    host_pos = 0;
    run(80);
    printf("  fed %zu host bytes, %zu remaining\n", host_len, host_len - host_pos);
    CHECK(host_pos == host_len, "every host byte was clocked in");

    blank_page = nonblank();
    CHECK(blank_page > 2000, "page rendered (%d pixels inked)", blank_page);
    CHECK(bg_tile(0, 0) != 0, "header banner drawn (tile 0,0 = 0x%02X)", bg_tile(0, 0));

    /* header text must reconstruct from the tilemap */
    CHECK(bg_tile(1, 2) == t_norm('O') && bg_tile(1, 3) == t_norm('P'),
          "host subtitle is centred at row 1 col 2 ('OP..')");
    CHECK(win_tile(0, 14) == t_norm('L') && win_tile(0, 15) == t_norm('I') &&
          win_tile(0, 16) == t_norm('N') && win_tile(0, 17) == t_norm('K'),
          "STREAM_DONE switched the status bar to LINK");

    shot(2);
    /* --- phase 3: interaction echo ---------------------------------- */
    printf("\n-- phase 3: widget interaction over the cable --\n");
    txlen = 0;
    press(PAD_A, 4);            /* focus = TABS -> TX_TAB(0,0) */
    run(20);
    decode_tx();
    CHECK(tx_count == 1,
          "A on TABS clocked one well-formed 5-byte frame (%d found)", tx_count);
    CHECK(tx_has(TX_TAB, 0, 0), "A on TABS echoed TX_TAB(0,0)");

    txlen = 0;
    press(PAD_RIGHT, 4);        /* TABS -> next tab */
    run(20);
    decode_tx();
    CHECK(tx_has(TX_TAB, 1, 0), "RIGHT advanced the tab and echoed TX_TAB(1,0)");

    txlen = 0;
    press(PAD_DOWN, 4);         /* focus -> BUTTON */
    run(10);
    txlen = 0;
    press(PAD_A, 4);
    run(20);
    decode_tx();
    CHECK(tx_has(TX_ACTION, 0x42, 0), "A on BUTTON echoed TX_ACTION(0x42,0)");

    txlen = 0;
    press(PAD_DOWN, 4);         /* focus -> TOGGLE (state 1) */
    run(10);
    txlen = 0;
    press(PAD_A, 4);
    run(20);
    decode_tx();
    CHECK(tx_has(TX_TOGGLE, 0x07, 0), "A on TOGGLE echoed TX_TOGGLE(0x07,0)");

    /* --- phase 3a: the TX ring wraps --------------------------------- */
    printf("\n-- phase 3a: 8 interaction frames wrap the TX ring --\n");
    {
        int k, want = 1, ok = 1;

        txlen = 0;
        for (k = 0; k < 8; k++) {
            press(PAD_A, 4);            /* TOGGLE flips once per press */
            run(24);
        }
        decode_tx();
        CHECK(tx_count == 8, "eight presses clocked eight intact frames (%d found)",
              tx_count);
        for (k = 0; k < tx_count; k++) {
            if (tx_frames[k][0] != TX_TOGGLE || tx_frames[k][1] != 0x07 ||
                tx_frames[k][2] != want)
                ok = 0;
            want = want ? 0 : 1;
        }
        CHECK(ok, "each frame decoded as TX_TOGGLE(0x07) with the right parity");
    }

    /* --- phase 3b: deep scroll over a 43 row page ------------------- */
    printf("\n-- phase 3b: tall-page viewport scroll --\n");
    press(PAD_DOWN, 60);
    run(30);
    {
        int base = (gb.hram_io[0x42] >> 3) & 31;
        int bottom = (base + UI_VIEW_ROWS - 1) & 31;
        CHECK(gb.hram_io[0x42] > 128,
              "SCY advanced past the first screen (SCY=%d)", gb.hram_io[0x42]);
        CHECK(bg_tile(bottom, 0) == t_norm('R') &&
              bg_tile(bottom, 1) == t_norm('2') &&
              bg_tile(bottom, 2) == t_norm('3'),
              "deep scroll exposes row 43 'R23' at map row %d", bottom);
    }

    /* --- phase 4: palettes ------------------------------------------ */
    printf("\n-- phase 4: SELECT cycles the DMG palettes --\n");
    bgp0 = gb.hram_io[0x47];
    CHECK(bgp0 == 0xE4, "default BGP is DMG olive 0xE4 (0x%02X)", bgp0);
    press(PAD_SELECT, 4);
    CHECK(gb.hram_io[0x47] == 0xC9, "palette 2 BGP 0xC9 (0x%02X)", gb.hram_io[0x47]);
    press(PAD_SELECT, 4);
    CHECK(gb.hram_io[0x47] == 0x1B, "palette 3 BGP 0x1B (0x%02X)", gb.hram_io[0x47]);
    press(PAD_SELECT, 4);
    CHECK(gb.hram_io[0x47] == 0x93, "palette 4 BGP 0x93 (0x%02X)", gb.hram_io[0x47]);
    press(PAD_SELECT, 4);
    CHECK(gb.hram_io[0x47] == 0xE4, "palette wraps to olive (0x%02X)", gb.hram_io[0x47]);

    /* --- phase 5: offline cartridge demos --------------------------- */
    printf("\n-- phase 5: START -> offline demo pages --\n");
    press(PAD_START, 6);
    ops = settle(900);
    CHECK(ops == 13 && nonblank() > 2000,
          "demo 1 TOKYO WEEKEND streams all %d ops (%d px)", ops, nonblank());
    CHECK(bg_tile(0, 3) == t_inv('T'), "demo 1 banner row reads TOKYO (0x%02X)",
          bg_tile(0, 3));
    shot(5);

    press(PAD_START, 6);
    ops = settle(900);
    CHECK(ops == 9 && nonblank() > 2000,
          "demo 2 SAAS REVENUE streams all %d ops (%d px)", ops, nonblank());
    CHECK(bg_tile(0, 4) == t_inv('S'), "demo 2 banner row reads SAAS (0x%02X)",
          bg_tile(0, 4));
    shot(6);

    press(PAD_START, 6);
    ops = settle(900);
    CHECK(ops == 13 && nonblank() > 2000,
          "demo 3 INCIDENT DESK streams all %d ops (%d px)", ops, nonblank());
    CHECK(bg_tile(0, 3) == t_inv('I'), "demo 3 banner row reads INCIDENT (0x%02X)",
          bg_tile(0, 3));
    shot(7);

    /* START on the last demo wraps to the first: never a sparse screen. */
    press(PAD_START, 6);
    ops = settle(900);
    CHECK(ops == 13 && nonblank() > 2000,
          "START on demo 3 wraps to demo 1 (%d px)", nonblank());

    /* B is the way home. */
    press(PAD_B, 6);
    run(30);
    CHECK(nonblank() > 2000 && bg_tile(0, 1) == t_inv('B'),
          "B returns to the title page (%d px)", nonblank());

    /* chart tiles must have been generated by the sparkline builder */
    {
        int nz = 0, t;
        for (t = 0; t < TILE_SPARK_COUNT; t++) {
            int y, any = 0;
            for (y = 0; y < 16; y++)
                if (gb.vram[TILE_SPARK * 16 + t * 16 + y])
                    any = 1;
            nz += any;
        }
        CHECK(nz > 0, "%d/32 sparkline tiles contain plotted line pixels", nz);
    }

    /* --- phase 6: screenshot ---------------------------------------- */
    printf("\n-- phase 6: screenshot --\n");
    run(20);
    if (argc > 2)
        dump_ppm(argv[2]);
    shot(9);
    if (getenv("BOOT_TEST_ASCII"))
        dump_ascii(18);

    printf("\n%s (%d failure%s, %d frames emulated)\n",
           fails ? "RESULT: FAIL" : "RESULT: PASS", fails, fails == 1 ? "" : "s", frame_no);
    return fails ? 1 : 0;
}
