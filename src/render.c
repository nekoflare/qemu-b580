// 3D and compute. (To be written: all of this is a stand-in.)
#include "parts.h"

const u32 RENDER_STATE_BYTES = 0;
void render_new(struct card *c) {}
void render_reset(struct card *c) {}
enum result render_command(struct card *c, const struct job *j, const u32 *words, u32 n) { return DONE; }
void render_flush(struct card *c, const struct job *j, u32 flags0, u32 flags1) {}
void render_save(struct card *c, enum engine e, void *to) {}
void render_load(struct card *c, enum engine e, const void *from) {}
