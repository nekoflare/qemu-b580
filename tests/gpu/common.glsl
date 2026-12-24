// What src/gpu.h says, for the shaders of tests/gpu.c, which stand in for the
// translator's. (tests/gpu/make.sh makes words of them.)
#extension GL_EXT_buffer_reference2 : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require
#extension GL_EXT_scalar_block_layout : require
layout(buffer_reference, std430, buffer_reference_align = 4) buffer Words { uint w[]; };
layout(buffer_reference, std430, buffer_reference_align = 8) readonly buffer Rows { uint64_t e[512]; };
struct Region { uint region, unused; uint64_t pages, to, marks; };
layout(buffer_reference, std430, buffer_reference_align = 32) readonly buffer Table { Region r[]; };
struct Start { uint lanes, dispatch_mask, vector_mask, number; };
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer Starts { Start s[]; };
struct Left {
  uint ip, why; uint64_t address; uint more, ran, left, barriers;
  uint at[32], flags[4], address_register[8], unused[8];
};
layout(buffer_reference, scalar, buffer_reference_align = 16) buffer Lefts { Left l[]; };
layout(push_constant, scalar) uniform Push {
  uint64_t table; uint regions, threads, first, budget;
  uint64_t starts, given[4], hows, lefts, registers, slm, surfaces, bindless, binding_table, general, instructions;
} p;
// (The runtime's stand-in for a translator sets these: threads of a group, and registers that are given.)
layout(local_size_x_id = 0) in;
layout(constant_id = 0) const uint GROUP = 1;
layout(constant_id = 1) const uint PLACE = 0;
layout(constant_id = 2) const uint ALL = 0;

const uint THERE = 1, WRITES = 2;
const uint ENDED = 1, STOPPED = 2, AGAIN = 4;
uint64_t where(uint64_t va, bool write) {
  va &= 0xfffffffffffful;
  uint region = uint(va >> 21) + 1, at = (region * 0x9e3779b1u) >> 12;
  for (uint n = 0; n < 4; n++, at++) {
    Region r = Table(p.table).r[at & p.regions];
    if (r.region == 0) return 0;
    if (r.region != region) continue;
    uint page = uint(va >> 12) & 511;
    uint64_t e = r.pages == 0 ? r.to : Rows(r.pages).e[page];
    if ((e & THERE) == 0 || (write && (e & WRITES) == 0)) return 0;
    if (write) Words(r.marks).w[page] = 1;
    return (e & ~4095ul) + (r.pages == 0 ? va & 0x1fffff : va & 4095);
  }
  return 0;
}
uint thread() { return (gl_WorkGroupID.x + p.first) * GROUP + gl_LocalInvocationIndex; }
// Word w of a register it begins with: r0 is its own, then PLACE of its place's, then ALL.
uint given(uint t, uint r, uint w) {
  if (r == 0) return Words(p.given[0]).w[t * 16 + w];
  if (r <= PLACE) return Words(p.given[1]).w[(gl_LocalInvocationIndex * PLACE + r - 1) * 16 + w];
  return Words(p.given[2]).w[(r - 1 - PLACE) * 16 + w];
}
