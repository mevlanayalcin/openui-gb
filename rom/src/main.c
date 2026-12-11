/* main.c -- BURN THE CARTRIDGE
 *
 * An OpenUI Lang 1.0 client that runs on a 1989 DMG-01 Game Boy.
 *
 * The cartridge is a dumb-terminal renderer: a host compiles an OpenUI page
 * into Link Cable packets (protocol.h), the Game Boy streams them into a WRAM
 * tile buffer, and the user pushes interactions back up the cable as fixed
 * 5-byte TX frames.  With no cable plugged in it boots into its own cartridge
 * demos so it is still an interactive machine on real hardware.
 *
 * Renderer pipeline
 *   sio_isr()  -> 256 byte WRAM ring   (never dropped during VBlank/rendering)
 *   parser     -> op handlers           (pure WRAM, no VRAM access at all)
 *   cells[][]  -> 32 row BG ring map    (<= 5 rows + 4 tiles per VBlank)
 *
 * The BG map is a ring: map row m always holds content row c with
 * c == m (mod 32), and SCY = (base*8) + sub.  The only row that needs rewriting
 * when the viewport moves is the one 8px above or below the visible area, so a
 * 48-row page scrolls on a 144px screen at 1 row/VBlank with no tearing.
 */

#include <gb/gb.h>
#include <stdint.h>
#include <string.h>

#include "protocol.h"
#include "tiles.h"
#include "audio.h"

/* ---- widget kinds ------------------------------------------------------ */

#define WK_BUTTON 1U
#define WK_TOGGLE 2U
#define WK_TABS   3U
#define WK_SPLASH 4U

#define NO_FOCUS  0xFFU

/* Half a second without a host byte means a partial packet was abandoned. */
#define UI_RX_TIMEOUT 30U

/* ---- modes ------------------------------------------------------------- */

#define MODE_TITLE 0U
#define MODE_LINK  1U
#define MODE_DEMO  2U

/* ---- demo buttons ------------------------------------------------------ */

#define BTN_SPLASH 0xFEU
#define DEMO_COUNT 3U

typedef struct {
    uint8_t kind;
    uint8_t id;
    uint8_t row;
    uint8_t inset;
    uint8_t state;
    uint8_t count;
    uint8_t len;
    char text[UI_LABEL_MAX];
} widget_t;

/* ---- virtual tile screen ----------------------------------------------- */

static uint8_t cells[UI_ROWS][UI_COLS];
static uint8_t dirty[4];
static uint8_t rows_used;
static uint8_t cur_row;
static uint8_t card_depth;
static uint8_t card_top[2];

/* ---- viewport ---------------------------------------------------------- */

static uint8_t scroll_px;
static uint8_t scroll_target;
static uint8_t shown_base;
static uint8_t need_full;
static uint8_t full_cursor;
static uint8_t spark_pending;
static uint8_t spark_next;

/* ---- widgets ----------------------------------------------------------- */

static widget_t widgets[UI_MAX_WIDGETS];
static uint8_t widget_n;
static uint8_t focus;

/* ---- link state -------------------------------------------------------- */

static uint8_t rx_ring[UI_RX_RING_SIZE];
static volatile uint16_t rx_head;
static volatile uint16_t rx_tail;

/* The ring is a power of two, so the indices wrap with a mask.  16 bit
 * indices are what makes 512 bytes addressable; the main loop snapshots
 * rx_head inside CRITICAL so an ISR update cannot tear the read. */
#define RX_NEXT(i) ((uint16_t)(((i) + 1U) & (UI_RX_RING_SIZE - 1U)))
#define RX_USED()  ((uint16_t)((rx_head + UI_RX_RING_SIZE - rx_tail) & \
                               (UI_RX_RING_SIZE - 1U)))
static volatile uint16_t rx_bytes;
static volatile uint8_t rx_drops;
static volatile uint8_t host_seen;

static uint8_t txq[UI_TX_QUEUE_SIZE];
static volatile uint8_t tx_head;
static volatile uint8_t tx_tail;
static volatile uint8_t sio_tx_active;

/* Producer and consumer both store already-masked indices, so every slot
 * reference stays inside txq[] for the whole session instead of running off
 * the end after the first few frames. */
#define TX_SLOT(i) ((uint8_t)((i) & UI_TX_QUEUE_MASK))

/* Frames since the host last supplied a byte.  A transmit may only start on a
 * clean packet boundary after the line has been quiet for two frames: changing
 * SC from 0x80 to 0x81 while an external-clock byte is mid-shift would lose
 * the first byte of the TX frame.  Half-duplex link, so the host must not
 * resume streaming until it has drained our five-byte echo. */
static volatile uint8_t rx_hold;

/* framing state machine */
static uint8_t ps;
static uint8_t pkt_op;
static uint8_t pkt_len;
static uint8_t pkt_pos;
static uint8_t pkt[UI_MAX_PAYLOAD];

/* ---- session state ----------------------------------------------------- */

static uint8_t ui_mode;
static uint8_t stream_ready;
static uint8_t pal_idx;
static uint8_t demo_idx;
static uint8_t demo_step;
static uint8_t rx_bad;

/* ---- status bar -------------------------------------------------------- */

static uint8_t win_buf[UI_COLS];
static uint8_t win_shown[UI_COLS];

/* ======================================================================== */
/* Serial link                                                              */
/* ======================================================================== */

/* Runs on every SIO interrupt.  Two cases:
 *   - listening (SC = 0x80, external clock): the host drove a byte, take it.
 *   - sending   (SC = 0x81, internal clock): a transfer just finished; clock
 *     out the next queued byte from here, because only an interrupt guarantees
 *     that the shifter is idle and the next byte will not be skipped.
 * 0xFF is the DMG's "nothing attached" level and is never a frame byte. */
static void sio_isr(void)
{
    uint8_t b = SB_REG;
    uint16_t next;

    if (b != UI_IDLE_BYTE)
    {
        next = RX_NEXT(rx_head);
        if (next != rx_tail)
        {
            rx_ring[rx_head] = b;
            rx_head = next;
            rx_bytes = (uint16_t)(rx_bytes + 1U);
            rx_hold = 0U;
            host_seen = 1U;
        }
        else
        {
            rx_drops = (uint8_t)(rx_drops + 1U);
        }
    }

    if (sio_tx_active)
    {
        if (tx_tail != tx_head)
        {
            SB_REG = txq[TX_SLOT(tx_tail)];
            tx_tail = TX_SLOT((uint8_t)(tx_tail + 1U));
            SC_REG = 0x81U;             /* internal clock: shift it out */
            return;
        }
        sio_tx_active = 0U;
    }

    SB_REG = 0x00U;                     /* idle level while listening   */
    SC_REG = 0x80U;                     /* external clock: listen again */
}

/* Queue a fixed 5-byte interaction frame.  Dropped if the host is not draining
 * fast enough; the user can press the key again. */
static void tx_send(uint8_t op, uint8_t a0, uint8_t a1)
{
    uint8_t h;
    uint8_t used;

    CRITICAL {
        h = tx_head;
        used = TX_SLOT((uint8_t)(h - tx_tail));
        if ((uint8_t)(UI_TX_QUEUE_SIZE - used) >= UI_TX_FRAME_LEN)
        {
            txq[TX_SLOT(h)] = UI_TX_MAGIC;
            h = TX_SLOT((uint8_t)(h + 1U));
            txq[TX_SLOT(h)] = op;
            h = TX_SLOT((uint8_t)(h + 1U));
            txq[TX_SLOT(h)] = a0;
            h = TX_SLOT((uint8_t)(h + 1U));
            txq[TX_SLOT(h)] = a1;
            h = TX_SLOT((uint8_t)(h + 1U));
            txq[TX_SLOT(h)] = UI_TX_XOR(op, a0, a1);
            tx_head = TX_SLOT((uint8_t)(h + 1U));
        }
    }
}

/* Kick the transmitter.  A DMG SIO shifter that is already mid-cycle silently
 * swallows the byte written together with the start bit, so the wake transfer
 * carries a disposable 0x00.  Its completion raises SIO_IFLAG (internal clock)
 * and sio_isr() then clocks out the real queued frame from a clean transfer
 * boundary.  A host therefore ignores non-0x5A noise and resynchronises on the
 * UI_TX_MAGIC that starts every five-byte interaction frame.
 *
 * The guard keeps a user interaction from cutting into a host packet that is
 * still being received; the parser must sit between packets and the line must
 * have been quiet for two frames. */
static void link_start_tx(void)
{
    if (sio_tx_active)
        return;
    if (tx_tail == tx_head)
        return;
    if (ps != 0U || rx_hold < 2U)
        return;

    CRITICAL {
        SB_REG = UI_TX_WAKE;            /* disposable wake byte */
        SC_REG = 0x81U;                 /* internal clock        */
        sio_tx_active = 1U;
    }
}

/* ======================================================================== */
/* Tile buffer primitives                                                   */
/* ======================================================================== */

static void mark_dirty(uint8_t row)
{
    uint8_t m = (uint8_t)(row & 31U);
    dirty[m >> 3] = (uint8_t)(dirty[m >> 3] | (uint8_t)(1U << (m & 7U)));
}

static void row_advance(uint8_t row)
{
    if ((uint8_t)(row + 1U) > rows_used)
        rows_used = (uint8_t)(row + 1U);
}

static uint8_t card_left(void)
{
    return card_depth;
}

static uint8_t card_right(void)
{
    return (uint8_t)(UI_COLS - 1U - card_depth);
}

static void put(uint8_t r, uint8_t c, uint8_t tile)
{
    if (r >= UI_ROWS || c >= UI_COLS)
        return;
    cells[r][c] = tile;
    mark_dirty(r);
}

static void put_row(uint8_t r, uint8_t tile)
{
    uint8_t c;
    for (c = 0; c < UI_COLS; c++)
        put(r, c, tile);
}

static void clear_seg(uint8_t r, uint8_t c0, uint8_t c1)
{
    uint8_t c;
    for (c = c0; c <= c1 && c < UI_COLS; c++)
        put(r, c, TILE_FONT);
}

static void put_ch(uint8_t r, uint8_t c, char ch, uint8_t inv)
{
    put(r, c, inv ? tile_of_inv(ch) : tile_of(ch));
}

static void put_str(uint8_t r, uint8_t c, const uint8_t *s, uint8_t n, uint8_t inv)
{
    uint8_t i;
    for (i = 0; i < n; i++)
    {
        if ((uint8_t)(c + i) >= UI_COLS)
            return;
        put_ch(r, (uint8_t)(c + i), (char)s[i], inv);
    }
}

static void put_z(uint8_t r, uint8_t c, const char *s, uint8_t inv)
{
    put_str(r, c, (const uint8_t *)s, (uint8_t)strlen(s), inv);
}

static void put_center(uint8_t r, const uint8_t *s, uint8_t n, uint8_t inv)
{
    uint8_t c;
    if (n >= UI_COLS)
    {
        put_str(r, 0, s, (uint8_t)(UI_COLS - 1U), inv);
        return;
    }
    c = (uint8_t)((UI_COLS - n) >> 1);
    put_str(r, c, s, n, inv);
}

/* Word wrap inside `width` columns, returns the last row written. */
static uint8_t text_wrap(uint8_t row, uint8_t col, uint8_t width,
                         const uint8_t *s, uint8_t n, uint8_t inv)
{
    uint8_t i = 0;
    uint8_t c = 0;
    uint8_t r = row;
    uint8_t wl, draw, j;

    while (i < n)
    {
        if (s[i] == ' ')
        {
            i++;
            if (c != 0U && c < width)
                c++;
            continue;
        }
        wl = 0;
        while ((uint8_t)(i + wl) < n && s[i + wl] != ' ')
            wl++;
        if (wl > width)
            wl = width;
        draw = wl;
        if (c != 0U && (uint8_t)(c + draw) > width)
        {
            r++;
            c = 0;
        }
        for (j = 0; j < draw; j++)
        {
            if ((uint8_t)(col + c) < UI_COLS)
                put_ch(r, (uint8_t)(col + c), (char)s[i + j], inv);
            c++;
        }
        /* Skip anything past the wrap width (over-long unbroken words). */
        i += wl;
        while ((uint8_t)(i) < n && (s[i] != ' ') && (c >= width))
            i++;
    }
    row_advance(r);
    return r;
}

/* ======================================================================== */
/* Widgets                                                                  */
/* ======================================================================== */

static uint8_t tab_start(const widget_t *w, uint8_t k)
{
    uint8_t i = 0;
    uint8_t idx = 0;
    while (i < w->len && idx < k)
    {
        if (w->text[i] == UI_TAB_SEPARATOR)
            idx++;
        i++;
    }
    return i;
}

static uint8_t tab_len(const widget_t *w, uint8_t k)
{
    uint8_t i = tab_start(w, k);
    uint8_t n = 0;
    while ((uint8_t)(i + n) < w->len && w->text[i + n] != UI_TAB_SEPARATOR)
        n++;
    return n;
}

static void widget_draw(uint8_t i)
{
    widget_t *w = &widgets[i];
    uint8_t left = w->inset;
    uint8_t right = (uint8_t)(UI_COLS - 1U - w->inset);
    uint8_t r = w->row;
    uint8_t inv = (i == focus) ? 1U : 0U;
    uint8_t c, k, j, n, s;

    clear_seg(r, left, right);

    if (w->kind == WK_SPLASH)
    {
        clear_seg((uint8_t)(r + 1U), left, right);
        if (inv)
            put(r, left, TILE_CURSOR);
        put_z(r, (uint8_t)(left + 1U), "[START]", inv);
        put_z(r, (uint8_t)(left + 9U), "OFFLINE", 0);
        put_z((uint8_t)(r + 1U), (uint8_t)(left + 9U), "DEMOS", 0);
        row_advance((uint8_t)(r + 1U));
        return;
    }

    if (w->kind == WK_TABS)
    {
        c = left;
        for (k = 0; k < w->count; k++)
        {
            uint8_t active = (k == w->state) ? 1U : 0U;
            j = 0;
            n = tab_len(w, k);
            s = tab_start(w, k);
            if (active)
            {
                put_ch(r, c, '[', 1);
                c++;
            }
            else if (c != left)
            {
                put(r, c, TILE_FONT);
                c++;
            }
            for (j = 0; j < n && c <= right; j++)
            {
                put_ch(r, c, w->text[s + j], active);
                c++;
            }
            if (active && c <= right)
            {
                put_ch(r, c, ']', 1);
                c++;
            }
        }
        row_advance(r);
        return;
    }

    c = left;
    if (inv)
        put(r, c, TILE_CURSOR);
    c++;

    if (w->kind == WK_BUTTON)
    {
        /* Focused, the whole control inverts -- brackets, gutter and label --
         * so the highlight is one solid bar, exactly like  >[START]  on the
         * title screen.  Leaving the brackets plain broke the bar in two. */
        put_ch(r, c, '[', inv);
        c++;
        put(r, c, inv ? TILE_FONT_INV : TILE_FONT);
        c++;
        for (k = 0; k < w->len && c <= right; k++)
        {
            put_ch(r, c, w->text[k], inv);
            c++;
        }
        if (c <= right)
            put(r, c, inv ? TILE_FONT_INV : TILE_FONT);
        c++;
        if (c <= right)
            put_ch(r, c, ']', inv);
    }
    else
    {
        put(r, c, w->state ? TILE_CHECK_ON : TILE_CHECK_OFF);
        c++;
        put(r, c, TILE_FONT);
        c++;
        for (k = 0; k < w->len && c <= right; k++)
        {
            put_ch(r, c, w->text[k], inv);
            c++;
        }
    }
    row_advance(r);
}

static widget_t *widget_new(uint8_t kind, uint8_t id, uint8_t row, uint8_t inset)
{
    widget_t *w;

    if (widget_n >= UI_MAX_WIDGETS)
        return 0;

    w = &widgets[widget_n];
    w->kind = kind;
    w->id = id;
    w->row = row;
    w->inset = inset;
    w->state = 0U;
    w->count = 0U;
    w->len = 0U;
    w->text[0] = 0;
    if (focus == NO_FOCUS)
        focus = widget_n;
    widget_n++;
    return w;
}

static void widgets_clear(void)
{
    widget_n = 0U;
    focus = NO_FOCUS;
}

/* ======================================================================== */
/* Page / viewport                                                          */
/* ======================================================================== */

static void page_clear(void)
{
    uint8_t r, c;

    for (r = 0; r < UI_ROWS; r++)
        for (c = 0; c < UI_COLS; c++)
            cells[r][c] = TILE_FONT;

    dirty[0] = 0xFFU;
    dirty[1] = 0xFFU;
    dirty[2] = 0xFFU;
    dirty[3] = 0xFFU;

    rows_used = 0U;
    cur_row = 0U;
    card_depth = 0U;
    widgets_clear();
    stream_ready = 0U;

    scroll_px = 0U;
    scroll_target = 0U;
    shown_base = 0U;
    need_full = 1U;
    full_cursor = 0U;
}

static uint8_t max_scroll(void)
{
    uint16_t h = (uint16_t)rows_used * 8U;
    if (h <= (uint16_t)(UI_VIEW_ROWS * 8U))
        return 0U;
    return (uint8_t)(h - (uint16_t)(UI_VIEW_ROWS * 8U));
}

static void scroll_step(void)
{
    uint8_t mx = max_scroll();
    uint8_t d;

    if (scroll_target > mx)
        scroll_target = mx;

    if (scroll_px < scroll_target)
    {
        d = (uint8_t)(scroll_target - scroll_px);
        scroll_px += (d > 8U) ? 8U : d;
    }
    else if (scroll_px > scroll_target)
    {
        d = (uint8_t)(scroll_px - scroll_target);
        scroll_px -= (d > 8U) ? 8U : d;
    }
}

static void scroll_by(int8_t dir)
{
    uint16_t t;

    if (dir > 0)
        t = (uint16_t)(scroll_target + 8U);
    else
        t = (scroll_target >= 8U) ? (uint16_t)(scroll_target - 8U) : 0U;

    if (t > max_scroll())
        t = max_scroll();
    scroll_target = (uint8_t)t;
}

/* Keep `row` inside the 17 row viewport with a one row margin. */
static void scroll_to_row(uint8_t row)
{
    uint8_t top = (uint8_t)(scroll_target >> 3);
    uint8_t t;

    if (row <= top)
        t = (row > 0U) ? (uint8_t)((row - 1U) * 8U) : 0U;
    else if (row >= (uint8_t)(top + UI_VIEW_ROWS - 2U))
        t = (uint8_t)((uint8_t)(row - (UI_VIEW_ROWS - 2U)) * 8U);
    else
        return;

    if (t > max_scroll())
        t = max_scroll();
    scroll_target = t;
}

/* ======================================================================== */
/* Opcode handlers                                                          */
/* ======================================================================== */

typedef struct {
    const uint8_t *p;
    uint8_t left;
} pcur_t;

static uint8_t pc_u8(pcur_t *c)
{
    if (c->left == 0U)
        return 0U;
    c->left--;
    return *c->p++;
}

static const uint8_t *pc_str(pcur_t *c, uint8_t *n)
{
    const uint8_t *s;
    uint8_t len = pc_u8(c);

    if (len > c->left)
        len = c->left;
    s = c->p;
    c->p += len;
    c->left = (uint8_t)(c->left - len);
    *n = len;
    return s;
}

static void op_header(const uint8_t *p, uint8_t len)
{
    pcur_t c;
    const uint8_t *title;
    const uint8_t *sub;
    uint8_t tn, sn;
    uint8_t i;

    c.p = p;
    c.left = len;
    title = pc_str(&c, &tn);
    sub = pc_str(&c, &sn);

    for (i = 0; i < UI_COLS; i++)
        put(0, i, TILE_FONT_INV);
    put_center(0, title, tn, 1);

    clear_seg(1, 0, (uint8_t)(UI_COLS - 1U));
    put_center(1, sub, sn, 0);

    for (i = 0; i < UI_COLS; i++)
        put(2, i, TILE_HATCH);

    rows_used = 3U;
    cur_row = 3U;
}

static void op_text(const uint8_t *p, uint8_t len)
{
    pcur_t c;
    uint8_t flags;
    uint8_t n;
    const uint8_t *s;
    uint8_t left = card_left();
    uint8_t width = (uint8_t)(UI_COLS - (card_depth * 2U));
    uint8_t r;

    c.p = p;
    c.left = len;
    flags = pc_u8(&c);
    s = pc_str(&c, &n);
    if (n == 0U)
        return;
    if (flags & UI_TEXT_CENTER)
    {
        if (n < width)
            put_str(cur_row, (uint8_t)(left + ((width - n) >> 1)), s, n,
                    (flags & UI_TEXT_INVERT) ? 1U : 0U);
        else
            put_str(cur_row, left, s, width, (flags & UI_TEXT_INVERT) ? 1U : 0U);
        rows_used = (uint8_t)(cur_row + 1U);
        cur_row = (uint8_t)(cur_row + 1U);
        return;
    }
    r = text_wrap(cur_row, left, width, s, n,
                  (flags & UI_TEXT_INVERT) ? 1U : 0U);
    cur_row = (uint8_t)(r + 1U);
}

static void op_metric(const uint8_t *p, uint8_t len)
{
    pcur_t c;
    uint8_t trend;
    const uint8_t *lbl;
    const uint8_t *val;
    uint8_t ln, vn;
    uint8_t left = card_left();
    uint8_t right = card_right();
    uint8_t vc;

    c.p = p;
    c.left = len;
    trend = pc_u8(&c);
    lbl = pc_str(&c, &ln);
    val = pc_str(&c, &vn);

    clear_seg(cur_row, left, right);
    put_str(cur_row, left, lbl, ln, 0);

    vc = (uint8_t)(right - (trend ? 2U : 1U));
    if (vn <= vc)
        vc = (uint8_t)(vc - vn + 1U);
    else
        vc = (uint8_t)(left + ln + 1U);
    if (vc < (uint8_t)(left + 1U))
        vc = (uint8_t)(left + 1U);
    put_str(cur_row, vc, val, vn, 0);

    if (trend == UI_TREND_UP)
        put(cur_row, right, TILE_ARROW_UP);
    else if (trend == UI_TREND_DOWN)
        put(cur_row, right, TILE_ARROW_DOWN);

    rows_used = (uint8_t)(cur_row + 1U);
    cur_row = (uint8_t)(cur_row + 1U);
}

static void op_bar_chart(const uint8_t *p, uint8_t len)
{
    pcur_t c;
    uint8_t count, tn;
    const uint8_t *title;
    uint8_t left = card_left();
    uint8_t top, bot, lab;
    uint8_t i, h, col;

    c.p = p;
    c.left = len;
    count = pc_u8(&c);
    if (count < 1U)
        count = 1U;
    if (count > UI_BAR_MAX_COUNT)
        count = UI_BAR_MAX_COUNT;
    title = pc_str(&c, &tn);

    if (tn != 0U)
    {
        clear_seg(cur_row, left, card_right());
        put_str(cur_row, left, title, tn, 0);
        rows_used = (uint8_t)(cur_row + 1U);
        cur_row = (uint8_t)(cur_row + 1U);
    }

    top = cur_row;
    bot = (uint8_t)(cur_row + 1U);
    lab = (uint8_t)(cur_row + 2U);

    clear_seg(top, left, card_right());
    clear_seg(bot, left, card_right());
    clear_seg(lab, left, card_right());

    /* Each bar is a fixed 3 character label followed by a 0..16 height. */
    for (i = 0; i < count; i++)
    {
        const uint8_t *lbl = c.p;

        if (c.left < (UI_BAR_LABEL_CHARS + 1U))
            break;
        c.p += UI_BAR_LABEL_CHARS;
        c.left = (uint8_t)(c.left - UI_BAR_LABEL_CHARS);
        h = pc_u8(&c);
        if (h > UI_BAR_MAX_HEIGHT)
            h = UI_BAR_MAX_HEIGHT;

        col = (uint8_t)(left + 1U + (i * 3U));
        if (col <= card_right())
        {
            put(top, col, (uint8_t)(TILE_FILL + ((h > 8U) ? (uint8_t)(h - 8U) : 0U)));
            put(bot, col, (uint8_t)(TILE_FILL + ((h > 8U) ? 8U : h)));
        }
        put_str(lab, (uint8_t)(left + (i * 3U)), lbl, UI_BAR_LABEL_CHARS, 0);
    }

    rows_used = (uint8_t)(lab + 1U);
    cur_row = (uint8_t)(lab + 1U);
}

static void op_line_chart(const uint8_t *p, uint8_t len)
{
    pcur_t c;
    uint8_t count, tn, half, col;
    const uint8_t *title;
    const uint8_t *pts;
    uint8_t left = card_left();
    uint8_t row0;

    c.p = p;
    c.left = len;
    count = pc_u8(&c);
    if (count < UI_LINE_MIN_COUNT)
        count = UI_LINE_MIN_COUNT;
    if (count > UI_LINE_MAX_COUNT)
        count = UI_LINE_MAX_COUNT;
    title = pc_str(&c, &tn);

    if (tn != 0U)
    {
        clear_seg(cur_row, left, card_right());
        put_str(cur_row, left, title, tn, 0);
        rows_used = (uint8_t)(cur_row + 1U);
        cur_row = (uint8_t)(cur_row + 1U);
    }

    pts = c.p;
    if (c.left < count)
        count = c.left;
    tiles_spark_points(pts, count);

    row0 = cur_row;
    for (half = 0; half < 2U; half++)
    {
        clear_seg((uint8_t)(row0 + half), left, card_right());
        for (col = 0; col < UI_LINE_MAX_COUNT; col++)
        {
            if ((uint8_t)(left + col) <= card_right())
                put((uint8_t)(row0 + half), (uint8_t)(left + col),
                    (uint8_t)(TILE_SPARK + (col * 2U) + half));
        }
    }

    /* One blank row below the chart.  A sparkline is 16px of solid pixels with
     * no padding of its own, so a callout bar directly under it reads as a
     * clipped chart: the gap keeps the two apart on every page. */
    rows_used = (uint8_t)(row0 + 3U);
    cur_row = (uint8_t)(row0 + 3U);

    /* Rewritten four tiles per VBlank by spark_flush(). */
    spark_pending = 1U;
    spark_next = 0U;
}

static void op_card_begin(void)
{
    uint8_t left = card_left();
    uint8_t right = card_right();
    uint8_t c;

    if (card_depth >= 2U)
        return;

    card_top[card_depth] = cur_row;
    put(cur_row, left, TILE_BOX_TL);
    for (c = (uint8_t)(left + 1U); c < right; c++)
        put(cur_row, c, TILE_BOX_T);
    if (right > left)
        put(cur_row, right, TILE_BOX_TR);
    card_depth++;
    rows_used = (uint8_t)(cur_row + 1U);
    cur_row = (uint8_t)(cur_row + 1U);
}

static void op_card_end(void)
{
    uint8_t left, right, r, c, top;

    if (card_depth == 0U)
        return;

    card_depth--;
    left = card_left();
    right = card_right();
    top = card_top[card_depth];

    for (r = (uint8_t)(top + 1U); r < cur_row; r++)
    {
        put(r, left, TILE_BOX_L);
        put(r, right, TILE_BOX_R);
    }

    put(cur_row, left, TILE_BOX_BL);
    for (c = (uint8_t)(left + 1U); c < right; c++)
        put(cur_row, c, TILE_BOX_B);
    if (right > left)
        put(cur_row, right, TILE_BOX_BR);

    rows_used = (uint8_t)(cur_row + 1U);
    cur_row = (uint8_t)(cur_row + 1U);
}

static void op_tabs(const uint8_t *p, uint8_t len)
{
    pcur_t c;
    uint8_t active, count, i, n, pos;
    const uint8_t *s;
    widget_t *w;

    c.p = p;
    c.left = len;
    active = pc_u8(&c);
    count = pc_u8(&c);
    if (count == 0U)
        return;

    w = widget_new(WK_TABS, 0U, cur_row, card_depth);
    if (w == 0)
        return;

    if (count > 6U)
        count = 6U;
    w->count = count;
    w->state = (active < count) ? active : 0U;

    pos = 0U;
    for (i = 0; i < count; i++)
    {
        s = pc_str(&c, &n);
        while (n > 0U && s[n - 1U] == ' ')
            n--;
        if (i != 0U && pos < (uint8_t)(UI_LABEL_MAX - 1U))
            w->text[pos++] = UI_TAB_SEPARATOR;
        while (n > 0U && pos < (uint8_t)(UI_LABEL_MAX - 1U))
        {
            w->text[pos++] = (char)*s++;
            n--;
        }
    }
    w->text[pos] = 0;
    w->len = pos;

    widget_draw((uint8_t)(widget_n - 1U));
    rows_used = (uint8_t)(cur_row + 1U);
    cur_row = (uint8_t)(cur_row + 1U);
}

static void op_button(const uint8_t *p, uint8_t len)
{
    pcur_t c;
    uint8_t id, n, i;
    const uint8_t *s;
    widget_t *w;

    c.p = p;
    c.left = len;
    id = pc_u8(&c);
    s = pc_str(&c, &n);
    if (n > (uint8_t)(UI_LABEL_MAX - 1U))
        n = (uint8_t)(UI_LABEL_MAX - 1U);

    w = widget_new(WK_BUTTON, id, cur_row, card_depth);
    if (w == 0)
        return;
    for (i = 0; i < n; i++)
        w->text[i] = (char)s[i];
    w->text[n] = 0;
    w->len = n;

    widget_draw((uint8_t)(widget_n - 1U));
    rows_used = (uint8_t)(cur_row + 1U);
    cur_row = (uint8_t)(cur_row + 1U);
    sfx_tick();
}

static void op_toggle(const uint8_t *p, uint8_t len)
{
    pcur_t c;
    uint8_t id, val, n, i;
    const uint8_t *s;
    widget_t *w;

    c.p = p;
    c.left = len;
    id = pc_u8(&c);
    val = pc_u8(&c);
    s = pc_str(&c, &n);
    if (n > (uint8_t)(UI_LABEL_MAX - 1U))
        n = (uint8_t)(UI_LABEL_MAX - 1U);

    w = widget_new(WK_TOGGLE, id, cur_row, card_depth);
    if (w == 0)
        return;
    w->state = val ? 1U : 0U;
    for (i = 0; i < n; i++)
        w->text[i] = (char)s[i];
    w->text[n] = 0;
    w->len = n;

    widget_draw((uint8_t)(widget_n - 1U));
    rows_used = (uint8_t)(cur_row + 1U);
    cur_row = (uint8_t)(cur_row + 1U);
    sfx_tick();
}

static void op_callout(const uint8_t *p, uint8_t len)
{
    pcur_t c;
    uint8_t kind, n, i;
    const uint8_t *s;
    uint8_t left = card_left();
    uint8_t right = card_right();
    uint8_t inv, tc;

    c.p = p;
    c.left = len;
    kind = pc_u8(&c);
    s = pc_str(&c, &n);

    inv = (kind >= UI_ALERT_WARN) ? 1U : 0U;
    if (inv)
    {
        for (i = left; i <= right; i++)
            put(cur_row, i, TILE_FONT_INV);
    }
    else
    {
        clear_seg(cur_row, left, right);
    }

    put(cur_row, left, TILE_BADGE);
    tc = (uint8_t)(left + 2U);
    if (kind == UI_ALERT_CRIT)
    {
        if ((uint8_t)(left + 1U) <= right)
            put(cur_row, (uint8_t)(left + 1U), TILE_BADGE);
        tc = (uint8_t)(left + 3U);
    }
    put_str(cur_row, tc, s, n, inv);

    rows_used = (uint8_t)(cur_row + 1U);
    cur_row = (uint8_t)(cur_row + 1U);
}

static void op_table_row(const uint8_t *p, uint8_t len)
{
    pcur_t c;
    const uint8_t *l;
    const uint8_t *r;
    uint8_t ln, rn, vc;
    uint8_t left = card_left();
    uint8_t right = card_right();

    c.p = p;
    c.left = len;
    l = pc_str(&c, &ln);
    r = pc_str(&c, &rn);

    clear_seg(cur_row, left, right);
    put_str(cur_row, left, l, ln, 0);

    vc = (uint8_t)(right + 1U);
    vc = (uint8_t)(vc - rn);
    if (vc < (uint8_t)(left + ln + 1U))
        vc = (uint8_t)(left + ln + 1U);
    if (vc > (uint8_t)(right + 1U))
        vc = (uint8_t)(right + 1U);
    put_str(cur_row, vc, r, rn, 0);

    rows_used = (uint8_t)(cur_row + 1U);
    cur_row = (uint8_t)(cur_row + 1U);
}

static void op_stream_done(void)
{
    stream_ready = 1U;
    sfx_chord();
}

static void dispatch(uint8_t op, uint8_t len, const uint8_t *p)
{
    switch (op)
    {
    case OP_CLEAR:
        rx_bad = 0U;
        page_clear();
        break;
    case OP_HEADER:     op_header(p, len); break;
    case OP_TEXT:       op_text(p, len); break;
    case OP_METRIC:     op_metric(p, len); break;
    case OP_BAR_CHART:  op_bar_chart(p, len); break;
    case OP_LINE_CHART: op_line_chart(p, len); break;
    case OP_CARD_BEGIN: op_card_begin(); break;
    case OP_CARD_END:   op_card_end(); break;
    case OP_TABS:       op_tabs(p, len); break;
    case OP_BUTTON:     op_button(p, len); break;
    case OP_TOGGLE:     op_toggle(p, len); break;
    case OP_CALLOUT:    op_callout(p, len); break;
    case OP_TABLE_ROW:  op_table_row(p, len); break;
    case OP_STREAM_DONE: op_stream_done(); break;
    default:
        rx_bad = (uint8_t)(rx_bad + 1U);
        sfx_error();
        break;
    }
}

static void parse_byte(uint8_t b)
{
    uint8_t i, x;

    switch (ps)
    {
    case 0U:
        if (b == UI_RX_MAGIC)
            ps = 1U;
        break;
    case 1U:
        pkt_op = b;
        ps = 2U;
        break;
    case 2U:
        pkt_len = b;
        pkt_pos = 0U;
        if (pkt_len > UI_MAX_PAYLOAD)
        {
            rx_bad = (uint8_t)(rx_bad + 1U);
            ps = 0U;
        }
        else
        {
            ps = (pkt_len == 0U) ? 4U : 3U;
        }
        break;
    case 3U:
        pkt[pkt_pos] = b;
        pkt_pos = (uint8_t)(pkt_pos + 1U);
        if (pkt_pos >= pkt_len)
            ps = 4U;
        break;
    default:
        x = UI_XOR_SEED(pkt_op, pkt_len);
        for (i = 0; i < pkt_len; i++)
            x = (uint8_t)(x ^ pkt[i]);
        if (x == b)
            dispatch(pkt_op, pkt_len, pkt);
        else
        {
            rx_bad = (uint8_t)(rx_bad + 1U);
            sfx_error();
        }
        ps = 0U;
        break;
    }
}

static void link_pump(void)
{
    uint8_t budget = 200U;
    uint16_t head;

    /* Snapshot the producer index: the SIO ISR owns rx_head and may add a
     * byte at any instruction boundary. */
    CRITICAL { head = rx_head; }
    if (rx_tail != head)
    {
        rx_hold = 0U;
    }
    else if (rx_hold < 0xFFU)
    {
        rx_hold = (uint8_t)(rx_hold + 1U);
        /* A cable pulled out in the middle of a packet must not leave the
         * parser waiting forever and, with it, block every TX interaction. */
        if (rx_hold >= UI_RX_TIMEOUT && ps != 0U)
            ps = 0U;
    }

    link_start_tx();

    while (rx_tail != head && budget != 0U)
    {
        uint8_t b = rx_ring[rx_tail];
        rx_tail = RX_NEXT(rx_tail);
        parse_byte(b);
        budget--;
    }
}

/* Local frame injection: the demo pages travel through the exact same ring and
 * parser as host bytes, so the protocol path is identical offline. */
static uint8_t link_emit(uint8_t op, const uint8_t *pl, uint8_t n)
{
    uint8_t need = (uint8_t)(n + 4U);
    uint16_t free_bytes;
    uint8_t i, x, ok = 0U;

    if (n > UI_MAX_PAYLOAD)
        return 0U;

    CRITICAL {
        free_bytes = (uint16_t)(UI_RX_RING_SIZE - 1U - RX_USED());
        if (free_bytes >= need)
        {
            x = UI_XOR_SEED(op, n);
            for (i = 0; i < n; i++)
                x = (uint8_t)(x ^ pl[i]);

            rx_ring[rx_head] = UI_RX_MAGIC;
            rx_head = RX_NEXT(rx_head);
            rx_ring[rx_head] = op;
            rx_head = RX_NEXT(rx_head);
            rx_ring[rx_head] = n;
            rx_head = RX_NEXT(rx_head);
            for (i = 0; i < n; i++)
            {
                rx_ring[rx_head] = pl[i];
                rx_head = RX_NEXT(rx_head);
            }
            rx_ring[rx_head] = x;
            rx_head = RX_NEXT(rx_head);
            ok = 1U;
        }
    }
    return ok;
}

/* ======================================================================== */
/* Cartridge demos                                                          */
/* ======================================================================== */

typedef struct {
    uint8_t op;
    uint8_t a;
    uint8_t b;
    const char *s0;
    const char *s1;
    const uint8_t *nums;
    const char *labels;
} demo_op_t;

#define DEMO_END { 0U, 0U, 0U, 0, 0, 0, 0 }

static const char lbl_q[] = "Q1Q2Q3Q4Q5";
static const uint8_t nums_q[] = { 6U, 9U, 12U, 14U, 16U };
static const uint8_t nums_saas[] = {
    4U, 5U, 5U, 7U, 6U, 8U, 9U, 8U, 11U, 10U, 12U, 11U, 13U, 12U, 14U, 15U
};
static const uint8_t nums_inc[] = {
    15U, 14U, 15U, 13U, 12U, 13U, 11U, 10U, 11U, 9U, 8U, 9U, 7U, 6U, 5U, 4U
};

static const demo_op_t demo_tokyo[] = {
    { OP_HEADER, 0U, 0U, "TOKYO WEEKEND", "SAT 09:00 / SHIBUYA", 0, 0 },
    { OP_CALLOUT, UI_ALERT_INFO, 0U, "RAIN CLEARS BY NOON", 0, 0, 0 },
    { OP_TABS, 0U, 3U, "PLAN|MAP|BOOK", 0, 0, 0 },
    { OP_TEXT, 0U, 0U, "TWO DAYS, THREE DISTRICTS, ONE SUICA CARD.", 0, 0, 0 },
    { OP_CARD_BEGIN, 0U, 0U, 0, 0, 0, 0 },
    { OP_TABLE_ROW, 0U, 0U, "HOTEL", "SHINJUKU", 0, 0 },
    { OP_TABLE_ROW, 0U, 0U, "DINNER", "21:30 EBISU", 0, 0 },
    { OP_TABLE_ROW, 0U, 0U, "TRAIN", "JR YAMANOTE", 0, 0 },
    { OP_CARD_END, 0U, 0U, 0, 0, 0, 0 },
    { OP_METRIC, UI_TREND_UP, 0U, "STEPS", "18.4K", 0, 0 },
    { OP_TOGGLE, 1U, 0U, "PACK UMBRELLA", 0, 0, 0 },
    { OP_BUTTON, 0x10U, 0U, "OPEN TIMELINE", 0, 0, 0 },
    { OP_STREAM_DONE, 0U, 0U, 0, 0, 0, 0 },
    DEMO_END
};

static const demo_op_t demo_saas[] = {
    { OP_HEADER, 0U, 0U, "SAAS REVENUE", "MRR / LAST 5 QUARTERS", 0, 0 },
    { OP_METRIC, UI_TREND_UP, 0U, "MRR", "$48.2K", 0, 0 },
    { OP_BAR_CHART, 0U, 5U, "QUARTERLY", 0, nums_q, lbl_q },
    { OP_LINE_CHART, 0U, 16U, "SIGNUPS / 16 WKS", 0, nums_saas, 0 },
    { OP_CALLOUT, UI_ALERT_WARN, 0U, "CHURN 1.8% - WATCH SMB", 0, 0, 0 },
    { OP_TABLE_ROW, 0U, 0U, "NRR", "118%", 0, 0 },
    { OP_TABLE_ROW, 0U, 0U, "CAC PAYBACK", "11 MO", 0, 0 },
    { OP_BUTTON, 0x11U, 0U, "SEND BOARD DECK", 0, 0, 0 },
    { OP_STREAM_DONE, 0U, 0U, 0, 0, 0, 0 },
    DEMO_END
};

static const demo_op_t demo_incident[] = {
    { OP_HEADER, 0U, 0U, "INCIDENT DESK", "SEV-1 / PAYMENTS API", 0, 0 },
    { OP_CALLOUT, UI_ALERT_CRIT, 0U, "P99 LATENCY 4.2S", 0, 0, 0 },
    { OP_LINE_CHART, 0U, 16U, "LATENCY LAST 16 MIN", 0, nums_inc, 0 },
    { OP_CARD_BEGIN, 0U, 0U, 0, 0, 0, 0 },
    { OP_TABLE_ROW, 0U, 0U, "STATUS", "MITIGATING", 0, 0 },
    { OP_TABLE_ROW, 0U, 0U, "ONCALL", "R. TANAKA", 0, 0 },
    { OP_TABLE_ROW, 0U, 0U, "INCIDENT", "#4821", 0, 0 },
    { OP_TABLE_ROW, 0U, 0U, "REGION", "AP-NE-1", 0, 0 },
    { OP_CARD_END, 0U, 0U, 0, 0, 0, 0 },
    { OP_TEXT, 0U, 0U, "FAILOVER DONE. ROLLBACK OF BUILD 9931 IS IN FLIGHT.", 0, 0, 0 },
    { OP_TOGGLE, 0x21U, 0U, "MUTE PAGER", 0, 0, 0 },
    { OP_BUTTON, 0x12U, 0U, "ACKNOWLEDGE", 0, 0, 0 },
    { OP_STREAM_DONE, 0U, 0U, 0, 0, 0, 0 },
    DEMO_END
};

static const demo_op_t *const demo_pages[DEMO_COUNT] = {
    demo_tokyo, demo_saas, demo_incident
};

static uint8_t dpl[UI_MAX_PAYLOAD];

static void dpl_push_str(uint8_t *n, const char *s)
{
    uint8_t l = (uint8_t)strlen(s);
    uint8_t i;

    if ((uint16_t)(*n + 1U + l) > UI_MAX_PAYLOAD)
        return;
    dpl[(*n)++] = l;
    for (i = 0; i < l; i++)
        dpl[(*n)++] = (uint8_t)s[i];
}

static void dpl_push_byte(uint8_t *n, uint8_t v)
{
    if (*n < UI_MAX_PAYLOAD)
        dpl[(*n)++] = v;
}

static uint8_t demo_emit(const demo_op_t *d)
{
    uint8_t n = 0U;
    uint8_t i, cnt, l;
    const char *s;

    switch (d->op)
    {
    case OP_HEADER:
        dpl_push_str(&n, d->s0);
        dpl_push_str(&n, d->s1);
        break;
    case OP_TEXT:
        dpl_push_byte(&n, 0U);
        dpl_push_str(&n, d->s0);
        break;
    case OP_METRIC:
        dpl_push_byte(&n, d->a);
        dpl_push_str(&n, d->s0);
        dpl_push_str(&n, d->s1);
        break;
    case OP_BAR_CHART:
        cnt = d->b;
        dpl_push_byte(&n, cnt);
        dpl_push_str(&n, d->s0);
        for (i = 0; i < cnt; i++)
        {
            dpl_push_byte(&n, (uint8_t)d->labels[i * 3U]);
            dpl_push_byte(&n, (uint8_t)d->labels[i * 3U + 1U]);
            dpl_push_byte(&n, (uint8_t)d->labels[i * 3U + 2U]);
            dpl_push_byte(&n, d->nums[i]);
        }
        break;
    case OP_LINE_CHART:
        cnt = d->b;
        dpl_push_byte(&n, cnt);
        dpl_push_str(&n, d->s0);
        for (i = 0; i < cnt; i++)
            dpl_push_byte(&n, d->nums[i]);
        break;
    case OP_TABS:
        cnt = 1U;
        for (s = d->s0; *s; s++)
            if (*s == UI_TAB_SEPARATOR)
                cnt++;
        dpl_push_byte(&n, d->a);
        dpl_push_byte(&n, cnt);
        s = d->s0;
        while (*s && n < UI_MAX_PAYLOAD)
        {
            for (l = 0; s[l] && s[l] != UI_TAB_SEPARATOR; l++)
                ;
            if ((uint16_t)(n + 1U + l) > UI_MAX_PAYLOAD)
                break;
            dpl[n++] = l;
            for (i = 0; i < l; i++)
                dpl[n++] = (uint8_t)s[i];
            s += l;
            if (*s == UI_TAB_SEPARATOR)
                s++;
        }
        break;
    case OP_BUTTON:
        dpl_push_byte(&n, d->b);
        dpl_push_str(&n, d->s0);
        break;
    case OP_TOGGLE:
        dpl_push_byte(&n, d->b);
        dpl_push_byte(&n, d->a);
        dpl_push_str(&n, d->s0);
        break;
    case OP_CALLOUT:
        dpl_push_byte(&n, d->a);
        dpl_push_str(&n, d->s0);
        break;
    case OP_TABLE_ROW:
        dpl_push_str(&n, d->s0);
        dpl_push_str(&n, d->s1);
        break;
    default:
        break;
    }

    return link_emit(d->op, dpl, n);
}

static void demo_pump(void)
{
    const demo_op_t *page;
    const demo_op_t *d;

    if (ui_mode != MODE_DEMO)
        return;
    if (demo_idx >= DEMO_COUNT)
        return;
    if (demo_step == 0xFFU)
        return;

    page = demo_pages[demo_idx];
    d = &page[demo_step];
    if (d->op == 0U)
        return;
    if (!demo_emit(d))
        return;
    demo_step++;
}

static void start_demo(uint8_t idx)
{
    ui_mode = MODE_DEMO;
    demo_idx = idx;
    demo_step = 0U;
    page_clear();
    sfx_move();
}

/* ======================================================================== */
/* Boot / title page                                                        */
/* ======================================================================== */

static void boot_page(void)
{
    widget_t *w;

    ui_mode = MODE_TITLE;
    demo_idx = 0U;
    demo_step = 0xFFU;
    page_clear();

    put_row(0, TILE_FONT_INV);
    put_z(0, 1, "BURN THE CARTRIDGE", 1);
    put_z(1, 0, "OPENUI LANG -> DMG01", 0);
    put_row(2, TILE_HATCH);

    put(3, 0, TILE_LINK);
    put_z(3, 2, "LINK: LISTENING...", 0);

    put_z(5, 0, "DMG-01 / 32KB CART", 0);
    put_z(6, 0, "LINK CABLE 8192BD", 0);

    w = widget_new(WK_SPLASH, BTN_SPLASH, 7U, 0U);
    if (w != 0)
        widget_draw((uint8_t)(widget_n - 1U));
    focus = 0U;

    put_z(10, 0, "UP/DN  FOCUS/SCROLL", 0);
    put_z(11, 0, "LEFT/RT SWITCH TAB", 0);
    put_z(12, 0, "A      ACTIVATE", 0);
    put_z(13, 0, "SELECT PALETTE", 0);
    put_row(15, TILE_HATCH);
    put_z(16, 0, "OPENUI LANG 1.0", 0);

    rows_used = 17U;
}

/* ======================================================================== */
/* Palettes                                                                 */
/* ======================================================================== */

static const uint8_t pal_bgp[4] = { 0xE4U, 0xC9U, 0x1BU, 0x93U };

/* Light -> dark ramps as CGB RGB555, used when the cart runs on a GBC. */
static const uint16_t pal_ramp[4][4] = {
    { 0x06F3U, 0x06B1U, 0x1986U, 0x04E1U },  /* DMG olive  */
    { 0x7FFFU, 0x5294U, 0x294AU, 0x0000U },  /* Pocket grey */
    { 0x63B7U, 0x221CU, 0x0090U, 0x0000U },  /* Burnt ember */
    { 0x7FD8U, 0x5208U, 0x1882U, 0x0820U }   /* Night cyan  */
};

static void palette_apply(uint8_t i)
{
    uint8_t k;
    uint8_t v;
    uint16_t col;

    BGP_REG = pal_bgp[i];
    OBP0_REG = pal_bgp[i];
    OBP1_REG = pal_bgp[i];

    if (_cpu != CGB_TYPE)
        return;

    /* The DMG shade permutation is replayed through the CGB palette so both
     * machines show the same image. */
    BCPS_REG = 0x80U;
    for (k = 0; k < 4U; k++)
    {
        v = (uint8_t)((pal_bgp[i] >> (k * 2U)) & 3U);
        col = pal_ramp[i][v];
        BCPD_REG = (uint8_t)(col & 0xFFU);
        BCPD_REG = (uint8_t)(col >> 8);
    }
    OCPS_REG = 0x80U;
    for (k = 0; k < 4U; k++)
        OCPD_REG = 0x00U;
}

/* ======================================================================== */
/* Rendering to VRAM (bounded, VBlank only)                                 */
/* ======================================================================== */

static void write_row(uint8_t map_row)
{
    uint8_t buf[UI_COLS];
    uint8_t c;
    uint8_t content = (uint8_t)(shown_base + (uint8_t)((map_row - shown_base) & 31U));

    if (content < rows_used)
    {
        for (c = 0; c < UI_COLS; c++)
            buf[c] = cells[content][c];
    }
    else
    {
        for (c = 0; c < UI_COLS; c++)
            buf[c] = TILE_FONT;
    }
    set_bkg_tiles(0, map_row, UI_COLS, 1, buf);
    dirty[map_row >> 3] = (uint8_t)(dirty[map_row >> 3] & (uint8_t)~(1U << (map_row & 7U)));
}

static void present(void)
{
    uint8_t base = (uint8_t)(scroll_px >> 3);
    uint8_t sub = (uint8_t)(scroll_px & 7U);
    uint8_t budget = 5U;
    uint8_t m;

    if (!need_full)
    {
        if (base == (uint8_t)(shown_base + 1U))
        {
            shown_base = base;
            write_row((uint8_t)((base + 31U) & 31U));
            budget--;
        }
        else if ((uint8_t)(base + 1U) == shown_base)
        {
            shown_base = base;
            write_row((uint8_t)(base & 31U));
            budget--;
        }
        else if (base != shown_base)
        {
            need_full = 1U;
            full_cursor = 0U;
            shown_base = base;
        }
    }

    while (need_full && budget != 0U)
    {
        write_row(full_cursor);
        full_cursor = (uint8_t)(full_cursor + 1U);
        budget--;
        if (full_cursor >= 32U)
            need_full = 0U;
    }

    if (!need_full)
    {
        for (m = 0; m < 32U && budget != 0U; m++)
        {
            if (dirty[m >> 3] & (uint8_t)(1U << (m & 7U)))
            {
                write_row(m);
                budget--;
            }
        }
    }

    move_bkg(0, (uint8_t)(((base & 31U) * 8U) + sub));
}

static void spark_flush(void)
{
    uint8_t buf[16];
    uint8_t n = 0U;

    if (!spark_pending)
        return;

    while (spark_next < TILE_SPARK_COUNT && n < 4U)
    {
        tiles_spark_tile(spark_next, buf);
        set_bkg_data((uint8_t)(TILE_SPARK + spark_next), 1, buf);
        spark_next = (uint8_t)(spark_next + 1U);
        n++;
    }
    if (spark_next >= TILE_SPARK_COUNT)
        spark_pending = 0U;
}

static uint8_t hex_tile(uint8_t nib)
{
    if (nib < 10U)
        return (uint8_t)(tile_of('0') + nib);
    return (uint8_t)(tile_of('A') + (uint8_t)(nib - 10U));
}

static void status_frame(void)
{
    uint8_t i, first = 0xFFU, last = 0U;
    uint16_t total;
    const char *st;

    for (i = 0; i < UI_COLS; i++)
        win_buf[i] = TILE_FONT;

    win_buf[0] = TILE_LINK;
    win_buf[1] = tile_of('R');
    win_buf[2] = tile_of('X');
    win_buf[3] = tile_of(':');

    CRITICAL { total = rx_bytes; }
    win_buf[4] = hex_tile((uint8_t)((total >> 12) & 0x0FU));
    win_buf[5] = hex_tile((uint8_t)((total >> 8) & 0x0FU));
    win_buf[6] = hex_tile((uint8_t)((total >> 4) & 0x0FU));
    win_buf[7] = hex_tile((uint8_t)(total & 0x0FU));

    win_buf[9] = tile_of('A');
    win_buf[10] = tile_of(':');
    if ((rx_drops != 0U) || (rx_bad != 0U))
    {
        win_buf[11] = tile_of('E');
        win_buf[12] = tile_of('R');
    }
    else
    {
        win_buf[11] = tile_of('O');
        win_buf[12] = tile_of('K');
    }

    if (rx_drops != 0U)
        st = "OVR ";
    else if (rx_bad != 0U)
        st = "ERR ";
    else if (ui_mode == MODE_TITLE)
        st = "LISN";
    else if (ui_mode == MODE_DEMO)
        st = "DEMO";
    else if (stream_ready)
        st = "LINK";
    else
        st = "WAIT";
    for (i = 0; i < 4U; i++)
        win_buf[14U + i] = tile_of(st[i]);

    /* The two demo op digits double as the offline test progress indicator.
     * Keep them blank outside demo mode: demo_step is 0xFF on the title page. */
    if (ui_mode == MODE_DEMO)
    {
        win_buf[18] = (uint8_t)(tile_of('0') + (demo_step / 10U));
        win_buf[19] = (uint8_t)(tile_of('0') + (demo_step % 10U));
    }

    for (i = 0; i < UI_COLS; i++)
    {
        if (win_buf[i] != win_shown[i])
        {
            if (first == 0xFFU)
                first = i;
            last = i;
        }
    }
    if (first != 0xFFU)
    {
        set_win_tiles(first, 0, (uint8_t)(last - first + 1U), 1, &win_buf[first]);
        for (i = first; i <= last; i++)
            win_shown[i] = win_buf[i];
    }
}

/* ======================================================================== */
/* Input                                                                    */
/* ======================================================================== */

/* The main loop can spend several frames drawing a chart, and the DMG joypad
 * is level triggered: a press that starts and ends between two joypad() polls
 * is simply lost.  Sampling in VBlank and accumulating the falling edges keeps
 * every press, however short, until input_frame() consumes it. */
static volatile uint8_t pad_level;
static volatile uint8_t pad_edges;

static void vbl_pad(void)
{
    uint8_t k = joypad();

    pad_edges = (uint8_t)(pad_edges | (uint8_t)(k & (uint8_t)~pad_level));
    pad_level = k;
}

static void focus_move(int8_t dir)
{
    if (widget_n == 0U)
        return;
    if (focus == NO_FOCUS)
    {
        focus = 0U;
        widget_draw(0U);
        sfx_move();
        return;
    }

    if (dir > 0)
    {
        if ((uint8_t)(focus + 1U) < widget_n)
        {
            uint8_t old = focus;
            focus = (uint8_t)(focus + 1U);
            widget_draw(old);
            widget_draw(focus);
            scroll_to_row(widgets[focus].row);
            sfx_move();
        }
    }
    else
    {
        if (focus > 0U)
        {
            uint8_t old = focus;
            focus = (uint8_t)(focus - 1U);
            widget_draw(old);
            widget_draw(focus);
            scroll_to_row(widgets[focus].row);
            sfx_move();
        }
    }
}

static void tab_shift(int8_t dir)
{
    uint8_t i, target = NO_FOCUS;
    widget_t *w;
    uint8_t next;

    if (focus != NO_FOCUS && focus < widget_n && widgets[focus].kind == WK_TABS)
        target = focus;
    else
        for (i = 0; i < widget_n; i++)
            if (widgets[i].kind == WK_TABS)
            {
                target = i;
                break;
            }

    if (target == NO_FOCUS)
        return;

    w = &widgets[target];
    if (w->count == 0U)
        return;

    if (dir > 0)
        next = (uint8_t)((w->state + 1U) % w->count);
    else
        next = (uint8_t)((w->state == 0U) ? (w->count - 1U) : (w->state - 1U));

    if (next == w->state)
        return;
    w->state = next;
    widget_draw(target);
    tx_send(TX_TAB, next, 0U);
    sfx_move();
}

static void activate(void)
{
    widget_t *w;

    if (focus == NO_FOCUS || focus >= widget_n)
        return;
    w = &widgets[focus];

    switch (w->kind)
    {
    case WK_BUTTON:
        sfx_confirm();
        tx_send(TX_ACTION, w->id, 0U);
        break;
    case WK_TOGGLE:
        w->state = w->state ? 0U : 1U;
        widget_draw(focus);
        sfx_confirm();
        tx_send(TX_TOGGLE, w->id, w->state);
        break;
    case WK_TABS:
        sfx_confirm();
        tx_send(TX_TAB, w->state, 0U);
        break;
    default:
        start_demo(0U);
        break;
    }
}

static void input_frame(void)
{
    uint8_t k;
    uint8_t pressed;

    CRITICAL {
        k = pad_level;
        pressed = pad_edges;
        pad_edges = 0U;
    }

    if (pressed & J_UP)
    {
        if ((widget_n != 0U) && (focus != NO_FOCUS) && (focus != 0U))
            focus_move(-1);
        else
            scroll_by(-1);
    }
    else if ((k & J_UP) && (widget_n == 0U || focus == 0U))
        scroll_by(-1);

    if (pressed & J_DOWN)
    {
        if ((widget_n != 0U) && (focus != NO_FOCUS) &&
            ((uint8_t)(focus + 1U) < widget_n))
            focus_move(1);
        else
            scroll_by(1);
    }
    else if ((k & J_DOWN) &&
             (widget_n == 0U || (uint8_t)(focus + 1U) >= widget_n))
        scroll_by(1);

    if (pressed & J_LEFT)
        tab_shift(-1);
    if (pressed & J_RIGHT)
        tab_shift(1);

    if (pressed & J_A)
        activate();

    if (pressed & J_START)
    {
        /* Cycle 1 -> 2 -> 3 -> 1: wrapping to the title page here used to drop
         * the user on a half-drawn screen.  B goes home instead. */
        if (ui_mode == MODE_DEMO)
            start_demo((uint8_t)((demo_idx + 1U) % DEMO_COUNT));
        else
            start_demo(0U);
    }

    if (pressed & J_B)
        boot_page();

    if (pressed & J_SELECT)
    {
        pal_idx = (uint8_t)((pal_idx + 1U) & 3U);
        palette_apply(pal_idx);
        sfx_move();
    }

    if (scroll_target > max_scroll())
        scroll_target = max_scroll();
}

/* ======================================================================== */
/* Entry point                                                              */
/* ======================================================================== */

void main(void)
{
    /* Park the LCD in VBlank and upload the tile set.  LCDCF_BG8000 must be
     * set *before* set_bkg_data(): GBDK picks the VRAM tile base from LCDC.4,
     * and with it clear every upload would land 0x1000 too high (the 0x9000
     * signed-tile window) while the renderer reads from 0x8000. */
    while (LY_REG < 144U)
        ;
    LCDC_REG = LCDCF_BG8000;

    palette_apply(0U);
    tiles_init();
    audio_init();

    move_win(UI_STATUS_WINDOW_X, UI_STATUS_ROW_Y);
    move_bkg(0, 0);

    CRITICAL {
        add_VBL(vbl_pad);
        add_SIO(sio_isr);
        add_SIO(nowait_int_handler);
    }
    set_interrupts((uint8_t)(VBL_IFLAG | SIO_IFLAG));

    pad_level = joypad();
    pad_edges = 0U;

    SB_REG = 0x00U;
    SC_REG = 0x80U;                 /* external clock: listen for the host */
    enable_interrupts();

    LCDC_REG = (uint8_t)(LCDCF_ON | LCDCF_WIN9C00 | LCDCF_WINON |
                         LCDCF_BG8000 | LCDCF_BGON);

    boot_page();
    status_frame();

    while (1)
    {
        vsync();
        input_frame();

        /* A byte from the cable always wins over the offline demos. */
        if (host_seen)
        {
            host_seen = 0U;
            if (ui_mode != MODE_LINK)
            {
                ui_mode = MODE_LINK;
                demo_step = 0xFFU;
            }
        }

        link_pump();
        demo_pump();
        audio_update();
        scroll_step();
        present();
        spark_flush();
        status_frame();
    }
}
