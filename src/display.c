// The display. (To be written: all of this is a stand-in.)
#include "parts.h"

void display_new(struct card *c) {}
void display_reset(struct card *c) {}
const u32 *display_picture(struct card *c, u32 *width, u32 *height) { return NULL; }
const char *display_status(struct card *c) { return "there is no display yet"; }
const char *display_uses(struct card *c, u32 page) { return NULL; }
