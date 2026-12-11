/* openui_gb_compiler.c -- OpenUI Lang 1.0 -> Game Boy Link Cable packets.
 *
 * See openui_gb_compiler.h for the mapping table and the public contract.
 *
 * Pipeline inside the compiler:
 *
 *   feed()       physical lines -> fence / marker / comment removal
 *   scan_line()  statement assembler: strings, bracket depth, open ternaries
 *   parse()      'name = expr' -> AST in a per-statement arena
 *   settle()     resolve `root` (or the top level statements), flatten the
 *                tree into slots, emit the slots past the cursor
 *   emit_*()     protocol packets into the byte queue
 *
 * The cursor is the streaming trick: a page is appended, never reordered, so
 * a reference that has not arrived yet simply stops the walk.  When it
 * arrives, the next settle() resumes at the same place and the Game Boy sees
 * one continuous stream.  Interactions rewind the cursor to zero and start
 * again with OP_CLEAR, which is what makes $state edits visible.
 */

#include "openui_gb_compiler.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "protocol.h"

/* ======================================================================== */
/* Values                                                                   */
/* ======================================================================== */

enum {
    V_NULL = 0,
    V_BOOL,
    V_NUM,
    V_STR,
    V_REF,      /* bare name  -> statement lookup                        */
    V_STATE,    /* $name      -> $state store                            */
    V_ARRAY,
    V_CALL,
    V_OBJECT,
    V_TERNARY,
    V_BINARY,
    V_MEMBER
};

enum {
    B_ADD = 1, B_SUB, B_MUL, B_DIV, B_MOD, B_NEG,
    B_EQ, B_NE, B_GT, B_LT, B_GE, B_LE, B_AND, B_OR
};

typedef struct ogb_value ogb_value;

struct ogb_value {
    uint8_t kind;
    uint8_t n;          /* items / args count                          */
    uint8_t op;         /* binary operator, or 1 for an '@' call       */
    uint8_t flags;
    int num;
    const char *text;   /* string bytes, name, or member field         */
    uint16_t len;
    ogb_value **items;  /* array elements / call args (item pool)      */
    ogb_value *x;
    ogb_value *y;
    ogb_value *z;
};

typedef struct {
    char name[OGB_NAME_MAX];
    uint8_t defined;
    uint8_t rendered;
    ogb_value nodes[OGB_VALUES_PER_STMT];
    uint16_t nodes_used;
    ogb_value *items[OGB_ITEMS_PER_STMT];
    uint16_t items_used;
    char strings[OGB_STRINGS_PER_STMT];
    uint16_t strings_used;
    ogb_value *value;
} ogb_stmt;

typedef struct {
    char name[OGB_NAME_MAX];
    uint8_t used;
    uint8_t is_text;
    uint8_t isset;
    uint8_t dirty;      /* written by an interaction: defaults stop winning */
    int value;
    char text[32];
} ogb_state;

typedef struct {
    uint8_t used;
    uint8_t id;
    const ogb_value *key;           /* SwitchItem node -> stable id       */
    char label[OGB_NAME_MAX];
    char state_name[OGB_NAME_MAX * 2];  /* "group.item" or "item"         */
    char group[OGB_NAME_MAX];
    uint8_t value;
} ogb_toggle;

typedef struct {
    uint8_t kind;                   /* OGB_EV_SET / RESET / ASSISTANT ... */
    char name[OGB_NAME_MAX];
    char text[64];
    int value;
} ogb_step;

typedef struct {
    uint8_t used;
    uint8_t id;
    const ogb_value *key;           /* Button node -> stable id           */
    char label[OGB_NAME_MAX];
    uint8_t nsteps;
    ogb_step steps[OGB_ACTION_STEPS];
} ogb_action;

typedef struct {
    uint8_t kind;
    uint8_t id;
    uint8_t value;
    char text[48];
} ogb_event;

enum {
    SLOT_LEAF = 1,
    SLOT_TEXT,
    SLOT_CARD_BEGIN,
    SLOT_CARD_END,
    SLOT_TABS
};

typedef struct {
    uint8_t kind;
    uint8_t depth;
    uint8_t id;
    ogb_value *call;
    const char *text;
    uint16_t len;
} ogb_slot;

#define OGB_SLOT_TEXT_MAX 1024

struct openui_gb {
    /* source + statement assembler */
    char src[OGB_SOURCE_MAX];
    size_t src_len;
    char line[OGB_SOURCE_MAX];
    size_t line_len;
    char stmt[OGB_SOURCE_MAX];
    size_t stmt_len;
    int depth;
    int ternary_open;
    char quote;
    int esc;
    int skip_block;
    int overflow;

    /* program */
    ogb_stmt stmts[OGB_MAX_STATEMENTS];
    int nstmts;
    int duplicates;
    int skipped;
    int parse_errors;
    int unresolved;

    /* $state */
    ogb_state states[OGB_MAX_STATES];
    int nstates;

    /* interaction tables */
    ogb_toggle toggles[OGB_MAX_TOGGLES];
    int ntoggles;
    uint8_t next_toggle_id;
    ogb_action actions[OGB_MAX_ACTIONS];
    int nactions;
    uint8_t next_action_id;

    int tab_active;
    int tab_groups;

    /* renderer */
    ogb_slot slots[OGB_MAX_SLOTS];
    int nslots;
    int cursor;
    int page_started;
    int done_emitted;
    int blocked;
    int walk_depth;
    const char *walk_stack[24];
    int renders;
    char slot_text[OGB_SLOT_TEXT_MAX];
    size_t slot_text_len;
    ogb_value *singles[8];          /* one element views for value_items()  */
    uint8_t singles_next;

    /* link queue */
    uint8_t q[OGB_QUEUE_MAX];
    size_t q_len;
    size_t packets;
    size_t bytes;
    size_t dropped;

    /* 0x5A receiver */
    uint8_t rx_state;
    uint8_t rx_op;
    uint8_t rx_a0;
    uint8_t rx_a1;

    /* events */
    ogb_event events[OGB_MAX_EVENTS];
    int nev;
    int events_dropped;

    char json[OGB_JSON_MAX];
};

/* ======================================================================== */
/* Small helpers                                                            */
/* ======================================================================== */

static int is_ident_start(int c)
{
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

static int is_ident(int c)
{
    return is_ident_start(c) || (c >= '0' && c <= '9');
}

static int ci_equal(const char *a, const char *b)
{
    size_t i = 0;

    if (!a || !b)
        return 0;
    while (a[i] && b[i]) {
        char ca = a[i], cb = b[i];
        if (ca >= 'A' && ca <= 'Z')
            ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z')
            cb = (char)(cb - 'A' + 'a');
        if (ca != cb)
            return 0;
        i++;
    }
    return a[i] == 0 && b[i] == 0;
}

static void copy_str(char *dst, size_t cap, const char *src, size_t len)
{
    size_t i;

    if (cap == 0)
        return;
    for (i = 0; i + 1 < cap && i < len && src[i]; i++)
        dst[i] = src[i];
    dst[i] = 0;
}

static void copy_z(char *dst, size_t cap, const char *src)
{
    copy_str(dst, cap, src, strlen(src));
}

/* Markdown has no meaning on a 160x144 screen: drop the markup characters and
 * fold newlines into spaces.  The ROM wraps the result itself. */
static size_t md_strip(const char *in, size_t len, char *out, size_t cap)
{
    size_t i = 0, n = 0;
    int space = 0;

    while (i < len && n + 1 < cap) {
        char c = in[i++];

        if (c == '\n' || c == '\r' || c == '\t' || c == ' ' ||
            c == '#' || c == '*' || c == '`') {
            space = 1;
            continue;
        }
        if (space && n > 0)
            out[n++] = ' ';
        space = 0;
        out[n++] = c;
    }
    out[n] = 0;
    return n;
}

static int state_find(openui_gb *u, const char *name)
{
    int i;

    for (i = 0; i < u->nstates; i++)
        if (u->states[i].used && strcmp(u->states[i].name, name) == 0)
            return i;
    return -1;
}

static ogb_state *state_get(openui_gb *u, const char *name, int create)
{
    int i = state_find(u, name);
    ogb_state *s;

    if (i >= 0)
        return &u->states[i];
    if (!create || u->nstates >= OGB_MAX_STATES)
        return NULL;
    s = &u->states[u->nstates++];
    memset(s, 0, sizeof(*s));
    copy_z(s->name, sizeof(s->name), name);
    s->used = 1;
    return s;
}

static int state_int(openui_gb *u, const char *name)
{
    int i = state_find(u, name);

    return i >= 0 ? u->states[i].value : 0;
}

static void state_set_int(openui_gb *u, const char *name, int value)
{
    ogb_state *s = state_get(u, name, 1);

    if (!s)
        return;
    s->value = value;
    s->is_text = 0;
    s->isset = 1;
    s->dirty = 1;
}

static ogb_stmt *stmt_find(openui_gb *u, const char *name)
{
    int i;

    for (i = 0; i < u->nstmts; i++)
        if (u->stmts[i].defined && strcmp(u->stmts[i].name, name) == 0)
            return &u->stmts[i];
    return NULL;
}

static ogb_stmt *stmt_new(openui_gb *u, const char *name)
{
    ogb_stmt *s;

    if (u->nstmts >= OGB_MAX_STATEMENTS)
        return NULL;
    s = &u->stmts[u->nstmts++];
    memset(s, 0, sizeof(*s));
    copy_z(s->name, sizeof(s->name), name);
    s->defined = 1;
    return s;
}

static ogb_value *node_new(ogb_stmt *s, uint8_t kind)
{
    ogb_value *v;

    if (s->nodes_used >= OGB_VALUES_PER_STMT)
        return NULL;
    v = &s->nodes[s->nodes_used++];
    memset(v, 0, sizeof(*v));
    v->kind = kind;
    return v;
}

static ogb_value **items_alloc(ogb_stmt *s, int n)
{
    ogb_value **out;

    if (n <= 0 || s->items_used + (uint16_t)n > OGB_ITEMS_PER_STMT)
        return NULL;
    out = &s->items[s->items_used];
    s->items_used = (uint16_t)(s->items_used + (uint16_t)n);
    memset(out, 0, sizeof(*out) * (size_t)n);
    return out;
}

static const char *str_new(ogb_stmt *s, const char *src, size_t len)
{
    char *out;

    if (s->strings_used + len + 1 > OGB_STRINGS_PER_STMT)
        return "";
    out = &s->strings[s->strings_used];
    memcpy(out, src, len);
    out[len] = 0;
    s->strings_used = (uint16_t)(s->strings_used + (uint16_t)len + 1U);
    return out;
}

/* ======================================================================== */
/* Packets                                                                  */
/* ======================================================================== */

static int emit_packet(openui_gb *u, uint8_t op, const uint8_t *pl, size_t n)
{
    uint8_t x;
    size_t i;

    if (n > OGB_PAYLOAD_MAX)
        n = OGB_PAYLOAD_MAX;
    if (u->q_len + n + 4 > OGB_QUEUE_MAX) {
        u->dropped++;
        return 0;
    }
    x = (uint8_t)(op ^ (uint8_t)n);
    u->q[u->q_len++] = UI_RX_MAGIC;
    u->q[u->q_len++] = op;
    u->q[u->q_len++] = (uint8_t)n;
    for (i = 0; i < n; i++) {
        u->q[u->q_len++] = pl[i];
        x = (uint8_t)(x ^ pl[i]);
    }
    u->q[u->q_len++] = x;
    u->packets++;
    u->bytes += n + 4;
    return 1;
}

/* Length prefixed string: the encoding every text payload uses.  A string
 * that would overflow the 240 byte payload is truncated rather than dropped;
 * a shortened line on screen beats a broken frame. */
static void pl_str(uint8_t *pl, size_t *n, const char *s, size_t len)
{
    size_t room;

    if (*n >= OGB_PAYLOAD_MAX)
        return;
    room = OGB_PAYLOAD_MAX - *n - 1;
    if (len > room)
        len = room;
    pl[(*n)++] = (uint8_t)len;
    memcpy(pl + *n, s, len);
    *n += len;
}

/* ======================================================================== */
/* Expressions                                                              */
/* ======================================================================== */

typedef struct {
    openui_gb *u;
    ogb_stmt *st;
    const char *s;
    size_t n;
    size_t i;
    int err;
} ogb_parser;

static void skip_ws(ogb_parser *p)
{
    while (p->i < p->n) {
        char c = p->s[p->i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
            p->i++;
        else
            break;
    }
}

static int peek(ogb_parser *p)
{
    return p->i < p->n ? (unsigned char)p->s[p->i] : -1;
}

static int peek2(ogb_parser *p)
{
    return p->i + 1 < p->n ? (unsigned char)p->s[p->i + 1] : -1;
}

static int eat(ogb_parser *p, char c)
{
    skip_ws(p);
    if (peek(p) == c) {
        p->i++;
        return 1;
    }
    return 0;
}

static ogb_value *parse_expr(ogb_parser *p);

static char hex_val(int c)
{
    if (c >= '0' && c <= '9')
        return (char)(c - '0');
    if (c >= 'a' && c <= 'f')
        return (char)(c - 'a' + 10);
    if (c >= 'A' && c <= 'F')
        return (char)(c - 'A' + 10);
    return 0;
}

static ogb_value *parse_string(ogb_parser *p)
{
    char quote = p->s[p->i++];
    char buf[OGB_TEXT_MAX * 2];
    size_t n = 0;
    ogb_value *v;

    while (p->i < p->n) {
        char c = p->s[p->i++];

        if (c == quote)
            break;
        if (c == '\\' && p->i < p->n) {
            char e = p->s[p->i++];
            if (e == 'n' || e == 't' || e == 'r')
                e = ' ';
            else if (e == 'u' && p->i + 4 <= p->n) {
                long code = (long)((unsigned)hex_val(p->s[p->i]) << 12) |
                            (long)((unsigned)hex_val(p->s[p->i + 1]) << 8) |
                            (long)((unsigned)hex_val(p->s[p->i + 2]) << 4) |
                            (long)(unsigned)hex_val(p->s[p->i + 3]);
                p->i += 4;
                e = (code >= 32 && code < 127) ? (char)code : '?';
            }
            if (n + 1 < sizeof(buf))
                buf[n++] = e;
            continue;
        }
        if (c == '\n' || c == '\r')
            c = ' ';
        if (n + 1 < sizeof(buf))
            buf[n++] = c;
    }
    v = node_new(p->st, V_STR);
    if (!v)
        return NULL;
    v->text = str_new(p->st, buf, n);
    v->len = (uint16_t)n;
    return v;
}

static ogb_value *parse_number(ogb_parser *p)
{
    int sign = 1;
    long val = 0;
    ogb_value *v;

    if (peek(p) == '-') {
        sign = -1;
        p->i++;
    }
    while (p->i < p->n && p->s[p->i] >= '0' && p->s[p->i] <= '9') {
        if (val < 1000000)
            val = val * 10 + (p->s[p->i] - '0');
        p->i++;
    }
    if (p->i < p->n && p->s[p->i] == '.' && p->i + 1 < p->n &&
        p->s[p->i + 1] >= '0' && p->s[p->i + 1] <= '9') {
        p->i++;
        while (p->i < p->n && p->s[p->i] >= '0' && p->s[p->i] <= '9')
            p->i++;
    }
    if (p->i < p->n && (p->s[p->i] == 'e' || p->s[p->i] == 'E')) {
        p->i++;
        if (p->i < p->n && (p->s[p->i] == '+' || p->s[p->i] == '-'))
            p->i++;
        while (p->i < p->n && p->s[p->i] >= '0' && p->s[p->i] <= '9')
            p->i++;
    }
    v = node_new(p->st, V_NUM);
    if (!v)
        return NULL;
    v->num = (int)(val * sign);
    return v;
}

static ogb_value *parse_array(ogb_parser *p)
{
    ogb_value *v = node_new(p->st, V_ARRAY);
    ogb_value *args[OGB_ITEMS_PER_STMT];
    ogb_value **items;
    int n = 0, i;

    if (!v)
        return NULL;
    p->i++;                     /* '[' */
    while (p->i < p->n) {
        ogb_value *item;

        skip_ws(p);
        if (peek(p) == ']') {
            p->i++;
            break;
        }
        if (peek(p) == -1)
            break;
        if (n >= OGB_ITEMS_PER_STMT) {
            p->err = 1;
            break;
        }
        item = parse_expr(p);
        if (!item) {
            p->err = 1;
            break;
        }
        args[n++] = item;
        skip_ws(p);
        if (peek(p) == ',')
            p->i++;
    }
    items = items_alloc(p->st, n > 0 ? n : 1);
    if (!items) {
        p->err = 1;
        return NULL;
    }
    for (i = 0; i < n; i++)
        items[i] = args[i];
    v->items = items;
    v->n = (uint8_t)n;
    return v;
}

static ogb_value *parse_object(ogb_parser *p)
{
    ogb_value *v = node_new(p->st, V_OBJECT);
    ogb_value *args[OGB_ITEMS_PER_STMT];
    ogb_value **pairs;
    int n = 0, i;

    if (!v)
        return NULL;
    p->i++;                     /* '{' */
    while (p->i < p->n) {
        ogb_value *val;
        char name[OGB_NAME_MAX] = "";
        ogb_value *key;

        skip_ws(p);
        if (peek(p) == '}') {
            p->i++;
            break;
        }
        if (peek(p) == -1)
            break;
        if (peek(p) == '"' || peek(p) == '\'') {
            ogb_value *s = parse_string(p);
            if (s)
                copy_str(name, sizeof(name), s->text, s->len);
        } else if (peek(p) == '$') {
            size_t start;
            p->i++;
            start = p->i;
            while (p->i < p->n && is_ident((unsigned char)p->s[p->i]))
                p->i++;
            copy_str(name, sizeof(name), p->s + start, p->i - start);
        } else {
            size_t start = p->i;
            while (p->i < p->n && (is_ident((unsigned char)p->s[p->i]) ||
                                   p->s[p->i] == '.'))
                p->i++;
            copy_str(name, sizeof(name), p->s + start, p->i - start);
        }
        key = node_new(p->st, V_STR);
        if (!key) {
            p->err = 1;
            break;
        }
        key->text = str_new(p->st, name, strlen(name));
        key->len = (uint16_t)strlen(key->text);
        if (!eat(p, ':')) {
            p->err = 1;
            break;
        }
        val = parse_expr(p);
        if (!val) {
            p->err = 1;
            break;
        }
        if (n + 2 > OGB_ITEMS_PER_STMT) {
            p->err = 1;
            break;
        }
        args[n++] = key;
        args[n++] = val;
        skip_ws(p);
        if (peek(p) == ',')
            p->i++;
    }
    pairs = items_alloc(p->st, n > 0 ? n : 1);
    if (!pairs) {
        p->err = 1;
        return NULL;
    }
    for (i = 0; i < n; i++)
        pairs[i] = args[i];
    v->items = pairs;
    v->n = (uint8_t)(n / 2);
    return v;
}

static ogb_value *parse_args(ogb_parser *p, ogb_value *call)
{
    ogb_value *args[24];
    ogb_value **items;
    int n = 0, i;

    while (p->i < p->n) {
        skip_ws(p);
        if (peek(p) == ')') {
            p->i++;
            break;
        }
        if (peek(p) == -1)
            break;
        if (n >= 24) {
            p->err = 1;
            break;
        }
        args[n] = parse_expr(p);
        if (!args[n]) {
            p->err = 1;
            break;
        }
        n++;
        skip_ws(p);
        if (peek(p) == ',')
            p->i++;
    }
    items = items_alloc(p->st, n > 0 ? n : 1);
    if (!items) {
        p->err = 1;
        return NULL;
    }
    for (i = 0; i < n; i++)
        items[i] = args[i];
    call->items = items;
    call->n = (uint8_t)n;
    return call;
}

static ogb_value *parse_ident_expr(ogb_parser *p)
{
    size_t start = p->i;
    char name[OGB_NAME_MAX];
    ogb_value *v;

    while (p->i < p->n && is_ident((unsigned char)p->s[p->i]))
        p->i++;
    copy_str(name, sizeof(name), p->s + start, p->i - start);

    if (ci_equal(name, "true") || ci_equal(name, "false")) {
        v = node_new(p->st, V_BOOL);
        if (v)
            v->num = ci_equal(name, "true") ? 1 : 0;
        return v;
    }
    if (ci_equal(name, "null"))
        return node_new(p->st, V_NULL);

    skip_ws(p);
    if (peek(p) == '(') {
        p->i++;
        v = node_new(p->st, V_CALL);
        if (!v)
            return NULL;
        v->text = str_new(p->st, name, strlen(name));
        return parse_args(p, v);
    }

    v = node_new(p->st, V_REF);
    if (v)
        v->text = str_new(p->st, name, strlen(name));
    return v;
}

static ogb_value *parse_primary(ogb_parser *p)
{
    int c;

    skip_ws(p);
    c = peek(p);
    if (c < 0) {
        p->err = 1;
        return NULL;
    }
    if (c == '(') {
        ogb_value *v;
        p->i++;
        v = parse_expr(p);
        eat(p, ')');
        return v;
    }
    if (c == '[')
        return parse_array(p);
    if (c == '{')
        return parse_object(p);
    if (c == '"' || c == '\'')
        return parse_string(p);
    if ((c >= '0' && c <= '9') ||
        (c == '-' && peek2(p) >= '0' && peek2(p) <= '9'))
        return parse_number(p);
    if (c == '$') {
        size_t start;
        ogb_value *v;
        p->i++;
        start = p->i;
        while (p->i < p->n && is_ident((unsigned char)p->s[p->i]))
            p->i++;
        v = node_new(p->st, V_STATE);
        if (v)
            v->text = str_new(p->st, p->s + start, p->i - start);
        return v;
    }
    if (c == '@') {
        size_t start;
        char name[OGB_NAME_MAX];
        ogb_value *v;

        p->i++;
        start = p->i;
        while (p->i < p->n && is_ident((unsigned char)p->s[p->i]))
            p->i++;
        copy_str(name, sizeof(name), p->s + start, p->i - start);
        if (!eat(p, '('))
            return node_new(p->st, V_NULL);
        v = node_new(p->st, V_CALL);
        if (!v)
            return NULL;
        v->text = str_new(p->st, name, strlen(name));
        v->op = 1;              /* '@' call */
        return parse_args(p, v);
    }
    if (is_ident_start(c))
        return parse_ident_expr(p);

    /* Unknown character: consume it so parsing always makes progress. */
    p->i++;
    return node_new(p->st, V_NULL);
}

static ogb_value *parse_postfix(ogb_parser *p)
{
    ogb_value *v = parse_primary(p);

    while (v && p->i < p->n) {
        skip_ws(p);
        if (peek(p) == '.') {
            size_t start;
            ogb_value *m;
            char field[OGB_NAME_MAX];

            p->i++;
            start = p->i;
            while (p->i < p->n && is_ident((unsigned char)p->s[p->i]))
                p->i++;
            copy_str(field, sizeof(field), p->s + start, p->i - start);
            m = node_new(p->st, V_MEMBER);
            if (!m)
                return v;
            m->x = v;
            m->text = str_new(p->st, field, strlen(field));
            v = m;
            continue;
        }
        if (peek(p) == '[') {
            ogb_value *m;
            p->i++;
            m = node_new(p->st, V_MEMBER);
            if (!m)
                return v;
            m->x = v;
            m->y = parse_expr(p);
            eat(p, ']');
            v = m;
            continue;
        }
        break;
    }
    return v;
}

static ogb_value *parse_unary(ogb_parser *p)
{
    skip_ws(p);
    if (peek(p) == '!' || peek(p) == '-') {
        char op = (char)peek(p);
        ogb_value *v;

        p->i++;
        v = node_new(p->st, V_BINARY);
        if (!v)
            return NULL;
        v->op = (uint8_t)(op == '!' ? B_EQ : B_NEG);
        v->x = parse_unary(p);
        return v;
    }
    return parse_postfix(p);
}

static ogb_value *parse_mul(ogb_parser *p)
{
    ogb_value *v = parse_unary(p);

    for (;;) {
        uint8_t op;
        ogb_value *r, *b;

        skip_ws(p);
        if (peek(p) == '*')
            op = B_MUL;
        else if (peek(p) == '/')
            op = B_DIV;
        else if (peek(p) == '%')
            op = B_MOD;
        else
            break;
        p->i++;
        r = parse_unary(p);
        if (!r)
            break;
        b = node_new(p->st, V_BINARY);
        if (!b)
            break;
        b->op = op;
        b->x = v;
        b->y = r;
        v = b;
    }
    return v;
}

static ogb_value *parse_add(ogb_parser *p)
{
    ogb_value *v = parse_mul(p);

    for (;;) {
        uint8_t op;
        ogb_value *r, *b;

        skip_ws(p);
        if (peek(p) == '+')
            op = B_ADD;
        else if (peek(p) == '-')
            op = B_SUB;
        else
            break;
        p->i++;
        r = parse_mul(p);
        if (!r)
            break;
        b = node_new(p->st, V_BINARY);
        if (!b)
            break;
        b->op = op;
        b->x = v;
        b->y = r;
        v = b;
    }
    return v;
}

static ogb_value *parse_cmp(ogb_parser *p)
{
    ogb_value *v = parse_add(p);

    for (;;) {
        uint8_t op;
        ogb_value *r, *b;

        skip_ws(p);
        if (peek(p) == '>' && peek2(p) == '=') {
            op = B_GE;
            p->i += 2;
        } else if (peek(p) == '<' && peek2(p) == '=') {
            op = B_LE;
            p->i += 2;
        } else if (peek(p) == '>') {
            op = B_GT;
            p->i++;
        } else if (peek(p) == '<') {
            op = B_LT;
            p->i++;
        } else
            break;
        r = parse_add(p);
        if (!r)
            break;
        b = node_new(p->st, V_BINARY);
        if (!b)
            break;
        b->op = op;
        b->x = v;
        b->y = r;
        v = b;
    }
    return v;
}

static ogb_value *parse_equality(ogb_parser *p)
{
    ogb_value *v = parse_cmp(p);

    for (;;) {
        uint8_t op;
        ogb_value *r, *b;

        skip_ws(p);
        if (peek(p) == '=' && peek2(p) == '=') {
            op = B_EQ;
            p->i += 2;
        } else if (peek(p) == '!' && peek2(p) == '=') {
            op = B_NE;
            p->i += 2;
        } else
            break;
        r = parse_cmp(p);
        if (!r)
            break;
        b = node_new(p->st, V_BINARY);
        if (!b)
            break;
        b->op = op;
        b->x = v;
        b->y = r;
        v = b;
    }
    return v;
}

static ogb_value *parse_and(ogb_parser *p)
{
    ogb_value *v = parse_equality(p);

    for (;;) {
        ogb_value *r, *b;

        skip_ws(p);
        if (peek(p) == '&') {
            p->i++;
            if (peek(p) == '&')
                p->i++;
        } else
            break;
        r = parse_equality(p);
        if (!r)
            break;
        b = node_new(p->st, V_BINARY);
        if (!b)
            break;
        b->op = B_AND;
        b->x = v;
        b->y = r;
        v = b;
    }
    return v;
}

static ogb_value *parse_or(ogb_parser *p)
{
    ogb_value *v = parse_and(p);

    for (;;) {
        ogb_value *r, *b;

        skip_ws(p);
        if (peek(p) == '|') {
            p->i++;
            if (peek(p) == '|')
                p->i++;
        } else
            break;
        r = parse_and(p);
        if (!r)
            break;
        b = node_new(p->st, V_BINARY);
        if (!b)
            break;
        b->op = B_OR;
        b->x = v;
        b->y = r;
        v = b;
    }
    return v;
}

static ogb_value *parse_expr(ogb_parser *p)
{
    ogb_value *cond = parse_or(p);

    skip_ws(p);
    if (peek(p) != '?' || !cond)
        return cond;
    p->i++;
    {
        ogb_value *a = parse_expr(p);
        ogb_value *b, *v;

        skip_ws(p);
        if (peek(p) == ':')
            p->i++;
        else
            p->err = 1;
        b = parse_expr(p);
        v = node_new(p->st, V_TERNARY);
        if (!v)
            return cond;
        v->x = cond;
        v->y = a;
        v->z = b;
        return v;
    }
}

/* ======================================================================== */
/* Statement text -> AST                                                    */
/* ======================================================================== */

static int find_top_equals(const char *s, size_t n, size_t *at)
{
    size_t i;
    int depth = 0;
    char q = 0;
    int esc = 0;

    for (i = 0; i < n; i++) {
        char c = s[i];

        if (q) {
            if (esc)
                esc = 0;
            else if (c == '\\' && q == '"')
                esc = 1;
            else if (c == q)
                q = 0;
            continue;
        }
        if (c == '"' || c == '\'') {
            q = c;
            continue;
        }
        if (c == '(' || c == '[' || c == '{') {
            depth++;
        } else if (c == ')' || c == ']' || c == '}') {
            depth = depth ? depth - 1 : 0;
        } else if (c == '=' && depth == 0) {
            if (i + 1 < n && s[i + 1] == '=')
                continue;
            if (i > 0 && (s[i - 1] == '=' || s[i - 1] == '>' ||
                          s[i - 1] == '<' || s[i - 1] == '!'))
                continue;
            *at = i;
            return 1;
        }
    }
    return 0;
}

static void parse_statement(openui_gb *u, const char *text, size_t len)
{
    size_t start = 0, end = len, eq = 0;
    char name[OGB_NAME_MAX];
    int is_state = 0;
    ogb_stmt *st;
    ogb_parser p;

    while (start < end && (text[start] == ' ' || text[start] == '\t' ||
                           text[start] == '\r' || text[start] == '\n'))
        start++;
    while (end > start && (text[end - 1] == ' ' || text[end - 1] == '\t' ||
                           text[end - 1] == '\r' || text[end - 1] == '\n'))
        end--;
    if (start >= end)
        return;

    if (end - start > 9 && memcmp(text + start, "]]>openui:", 9) == 0)
        start += 9;
    if (start >= end)
        return;

    if (!find_top_equals(text + start, end - start, &eq)) {
        u->skipped++;
        return;
    }
    {
        size_t lstart = start, lend = start + eq;
        size_t rstart = start + eq + 1;
        size_t rlen;

        while (lend > lstart && (text[lend - 1] == ' ' || text[lend - 1] == '\t'))
            lend--;
        while (rstart < end && (text[rstart] == ' ' || text[rstart] == '\t'))
            rstart++;
        rlen = end - rstart;

        if (lstart < lend && text[lstart] == '$') {
            is_state = 1;
            lstart++;
        }
        if (lstart >= lend) {
            u->parse_errors++;
            return;
        }
        {
            size_t i;
            for (i = lstart; i < lend; i++) {
                if (!is_ident((unsigned char)text[i])) {
                    u->skipped++;
                    return;
                }
            }
        }
        copy_str(name, sizeof(name), text + lstart, lend - lstart);

        memset(&p, 0, sizeof(p));
        p.u = u;
        p.s = text;
        p.n = end;
        p.i = rstart;
        if (rlen == 0) {
            u->parse_errors++;
            return;
        }

        if (is_state) {
            ogb_stmt tmp;
            ogb_state *sv = state_get(u, name, 1);

            memset(&tmp, 0, sizeof(tmp));
            copy_z(tmp.name, sizeof(tmp.name), name);
            tmp.defined = 1;
            p.st = &tmp;
            {
                ogb_value *val = parse_expr(&p);
                /* Defaults: the last declaration wins until an interaction
                 * writes the variable (that is what $dirty tracks). */
                if (sv && !sv->dirty) {
                    if (val && val->kind == V_STR) {
                        copy_str(sv->text, sizeof(sv->text), val->text, val->len);
                        sv->is_text = 1;
                        sv->isset = 1;
                        sv->value = val->len != 0 ? 1 : 0;
                    } else if (val && (val->kind == V_NUM ||
                                       val->kind == V_BOOL)) {
                        sv->value = val->num;
                        sv->is_text = 0;
                        sv->isset = 1;
                    }
                }
            }
            return;
        }

        if (stmt_find(u, name)) {
            u->duplicates++;    /* the first completed definition wins */
            return;
        }
        st = stmt_new(u, name);
        if (!st) {
            u->parse_errors++;
            return;
        }
        p.st = st;
        st->value = parse_expr(&p);
        if (!st->value || p.err)
            u->parse_errors++;
    }
}

/* ======================================================================== */
/* Evaluation                                                               */
/* ======================================================================== */

static ogb_value *resolve_ref(openui_gb *u, ogb_value *v, int depth)
{
    int guard = 0;

    if (!v || depth > 24)
        return v;
    while (v && v->kind == V_REF) {
        ogb_stmt *s = stmt_find(u, v->text);
        if (!s || !s->value)
            return NULL;
        v = s->value;
        if (++guard > 16)
            return NULL;
    }
    return v;
}

static int text_to_int(const char *s)
{
    int sign = 1, val = 0, seen = 0;

    while (*s == ' ')
        s++;
    if (*s == '-') {
        sign = -1;
        s++;
    }
    while (*s >= '0' && *s <= '9') {
        val = val * 10 + (*s - '0');
        seen = 1;
        s++;
    }
    return seen ? sign * val : 0;
}

static int eval_int(openui_gb *u, ogb_value *v, int depth)
{
    if (!v || depth > 24)
        return 0;
    switch (v->kind) {
    case V_NULL:
        return 0;
    case V_BOOL:
    case V_NUM:
        return v->num;
    case V_STR:
        return text_to_int(v->text);
    case V_STATE:
        return state_int(u, v->text);
    case V_REF: {
        ogb_stmt *s = stmt_find(u, v->text);
        if (!s)
            return 0;
        return eval_int(u, s->value, depth + 1);
    }
    case V_TERNARY:
        return eval_int(u, eval_int(u, v->x, depth + 1) ? v->y : v->z, depth + 1);
    case V_BINARY: {
        int a = eval_int(u, v->x, depth + 1);
        int b;

        if (v->op == B_NEG)
            return -a;
        if (v->op == B_EQ && !v->y)
            return a == 0;
        b = eval_int(u, v->y, depth + 1);
        switch (v->op) {
        case B_ADD: return a + b;
        case B_SUB: return a - b;
        case B_MUL: return a * b;
        case B_DIV: return b != 0 ? a / b : 0;
        case B_MOD: return b != 0 ? a % b : 0;
        case B_EQ: return a == b;
        case B_NE: return a != b;
        case B_GT: return a > b;
        case B_LT: return a < b;
        case B_GE: return a >= b;
        case B_LE: return a <= b;
        case B_AND: return (a != 0) && (b != 0);
        case B_OR: return (a != 0) || (b != 0);
        default: return 0;
        }
    }
    default:
        return 0;
    }
}

static size_t eval_text(openui_gb *u, ogb_value *v, char *out, size_t cap,
                        int depth)
{
    if (!out || cap == 0)
        return 0;
    out[0] = 0;
    if (!v || depth > 24)
        return 0;
    switch (v->kind) {
    case V_STR:
        copy_str(out, cap, v->text, v->len);
        return strlen(out);
    case V_BOOL:
        copy_z(out, cap, v->num ? "TRUE" : "FALSE");
        return strlen(out);
    case V_NUM:
        snprintf(out, cap, "%d", v->num);
        return strlen(out);
    case V_STATE: {
        int i = state_find(u, v->text);
        if (i < 0)
            return 0;
        if (u->states[i].is_text)
            copy_z(out, cap, u->states[i].text);
        else
            snprintf(out, cap, "%d", u->states[i].value);
        return strlen(out);
    }
    case V_REF: {
        ogb_stmt *s = stmt_find(u, v->text);
        if (!s)
            return 0;
        return eval_text(u, s->value, out, cap, depth + 1);
    }
    case V_TERNARY:
        return eval_text(u, eval_int(u, v->x, depth + 1) ? v->y : v->z,
                         out, cap, depth + 1);
    case V_BINARY:
        if (v->op == B_ADD) {
            char a[OGB_TEXT_MAX], b[OGB_TEXT_MAX];
            size_t an = eval_text(u, v->x, a, sizeof(a), depth + 1);
            size_t bn = eval_text(u, v->y, b, sizeof(b), depth + 1);

            copy_str(out, cap, a, an);
            if (an < cap - 1)
                copy_str(out + an, cap - an, b, bn);
            return strlen(out);
        }
        snprintf(out, cap, "%d", eval_int(u, v, depth));
        return strlen(out);
    case V_MEMBER:
        /* "$group.item" is how SwitchGroup bindings expose each switch. */
        if (v->x && v->x->kind == V_STATE && v->text) {
            char name[OGB_NAME_MAX * 2];
            int i;
            snprintf(name, sizeof(name), "%s.%s", v->x->text, v->text);
            i = state_find(u, name);
            if (i >= 0) {
                snprintf(out, cap, "%d", u->states[i].value);
                return strlen(out);
            }
        }
        return 0;
    default:
        return 0;
    }
}

/* Resolve an argument that may be a bare reference to a statement. */
static ogb_value *arg_value(openui_gb *u, ogb_value *call, int i)
{
    if (!call || i < 0 || i >= (int)call->n || !call->items)
        return NULL;
    return resolve_ref(u, call->items[i], 0);
}

/* Arrays hand back their own item pool; a single value is exposed as a one
 * element view from a small ring, because nesting is bounded (a Table calls
 * this for at most two columns at a time). */
static int value_items(openui_gb *u, ogb_value *v, ogb_value ***out)
{
    if (!v || !out)
        return 0;
    if (v->kind == V_ARRAY) {
        *out = v->items;
        return (int)v->n;
    }
    u->singles[u->singles_next] = v;
    *out = &u->singles[u->singles_next];
    u->singles_next = (uint8_t)((u->singles_next + 1U) & 7U);
    return 1;
}
/* ======================================================================== */
/* Component mapping                                                        */
/* ======================================================================== */

enum {
    CK_UNKNOWN = 0,
    CK_HEADER,
    CK_TEXT,
    CK_METRIC,
    CK_METRIC_DOWN,
    CK_BAR,
    CK_LINE,
    CK_CARD,
    CK_TABS,
    CK_TABITEM,
    CK_BUTTON,
    CK_TOGGLE_GROUP,
    CK_TOGGLE_ITEM,
    CK_CALLOUT,
    CK_TABLE,
    CK_COL,
    CK_LIST,
    CK_SERIES,
    CK_ACTION
};

static int component_kind(const char *n)
{
    if (!n)
        return CK_UNKNOWN;
    if (!strcmp(n, "CardHeader") || !strcmp(n, "InlineHeader"))
        return CK_HEADER;
    if (!strcmp(n, "Text") || !strcmp(n, "BoldText") ||
        !strcmp(n, "TextContent") || !strcmp(n, "MarkDownRenderer") ||
        !strcmp(n, "Label"))
        return CK_TEXT;
    if (!strcmp(n, "MetricIndicatorInline"))
        return CK_METRIC;
    if (!strcmp(n, "MetricIndicatorWithStrikethrough"))
        return CK_METRIC_DOWN;
    if (!strcmp(n, "BarChart") || !strcmp(n, "HorizontalBarChart"))
        return CK_BAR;
    if (!strcmp(n, "LineChart") || !strcmp(n, "AreaChart"))
        return CK_LINE;
    if (!strcmp(n, "Card"))
        return CK_CARD;
    if (!strcmp(n, "Tabs"))
        return CK_TABS;
    if (!strcmp(n, "TabItem"))
        return CK_TABITEM;
    if (!strcmp(n, "Button"))
        return CK_BUTTON;
    if (!strcmp(n, "SwitchGroup") || !strcmp(n, "CheckBoxGroup"))
        return CK_TOGGLE_GROUP;
    if (!strcmp(n, "SwitchItem") || !strcmp(n, "CheckBoxItem"))
        return CK_TOGGLE_ITEM;
    if (!strcmp(n, "Callout") || !strcmp(n, "TextCallout"))
        return CK_CALLOUT;
    if (!strcmp(n, "Table"))
        return CK_TABLE;
    if (!strcmp(n, "Col"))
        return CK_COL;
    if (!strcmp(n, "EntityList") || !strcmp(n, "ListBlock") ||
        !strcmp(n, "Steps") || !strcmp(n, "List"))
        return CK_LIST;
    if (!strcmp(n, "Series"))
        return CK_SERIES;
    if (!strcmp(n, "Action"))
        return CK_ACTION;
    return CK_UNKNOWN;
}

/* Components that are meaningful on their own at the top of a page. */
static int is_visual(int ck)
{
    return ck != CK_UNKNOWN && ck != CK_COL && ck != CK_SERIES &&
           ck != CK_ACTION && ck != CK_TOGGLE_ITEM;
}

/* ======================================================================== */
/* Events                                                                   */
/* ======================================================================== */

static void push_event(openui_gb *u, uint8_t kind, uint8_t id, uint8_t value,
                       const char *text)
{
    ogb_event *e;

    if (u->nev >= OGB_MAX_EVENTS) {
        u->events_dropped++;
        return;
    }
    e = &u->events[u->nev++];
    e->kind = kind;
    e->id = id;
    e->value = value;
    copy_z(e->text, sizeof(e->text), text ? text : "");
}

static const char *event_kind_name(uint8_t kind)
{
    switch (kind) {
    case OGB_EV_ACTION: return "action";
    case OGB_EV_TOGGLE: return "toggle";
    case OGB_EV_TAB: return "tab";
    case OGB_EV_SET: return "set";
    case OGB_EV_RESET: return "reset";
    case OGB_EV_ASSISTANT: return "assistant";
    case OGB_EV_OPEN_URL: return "open_url";
    case OGB_EV_STREAM_DONE: return "stream_done";
    default: return "error";
    }
}

static size_t json_escape(char *dst, size_t cap, const char *src)
{
    size_t n = 0;

    if (cap == 0)
        return 0;
    while (src && *src && n + 2 < cap) {
        unsigned char c = (unsigned char)*src++;
        if (c == '"' || c == '\\') {
            dst[n++] = '\\';
            dst[n++] = (char)c;
        } else if (c == '\n' || c == '\r' || c == '\t') {
            dst[n++] = ' ';
        } else if (c < 32) {
            /* drop other control bytes */
        } else {
            dst[n++] = (char)c;
        }
    }
    dst[n] = 0;
    return n;
}

/* ======================================================================== */
/* Toggle / action tables                                                   */
/* ======================================================================== */

static ogb_toggle *toggle_by_key(openui_gb *u, const ogb_value *key)
{
    int i;

    for (i = 0; i < u->ntoggles; i++)
        if (u->toggles[i].used && u->toggles[i].key == key)
            return &u->toggles[i];
    return NULL;
}

static ogb_toggle *toggle_by_id(openui_gb *u, int id)
{
    int i;

    for (i = 0; i < u->ntoggles; i++)
        if (u->toggles[i].used && u->toggles[i].id == id)
            return &u->toggles[i];
    return NULL;
}

static ogb_toggle *toggle_bind(openui_gb *u, const ogb_value *key,
                               const char *group, const char *item,
                               const char *label, int initial)
{
    ogb_toggle *t = toggle_by_key(u, key);

    if (t)
        return t;
    if (u->ntoggles >= OGB_MAX_TOGGLES || u->next_toggle_id == 0xFF)
        return NULL;
    t = &u->toggles[u->ntoggles++];
    memset(t, 0, sizeof(*t));
    t->used = 1;
    t->id = u->next_toggle_id++;
    t->key = key;
    t->value = initial ? 1 : 0;
    copy_z(t->label, sizeof(t->label), label);
    copy_z(t->group, sizeof(t->group), group);
    if (group && group[0])
        snprintf(t->state_name, sizeof(t->state_name), "%s.%s", group, item);
    else
        copy_z(t->state_name, sizeof(t->state_name), item);
    return t;
}

static ogb_action *action_bind(openui_gb *u, const ogb_value *key,
                               const char *label)
{
    ogb_action *a;
    int i;

    for (i = 0; i < u->nactions; i++)
        if (u->actions[i].used && u->actions[i].key == key)
            return &u->actions[i];
    if (u->nactions >= OGB_MAX_ACTIONS || u->next_action_id == 0xFF)
        return NULL;
    a = &u->actions[u->nactions++];
    memset(a, 0, sizeof(*a));
    a->used = 1;
    a->id = u->next_action_id++;
    a->key = key;
    copy_z(a->label, sizeof(a->label), label);
    return a;
}

/* ======================================================================== */
/* Emitters                                                                 */
/* ======================================================================== */

static void emit_text_flags(openui_gb *u, uint8_t flags, const char *s,
                            size_t len)
{
    uint8_t pl[OGB_PAYLOAD_MAX];
    size_t n = 0;
    char clean[OGB_TEXT_MAX];

    if (len > OGB_TEXT_MAX - 1)
        len = OGB_TEXT_MAX - 1;
    md_strip(s, len, clean, sizeof(clean));
    pl[n++] = flags;
    pl_str(pl, &n, clean, strlen(clean));
    emit_packet(u, OP_TEXT, pl, n);
}

static void emit_text(openui_gb *u, const char *s, size_t len)
{
    emit_text_flags(u, 0, s, len);
}

static void emit_text_value(openui_gb *u, ogb_value *v)
{
    char buf[OGB_TEXT_MAX];
    size_t n;

    if (!v)
        return;
    n = eval_text(u, v, buf, sizeof(buf), 0);
    if (n)
        emit_text(u, buf, n);
}

static void emit_header(openui_gb *u, ogb_value *call)
{
    char title[24], sub[24];
    uint8_t pl[OGB_PAYLOAD_MAX];
    size_t n = 0;

    eval_text(u, arg_value(u, call, 0), title, sizeof(title), 0);
    eval_text(u, arg_value(u, call, 1), sub, sizeof(sub), 0);
    pl_str(pl, &n, title, strlen(title));
    pl_str(pl, &n, sub, strlen(sub));
    emit_packet(u, OP_HEADER, pl, n);
}

static void emit_metric(openui_gb *u, ogb_value *call, int strikethrough)
{
    char label[24], value[24], trend[16];
    uint8_t pl[OGB_PAYLOAD_MAX];
    uint8_t kind = UI_TREND_FLAT;
    size_t n = 0;

    eval_text(u, arg_value(u, call, 0), label, sizeof(label), 0);
    eval_text(u, arg_value(u, call, 1), value, sizeof(value), 0);
    eval_text(u, arg_value(u, call, 2), trend, sizeof(trend), 0);
    if (ci_equal(trend, "up"))
        kind = UI_TREND_UP;
    else if (ci_equal(trend, "down"))
        kind = UI_TREND_DOWN;
    else if (strikethrough)
        kind = UI_TREND_DOWN;
    pl[n++] = kind;
    pl_str(pl, &n, label, strlen(label));
    pl_str(pl, &n, value, strlen(value));
    emit_packet(u, OP_METRIC, pl, n);
}

/* Only the first series is drawn: five bars and one sparkline is all 160
 * pixels can hold.  The title comes from xLabel, else the series category. */
static void chart_title(openui_gb *u, ogb_value *call, char *buf, size_t cap)
{
    ogb_value *label = arg_value(u, call, 3);
    ogb_value *series = arg_value(u, call, 1);
    ogb_value *first = NULL;

    buf[0] = 0;
    if (label && label->kind == V_STR) {
        eval_text(u, label, buf, cap, 0);
        return;
    }
    if (series) {
        if (series->kind == V_ARRAY && series->n > 0)
            first = resolve_ref(u, series->items[0], 0);
        else
            first = series;
        if (first && first->kind == V_CALL &&
            component_kind(first->text) == CK_SERIES) {
            eval_text(u, arg_value(u, first, 0), buf, cap, 0);
            return;
        }
    }
    eval_text(u, arg_value(u, call, 4), buf, cap, 0);
}

static ogb_value *chart_values(openui_gb *u, ogb_value *call)
{
    ogb_value *series = arg_value(u, call, 1);
    ogb_value *first;

    if (!series)
        return NULL;
    if (series->kind == V_ARRAY && series->n > 0)
        first = resolve_ref(u, series->items[0], 0);
    else
        first = series;
    if (first && first->kind == V_CALL &&
        component_kind(first->text) == CK_SERIES)
        return arg_value(u, first, 1);
    return first;
}

static void emit_bar_chart(openui_gb *u, ogb_value *call)
{
    ogb_value **labels = NULL;
    ogb_value *values;
    int nlabels = value_items(u, arg_value(u, call, 0), &labels);
    int count = nlabels;
    char title[24];
    uint8_t pl[OGB_PAYLOAD_MAX];
    size_t n = 0;
    int i, max = 0;

    values = chart_values(u, call);
    if (count > (int)UI_BAR_MAX_COUNT)
        count = (int)UI_BAR_MAX_COUNT;
    if (count < 1)
        count = 1;

    for (i = 0; i < (values ? (int)values->n : 0); i++) {
        int v = eval_int(u, resolve_ref(u, values->items[i], 0), 0);
        if (v > max)
            max = v;
    }
    chart_title(u, call, title, sizeof(title));

    pl[n++] = (uint8_t)count;
    pl_str(pl, &n, title, strlen(title));
    for (i = 0; i < count; i++) {
        char lbl[8];
        int v = 0, h = 0;
        size_t k;

        if (labels && i < nlabels)
            eval_text(u, resolve_ref(u, labels[i], 0), lbl, sizeof(lbl), 0);
        else
            lbl[0] = 0;
        for (k = strlen(lbl); k < 3; k++)
            lbl[k] = ' ';
        lbl[3] = 0;
        if (values && i < (int)values->n)
            v = eval_int(u, resolve_ref(u, values->items[i], 0), 0);
        if (max > 0 && v > 0)
            h = (v * (int)UI_BAR_MAX_HEIGHT + max / 2) / max;
        if (h < 1 && v > 0)
            h = 1;
        if (h > (int)UI_BAR_MAX_HEIGHT)
            h = (int)UI_BAR_MAX_HEIGHT;
        pl[n++] = (uint8_t)lbl[0];
        pl[n++] = (uint8_t)lbl[1];
        pl[n++] = (uint8_t)lbl[2];
        pl[n++] = (uint8_t)h;
    }
    emit_packet(u, OP_BAR_CHART, pl, n);
}

static void emit_line_chart(openui_gb *u, ogb_value *call)
{
    ogb_value *values = chart_values(u, call);
    int count = values ? (int)values->n : 0;
    char title[24];
    uint8_t pl[OGB_PAYLOAD_MAX];
    size_t n = 0;
    int i, max = 0;

    if (!values)
        return;
    if (count > (int)UI_LINE_MAX_COUNT)
        count = (int)UI_LINE_MAX_COUNT;
    if (count < (int)UI_LINE_MIN_COUNT)
        count = (int)UI_LINE_MIN_COUNT;
    for (i = 0; i < (int)values->n; i++) {
        int v = eval_int(u, resolve_ref(u, values->items[i], 0), 0);
        if (v > max)
            max = v;
    }
    chart_title(u, call, title, sizeof(title));

    pl[n++] = (uint8_t)count;
    pl_str(pl, &n, title, strlen(title));
    for (i = 0; i < count; i++) {
        int v = 0, pt = 0;

        if (values->n > 0) {
            int idx = i < (int)values->n ? i : (int)values->n - 1;
            v = eval_int(u, resolve_ref(u, values->items[idx], 0), 0);
        }
        if (max > 0 && v > 0)
            pt = (v * (int)(UI_LINE_HEIGHT - 1U) + max / 2) / max;
        if (pt > (int)(UI_LINE_HEIGHT - 1U))
            pt = (int)(UI_LINE_HEIGHT - 1U);
        pl[n++] = (uint8_t)pt;
    }
    emit_packet(u, OP_LINE_CHART, pl, n);
}

static void emit_table_row(openui_gb *u, const char *left, const char *right)
{
    uint8_t pl[OGB_PAYLOAD_MAX];
    size_t n = 0;

    pl_str(pl, &n, left, strlen(left));
    pl_str(pl, &n, right, strlen(right));
    emit_packet(u, OP_TABLE_ROW, pl, n);
}

static void emit_table(openui_gb *u, ogb_value *call)
{
    ogb_value **cols = NULL;
    int ncols = value_items(u, arg_value(u, call, 0), &cols);
    int rows, i, c;
    ogb_value **d0 = NULL;
    int n0;

    if (ncols <= 0)
        return;

    cols[0] = resolve_ref(u, cols[0], 0);
    if (!cols[0] || cols[0]->kind != V_CALL)
        return;
    n0 = value_items(u, arg_value(u, cols[0], 1), &d0);
    rows = n0;

    {
        char left[24] = "", right[24] = "";

        eval_text(u, arg_value(u, cols[0], 0), left, sizeof(left), 0);
        if (ncols > 1) {
            cols[1] = resolve_ref(u, cols[1], 0);
            if (cols[1] && cols[1]->kind == V_CALL)
                eval_text(u, arg_value(u, cols[1], 0), right, sizeof(right), 0);
        }
        if (left[0] || right[0])
            emit_table_row(u, left, right);
    }

    for (i = 0; i < rows; i++) {
        char left[32] = "", right[32] = "";

        eval_text(u, resolve_ref(u, d0[i], 0), left, sizeof(left), 0);
        if (ncols > 1) {
            ogb_value **d1 = NULL;
            int n1 = value_items(u, arg_value(u, cols[1], 1), &d1);
            if (i < n1)
                eval_text(u, resolve_ref(u, d1[i], 0), right, sizeof(right), 0);
        }
        emit_table_row(u, left, right);

        /* Third and later columns become their own labelled rows; there is no
         * horizontal room for them beside the first two. */
        for (c = 2; c < ncols; c++) {
            ogb_value *col = resolve_ref(u, cols[c], 0);
            ogb_value **dc = NULL;
            int nc;
            char label[24] = "", value[32] = "";

            if (!col || col->kind != V_CALL)
                continue;
            nc = value_items(u, arg_value(u, col, 1), &dc);
            eval_text(u, arg_value(u, col, 0), label, sizeof(label), 0);
            if (i < nc)
                eval_text(u, resolve_ref(u, dc[i], 0), value, sizeof(value), 0);
            emit_table_row(u, label, value);
        }
    }
}

static void emit_list(openui_gb *u, ogb_value *call)
{
    ogb_value **items = NULL;
    int n = value_items(u, arg_value(u, call, 0), &items);
    int i;

    for (i = 0; i < n; i++) {
        ogb_value *item = resolve_ref(u, items[i], 0);
        char left[32] = "", right[32] = "";

        if (!item)
            continue;
        if (item->kind == V_STR) {
            eval_text(u, item, left, sizeof(left), 0);
        } else if (item->kind == V_CALL) {
            eval_text(u, arg_value(u, item, 0), left, sizeof(left), 0);
            eval_text(u, arg_value(u, item, 1), right, sizeof(right), 0);
            if (!right[0])
                eval_text(u, arg_value(u, item, 2), right, sizeof(right), 0);
        } else if (item->kind == V_OBJECT) {
            int k;
            for (k = 0; k < (int)item->n; k++) {
                ogb_value *key = item->items[k * 2];
                ogb_value *val = item->items[k * 2 + 1];
                if (key && key->kind == V_STR && key->text &&
                    (ci_equal(key->text, "label") ||
                     ci_equal(key->text, "title")))
                    eval_text(u, val, left, sizeof(left), 0);
                else if (key && key->kind == V_STR && key->text &&
                         (ci_equal(key->text, "value") ||
                          ci_equal(key->text, "description")))
                    eval_text(u, val, right, sizeof(right), 0);
            }
        } else {
            eval_text(u, item, left, sizeof(left), 0);
        }
        emit_table_row(u, left, right);
    }
}

static void emit_callout(openui_gb *u, ogb_value *call)
{
    char a[64] = "", b[64] = "";
    uint8_t pl[OGB_PAYLOAD_MAX];
    uint8_t kind = UI_ALERT_INFO;
    size_t n = 0;
    char text[OGB_TEXT_MAX];
    uint8_t severity = 0;

    eval_text(u, arg_value(u, call, 0), a, sizeof(a), 0);
    eval_text(u, arg_value(u, call, 1), b, sizeof(b), 0);

    /* A recognised first argument is a severity, not copy: the cartridge draws
     * it as a badge, so echoing the word would spend 7 of the 18 columns an
     * alert text has on a duplicate.  Anything else is a free-form title and
     * is joined with the message. */
    if (ci_equal(a, "warning") || ci_equal(a, "warn")) {
        kind = UI_ALERT_WARN;
        severity = 1;
    } else if (ci_equal(a, "error") || ci_equal(a, "danger") ||
               ci_equal(a, "critical")) {
        kind = UI_ALERT_CRIT;
        severity = 1;
    } else if (ci_equal(a, "info") || ci_equal(a, "success") ||
               ci_equal(a, "neutral") || ci_equal(a, "note")) {
        kind = UI_ALERT_INFO;
        severity = 1;
    }

    if (severity)
        copy_z(text, sizeof(text), b);
    else if (b[0] && a[0] && strcmp(a, b) != 0)
        snprintf(text, sizeof(text), "%s: %s", a, b);
    else
        copy_z(text, sizeof(text), a);

    pl[n++] = kind;
    pl_str(pl, &n, text, strlen(text));
    emit_packet(u, OP_CALLOUT, pl, n);
}

/* @Set($mute, false) carries the variable name in a V_STATE node; reading it
 * as text would give the current value instead of the name. */
static void action_state_name(openui_gb *u, ogb_value *call, char *out,
                              size_t cap)
{
    ogb_value *v = call && call->n > 0 && call->items ? call->items[0] : NULL;

    out[0] = 0;
    if (v && v->kind == V_STATE && v->text) {
        copy_z(out, cap, v->text);
        return;
    }
    if (!v)
        return;
    eval_text(u, v, out, cap, 0);
    if (out[0] == '$')
        memmove(out, out + 1, strlen(out));
}

static void emit_button(openui_gb *u, ogb_value *call)
{
    char label[24];
    ogb_value *action = arg_value(u, call, 1);
    ogb_action *a;
    uint8_t pl[OGB_PAYLOAD_MAX];
    size_t n = 0;
    ogb_value **steps = NULL;
    int nsteps = 0;

    eval_text(u, arg_value(u, call, 0), label, sizeof(label), 0);
    if (!label[0])
        copy_z(label, sizeof(label), "BUTTON");

    a = action_bind(u, call, label);
    if (!a)
        return;

    if (action && action->kind == V_CALL &&
        component_kind(action->text) == CK_ACTION) {
        nsteps = value_items(u, arg_value(u, action, 0), &steps);
    } else if (action && action->kind == V_ARRAY) {
        nsteps = value_items(u, action, &steps);
    } else if (action && action->kind == V_CALL) {
        steps = action->items;
        nsteps = 1;
    }

    a->nsteps = 0;
    {
        int i;
        for (i = 0; i < nsteps && a->nsteps < OGB_ACTION_STEPS; i++) {
            ogb_value *st = resolve_ref(u, steps[i], 0);
            ogb_step *step;

            if (!st || st->kind != V_CALL || !st->text)
                continue;
            step = &a->steps[a->nsteps];
            memset(step, 0, sizeof(*step));
            if (ci_equal(st->text, "Set")) {
                char name[32];
                action_state_name(u, st, name, sizeof(name));
                step->kind = OGB_EV_SET;
                copy_z(step->name, sizeof(step->name), name);
                step->value = eval_int(u, arg_value(u, st, 1), 0);
                a->nsteps++;
            } else if (ci_equal(st->text, "Reset")) {
                char name[32];
                action_state_name(u, st, name, sizeof(name));
                step->kind = OGB_EV_RESET;
                copy_z(step->name, sizeof(step->name), name);
                a->nsteps++;
            } else if (ci_equal(st->text, "ToAssistant")) {
                step->kind = OGB_EV_ASSISTANT;
                eval_text(u, arg_value(u, st, 0), step->text,
                          sizeof(step->text), 0);
                a->nsteps++;
            } else if (ci_equal(st->text, "OpenUrl")) {
                step->kind = OGB_EV_OPEN_URL;
                eval_text(u, arg_value(u, st, 0), step->text,
                          sizeof(step->text), 0);
                a->nsteps++;
            }
        }
    }

    pl[n++] = a->id;
    pl_str(pl, &n, label, strlen(label));
    emit_packet(u, OP_BUTTON, pl, n);
}

/* SwitchGroup / CheckBoxGroup: every item becomes one OP_TOGGLE.  With a
 * $binding, each item is stored as "$group.item" so ternaries can read
 * individual switches, and the group variable is 1 while any item is on. */
static void emit_toggle_group(openui_gb *u, ogb_value *call)
{
    char gname[OGB_NAME_MAX] = "";
    ogb_value **items = NULL;
    int n = value_items(u, arg_value(u, call, 1), &items);
    char binding[OGB_NAME_MAX] = "";
    char group_key[OGB_NAME_MAX];
    int i;
    int any = 0;

    eval_text(u, arg_value(u, call, 0), gname, sizeof(gname), 0);
    for (i = 2; i < (int)call->n; i++) {
        ogb_value *v = arg_value(u, call, i);
        if (v && v->kind == V_STATE) {
            copy_z(binding, sizeof(binding), v->text);
            break;
        }
    }
    if (binding[0])
        copy_z(group_key, sizeof(group_key), binding);
    else
        copy_z(group_key, sizeof(group_key), gname);

    for (i = 0; i < n; i++) {
        ogb_value *item = resolve_ref(u, items[i], 0);
        char label[24] = "", key[OGB_NAME_MAX] = "";
        char full[OGB_NAME_MAX * 2];
        int initial = 0;
        ogb_toggle *t;
        uint8_t pl[OGB_PAYLOAD_MAX];
        size_t pn = 0;

        if (!item || item->kind != V_CALL)
            continue;
        eval_text(u, arg_value(u, item, 0), label, sizeof(label), 0);
        eval_text(u, arg_value(u, item, 2), key, sizeof(key), 0);
        if (!key[0]) {
            size_t j;
            for (j = 0; label[j] && j < sizeof(key) - 1; j++) {
                char c = label[j];
                key[j] = (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c;
            }
            key[j] = 0;
            if (!key[0])
                snprintf(key, sizeof(key), "item%d", i + 1);
        }
        initial = eval_int(u, arg_value(u, item, 3), 0);

        snprintf(full, sizeof(full), "%s.%s", group_key, key);
        {
            ogb_state *sv = state_get(u, full, 1);
            if (sv && !sv->isset) {
                sv->value = initial ? 1 : 0;
                sv->isset = 1;
            }
        }

        t = toggle_bind(u, item, group_key, key, label, initial);
        if (!t)
            continue;
        t->value = state_int(u, full) ? 1 : 0;
        if (t->value)
            any = 1;
        pl[pn++] = t->id;
        pl[pn++] = t->value;
        pl_str(pl, &pn, t->label, strlen(t->label));
        emit_packet(u, OP_TOGGLE, pl, pn);
    }
    if (binding[0])
        state_set_int(u, binding, any);
}

static void emit_tabs(openui_gb *u, ogb_value *call, int group)
{
    ogb_value **items = NULL;
    int n = value_items(u, arg_value(u, call, 0), &items);
    uint8_t pl[OGB_PAYLOAD_MAX];
    size_t pn = 0;
    int i;
    int active;

    if (n > (int)OGB_MAX_TABS)
        n = (int)OGB_MAX_TABS;
    if (n <= 0)
        return;
    active = u->tab_active;
    if (active < 0)
        active = 0;
    if (active >= n)
        active = n - 1;
    if (group == 0)
        u->tab_active = active;

    pl[pn++] = (uint8_t)active;
    pl[pn++] = (uint8_t)n;
    for (i = 0; i < n; i++) {
        ogb_value *item = resolve_ref(u, items[i], 0);
        char label[OGB_TAB_LABEL] = "";

        if (item && item->kind == V_CALL)
            eval_text(u, arg_value(u, item, 1), label, sizeof(label), 0);
        if (!label[0])
            snprintf(label, sizeof(label), "TAB%d", i + 1);
        pl_str(pl, &pn, label, strlen(label));
    }
    emit_packet(u, OP_TABS, pl, pn);
}

static void emit_leaf(openui_gb *u, ogb_value *call)
{
    int ck;

    if (!call)
        return;
    ck = component_kind(call->text);
    switch (ck) {
    case CK_HEADER:
        emit_header(u, call);
        break;
    case CK_TEXT: {
        char buf[OGB_TEXT_MAX];
        char variant[24] = "";
        uint8_t flags = 0;
        size_t n;

        eval_text(u, arg_value(u, call, 1), variant, sizeof(variant), 0);
        if (strstr(variant, "invert") || strstr(variant, "emphasis"))
            flags |= UI_TEXT_INVERT;
        n = eval_text(u, arg_value(u, call, 0), buf, sizeof(buf), 0);
        emit_text_flags(u, flags, buf, n);
        break;
    }
    case CK_METRIC:
    case CK_METRIC_DOWN:
        emit_metric(u, call, ck == CK_METRIC_DOWN);
        break;
    case CK_BAR:
        emit_bar_chart(u, call);
        break;
    case CK_LINE:
        emit_line_chart(u, call);
        break;
    case CK_BUTTON:
        emit_button(u, call);
        break;
    case CK_TOGGLE_GROUP:
        emit_toggle_group(u, call);
        break;
    case CK_CALLOUT:
        emit_callout(u, call);
        break;
    case CK_TABLE:
        emit_table(u, call);
        break;
    case CK_LIST:
        emit_list(u, call);
        break;
    case CK_COL:
    case CK_SERIES:
    case CK_TABITEM:
    case CK_ACTION:
        break;
    default:
        /* Unknown component: show its first argument rather than dropping
         * content on the floor. */
        if (call->n > 0)
            emit_text_value(u, arg_value(u, call, 0));
        break;
    }
}

/* ======================================================================== */
/* Tree walk                                                                */
/* ======================================================================== */

static int walk_value(openui_gb *u, ogb_value *v, int depth, int *tabs_seen);

/* A leaf component reads its arguments, so it may only be emitted once every
 * reference those arguments reach exists.  Without this a Table would emit
 * before its Col statements arrived and simply draw nothing. */
static int value_ready(openui_gb *u, ogb_value *v, int depth)
{
    int i;

    if (!v || depth > 24)
        return 1;
    switch (v->kind) {
    case V_REF: {
        ogb_stmt *s = stmt_find(u, v->text);
        if (!s)
            return 0;
        return value_ready(u, s->value, depth + 1);
    }
    case V_ARRAY:
    case V_CALL:
    case V_OBJECT:
        for (i = 0; i < (int)v->n; i++)
            if (v->items && !value_ready(u, v->items[i], depth + 1))
                return 0;
        return 1;
    case V_TERNARY:
        return value_ready(u, v->x, depth + 1) &&
               value_ready(u, v->y, depth + 1) &&
               value_ready(u, v->z, depth + 1);
    case V_BINARY:
    case V_MEMBER:
        return value_ready(u, v->x, depth + 1) &&
               value_ready(u, v->y, depth + 1);
    default:
        return 1;
    }
}

static int add_slot(openui_gb *u, uint8_t kind, ogb_value *call,
                    const char *text, size_t len, int depth, int id)
{
    ogb_slot *s;

    if (u->nslots >= OGB_MAX_SLOTS) {
        u->blocked = 1;
        return 0;
    }
    s = &u->slots[u->nslots++];
    s->kind = kind;
    s->depth = (uint8_t)depth;
    s->id = (uint8_t)id;
    s->call = call;
    s->text = text;
    s->len = (uint16_t)len;
    return 1;
}

/* Text slots point into a per-build arena: the walk is rebuilt every settle,
 * so the strings only have to live until the next build. */
static void add_text_slot(openui_gb *u, const char *s, size_t len, int depth)
{
    char *keep;

    if (len == 0)
        return;
    if (u->slot_text_len + len + 1 > sizeof(u->slot_text)) {
        u->blocked = 1;
        return;
    }
    keep = u->slot_text + u->slot_text_len;
    memcpy(keep, s, len);
    keep[len] = 0;
    u->slot_text_len += len + 1;
    add_slot(u, SLOT_TEXT, NULL, keep, len, depth, 0);
}

static int walk_children(openui_gb *u, ogb_value *v, int depth, int *tabs_seen)
{
    ogb_value **items = NULL;
    int n, i;

    if (!v)
        return 1;
    if (v->kind != V_ARRAY)
        return walk_value(u, v, depth + 1, tabs_seen);
    n = value_items(u, v, &items);
    for (i = 0; i < n; i++)
        if (!walk_value(u, items[i], depth + 1, tabs_seen))
            return 0;
    return 1;
}

static int walk_value(openui_gb *u, ogb_value *v, int depth, int *tabs_seen)
{
    if (u->blocked)
        return 0;
    if (!v)
        return 1;
    if (depth > 24) {
        u->blocked = 1;
        return 0;
    }

    switch (v->kind) {
    case V_NULL:
        return 1;
    case V_STR:
    case V_NUM:
    case V_BOOL:
    case V_BINARY:
    case V_MEMBER:
    case V_STATE: {
        char buf[OGB_TEXT_MAX];
        size_t n = eval_text(u, v, buf, sizeof(buf), 0);

        if (n)
            add_text_slot(u, buf, n, depth);
        return 1;
    }
    case V_REF: {
        ogb_stmt *s = stmt_find(u, v->text);
        int i;

        if (!s) {
            u->blocked = 1;
            u->unresolved++;
            return 0;
        }
        for (i = 0; i < u->walk_depth; i++)
            if (u->walk_stack[i] == s->name)
                return 1;       /* cycle: render nothing extra */
        if (u->walk_depth >= 24) {
            u->blocked = 1;
            return 0;
        }
        u->walk_stack[u->walk_depth++] = s->name;
        {
            int ok = walk_value(u, s->value, depth + 1, tabs_seen);
            u->walk_depth--;
            if (ok)
                s->rendered = 1;
            return ok;
        }
    }
    case V_ARRAY: {
        ogb_value **items = NULL;
        int n = value_items(u, v, &items);
        int i;

        for (i = 0; i < n; i++)
            if (!walk_value(u, items[i], depth + 1, tabs_seen))
                return 0;
        return 1;
    }
    case V_TERNARY:
        return walk_value(u, eval_int(u, v->x, 0) ? v->y : v->z,
                          depth + 1, tabs_seen);
    case V_CALL: {
        int ck;

        if (v->op == 1)         /* '@' call in value position */
            return 1;
        ck = component_kind(v->text);
        if (ck == CK_CARD) {
            int mark = u->nslots;
            ogb_value *children = arg_value(u, v, 0);
            ogb_value **items = NULL;
            int n = 0, first = 0, i;

            /* A CardHeader as the first child is the page banner: the ROM's
             * OP_HEADER rewinds the layout to row 0, so it has to go before
             * the card border or it would draw over the frame. */
            if (children && children->kind == V_ARRAY) {
                n = value_items(u, children, &items);
                if (n > 0) {
                    ogb_value *c0 = resolve_ref(u, items[0], 0);
                    if (c0 && c0->kind == V_CALL &&
                        component_kind(c0->text) == CK_HEADER) {
                        if (!walk_value(u, c0, depth, tabs_seen)) {
                            u->nslots = mark;
                            return 0;
                        }
                        first = 1;
                    }
                }
            }
            add_slot(u, SLOT_CARD_BEGIN, v, NULL, 0, depth, 0);
            if (n > 0) {
                for (i = first; i < n; i++) {
                    if (!walk_value(u, items[i], depth + 1, tabs_seen)) {
                        u->nslots = mark;   /* never emit half a card */
                        return 0;
                    }
                }
            } else if (!walk_children(u, children, depth, tabs_seen)) {
                u->nslots = mark;
                return 0;
            }
            add_slot(u, SLOT_CARD_END, v, NULL, 0, depth, 0);
            return 1;
        }
        if (ck == CK_TABS) {
            int mark = u->nslots;
            ogb_value **items = NULL;
            int n = value_items(u, arg_value(u, v, 0), &items);
            int active, id = *tabs_seen;
            ogb_value *item;
            int i;

            if (n <= 0)
                return 1;
            if (n > (int)OGB_MAX_TABS)
                n = (int)OGB_MAX_TABS;
            active = u->tab_active;
            if (active < 0)
                active = 0;
            if (active >= n)
                active = n - 1;
            /* Every TabItem must exist before the bar is drawn: the labels
             * are part of the same packet and cannot be patched later. */
            for (i = 0; i < n; i++) {
                ogb_value *it = resolve_ref(u, items[i], 0);
                if (!it || it->kind != V_CALL ||
                    component_kind(it->text) != CK_TABITEM) {
                    u->blocked = 1;
                    return 0;
                }
            }
            (*tabs_seen)++;
            add_slot(u, SLOT_TABS, v, NULL, 0, depth, id);
            item = resolve_ref(u, items[active], 0);
            if (!item || item->kind != V_CALL ||
                component_kind(item->text) != CK_TABITEM) {
                u->nslots = mark;
                return 0;
            }
            if (!walk_children(u, arg_value(u, item, 2), depth, tabs_seen)) {
                u->nslots = mark;
                return 0;
            }
            return 1;
        }
        if (ck == CK_TABITEM)
            return walk_children(u, arg_value(u, v, 2), depth, tabs_seen);
        if (!value_ready(u, v, depth)) {
            u->blocked = 1;
            return 0;
        }
        return add_slot(u, SLOT_LEAF, v, NULL, 0, depth, 0);
    }
    default:
        return 1;
    }
}

static int ast_refs(openui_gb *u, ogb_value *v, const char *name, int depth)
{
    int i;

    if (!v || depth > 24)
        return 0;
    switch (v->kind) {
    case V_REF:
        return v->text && strcmp(v->text, name) == 0;
    case V_CALL:
    case V_ARRAY:
    case V_OBJECT:
        for (i = 0; i < (int)v->n; i++)
            if (v->items && ast_refs(u, v->items[i], name, depth + 1))
                return 1;
        return 0;
    case V_TERNARY:
        return ast_refs(u, v->x, name, depth + 1) ||
               ast_refs(u, v->y, name, depth + 1) ||
               ast_refs(u, v->z, name, depth + 1);
    case V_BINARY:
    case V_MEMBER:
        return ast_refs(u, v->x, name, depth + 1) ||
               ast_refs(u, v->y, name, depth + 1);
    default:
        return 0;
    }
}

static int stmt_referenced(openui_gb *u, const char *name)
{
    int i;

    for (i = 0; i < u->nstmts; i++)
        if (u->stmts[i].defined && u->stmts[i].value &&
            strcmp(u->stmts[i].name, name) != 0 &&
            ast_refs(u, u->stmts[i].value, name, 0))
            return 1;
    return 0;
}

/* Build the slot list for the current program.  `root` wins when present;
 * otherwise the page is the top level component statements that nothing else
 * references, in program order.  That fallback is what makes a page stream
 * statement by statement instead of all at once. */
static int build_slots(openui_gb *u)
{
    ogb_stmt *root;
    int tabs_seen = 0;
    int any = 0;
    int i;

    u->nslots = 0;
    u->blocked = 0;
    u->walk_depth = 0;
    u->slot_text_len = 0;
    u->tab_groups = 0;
    /* A dangling reference is normal while the page is still streaming in, so
     * the counter describes the render being built now rather than the whole
     * session.  A finished, valid page leaves it at zero. */
    u->unresolved = 0;

    root = stmt_find(u, "root");
    if (root && root->value) {
        int ok = walk_value(u, root->value, 0, &tabs_seen);
        u->tab_groups = tabs_seen;
        return ok;
    }

    for (i = 0; i < u->nstmts; i++) {
        ogb_stmt *s = &u->stmts[i];
        ogb_value *v;

        if (!s->defined || !s->value)
            continue;
        v = resolve_ref(u, s->value, 0);
        if (!v || v->kind != V_CALL || !is_visual(component_kind(v->text)))
            continue;
        if (stmt_referenced(u, s->name))
            continue;
        if (!walk_value(u, s->value, 0, &tabs_seen)) {
            u->tab_groups = tabs_seen;
            return 0;
        }
        any = 1;
    }
    u->tab_groups = tabs_seen;
    return any;
}

static int emit_slots(openui_gb *u)
{
    int before = (int)u->packets;

    if (u->cursor > u->nslots)
        u->cursor = u->nslots;
    /* A new page always starts from a blank WRAM tile map: OP_CLEAR is the
     * only way the cartridge forgets the previous page. */
    if (!u->page_started && u->cursor < u->nslots) {
        emit_packet(u, OP_CLEAR, NULL, 0);
        u->page_started = 1;
    }
    while (u->cursor < u->nslots) {
        ogb_slot *s = &u->slots[u->cursor];

        if (s->kind == SLOT_TEXT)
            emit_text(u, s->text, s->len);
        else if (s->kind == SLOT_CARD_BEGIN)
            emit_packet(u, OP_CARD_BEGIN, NULL, 0);
        else if (s->kind == SLOT_CARD_END)
            emit_packet(u, OP_CARD_END, NULL, 0);
        else if (s->kind == SLOT_TABS)
            emit_tabs(u, s->call, s->id);
        else
            emit_leaf(u, s->call);
        u->cursor++;
    }
    if (u->cursor > 0)
        u->page_started = 1;
    return (int)u->packets - before;
}

/* Streaming settle: build, then append everything past the cursor.  No
 * OP_STREAM_DONE here; that byte means "the program ended" and only finish()
 * or an interaction may send it. */
static int settle(openui_gb *u)
{
    build_slots(u);     /* keeps the resolvable prefix even when blocked */
    return emit_slots(u);
}

/* Interactions restart the page: OP_CLEAR, then the same walk from slot 0. */
static int rerender(openui_gb *u)
{
    int before = (int)u->packets;
    int tabs_seen = 0;

    emit_packet(u, OP_CLEAR, NULL, 0);
    u->cursor = 0;
    u->nslots = 0;
    u->blocked = 0;
    u->walk_depth = 0;
    u->slot_text_len = 0;
    u->page_started = 1;    /* the CLEAR above opened the page */
    u->tab_groups = 0;
    build_slots(u);
    emit_slots(u);
    (void)tabs_seen;
    emit_packet(u, OP_STREAM_DONE, NULL, 0);
    u->done_emitted = 1;
    u->renders++;
    push_event(u, OGB_EV_STREAM_DONE, 0, 0, "");
    return (int)u->packets - before;
}

/* ======================================================================== */
/* Statement scanner                                                        */
/* ======================================================================== */

static void stmt_reset(openui_gb *u)
{
    u->stmt_len = 0;
    u->depth = 0;
    u->ternary_open = 0;
    u->quote = 0;
    u->esc = 0;
}

static void stmt_put(openui_gb *u, char c)
{
    if (u->stmt_len + 1 < sizeof(u->stmt))
        u->stmt[u->stmt_len++] = c;
    else
        u->overflow = 1;
}

static void scan_line(openui_gb *u, const char *s, size_t n)
{
    size_t i = 0;

    while (i < n) {
        char c = s[i];

        if (u->quote) {
            stmt_put(u, c);
            if (u->esc)
                u->esc = 0;
            else if (c == '\\' && u->quote == '"')
                u->esc = 1;
            else if (c == u->quote)
                u->quote = 0;
            i++;
            continue;
        }
        if (c == '"' || c == '\'') {
            u->quote = c;
            stmt_put(u, c);
            i++;
            continue;
        }
        if (c == '/' && i + 1 < n && s[i + 1] == '/')
            break;
        if (c == '#')
            break;
        if (c == '(' || c == '[' || c == '{')
            u->depth++;
        else if (c == ')' || c == ']' || c == '}')
            u->depth = u->depth ? u->depth - 1 : 0;
        else if (c == '?')
            u->ternary_open++;
        else if (c == ':' && u->ternary_open)
            u->ternary_open--;
        stmt_put(u, c);
        i++;
    }

    if (u->quote || u->depth > 0 || u->ternary_open > 0) {
        stmt_put(u, '\n');      /* statement continues on the next line */
        return;
    }
    if (u->stmt_len > 0) {
        parse_statement(u, u->stmt, u->stmt_len);
        stmt_reset(u);
    }
}

static void process_line(openui_gb *u, const char *s, size_t n)
{
    size_t i = 0;

    while (i < n && (s[i] == ' ' || s[i] == '\t'))
        i++;
    if (i == n)
        return;

    if (i + 3 <= n && s[i] == '`' && s[i + 1] == '`' && s[i + 2] == '`') {
        if (u->skip_block) {
            u->skip_block = 0;
            return;
        }
        if (i + 12 <= n && memcmp(s + i, "```openui-js", 12) == 0) {
            u->skip_block = 1;
            return;
        }
        return;                 /* fence line: not part of the program */
    }
    if (u->skip_block)
        return;
    if (i + 9 <= n && memcmp(s + i, "]]>openui:", 9) == 0) {
        i += 9;
        if (i >= n)
            return;
    }
    scan_line(u, s + i, n - i);
}

static void feed_char(openui_gb *u, char c)
{
    if (c == '\n') {
        process_line(u, u->line, u->line_len);
        u->line_len = 0;
    } else if (c != '\r') {
        if (u->line_len + 1 < sizeof(u->line))
            u->line[u->line_len++] = c;
        else
            u->overflow = 1;
    }
    if (u->src_len + 1 < sizeof(u->src))
        u->src[u->src_len++] = c;
    else
        u->overflow = 1;
}

/* ======================================================================== */
/* Public API                                                               */
/* ======================================================================== */

openui_gb *openui_gb_new(void)
{
    openui_gb *u = (openui_gb *)calloc(1, sizeof(openui_gb));

    if (!u)
        return NULL;
    openui_gb_reset(u);
    return u;
}

void openui_gb_free(openui_gb *u)
{
    free(u);
}

void openui_gb_reset(openui_gb *u)
{
    if (!u)
        return;
    memset(u, 0, sizeof(*u));
    u->next_toggle_id = 1;
    u->next_action_id = 1;
    u->tab_active = 0;
}

int openui_gb_compile(openui_gb *u, const char *source)
{
    int before;

    if (!u || !source)
        return -1;
    openui_gb_reset(u);
    before = (int)u->packets;
    if (openui_gb_feed(u, source, strlen(source)) < 0)
        return -1;
    openui_gb_finish(u);
    return (int)u->packets - before;
}

int openui_gb_feed(openui_gb *u, const char *chunk, size_t len)
{
    size_t i;
    int before;

    if (!u || (!chunk && len))
        return -1;
    before = (int)u->packets;
    for (i = 0; i < len; i++)
        feed_char(u, chunk[i]);
    if (u->overflow)
        return -1;
    settle(u);
    if (u->overflow)
        return -1;
    return (int)u->packets - before;
}

int openui_gb_finish(openui_gb *u)
{
    int before;

    if (!u)
        return 0;
    before = (int)u->packets;
    if (u->line_len > 0) {
        process_line(u, u->line, u->line_len);
        u->line_len = 0;
    }
    if (u->stmt_len > 0) {
        parse_statement(u, u->stmt, u->stmt_len);
        stmt_reset(u);
    }
    build_slots(u);
    emit_slots(u);
    if (!u->done_emitted && u->page_started) {
        emit_packet(u, OP_STREAM_DONE, NULL, 0);
        u->done_emitted = 1;
        u->renders++;
        push_event(u, OGB_EV_STREAM_DONE, 0, 0, "");
    }
    return (int)u->packets - before;
}

size_t openui_gb_pending(const openui_gb *u)
{
    return u ? u->q_len : 0;
}

size_t openui_gb_read(openui_gb *u, uint8_t *dst, size_t cap)
{
    size_t n;

    if (!u || !dst)
        return 0;
    n = u->q_len < cap ? u->q_len : cap;
    if (n) {
        memcpy(dst, u->q, n);
        memmove(u->q, u->q + n, u->q_len - n);
        u->q_len -= n;
    }
    return n;
}

size_t openui_gb_peek(const openui_gb *u, uint8_t *dst, size_t cap, size_t off)
{
    size_t n;

    if (!u || !dst || off >= u->q_len)
        return 0;
    n = u->q_len - off;
    if (n > cap)
        n = cap;
    memcpy(dst, u->q + off, n);
    return n;
}

int openui_gb_rx_byte(openui_gb *u, uint8_t byte)
{
    if (!u)
        return 0;
    switch (u->rx_state) {
    case 0:
        if (byte == UI_TX_MAGIC)
            u->rx_state = 1;
        break;
    case 1:
        u->rx_op = byte;
        u->rx_state = 2;
        break;
    case 2:
        u->rx_a0 = byte;
        u->rx_state = 3;
        break;
    case 3:
        u->rx_a1 = byte;
        u->rx_state = 4;
        break;
    default:
        u->rx_state = 0;
        if (UI_TX_XOR(u->rx_op, u->rx_a0, u->rx_a1) != byte) {
            push_event(u, OGB_EV_ERROR, u->rx_op, 0, "bad xor");
            return -1;
        }
        return openui_gb_tx_frame(u, u->rx_op, u->rx_a0, u->rx_a1);
    }
    return 0;
}

/* A button's @Set/@Reset writes $state directly.  The bound Switch/CheckBox
 * items still carry the old value, and rerender() resyncs the group from
 * those items, which would undo the write.  Push the new value into every
 * toggle bound to that state (item name or group name) first. */
static void state_apply_to_toggles(openui_gb *u, const char *name, int value)
{
    int i;
    uint8_t v = value ? 1U : 0U;

    for (i = 0; i < u->ntoggles; i++) {
        ogb_toggle *t = &u->toggles[i];

        if (!t->used)
            continue;
        if (strcmp(t->state_name, name) == 0)
        {
            t->value = v;
            state_set_int(u, t->state_name, v);
        }
        else if (t->group[0] && strcmp(t->group, name) == 0)
        {
            t->value = v;
            state_set_int(u, t->state_name, v);
        }
    }
}

int openui_gb_tx_frame(openui_gb *u, uint8_t op, uint8_t arg0, uint8_t arg1)
{
    if (!u)
        return 0;
    if (op == TX_TOGGLE) {
        ogb_toggle *t = toggle_by_id(u, arg0);
        int i, any = 0;

        if (!t) {
            push_event(u, OGB_EV_ERROR, arg0, arg1, "unknown toggle");
            return -1;
        }
        t->value = arg1 ? 1 : 0;
        state_set_int(u, t->state_name, t->value);
        if (t->group[0]) {
            for (i = 0; i < u->ntoggles; i++)
                if (u->toggles[i].used &&
                    strcmp(u->toggles[i].group, t->group) == 0 &&
                    u->toggles[i].value)
                    any = 1;
            state_set_int(u, t->group, any);
        }
        push_event(u, OGB_EV_TOGGLE, t->id, t->value, t->state_name);
        rerender(u);
        return 1;
    }
    if (op == TX_ACTION) {
        ogb_action *a = NULL;
        int i;
        int changed = 0;

        for (i = 0; i < u->nactions; i++)
            if (u->actions[i].used && u->actions[i].id == arg0)
                a = &u->actions[i];
        if (!a) {
            push_event(u, OGB_EV_ERROR, arg0, 0, "unknown action");
            return -1;
        }
        push_event(u, OGB_EV_ACTION, a->id, 0, a->label);
        for (i = 0; i < (int)a->nsteps; i++) {
            ogb_step *s = &a->steps[i];
            if (s->kind == OGB_EV_SET) {
                state_set_int(u, s->name, s->value);
                state_apply_to_toggles(u, s->name, s->value);
                push_event(u, OGB_EV_SET, a->id, (uint8_t)s->value, s->name);
                changed = 1;
            } else if (s->kind == OGB_EV_RESET) {
                state_set_int(u, s->name, 0);
                state_apply_to_toggles(u, s->name, 0);
                push_event(u, OGB_EV_RESET, a->id, 0, s->name);
                changed = 1;
            } else if (s->kind == OGB_EV_ASSISTANT) {
                push_event(u, OGB_EV_ASSISTANT, a->id, 0, s->text);
            } else if (s->kind == OGB_EV_OPEN_URL) {
                push_event(u, OGB_EV_OPEN_URL, a->id, 0, s->text);
            }
        }
        if (changed)
            rerender(u);
        return 1;
    }
    if (op == TX_TAB) {
        u->tab_active = arg0;
        push_event(u, OGB_EV_TAB, 0, arg0, "");
        rerender(u);
        return 1;
    }
    push_event(u, OGB_EV_ERROR, op, arg0, "unknown tx op");
    return -1;
}

const char *openui_gb_events_json(openui_gb *u)
{
    size_t used = 0;
    int i;

    if (!u)
        return "[]";
    used += (size_t)snprintf(u->json + used, OGB_JSON_MAX - used, "[");
    for (i = 0; i < u->nev && used + 128 < OGB_JSON_MAX; i++) {
        ogb_event *e = &u->events[i];
        char text[100];

        json_escape(text, sizeof(text), e->text);
        used += (size_t)snprintf(u->json + used, OGB_JSON_MAX - used,
                                 "%s{\"type\":\"%s\",\"id\":%d,\"value\":%d,"
                                 "\"text\":\"%s\"}",
                                 i ? "," : "", event_kind_name(e->kind),
                                 (int)e->id, (int)e->value, text);
    }
    snprintf(u->json + used, OGB_JSON_MAX - used, "]");
    u->nev = 0;
    return u->json;
}

int openui_gb_event_count(const openui_gb *u)
{
    return u ? u->nev : 0;
}

const char *openui_gb_stats_json(const openui_gb *u)
{
    char *json;

    if (!u)
        return "{}";
    json = ((openui_gb *)u)->json;
    snprintf(json, OGB_JSON_MAX,
             "{\"packets\":%lu,\"bytes\":%lu,\"queue\":%lu,\"dropped\":%lu,"
             "\"statements\":%d,\"skipped\":%d,\"duplicates\":%d,"
             "\"errors\":%d,\"unresolved\":%d,\"renders\":%d,"
             "\"toggles\":%d,\"actions\":%d,\"states\":%d,"
             "\"tab\":%d,\"events\":%d}",
             (unsigned long)u->packets, (unsigned long)u->bytes,
             (unsigned long)u->q_len, (unsigned long)u->dropped,
             u->nstmts, u->skipped, u->duplicates, u->parse_errors,
             u->unresolved, u->renders, u->ntoggles, u->nactions, u->nstates,
             u->tab_active, u->nev);
    return json;
}

int openui_gb_state_int(openui_gb *u, const char *name, int *out)
{
    int i;

    if (!u || !name)
        return 0;
    i = state_find(u, name);
    if (i < 0)
        return 0;
    if (out)
        *out = u->states[i].value;
    return 1;
}

int openui_gb_set_state_int(openui_gb *u, const char *name, int value)
{
    if (!u || !name)
        return 0;
    state_set_int(u, name, value);
    return 1;
}

int openui_gb_state_count(const openui_gb *u)
{
    return u ? u->nstates : 0;
}

const char *openui_gb_state_name(const openui_gb *u, int index, int *value)
{
    if (!u || index < 0 || index >= u->nstates || !u->states[index].used)
        return NULL;
    if (value)
        *value = u->states[index].is_text ? 0 : u->states[index].value;
    return u->states[index].name;
}

int openui_gb_active_tab(const openui_gb *u)
{
    return u ? u->tab_active : 0;
}

int openui_gb_tab_count(const openui_gb *u)
{
    return u ? u->tab_groups : 0;
}

size_t openui_gb_packet_count(const openui_gb *u)
{
    return u ? u->packets : 0;
}

size_t openui_gb_bytes_emitted(const openui_gb *u)
{
    return u ? u->bytes : 0;
}

size_t openui_gb_queue_dropped(const openui_gb *u)
{
    return u ? u->dropped : 0;
}

int openui_gb_toggle_count(const openui_gb *u)
{
    return u ? u->ntoggles : 0;
}

int openui_gb_action_count(const openui_gb *u)
{
    return u ? u->nactions : 0;
}

int openui_gb_toggle_info(const openui_gb *u, int state_id,
                          const char **label, const char **state_name,
                          int *value)
{
    int i;

    if (!u)
        return 0;
    for (i = 0; i < u->ntoggles; i++) {
        if (u->toggles[i].used && u->toggles[i].id == state_id) {
            if (label)
                *label = u->toggles[i].label;
            if (state_name)
                *state_name = u->toggles[i].state_name;
            if (value)
                *value = u->toggles[i].value;
            return 1;
        }
    }
    return 0;
}

int openui_gb_action_info(const openui_gb *u, int action_id,
                          const char **label, const char **url,
                          const char **assistant)
{
    static const char *empty = "";
    int i, k;

    if (!u)
        return 0;
    if (url)
        *url = empty;
    if (assistant)
        *assistant = empty;
    for (i = 0; i < u->nactions; i++) {
        if (!u->actions[i].used || u->actions[i].id != action_id)
            continue;
        if (label)
            *label = u->actions[i].label;
        for (k = 0; k < (int)u->actions[i].nsteps; k++) {
            const ogb_step *s = &u->actions[i].steps[k];
            if (s->kind == OGB_EV_OPEN_URL && url)
                *url = s->text;
            if (s->kind == OGB_EV_ASSISTANT && assistant)
                *assistant = s->text;
        }
        return 1;
    }
    return 0;
}
