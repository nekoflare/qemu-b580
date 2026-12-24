// What's of the card as a whole: which one it is, its memory, its errors.
#include "b580.h"

void whole_new(struct card *c) {
  // Graphics 20.01 A0, media 13.01 A1, display 14.01 B0.
  reg(c, 0xd8c, "GMD_ID", 20u << 22 | 1 << 14, ONES)->domain = ALWAYS;
  reg(c, 0x380d8c, "GMD_ID (media)", 13u << 22 | 1 << 14 | 1, 0);
  reg(c, 0x510a0, "GMD_ID (display)", 14u << 22 | 1 << 14 | 4, 0);
  reg(c, 0x1083a0, "SG_TILE_ADDR_RANGE", (u32)(VRAM / GIB) << 8, 0);
}
