// An instruction as text, for what's said of it: as Mesa's gentool writes them, in short.
#include "eu.h"
#include <stdio.h>
#include <string.h>

struct text {
  char *to;
  size_t n, at;
};
__attribute__((format(printf, 2, 3))) static void add(struct text *t, const char *fmt, ...) {
  if (t->at + 1 >= t->n) return;
  va_list args;
  va_start(args, fmt);
  const int n = vsnprintf(t->to + t->at, t->n - t->at, fmt, args);
  va_end(args);
  if (n > 0) t->at += (size_t)n < t->n - t->at ? (size_t)n : t->n - t->at - 1;
}

static const char *type_name(u32 t) {
  static const char *const NAMES[] = {"ub", "uw", "ud", "uq", "b", "w", "d", "q", "?", "hf", "f", "df", "?", "bf"};
  return t == UV ? "uv" : t == V ? "v" : t == VF ? "vf" : t < COUNT(NAMES) ? NAMES[t] : "?";
}
static void name(struct text *t, const struct operand *o) {
  static const char *const KINDS[] = {"null", "a", "acc", "f", "mask", "msg", "s", "sr", "cr", "n", "ip", "tdr", "tm"};
  if (o->file == GRF) add(t, "r%u", o->nr);
  else if (o->nr >> 4 < COUNT(KINDS)) add(t, "%s", KINDS[o->nr >> 4]);
  else add(t, "arf%u", o->nr);
  if (o->file == ARF && o->nr >> 4 != A_NULL && o->nr >> 4 != A_IP) add(t, "%u", o->nr & 15);
}
/** nth: which source; -1: the destination. */
static void operand(struct text *t, const struct operand *o, int nth, u32 sources) {
  const bool source = nth >= 0;
  add(t, " ");
  if (o->file == IMM) {
    if (o->type == D || o->type == W) add(t, "%d", o->type == D ? (i32)o->imm : (int16_t)o->imm);
    else if (o->type == UW) add(t, "%u", (u16)o->imm);
    else add(t, type_size(o->type) == 8 ? "0x%016llx" : type_size(o->type) == 4 || o->type > BAD_TYPE ? "0x%08llx" : "0x%04llx", (unsigned long long)o->imm);
    add(t, ":%s", type_name(o->type));
    return;
  }
  const bool null = o->file == ARF && o->nr >> 4 == A_NULL;
  if (o->negate) add(t, "-");
  if (o->abs) add(t, "(abs)");
  if (o->indirect) add(t, "r[a0.%u%+d]", o->sub, o->add);
  else {
    name(t, o);
    if (null && source) return;
    if (!null) add(t, ".%u", o->sub / type_size(o->type));
  }
  if (!source) add(t, "<%u>", o->hstride);
  else if (o->vstride == VXH) add(t, "<%u,%u>", o->width, o->hstride);
  else if (sources == 3 && nth == 2) add(t, "<%u>", o->vstride);
  else if (sources == 3) add(t, "<%u;%u>", o->vstride, o->hstride);
  else add(t, "<%u;%u,%u>", o->vstride, o->width, o->hstride);
  add(t, ":%s", type_name(o->type));
}
static void waits(struct text *t, const struct wait *w) {
  static const char PIPE[] = {0, 'F', 'I', 'L', 'M', 'A'};
  if (w->distance == 0 && w->mode == T_NONE) return;
  add(t, " {");
  if (w->distance != 0) {
    if (w->pipe != NO_PIPE) add(t, "%c", PIPE[w->pipe]);
    add(t, "@%u%s", w->distance, w->mode != T_NONE ? "," : "");
  }
  if (w->mode != T_NONE) add(t, "$%u%s", w->token, w->mode == T_SET ? "" : w->mode == T_DST ? ".dst" : ".src");
  add(t, "}");
}

void eu_text(const struct inst *i, char *to, size_t n) {
  static const char *const CONDITIONS[16] = {"", "eq", "ne", "gt", "ge", "lt", "le", "?", "ov", "un", "?", "?", "?", "?", "?", "?"};
  static const char *const FUNCTIONS[16] = {"0",   "inv", "log",  "exp",  "sqt",  "rsq",  "sin",  "cos",
                                            "8",   "9",   "pow",  "idiv", "iqot", "irem", "invm", "rsqrtm"};
  static const char *const SYNCS[16] = {[S_NOP] = "nop", [S_ALLRD] = "allrd", [S_ALLWR] = "allwr",
                                        [S_FENCE] = "fence", [S_BAR] = "bar", [S_HOST] = "host"};
  static const char *const UNITS[16] = {"null", "1", "smpl", "gtwy", "hdc2", "render", "urb", "btd",
                                        "rtaccel", "hdc_ro", "hdc0", "pi", "hdc1", "tgm", "slm", "ugm"};
  struct text t = {to, n, 0};
  if (n > 0) to[0] = 0;
  if (i->no_mask && i->predicate == P_NONE) add(&t, "(W) ");
  if (i->predicate != P_NONE)
    add(&t, "(%s%sf%u.%u%s) ", i->no_mask ? "W&" : "", i->inverse ? "~" : "", i->flag >> 1, i->flag & 1,
        i->predicate == P_ANY ? ".any" : i->predicate == P_ALL ? ".all" : "");
  add(&t, "%s", eu_opcode_name(i->op));
  if (i->op == OP_MATH) add(&t, ".%s", FUNCTIONS[i->function]);
  if (i->op == OP_SYNC) add(&t, ".%s", SYNCS[i->function] == NULL ? "?" : SYNCS[i->function]);
  if (i->op == OP_BFN) add(&t, ".0x%02x", i->function);
  if (i->saturate) add(&t, ".sat");
  if (i->form == FORM_SEND) add(&t, ".%s", UNITS[i->function]);
  if (i->form == FORM_DPAS) add(&t, ".%ux%u", i->depth, i->repeat);
  if (i->form == FORM_NOP || i->form == FORM_NONE) return;
  add(&t, " (%u|M%u)", i->lanes, i->first);
  if (i->cond != C_NONE) add(&t, " (%s)f%u.%u", CONDITIONS[i->cond], i->flag >> 1, i->flag & 1);
  if (i->form == FORM_BRANCH) {
    if (i->op == OP_CALL || i->op == OP_CALLA) operand(&t, &i->dst, -1, 0);
    if (i->src[0].file != IMM) operand(&t, &i->src[0], 0, 1);
    else {
      add(&t, " jip:%+d", i->jip);
      if (i->sources == 2) add(&t, " uip:%+d", i->uip);
    }
  } else if (i->form == FORM_SEND) {
    for (int k = -1; k < 2; k++) {
      add(&t, " ");
      name(&t, k < 0 ? &i->dst : &i->src[k]);
    }
    add(&t, ":%u", i->second_length);
    if (i->extended_in_a0) add(&t, " a0.%u", i->extended_from / 4);
    else add(&t, " 0x%08x", i->extended | (u32)i->second_length << 6);
    if (i->descriptor_in_a0) add(&t, " a0.0");
    else add(&t, " 0x%08x", i->descriptor);
    if (i->ends) add(&t, " {EOT}");
  } else {
    if (i->op != OP_SYNC) operand(&t, &i->dst, -1, 0);
    for (u32 k = 0; k < i->sources; k++) operand(&t, &i->src[k], (int)k, i->sources);
  }
  waits(&t, &i->wait);
}
