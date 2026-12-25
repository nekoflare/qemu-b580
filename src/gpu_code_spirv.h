// SPIR-V, made word by word: what gpu_code*.c write with. The numbers are the
// specification's (Khronos' spirv.h has the same names with Spv before them).
#pragma once
#include "b580.h"

enum spv_op {
  OpUndef = 1, OpExtension = 10, OpExtInstImport, OpExtInst, OpMemoryModel = 14, OpEntryPoint, OpExecutionMode, OpCapability,
  OpTypeVoid = 19, OpTypeBool, OpTypeInt, OpTypeFloat, OpTypeVector, OpTypeArray = 28, OpTypeRuntimeArray, OpTypeStruct,
  OpTypePointer = 32, OpTypeFunction, OpConstantTrue = 41, OpConstantFalse, OpConstant, OpConstantComposite, OpConstantNull = 46,
  OpFunction = 54, OpFunctionParameter, OpFunctionEnd, OpFunctionCall, OpVariable = 59, OpLoad = 61, OpStore, OpAccessChain = 65,
  OpDecorate = 71, OpMemberDecorate, OpVectorShuffle = 79, OpCompositeConstruct, OpCompositeExtract,
  OpConvertFToU = 109, OpConvertFToS, OpConvertSToF, OpConvertUToF, OpUConvert, OpSConvert, OpFConvert, OpConvertUToPtr = 120,
  OpBitcast = 124, OpIAdd = 128, OpFAdd, OpISub, OpFSub, OpIMul, OpFMul, OpUDiv, OpSDiv, OpFDiv, OpUMod,
  OpUMulExtended = 151, OpSMulExtended, OpIsNan = 156, OpIsInf, OpLogicalEqual = 164, OpLogicalNotEqual, OpLogicalOr, OpLogicalAnd, OpLogicalNot, OpSelect,
  OpIEqual, OpINotEqual, OpUGreaterThan, OpSGreaterThan, OpUGreaterThanEqual, OpSGreaterThanEqual, OpULessThan, OpSLessThan,
  OpULessThanEqual, OpSLessThanEqual, OpFOrdEqual, OpFUnordNotEqual = 183, OpFOrdLessThan, OpFOrdGreaterThan = 186,
  OpFOrdLessThanEqual = 188, OpFOrdGreaterThanEqual = 190,
  OpShiftRightLogical = 194, OpShiftRightArithmetic, OpShiftLeftLogical, OpBitwiseOr, OpBitwiseXor, OpBitwiseAnd, OpNot,
  OpBitFieldInsert, OpBitFieldSExtract, OpBitFieldUExtract, OpBitReverse, OpBitCount,
  OpControlBarrier = 224, OpMemoryBarrier, OpAtomicLoad = 227, OpAtomicStore, OpAtomicExchange, OpAtomicCompareExchange,
  OpAtomicIAdd = 234, OpAtomicISub, OpAtomicSMin, OpAtomicUMin, OpAtomicSMax, OpAtomicUMax, OpAtomicAnd, OpAtomicOr, OpAtomicXor,
  OpPhi = 245, OpLoopMerge, OpSelectionMerge, OpLabel, OpBranch, OpBranchConditional, OpSwitch, OpReturn = 253, OpReturnValue, OpUnreachable,
  OpGroupNonUniformAll = 334, OpGroupNonUniformAny, OpGroupNonUniformBroadcast = 337, OpGroupNonUniformBallot = 339,
  OpGroupNonUniformShuffle = 345, OpFmaKHR = 4427, OpAtomicFMinEXT = 5614, OpAtomicFMaxEXT, OpAtomicFAddEXT = 6035,
};
/** GLSL.std.450's. */
enum spv_glsl {
  GlRoundEven = 2, GlTrunc, GlFAbs, GlFloor = 8, GlCeil, GlSin = 13, GlCos, GlExp2 = 29, GlLog2, GlSqrt, GlInverseSqrt,
  GlUMin = 38, GlSMin, GlUMax = 41, GlSMax, GlFma = 50, GlFindILsb = 73, GlFindUMsb = 75,
};
enum spv_capability {
  CanShader = 1, CanFloat16 = 9, CanFloat64, CanInt64, CanInt64Atomics, CanInt16 = 22, CanInt8 = 39,
  CanSubgroups = 61, CanSubgroupVote, CanSubgroupArithmetic, CanSubgroupBallot, CanSubgroupShuffle,
  CanStorage16 = 4433, CanStorage8 = 4448, CanDenormPreserve = 4464, CanDenormFlushToZero, CanSignedZeroInfNanPreserve,
  CanRoundingModeRTE, CanRoundingModeRTZ, CanPhysicalAddresses = 5347, CanAtomicFloatMinMax = 5612, CanFma = 6030, CanAtomicFloatAdd = 6033,
};
enum spv_mode { ModeLocalSize = 17, ModeDenormPreserve = 4459, ModeDenormFlushToZero, ModeSignedZeroInfNanPreserve, ModeRoundingModeRTE, ModeRoundingModeRTZ };
enum spv_mark { MarkBlock = 2, MarkArrayStride = 6, MarkBuiltIn = 11, MarkNonWritable = 24, MarkOffset = 35, MarkNoContraction = 42 };
enum spv_storage { InInput = 1, InWorkgroup = 4, InPrivate = 6, InFunction, InPushConstant = 9, InPhysical = 5349 };
enum spv_builtin { WorkgroupId = 26, LocalInvocationIndex = 29, SubgroupId = 40, SubgroupLocalInvocationId };

/** Sections, in the order they're written in; types, constants and what's global are one. FUNCTIONS: all but main(); LOCALS: its variables;
 *  START: what it begins with. */
enum spv_part { CAPABILITIES, EXTENSIONS, IMPORTS, MODEL, ENTRY, MODES, MARKS, GLOBALS, FUNCTIONS, LOCALS, START, BODY, PARTS };
struct words {
  u32 *at;
  u32 n, room;
};
/** Types there's a short name for. */
enum spv_type { NO_TYPE, VOID_, BOOL_, U8_, U16_, U32_, U64_, F16_, F32_, F64_, V2_, V3_, V4_, TYPES_ };
struct spirv {
  struct words part[PARTS];
  /** The next result's number. */
  u32 ids;
  u32 types[TYPES_], glsl;
  /** Types and constants there are, by their words: where in GLOBALS + 1. */
  u32 *seen;
  u32 seen_n, seen_room;
  /** Results that are constants, by their number: 1: of 32 bits, 2: a bool. */
  struct known {
    u32 is, v;
  } *known;
  u32 known_room;
  /**
   * 0, or a u32 that's all ones, which the driver can't know: what's turned around is so by xor then. Mesa's compiler for Intel's GPUs (brw,
   * as of 26.3) puts "not" of a register into the instruction that uses the result, as a minus of that one's source, also where the
   * register was written to in between, and so gives something else.
   */
  u32 ones;
  /** Variables the entry point has to list. */
  struct words interface;
};
void spv_new(struct spirv *s);
void spv_free(struct spirv *s);
/** The whole module, by malloc(). `main` is the entry point's function. */
u32 *spv_whole(struct spirv *s, u32 main, u32 *count);

void spv_put(struct spirv *s, enum spv_part part, u32 op, const u32 *words, u32 n);
/** One that has a result, at the end of the body. */
u32 spv_make(struct spirv *s, u32 op, u32 type, const u32 *words, u32 n);
/** A type or a constant, once. */
u32 spv_once(struct spirv *s, u32 op, u32 type, const u32 *words, u32 n);
#define PUT(s, part, op, ...) spv_put(s, part, op, (const u32[]){__VA_ARGS__}, sizeof((const u32[]){__VA_ARGS__}) / 4)
#define DO(s, op, ...) PUT(s, BODY, op, __VA_ARGS__)
#define MAKE(s, op, type, ...) spv_make(s, op, type, (const u32[]){__VA_ARGS__}, sizeof((const u32[]){__VA_ARGS__}) / 4)
#define ONCE(s, op, type, ...) spv_once(s, op, type, (const u32[]){__VA_ARGS__}, sizeof((const u32[]){__VA_ARGS__}) / 4)

void spv_capability(struct spirv *s, u32 capability);
void spv_extension(struct spirv *s, const char *name);
u32 spv_type(struct spirv *s, enum spv_type t);
u32 spv_pointer(struct spirv *s, enum spv_storage storage, u32 type);
u32 spv_array(struct spirv *s, u32 type, u32 n, u32 stride);
/** Members' offsets, if it's a Block. */
u32 spv_struct(struct spirv *s, const u32 *types, const u32 *offsets, u32 n);
/** One of main()'s; one of a storage class of its own. */
u32 spv_local(struct spirv *s, u32 type);
/** With a constant it has at first. */
u32 spv_local_of(struct spirv *s, u32 type, u32 value);
u32 spv_global(struct spirv *s, enum spv_storage storage, u32 type);
u32 spv_builtin(struct spirv *s, enum spv_builtin b, u32 type);
u32 spv_undef(struct spirv *s, u32 type);

u32 spv_u32(struct spirv *s, u32 v);
u32 spv_u64(struct spirv *s, u64 v);
u32 spv_f32(struct spirv *s, float v);
u32 spv_f64(struct spirv *s, double v);
u32 spv_bool(struct spirv *s, bool v);
bool spv_known(const struct spirv *s, u32 id, u32 *v);

// 32 bits, what's constant being worked out here. Shifts are by less than 32.
u32 spv_add(struct spirv *s, u32 a, u32 b);
u32 spv_sub(struct spirv *s, u32 a, u32 b);
u32 spv_mul(struct spirv *s, u32 a, u32 b);
u32 spv_and(struct spirv *s, u32 a, u32 b);
u32 spv_or(struct spirv *s, u32 a, u32 b);
u32 spv_xor(struct spirv *s, u32 a, u32 b);
u32 spv_not(struct spirv *s, u32 a);
u32 spv_shl(struct spirv *s, u32 a, u32 b);
u32 spv_shr(struct spirv *s, u32 a, u32 b);
u32 spv_sar(struct spirv *s, u32 a, u32 b);
/** All 64 bits of a product, in two halves; sign: of numbers with one. */
void spv_mul_whole(struct spirv *s, u32 a, u32 b, bool sign, u32 half[2]);
/** Of any two u32, by one of OpIEqual to OpSLessThanEqual. */
u32 spv_compare(struct spirv *s, u32 op, u32 a, u32 b);
u32 spv_both(struct spirv *s, u32 a, u32 b);
u32 spv_either(struct spirv *s, u32 a, u32 b);
u32 spv_never(struct spirv *s, u32 a);
/** c ? a : b, of any type. */
u32 spv_select(struct spirv *s, u32 type, u32 c, u32 a, u32 b);
u32 spv_glsl1(struct spirv *s, u32 type, enum spv_glsl f, u32 a);
u32 spv_glsl2(struct spirv *s, u32 type, enum spv_glsl f, u32 a, u32 b);

u32 spv_load(struct spirv *s, u32 type, u32 variable);
void spv_store(struct spirv *s, u32 variable, u32 value);
/** By an address of 64 bits; align: in bytes. */
u32 spv_peek(struct spirv *s, u32 type, u32 address, u32 align);
void spv_poke(struct spirv *s, u32 type, u32 address, u32 value, u32 align);

u32 spv_label(struct spirv *s);
void spv_at(struct spirv *s, u32 label);
void spv_goto(struct spirv *s, u32 label);
/** To one of two labels, by a bool; both ways lead to merge, if they don't leave a loop. */
void spv_fork(struct spirv *s, u32 c, u32 yes, u32 no, u32 merge);
/** What's made from here on is another function than main(), which goes on after spv_function_end(). kinds: of what it's given, whose
 *  numbers come to `given`. */
u32 spv_function(struct spirv *s, u32 type, const u32 *kinds, u32 *given, u32 n);
void spv_function_end(struct spirv *s);
/** What's made from here on is where main() begins, so that all of it may use it (no labels there); and, called again, no more. */
void spv_at_start(struct spirv *s);
/** if (c) { ... } : what spv_if() gives is for spv_fi(). */
u32 spv_if(struct spirv *s, u32 c);
void spv_fi(struct spirv *s, u32 merge);
/** for (n = 0; n < count; n++) { ... } */
struct spv_for {
  u32 counter, n, header, more, merge;
};
struct spv_for spv_for(struct spirv *s, u32 count);
void spv_rof(struct spirv *s, const struct spv_for *f);
