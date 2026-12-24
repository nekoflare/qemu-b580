// The engines. (To be written: all of this is a stand-in.)
#include "parts.h"

void engines_new(struct card *c) {}
void engines_reset(struct card *c) {}
void engine_run(struct card *c, enum engine e, u64 descriptor) {}
void engine_look(struct card *c, enum engine e) {}
void engine_take_off(struct card *c, enum engine e) {}
void engine_kill(struct card *c, enum engine e) {}
u64 engine_running(struct card *c, enum engine e) { return 0; }
