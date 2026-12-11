/* protocol.h -- OpenUI Link Cable protocol, shared by the Game Boy cartridge
 * (GBDK / SDCC) and the host-side compiler (C99 / C++20).
 *
 * Deliberately restricted to preprocessor constants, plain structs and POD
 * types: no stdlib, no inline functions, no designated initialisers, no '//'
 * comments.  This file must compile as C89, C99, and C++20 with zero warnings.
 *
 * ---------------------------------------------------------------------------
 * HOST -> GAME BOY frame
 * ---------------------------------------------------------------------------
 *   [0xA5] [opcode] [len] [payload[0] .. payload[len-1]] [xor8]
 *
 *   xor8 = opcode ^ len ^ payload[0] ^ ... ^ payload[len-1]
 *
 *   The magic is *not* part of the xor (it is the resync marker).  A receiver
 *   hunting for framing must resynchronise on the next 0xA5 after a bad xor.
 *   len == 0 is legal for opcodes that carry no payload.
 *
 * ---------------------------------------------------------------------------
 * GAME BOY -> HOST frame (interaction echo)
 * ---------------------------------------------------------------------------
 *   [0x5A] [tx_op] [arg0] [arg1] [xor8]
 *
 *   xor8 = tx_op ^ arg0 ^ arg1
 *
 *   Fixed 5 bytes, so the host can drain it without a length byte.  A DMG SIO
 *   shifter that is already mid-cycle swallows the byte written with the start
 *   bit, so the ROM may emit one UI_TX_WAKE byte before a frame.  Hosts ignore
 *   everything until UI_TX_MAGIC and then consume exactly five bytes.
 *
 * ---------------------------------------------------------------------------
 * Link parameters
 * ---------------------------------------------------------------------------
 *   DMG serial port, 8 bit, no parity, 8192 baud.
 *   The cartridge listens with an external clock (SC_REG = 0x80) and drives a
 *   byte with the internal clock (SC_REG = 0x81).  0xFF is the "no peripheral
 *   attached" idle byte on a DMG signal line and is never part of a frame.
 */

#ifndef OPENUI_PROTOCOL_H
#define OPENUI_PROTOCOL_H

#include <stdint.h>

/* ---- framing ------------------------------------------------------------ */

#define UI_RX_MAGIC          0xA5U
#define UI_TX_MAGIC          0x5AU
#define UI_IDLE_BYTE         0xFFU
#define UI_TX_WAKE           0x00U  /* disposable wake byte, never a frame byte */

#define UI_XOR_SEED(op, len) ((uint8_t)((uint8_t)(op) ^ (uint8_t)(len)))
#define UI_TX_XOR(op, a0, a1) \
    ((uint8_t)((uint8_t)(op) ^ (uint8_t)(a0) ^ (uint8_t)(a1)))

#define UI_TX_FRAME_LEN      5U
#define UI_MAX_PAYLOAD       240U   /* len byte is 8 bit; the ROM caps at 240  */

/* The ring is ISR fed and drained from the main loop, so it is the cartridge's
 * only defence against a host that outruns the parser: a full page (a CLEAR
 * plus every widget) has to fit without a single drop, otherwise a lost byte
 * desynchronises the page and its controls.  1 KiB covers a full re-render of
 * the largest page the 20x48 tile buffer can hold. */
#define UI_RX_RING_SIZE      1024U

/* Power of two: the ISR and the producer index it with a mask, so a byte is
 * never written past the array no matter how long the session runs. */
#define UI_TX_QUEUE_SIZE     32U
#define UI_TX_QUEUE_MASK     (UI_TX_QUEUE_SIZE - 1U)

/* ---- host -> GB opcodes ------------------------------------------------- */

#define OP_CLEAR             0x01U  /* no payload                             */
#define OP_HEADER            0x02U  /* [tlen][title][slen][sub]               */
#define OP_TEXT              0x03U  /* [flags][len][text]                     */
#define OP_METRIC            0x04U  /* [trend][llen][lbl][vlen][val]          */
#define OP_BAR_CHART         0x05U  /* [count][tlen][title][count*(3,height)] */
#define OP_LINE_CHART        0x06U  /* [count][tlen][title][count*point]      */
#define OP_CARD_BEGIN        0x07U  /* no payload                             */
#define OP_CARD_END          0x08U  /* no payload                             */
#define OP_TABS              0x09U  /* [active][count][len][label]...         */
#define OP_BUTTON            0x0AU  /* [action_id][len][label]                */
#define OP_TOGGLE            0x0BU  /* [state_id][val][len][label]            */
#define OP_CALLOUT           0x0CU  /* [kind][len][text]                      */
#define OP_TABLE_ROW         0x0DU  /* [llen][left][rlen][right]              */
#define OP_STREAM_DONE       0x0EU  /* no payload                             */

#define OP_MAX               0x0EU

/* ---- GB -> host interaction opcodes ------------------------------------ */

#define TX_ACTION            0x01U  /* (action_id, 0)     BUTTON pressed      */
#define TX_TOGGLE            0x02U  /* (state_id, new)    TOGGLE flipped      */
#define TX_TAB               0x03U  /* (new_active, 0)    TABS switched       */

/* ---- field constants --------------------------------------------------- */

#define UI_TREND_FLAT        0U
#define UI_TREND_UP          1U
#define UI_TREND_DOWN        2U

#define UI_TEXT_CENTER       0x01U  /* centre on the row instead of left      */
#define UI_TEXT_INVERT       0x02U  /* inverse video                          */

#define UI_ALERT_INFO        0U     /* '!' badge, plain text                  */
#define UI_ALERT_WARN        1U     /* '!' badge, inverse text                */
#define UI_ALERT_CRIT        2U     /* '!!' badge, inverse text               */

#define UI_BAR_MAX_COUNT     5U
#define UI_BAR_MAX_HEIGHT    16U    /* two stacked 8px tiles                 */
#define UI_BAR_LABEL_CHARS   3U
#define UI_LINE_MIN_COUNT    2U
#define UI_LINE_MAX_COUNT    16U
#define UI_LINE_HEIGHT       16U    /* chart resolution, 0..15               */

#define UI_TAB_SEPARATOR     '|'    /* inside the widget label cache         */

/* ---- screen geometry --------------------------------------------------- */

#define UI_COLS              20U
#define UI_ROWS              48U    /* virtual tile rows held in WRAM         */
#define UI_VIEW_ROWS         17U    /* 136px above the window status bar      */
#define UI_STATUS_ROW_Y      136U
#define UI_STATUS_WINDOW_X   7U     /* WX_REG for a left-aligned window       */

/* ---- limits shared with the host --------------------------------------- */

#define UI_MAX_WIDGETS       12U
#define UI_LABEL_MAX         22U

/* ---- packet structs (wire layout, byte exact) -------------------------- */

struct ui_rx_header
{
    uint8_t magic;                  /* UI_RX_MAGIC                           */
    uint8_t opcode;
    uint8_t len;
};

struct ui_tx_frame
{
    uint8_t magic;                  /* UI_TX_MAGIC                           */
    uint8_t opcode;
    uint8_t arg0;
    uint8_t arg1;
    uint8_t xor8;
};

struct ui_rect
{
    uint8_t x;
    uint8_t y;
    uint8_t w;
    uint8_t h;
};

#endif /* OPENUI_PROTOCOL_H */
