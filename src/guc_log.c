// GuC's log: the buffer its parameters name (GUC_CTL_LOG_PARAMS), whose first
// page has a state for each of its three parts (abi/guc_log_abi.h: events, a
// crash's dump, what it captures of a hang). What GuC writes in them is its
// own, and nobody here knows it: they stay empty, so that what reads them
// finds nothing wrong, only nothing. Nor does it capture registers when an
// engine is reset (STATE_CAPTURE_NOTIFICATION is never sent): Linux then
// has no GuC capture in its devcoredump, which is all.
#include "guc.h"
#include <string.h>

void log_start(struct uc *u) {
  if (u->log_at == 0) return;
  const u32 log = u->log_flags;
  const u32 unit = log & BIT(3) ? MIB : 4 * KIB, capture_unit = log & BIT(2) ? MIB : 4 * KIB;
  // In the order of enum guc_log_type: events, crash, capture.
  const u32 sizes[3] = {(FIELD(log, 9, 6) + 1) * unit, (FIELD(log, 5, 4) + 1) * unit, (FIELD(log, 11, 10) + 1) * capture_unit};
  u32 state[3][9];
  memset(state, 0, sizeof state);
  for (int i = 0; i < 3; i++) state[i][4] = sizes[i];
  ggtt_write(u->c, u->log_at, state, sizeof state, uc_name(u));
}
void log_event(struct uc *u, const char *what) {}
