/* tiles.h -- tile slot map for the OpenUI cartridge. */

#ifndef OPENUI_TILES_H
#define OPENUI_TILES_H

#include <stdint.h>

#include "protocol.h"

/* 0 .. 94: printable ASCII 32..126 */
#define TILE_FONT         ((uint8_t)0)
#define TILE_FONT_COUNT   ((uint8_t)95)
/* 95 .. 189: the same glyphs, inverse video */
#define TILE_FONT_INV     ((uint8_t)95)
/* 190 .. 198: bar fill level 0..8, bottom aligned */
#define TILE_FILL         ((uint8_t)190)
#define TILE_FILL_LEVELS  ((uint8_t)9)
/* 199 .. 206: box border pieces */
#define TILE_BOX          ((uint8_t)199)
#define TILE_BOX_TL       ((uint8_t)199)
#define TILE_BOX_T        ((uint8_t)200)
#define TILE_BOX_TR       ((uint8_t)201)
#define TILE_BOX_L        ((uint8_t)202)
#define TILE_BOX_R        ((uint8_t)203)
#define TILE_BOX_BL       ((uint8_t)204)
#define TILE_BOX_B        ((uint8_t)205)
#define TILE_BOX_BR       ((uint8_t)206)
/* 207 .. 215: widget glyphs */
#define TILE_CURSOR       ((uint8_t)207)
#define TILE_CHECK_OFF    ((uint8_t)208)
#define TILE_CHECK_ON     ((uint8_t)209)
#define TILE_ARROW_UP     ((uint8_t)210)
#define TILE_ARROW_DOWN   ((uint8_t)211)
#define TILE_BADGE        ((uint8_t)212)
#define TILE_LINK         ((uint8_t)213)
#define TILE_HATCH        ((uint8_t)214)
#define TILE_BLOCK        ((uint8_t)215)
/* 216 .. 247: sparkline, generated at run time */
#define TILE_SPARK        ((uint8_t)216)
#define TILE_SPARK_COUNT  ((uint8_t)32)
/* 248 .. 249: chart decoration */
#define TILE_GRID         ((uint8_t)248)
#define TILE_BULLET       ((uint8_t)249)

#define TILE_TOTAL        ((uint16_t)250)

/* Font is uploaded with the LCD off; call once from main(). */
void tiles_init(void);

uint8_t tile_of(char ch);
uint8_t tile_of_inv(char ch);

/* The sparkline owns one shared 32-tile bank: the last OP_LINE_CHART on a
 * page wins (a DMG only has 256 tiles in total). */
void tiles_spark_points(const uint8_t *pts, uint8_t count);
void tiles_spark_tile(uint8_t slot, uint8_t *out16);

#endif /* OPENUI_TILES_H */
