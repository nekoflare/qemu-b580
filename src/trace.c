// --trace: every access of the driver's, in words, as it happens. It's for
// when a driver does something else than its author thinks. What's the same
// line again (a driver that polls) is counted, not written.
//
// Fields' names are after Linux's (xe/regs/, xe/abi/, i915/display/).
#include "parts.h"
#include <stdio.h>
#include <string.h>

enum { LINE = 700 };

void trace(struct card *c, const char *fmt, ...) {
  if (!c->o.trace && !c->o.guc_log) return;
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
  strcpy(last, line);
  fprintf(stderr, "%12.6f   %s\n", (double)now_ns(c) / 1e9, line);
}

// --------------------------------------------------------------- registers

/**
 * What a register's bits are: "high:low name" is a number, "bit name" is said if it's set, and "bit name/other" says
 * the other if it isn't. A hexadecimal number has an x after the bits.
 */
struct fields {
  u32 at;
  const char *text;
};
static const struct fields FIELDS[] = {
    // What the card is, and the GT.
    {0xd8c, "31:22 architecture, 21:14 release, 5:0 revision"},
    {0x510a0, "31:22 architecture, 21:14 release, 5:0 revision"},
    {0x101010, "31 reset of all, 7 video memory is there"},
    {0x1083a0, "17:8 GiB, 7:1 from GiB"},
    {0xa188, "0 the GT is wanted/the GT isn't wanted, 31:16x mask"},
    {0xa278, "0 render is wanted/render isn't wanted, 31:16x mask"},
    {0xdfc, "0 the GT is awake/the GT may sleep"},
    {0xd84, "0 render is awake/render may sleep"},
    {0xfd0, "0 yours/somebody else's"},
    {0xfd4, "31 writes reach all copies, 12:8 group, 3:0 instance"},
    {0x941c, "0 the whole GT, 3 GuC"},
    {0xc60, "8:0 times 50/3 MHz, 12:9 state"},
    {0xb404, "0 the L2 is being written back"},
    {0xcf7c, "0 now"},
    {0xcf80, "6 all of the GGTT's TLB"},
    {0x14800, "0 compute engines on, 1 slices by CCS_MODE, 31:16x mask"},
    {0x14804, "2:0 slice 0's, 5:3 slice 1's, 31:16x mask"},
    {0x138124, "31 runs, 7:0x command, 15:8x with, 27:16x and"},
    // GuC.
    {0xc000, "0 in reset, 7:1x boot ROM, 15:8x kernel, 18:16 core, 31:30 signature"},
    {0xc050, "0 locked/not locked, 31:12x pages"},
    {0xc340, "0 locked/not locked, 1 with HuC, 31:14 times 16 KiB"},
    {0xc304, "20:16 space (7 WOPCM; 8 GGTT)"},
    {0xc30c, "20:16 space (7 WOPCM; 8 GGTT)"},
    {0xc314, "0 begin/done, 4 GuC's kernel, 9 HuC's, 31:16x mask"},
    // Interrupts.
    {0x190008, "31 on/off, 0 tile 0"},
    {0x190010,
     "31 on, 0 GT 0, 1 GT 1, 16 display, 26 correctable error, 27 nonfatal error, 28 fatal error, 29 GU_MISC"},
    {0x190018, "0 rcs0, 4 ccs0, 5 ccs1, 15 bcs0, 23 bcs8, 24 media GuC, 25 GuC, 31 GSC"},
    {0x19001c, "0 vcs0, 2 vcs2, 31 vecs0, 30 vecs1"},
    {0x190060, "31 valid, 18:16 class, 25:20 instance, 15:0x reasons"},
    {0x190064, "31 valid, 18:16 class, 25:20 instance, 15:0x reasons"},
    {0x44200, "31 on/off, 16 pipe A, 17 pipe B, 18 pipe C, 19 pipe D, 20 port, 21 hotplug, 22 misc"},
    {0x44400, "0 vblank, 1 vsync, 3 plane 1 flipped, 31 underrun"},
    {0x44408, "0 vblank, 1 vsync, 3 plane 1 flipped, 31 underrun"},
    // The display: pipe A's; the others are 0x1000 apart.
    {0x60000, "31:16 total - 1, 15:0 active - 1"},
    {0x60004, "31:16 blank to, 15:0 from"},
    {0x60008, "31:16 sync to, 15:0 from"},
    {0x6000c, "31:16 total - 1, 15:0 active - 1"},
    {0x60010, "31:16 blank to, 15:0 from"},
    {0x60014, "31:16 sync to, 15:0 from"},
    {0x6001c, "31:16 width - 1, 15:0 height - 1"},
    {0x60400, "31 on/off, 30:27 port + 1, 26:24 mode, 22:20 bits, 17 vsync high, 16 hsync high"},
    {0x70008, "31 on/off, 30 it runs"},
    {0x70080, "2:0 mode, 5:3 size, 28 256 lines"},
    {0x70084, "31:12x page"},
    {0x70088, "15:0 x, 31:16 y"},
    {0x70180, "31 on/off, 27:23 format, 20 RGBX, 12:10 tiling, 9 at once, 15 compressed"},
    {0x70188, "11:0 times 64 bytes"},
    {0x7018c, "15:0 x, 31:16 y"},
    {0x70190, "15:0 width - 1, 31:16 height - 1"},
    {0x7019c, "31:12x page"},
};
/** What writing says where that's something else than what's read. */
static const struct fields WRITTEN[] = {
    {0xd8c, "has the GGTT's entries that were written arrive"},
    {0xfd0, "0 given back"},
    {0x1901f8, "has what was written before arrive"},
    {0x1901f0, "GuC is to look for a message"},
};
/** An engine's, by their offset from its base. */
static const struct fields RING_FIELDS[] = {
    {0x30, "20:3 times 8 bytes"},
    {0x34, "20:2 times 4 bytes"},
    {0x3c, "0 valid, 20:12 pages - 1"},
    {0x50, "0 no idle messages, 7 no power down at waits, 12 none at semaphores, 31:16x mask"},
    {0x9c, "8 stop, 9 idle, 31:16x mask"},
    {0xc4, "6:1 MOCS for reads, 13:8 MOCS for writes, 31:16x mask"},
    {0x23c, "20:0 idle for, 31 no switch until it's preempted"},
    {0x244, "0 nothing is restored, 3 no switch at waits, 31:16x mask"},
    {0x29c, "3 no legacy mode, 13 MSI-X, 31:16x mask"},
};
static const char *fields_of(u32 at, bool write) {
  if (write)
    for (u32 i = 0; i < COUNT(WRITTEN); i++)
      if (WRITTEN[i].at == at) return WRITTEN[i].text;
  // xe_pat.c, xe_mocs.c.
  if (at >= 0x4800 && at < 0x4898) return "9 compressed, 7:6 L3's class, 5:4 L3's policy, 3:2 L4's policy, 1:0 coherency";
  if (at >= 0x4000 && at < 0x4040) return "8 whatever PAT says/unless PAT says otherwise, 5:4 L3's policy, 3:2 L4's policy";
  // (The media GT's are the main one's, further up; so are the display's pipes and planes.)
  const u32 media = at >= 0x380000 && at < 0x3c0000 ? at - 0x380000 : at;
  const u32 pipe = at >= 0x60000 && at < 0x74000 && (at & 0xf000) != 0 ? (at & 0xf0fff) : at;
  for (u32 i = 0; i < COUNT(FIELDS); i++)
    if (FIELDS[i].at == at || FIELDS[i].at == media || FIELDS[i].at == pipe) return FIELDS[i].text;
  for (enum engine e = 0; e < ENGINES; e++) {
    if (at < ENGINE[e].base || at >= ENGINE[e].base + 0x800) continue;
    for (u32 i = 0; i < COUNT(RING_FIELDS); i++)
      if (RING_FIELDS[i].at == at - ENGINE[e].base) return RING_FIELDS[i].text;
  }
  return NULL;
}
/** v in words, by a text as above. */
static void describe(char *to, size_t room, const char *text, u32 v) {
  size_t n = 0;
  to[0] = 0;
  while (*text != 0 && n + 60 < room) {
    int high, low = -1, used = 0;
    if (sscanf(text, "%d:%d%n", &high, &low, &used) != 2) {
      used = 0;
      low = -1;
      sscanf(text, "%d%n", &high, &used);
    }
    // (Without a bit: only words.)
    if (used == 0) {
      snprintf(to, room, "%s", text);
      return;
    }
    text += used;
    const bool hex = *text == 'x';
    if (hex) text++;
    while (*text == ' ') text++;
    const int length = (int)strcspn(text, ",");
    const char *between = n == 0 ? "" : ", ";
    if (low >= 0) {
      const u32 f = FIELD(v, high, low);
      n += (size_t)snprintf(to + n, room - n, hex ? "%s%.*s %x" : "%s%.*s %u", between, length, text, f);
    } else {
      const char *other = memchr(text, '/', (size_t)length);
      const bool set = v >> high & 1;
      if (set)
        n += (size_t)snprintf(to + n, room - n, "%s%.*s", between, other != NULL ? (int)(other - text) : length, text);
      else if (other != NULL)
        n += (size_t)snprintf(to + n, room - n, "%s%.*s", between, length - (int)(other + 1 - text), other + 1);
    }
    text += length;
    if (*text == ',') text += 2;
  }
}

void trace_register(struct card *c, bool write, u32 at, u32 v) {
  const struct reg *r = reg_find(c, at);
  char words[400] = "";
  const char *fields = fields_of(at, write);
  // (A dozen registers are there for each engine.)
  const char *whose = "", *of = "";
  for (enum engine e = 0; e < ENGINES; e++)
    if (at >= ENGINE[e].base && at < ENGINE[e].base + 0x800) whose = ENGINE[e].name, of = "'s ";
  if (fields != NULL) describe(words, sizeof words, fields, v);
  trace(c, "%s %s%s%s (%x): %08x%s%s", write ? "writes" : "reads ", whose, of, r != NULL ? r->name : "?", at, v,
        *words ? "  " : "", words);
}

void trace_entry(struct card *c, bool write, u32 page, u64 entry) {
  char where[80] = "nothing is there";
  if (entry & 1)
    snprintf(where, sizeof where, "%s at %llx, PAT %u", entry & 2 ? "video memory" : "the machine's memory",
             (unsigned long long)(entry & 0xffffffffff000ull), FIELD(entry, 53, 52));
  trace(c, "%s the GGTT's entry of %08llx: %016llx  %s", write ? "writes" : "reads ", (unsigned long long)page * PAGE,
        (unsigned long long)entry, where);
}

void trace_config(struct card *c, bool write, u32 at, const u8 *bytes, u32 n) {
  static const struct {
    u32 from, to;
    const char *name;
  } parts[] = {
      {0x00, 0x04, "IDs"},
      {0x04, 0x06, "command"},
      {0x06, 0x08, "status"},
      {0x08, 0x0c, "class"},
      {0x10, 0x18, "BAR 0"},
      {0x18, 0x20, "BAR 2"},
      {0x2c, 0x30, "subsystem"},
      {0x30, 0x34, "option ROM"},
      {0x34, 0x35, "capabilities"},
      {0x3c, 0x3d, "interrupt line"},
      {0x3d, 0x3e, "interrupt pin"},
      {0x70, 0xac, "PCI Express"},
      {0xac, 0xc4, "MSI"},
      {0xd0, 0xd8, "power"},
      {0x200, 0x208, "ATS"},
      {0x400, 0x408, "LTR"},
      {0x420, 0x42c, "resizable BAR"},
  };
  const char *name = "";
  for (u32 i = 0; i < COUNT(parts); i++)
    if (at >= parts[i].from && at < parts[i].to) name = parts[i].name;
  u64 v = 0;
  memcpy(&v, bytes, n < 8 ? n : 8);
  char words[100] = "";
  if (at == 4 && n >= 2) describe(words, sizeof words, "1 memory, 2 bus master, 10 no INTx", (u32)v & 0xffff);
  trace(c, "%s configuration space %x%s%s%s: %0*llx%s%s%s", write ? "writes" : "reads ", at, *name ? " (" : "", name,
        *name ? ")" : "", (int)(n < 8 ? n : 8) * 2, (unsigned long long)v, n > 8 ? "..." : "", *words ? "  " : "",
        words);
}

// ---------------------------------------------------------- messages of GuC

/** xe/abi/guc_actions_abi.h. */
static const struct {
  u16 number;
  const char *name;
} ACTIONS[] = {
    {0x0002, "REQUEST_PREEMPTION"},
    {0x0003, "REQUEST_ENGINE_RESET"},
    {0x0506, "GLOBAL_SCHED_POLICY_CHANGE"},
    {0x0508, "SELF_CFG"},
    {0x0509, "UPDATE_SCHEDULING_POLICIES_KLV"},
    {0x1000, "SCHED_CONTEXT"},
    {0x1001, "SCHED_CONTEXT_MODE_SET"},
    {0x1002, "SCHED_CONTEXT_MODE_DONE"},
    {0x1003, "SCHED_ENGINE_MODE_SET"},
    {0x1004, "SCHED_ENGINE_MODE_DONE"},
    {0x1008, "CONTEXT_RESET_NOTIFICATION"},
    {0x1009, "ENGINE_FAILURE_NOTIFICATION"},
    {0x100b, "UPDATE_CONTEXT_POLICIES"},
    {0x3003, "PC_SLPC_REQUEST"},
    {0x3004, "SETUP_PC_GUCRC"},
    {0x4000, "AUTHENTICATE_HUC"},
    {0x4100, "GET_HWCONFIG"},
    {0x4502, "REGISTER_CONTEXT"},
    {0x4503, "DEREGISTER_CONTEXT"},
    {0x4505, "REGISTER_COMMAND_TRANSPORT_BUFFER"},
    {0x4506, "DEREGISTER_COMMAND_TRANSPORT_BUFFER"},
    {0x4509, "CONTROL_CTB"},
    {0x4600, "DEREGISTER_CONTEXT_DONE"},
    {0x4601, "REGISTER_CONTEXT_MULTI_LRC"},
    {0x5507, "CLIENT_SOFT_RESET"},
    {0x550a, "SET_ENG_UTIL_BUFF"},
    {0x550c, "SET_DEVICE_ENGINE_ACTIVITY_BUFFER"},
    {0x550e, "OPT_IN_FEATURE_KLV"},
    {0x6000, "NOTIFY_MEMORY_CAT_ERROR"},
    {0x6002, "REPORT_PAGE_FAULT_REQ_DESC"},
    {0x6003, "PAGE_FAULT_RES_DESC"},
    {0x7000, "TLB_INVALIDATION"},
    {0x7001, "TLB_INVALIDATION_DONE"},
    {0x7002, "TLB_INVALIDATION_ALL"},
    {0x7003, "PAGE_RECLAMATION"},
    {0x7004, "PAGE_RECLAMATION_DONE"},
    {0x8002, "STATE_CAPTURE_NOTIFICATION"},
    {0x8003, "NOTIFY_FLUSH_LOG_BUFFER_TO_FILE"},
    {0x8004, "NOTIFY_CRASH_DUMP_POSTED"},
    {0x8005, "NOTIFY_EXCEPTION"},
};
void trace_message(struct card *c, who_t guc, bool to_guc, const u32 *words, u32 n) {
  // Bits 30:28 of the first word (xe/abi/guc_messages_abi.h).
  static const char *const kinds[8] = {"asks", "says", "asks", "is busy with", "?", "later", "refuses", "answers"};
  if (n == 0) return;
  const u32 kind = FIELD(words[0], 30, 28);
  const char *name = "?";
  for (u32 i = 0; i < COUNT(ACTIONS); i++)
    if (ACTIONS[i].number == (words[0] & 0xffff)) name = ACTIONS[i].name;
  char all[500];
  int at = 0;
  all[0] = 0;
  // (An answer has no action: 27:0 are its first data, or the error and a hint.)
  for (u32 i = 1; i < n && at < (int)sizeof all - 10; i++)
    at += snprintf(all + at, sizeof all - (size_t)at, " %x", words[i]);
  char who[60];
  snprintf(who, sizeof who, to_guc ? "to %s: the host" : "%s", guc);
  if (kind <= 2)
    trace(c, "%s %s%s: %s (%x)%s%s", who, kinds[kind], kind == 2 ? ", without an answer" : "", name, words[0] & 0xffff,
          *all ? ":" : "", all);
  else if (kind == 6)
    trace(c, "%s refuses: error %x, hint %x%s", who, words[0] & 0xffff, FIELD(words[0], 27, 16), all);
  else
    trace(c, "%s %s: %x%s", who, kinds[kind], words[0] & 0x0fffffff, all);
}

void trace_guc_log(struct card *c, who_t guc, u64 when, u32 what, const u32 values[2]) {
  // (A value it has none for is deadbeee.)
  char all[2][12];
  for (int i = 0; i < 2; i++)
    if (values[i] == 0xdeadbeee) strcpy(all[i], "-");
    else snprintf(all[i], sizeof all[i], "%x", values[i]);
  trace(c, "%s's log, at %llu: event %x: %s %s", guc, (unsigned long long)when, what, all[0], all[1]);
}
