// --trace: every access of the driver's, in words, as it happens. It's for
// when a driver does something else than its author thinks. What's the same
// line again (a driver that polls) is counted, not written.
#include "b580.h"
#include <stdio.h>
#include <string.h>

enum { LINE = 600 };

void trace(struct card *c, const char *fmt, ...) {
  if (!c->o.trace) return;
  static char last[LINE];
  static u64 again;
  char line[LINE];
  va_list args;
  va_start(args, fmt);
  vsnprintf(line, sizeof line, fmt, args);
  va_end(args);
  if (strcmp(line, last) == 0) {
    again++;
    return;
  }
  if (again > 0) fprintf(stderr, "             (%llu times more)\n", (unsigned long long)again);
  again = 0;
  memcpy(last, line, sizeof last);
  fprintf(stderr, "%12.6f   %s\n", (double)now_ns(c) / 1e9, line);
}

void trace_register(struct card *c, bool write, u32 at, u32 v) {
  const struct reg *r = reg_find(c, at);
  trace(c, "%s %s (%x): %08x", write ? "writes" : "reads ", r != NULL ? r->name : "?", at, v);
}

void trace_entry(struct card *c, bool write, u32 page, u64 entry) {
  char where[60] = "nothing there";
  if (entry & 1)
    snprintf(where, sizeof where, "%s at %llx", entry & 2 ? "video memory" : "the machine's memory",
             (unsigned long long)(entry & 0xffffffffff000ull));
  trace(c, "%s the GGTT's entry for %08llx: %016llx, %s", write ? "writes" : "reads ", (unsigned long long)page * PAGE,
        (unsigned long long)entry, where);
}

void trace_config(struct card *c, bool write, u32 at, const u8 *bytes, u32 n) {
  static const struct {
    u32 from, to;
    const char *name;
  } parts[] = {
      {0x00, 0x04, "IDs"},           {0x04, 0x06, "command"},      {0x06, 0x08, "status"},      {0x08, 0x0c, "class"},
      {0x10, 0x18, "BAR 0"},         {0x18, 0x20, "BAR 2"},        {0x2c, 0x30, "subsystem"},   {0x30, 0x34, "option ROM"},
      {0x34, 0x35, "capabilities"},  {0x70, 0xac, "PCI Express"},  {0xac, 0xc4, "MSI"},         {0xd0, 0xd8, "power"},
      {0x200, 0x208, "ATS"},         {0x400, 0x408, "LTR"},        {0x420, 0x42c, "resizable BAR"},
  };
  const char *name = "";
  for (u32 i = 0; i < COUNT(parts); i++)
    if (at >= parts[i].from && at < parts[i].to) name = parts[i].name;
  u64 v = 0;
  memcpy(&v, bytes, n < 8 ? n : 8);
  trace(c, "%s configuration space %x%s%s%s: %0*llx%s", write ? "writes" : "reads ", at, *name ? " (" : "", name, *name ? ")" : "",
        (int)(n < 8 ? n : 8) * 2, (unsigned long long)v, n > 8 ? "..." : "");
}

void trace_message(struct card *c, bool to_guc, const u32 *words, u32 n) {
  char all[200];
  int at = 0;
  for (u32 i = 0; i < n && at < (int)sizeof all - 10; i++) at += snprintf(all + at, sizeof all - (size_t)at, " %08x", words[i]);
  all[at] = 0;
  trace(c, "%s%s", to_guc ? "to GuC:  " : "from GuC:", all);
}
