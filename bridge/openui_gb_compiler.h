/* openui_gb_compiler.h -- OpenUI Lang 1.0 -> Game Boy Link Cable compiler.
 *
 * Pure C99, no third-party dependencies, no allocation after creation.
 *
 * The compiler turns an OpenUI Lang program into exactly the byte stream the
 * cartridge in rom/ understands (rom/include/protocol.h):
 *
 *   host -> GB   [0xA5] [opcode] [len] [payload...] [xor8]
 *   GB -> host   [0x5A] [tx_op]  [arg0] [arg1]     [xor8]
 *
 * It runs in two modes that share one state machine:
 *
 *   openui_gb_feed(ctx, chunk, len)   streaming: parse whatever arrives,
 *                                     emit packets for newly resolved nodes
 *   openui_gb_compile(ctx, source)    whole program in one call
 *
 * Either way the packets land in an internal byte queue that the caller
 * drains with openui_gb_read() and clocks down the cable.  Interactions from
 * the Game Boy go back in with openui_gb_tx_frame() (or byte by byte with
 * openui_gb_rx_byte()); the compiler applies them to its $state store and
 * re-streams the page.
 *
 * Component mapping (OpenUI name -> protocol opcode)
 * --------------------------------------------------
 *   CardHeader, InlineHeader           OP_HEADER
 *   Text, BoldText, TextContent,       OP_TEXT
 *   MarkDownRenderer, Label
 *   MetricIndicatorInline,             OP_METRIC
 *   MetricIndicatorWithStrikethrough
 *   BarChart, HorizontalBarChart       OP_BAR_CHART
 *   LineChart, AreaChart               OP_LINE_CHART
 *   Card                               OP_CARD_BEGIN .. OP_CARD_END
 *   Tabs, TabItem                      OP_TABS + active tab content
 *   Button (+ Action)                  OP_BUTTON + action table
 *   SwitchGroup, SwitchItem,           OP_TOGGLE + $state bindings
 *   CheckBoxGroup, CheckBoxItem
 *   Callout, TextCallout               OP_CALLOUT
 *   Table, Col, EntityList, Steps,     OP_TABLE_ROW
 *   ListBlock, List
 *   Series                             (consumed by the charts)
 *
 * Unsupported syntax (member access, @Count/@Sort/... built-ins, custom
 * functions) evaluates to null or zero instead of aborting the page; the
 * DMG's 240 byte payload is the real constraint, not the parser.
 */

#ifndef OPENUI_GB_COMPILER_H
#define OPENUI_GB_COMPILER_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- limits (all fixed, so no allocation after openui_gb_new) ---------- */

#define OGB_SOURCE_MAX        4096
#define OGB_MAX_STATEMENTS    40
#define OGB_VALUES_PER_STMT   40
#define OGB_ITEMS_PER_STMT    96
#define OGB_STRINGS_PER_STMT  768
/* Long enough for the longest component or identifier the mapper accepts:
 * "MetricIndicatorWithStrikethrough" is 34 characters.  A smaller buffer
 * truncates the name before component_kind() sees it, and an unrecognised
 * name is dropped from the page instead of drawn. */
#define OGB_NAME_MAX          40
#define OGB_TEXT_MAX          200
#define OGB_PAYLOAD_MAX       240
#define OGB_QUEUE_MAX         4096
#define OGB_MAX_SLOTS         96
#define OGB_MAX_STATES        32
#define OGB_MAX_TOGGLES       24
#define OGB_MAX_ACTIONS       16
#define OGB_ACTION_STEPS      4
#define OGB_MAX_EVENTS        24
#define OGB_MAX_TABS          6
#define OGB_TAB_LABEL         12
#define OGB_JSON_MAX          1536

/* ---- event kinds reported to the host --------------------------------- */

#define OGB_EV_ACTION         1   /* Button pressed                    */
#define OGB_EV_TOGGLE         2   /* Switch / CheckBox flipped         */
#define OGB_EV_TAB            3   /* Tabs switched                     */
#define OGB_EV_SET            4   /* @Set applied                      */
#define OGB_EV_RESET          5   /* @Reset applied                    */
#define OGB_EV_ASSISTANT      6   /* @ToAssistant(text)                */
#define OGB_EV_OPEN_URL       7   /* @OpenUrl(url)                     */
#define OGB_EV_STREAM_DONE    8   /* OP_STREAM_DONE reached            */
#define OGB_EV_ERROR          9   /* framing / parse problem           */

typedef struct openui_gb openui_gb;

/* ---- lifecycle --------------------------------------------------------- */

openui_gb *openui_gb_new(void);
void       openui_gb_free(openui_gb *u);

/* Drop all state and start a new session on the same allocation. */
void       openui_gb_reset(openui_gb *u);

/* ---- compiling --------------------------------------------------------- */

/* Whole program: reset, feed, finish.  Returns packets emitted, or -1 if the
 * source does not fit in OGB_SOURCE_MAX. */
int  openui_gb_compile(openui_gb *u, const char *source);

/* Streaming: append a chunk.  Statements are parsed and rendered as soon as
 * their terminating newline (and any open ternary) completes, so packets can
 * reach the Game Boy before the program ends.  Returns packets emitted by
 * this chunk, or -1 on source overflow. */
int  openui_gb_feed(openui_gb *u, const char *chunk, size_t len);

/* Close the unterminated last statement and emit OP_STREAM_DONE. */
int  openui_gb_finish(openui_gb *u);

/* ---- draining the Link Cable queue ------------------------------------ */

size_t openui_gb_pending(const openui_gb *u);
size_t openui_gb_read(openui_gb *u, uint8_t *dst, size_t cap);

/* Peek without consuming; returns bytes copied. */
size_t openui_gb_peek(const openui_gb *u, uint8_t *dst, size_t cap, size_t off);

/* ---- Game Boy -> host packets ------------------------------------------ */

/* Feed 0x5A frames one byte at a time (what a serial ISR sees). */
int  openui_gb_rx_byte(openui_gb *u, uint8_t byte);

/* Feed an already decoded 0x5A frame. */
int  openui_gb_tx_frame(openui_gb *u, uint8_t op, uint8_t arg0, uint8_t arg1);

/* ---- inspection -------------------------------------------------------- */

/* JSON array of events queued since the last call; the call drains them. */
const char *openui_gb_events_json(openui_gb *u);
int         openui_gb_event_count(const openui_gb *u);

/* JSON object with counters (packets, bytes, statements, renders, ...). */
const char *openui_gb_stats_json(const openui_gb *u);

/* $state access.  Names are given without the '$'.  Item bindings of a
 * SwitchGroup bound to $group are stored as "group.item". */
int openui_gb_state_int(openui_gb *u, const char *name, int *out);
int openui_gb_set_state_int(openui_gb *u, const char *name, int value);
int openui_gb_state_count(const openui_gb *u);
const char *openui_gb_state_name(const openui_gb *u, int index, int *value);

int    openui_gb_active_tab(const openui_gb *u);
int    openui_gb_tab_count(const openui_gb *u);
size_t openui_gb_packet_count(const openui_gb *u);
size_t openui_gb_bytes_emitted(const openui_gb *u);
size_t openui_gb_queue_dropped(const openui_gb *u);
int    openui_gb_toggle_count(const openui_gb *u);
int    openui_gb_action_count(const openui_gb *u);

/* Data bound to a toggle / button, for host UIs and tests. */
int openui_gb_toggle_info(const openui_gb *u, int state_id,
                          const char **label, const char **state_name,
                          int *value);
int openui_gb_action_info(const openui_gb *u, int action_id,
                          const char **label, const char **url,
                          const char **assistant);

#ifdef __cplusplus
}
#endif

#endif /* OPENUI_GB_COMPILER_H */
