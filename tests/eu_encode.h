// An instruction as its 16 bytes: the other way round than eu_decode() does
// it, for tests that make programs of their own.
#pragma once
#include "../src/eu.h"
#include <string.h>

static void eu_field(u64 w[2], u32 high, u32 low, u64 v) {
  const u32 n = high - low + 1;
  w[low / 64] |= (v & (n == 64 ? ~0ull : (1ull << n) - 1)) << (low % 64);
}
static u64 eu_stride(u32 v) { return v == 0 ? 0 : (u64)__builtin_ctz(v) + 1; }
static u64 eu_fourteen(const struct operand *o) {
  if (o->indirect) return (u64)(o->sub & 15) << 10 | ((u64)(o->add >> 1) & 0x3ff);
  return (o->file == GRF) | (u64)(o->sub >> 1) << 1 | (u64)o->nr << 6;
}
static u64 eu_byte(const struct operand *o) { return o->indirect ? o->add & 1 : o->sub & 1; }
static u64 eu_long_type(u32 t) { return t == UV ? 0 : t == V ? 4 : t == VF ? 8 : t; }
static u64 eu_short_type(u32 t) { return t == HF ? 1 : t == F ? 2 : t == DF ? 3 : t == BF ? 5 : t; }
/** Rows of three-source instructions: 0, 1, 4 or 8. */
static u64 eu_row(u32 v) { return v == 0 ? 0 : v == 1 ? 1 : v == 4 ? 2 : 3; }

static void eu_encode(const struct inst *i, u32 *words) {
  u64 w[2] = {0};
#define PUT_(high, low, v) eu_field(w, high, low, (u64)(v))
  const struct operand *const d = &i->dst, *const s = i->src;
  PUT_(6, 0, i->op);
  PUT_(20, 18, __builtin_ctz(i->lanes == 0 ? 1 : i->lanes));
  PUT_(23, 21, i->flag);
  PUT_(25, 24, i->first / 8);
  PUT_(27, 26, i->predicate);
  PUT_(28, 28, i->inverse);
  PUT_(31, 31, i->no_mask);
  PUT_(32, 32, i->atomic);
  switch (i->form) {
  case FORM_ONE:
  case FORM_TWO:
    PUT_(34, 34, i->saturate);
    PUT_(63, 50, eu_fourteen(d));
    PUT_(33, 33, eu_byte(d));
    PUT_(35, 35, d->indirect);
    PUT_(39, 36, d->type);
    PUT_(49, 48, eu_stride(d->hstride));
    PUT_(43, 40, eu_long_type(s[0].type));
    PUT_(95, 92, i->op == OP_MATH || i->op == OP_SYNC ? i->function : i->cond);
    if (s[0].file == IMM) {
      PUT_(46, 46, 1);
      PUT_(127, 96, s[0].imm);
      if (type_size(s[0].type) == 8) PUT_(95, 64, s[0].imm >> 32);
    } else {
      PUT_(79, 66, eu_fourteen(&s[0]));
      PUT_(87, 87, eu_byte(&s[0]));
      PUT_(80, 80, s[0].indirect);
      PUT_(44, 44, s[0].abs);
      PUT_(45, 45, s[0].negate);
      PUT_(65, 64, eu_stride(s[0].hstride));
      PUT_(83, 81, __builtin_ctz(s[0].width == 0 ? 1 : s[0].width));
      PUT_(86, 84, s[0].vstride == VXH ? 7 : eu_stride(s[0].vstride));
    }
    if (i->form == FORM_ONE) break;
    PUT_(91, 88, eu_long_type(s[1].type));
    if (s[1].file == IMM) {
      PUT_(47, 47, 1);
      PUT_(127, 96, s[1].imm);
      break;
    }
    PUT_(111, 98, eu_fourteen(&s[1]));
    PUT_(112, 112, s[1].indirect);
    PUT_(120, 120, s[1].abs);
    PUT_(121, 121, s[1].negate);
    PUT_(97, 96, eu_stride(s[1].hstride));
    PUT_(115, 113, __builtin_ctz(s[1].width == 0 ? 1 : s[1].width));
    PUT_(118, 116, s[1].vstride == VXH ? 7 : eu_stride(s[1].vstride));
    break;
  case FORM_THREE:
    PUT_(34, 34, i->saturate);
    PUT_(39, 39, type_float(d->type));
    PUT_(63, 50, eu_fourteen(d));
    PUT_(38, 36, eu_short_type(d->type));
    PUT_(48, 48, d->hstride - 1);
    PUT_(42, 40, eu_short_type(s[0].type));
    PUT_(90, 88, eu_short_type(s[1].type));
    PUT_(82, 80, eu_short_type(s[2].type));
    if (s[0].file == IMM) {
      PUT_(46, 46, 1);
      PUT_(79, 64, s[0].imm);
    } else {
      PUT_(79, 66, eu_fourteen(&s[0]));
      PUT_(43, 43, eu_row(s[0].vstride) >> 1);
      PUT_(35, 35, eu_row(s[0].vstride));
      PUT_(65, 64, eu_stride(s[0].hstride));
    }
    PUT_(111, 98, eu_fourteen(&s[1]));
    PUT_(91, 91, eu_row(s[1].vstride) >> 1);
    PUT_(83, 83, eu_row(s[1].vstride));
    PUT_(97, 96, eu_stride(s[1].hstride));
    if (s[2].file == IMM) {
      PUT_(47, 47, 1);
      PUT_(127, 112, s[2].imm);
    } else {
      PUT_(127, 114, eu_fourteen(&s[2]));
      PUT_(113, 112, eu_stride(s[2].vstride));
    }
    if (i->op == OP_BFN) {
      PUT_(45, 44, i->cond == C_Z ? 1 : i->cond == C_G ? 2 : i->cond == C_L ? 3 : 0);
      PUT_(95, 92, i->function >> 4);
      PUT_(87, 84, i->function);
      break;
    }
    PUT_(95, 92, i->cond);
    PUT_(44, 44, s[0].abs);
    PUT_(45, 45, s[0].negate);
    PUT_(86, 86, s[1].abs);
    PUT_(87, 87, s[1].negate);
    PUT_(84, 84, s[2].abs);
    PUT_(85, 85, s[2].negate);
    break;
  case FORM_BRANCH:
    PUT_(33, 33, i->branch_control);
    PUT_(46, 46, 1);
    PUT_(127, 96, (u32)i->jip);
    if (i->sources == 2) PUT_(95, 64, (u32)i->uip);
    break;
  case FORM_SEND: {
    PUT_(34, 34, i->ends);
    PUT_(95, 92, i->function);
    PUT_(63, 56, d->nr);
    PUT_(50, 50, d->file == GRF);
    PUT_(79, 72, s[0].nr);
    PUT_(66, 66, s[0].file == GRF);
    PUT_(111, 104, s[1].nr);
    PUT_(98, 98, s[1].file == GRF);
    const u32 e = i->descriptor, x = i->extended;
    PUT_(123, 122, e >> 30);
    PUT_(71, 67, e >> 25);
    PUT_(55, 51, e >> 20);
    PUT_(121, 113, e >> 11);
    PUT_(91, 81, e);
    PUT_(103, 99, i->second_length);
    if (i->extended_in_a0) {
      PUT_(49, 49, 1);
      PUT_(42, 40, i->extended_from / 4);
      PUT_(127, 124, i->extra >> 28);
      PUT_(97, 96, i->extra >> 26);
      PUT_(65, 64, i->extra >> 24);
      PUT_(47, 43, i->extra >> 19);
      PUT_(39, 36, i->extra >> 12);
      break;
    }
    PUT_(127, 124, x >> 28);
    PUT_(97, 96, x >> 26);
    PUT_(65, 64, x >> 24);
    PUT_(47, 35, x >> 11);
    break;
  }
  default: break;
  }
#undef PUT_
  memcpy(words, w, 16);
}
