#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wren_aot_a64.h"
#include "wren_aot.h"
#include "wren_vm.h"
#include "wren_aot_layout.h"

// The machine code works on NaN-tagged values. A wren_aot built without NaN
// tagging still compiles, but this backend then refuses every function.
#if WREN_NAN_TAGGING

// Registers ----------------------------------------------------------------------
//
// AAPCS64: X0-X7 carry arguments and results, X8-X18 are scratch (X16 and
// X17 may be clobbered by linker veneers at a call, X18 is the platform
// register and never touched), X19-X28 are callee-saved, X29 is the frame
// pointer and X30 the link register.
//
// Native code pins the values it uses everywhere in X19-X26. Every other
// register is scratch and never holds anything across a call: X0-X7 for
// values and arguments, X15 for QNAN in the Num fast paths, X16 for constants
// that don't fit an instruction, and X17 for memory offsets that don't fit
// one (only mem() and addImm() use X17).

enum
{
  X0 = 0, X1, X2, X3, X4, X5, X6, X7, X8, X9, X10, X11, X12,
  X15 = 15, X16 = 16, X17 = 17,
  X19 = 19, X20, X21, X22, X23, X24, X25, X26,
  FP = 29, LR = 30,
  SP = 31,    // As a base register or ADD/SUB immediate operand.
  XZR = 31    // Elsewhere.
};

#define VM         X19
#define FIBER      X20
#define FRAME      X21
#define STACK      X22    // The frame's stack start.
#define CODE       X23    // The function's bytecode.
#define CONSTANTS  X24
#define UPVALUES   X25    // &closure->upvalues[0].
#define FN         X26

#define QNAN_REG   X15

// D registers for the Num fast paths.
enum { D0 = 0, D1 = 1 };

// Condition codes.
enum
{
  COND_EQ = 0x0, COND_NE = 0x1, COND_HS = 0x2, COND_LO = 0x3,
  COND_MI = 0x4, COND_PL = 0x5, COND_HI = 0x8, COND_LS = 0x9,
  COND_GE = 0xA, COND_LT = 0xB, COND_GT = 0xC, COND_LE = 0xD
};

static int invert(int cond) { return cond ^ 1; }

// The frame: X29 and X30, then X19-X26, 80 bytes. Nothing else lives in it:
// helpers take at most six arguments, so no call passes any on the stack.
#define FRAME_SIZE 80

void aotA64WriteLayoutCheck(AotBuffer* out, const char* table)
{
  aotWriteLayoutCheck(out,
    "defined(__aarch64__) && !defined(__ILP32__) && !defined(_WIN32) && "
    "!defined(__APPLE__)",
    "AArch64 Linux", table);
}

// Encoder ----------------------------------------------------------------------------

typedef enum
{
  FIX_B26,      // B: imm26 at bits 0-25.
  FIX_IMM19     // B.cond, CBZ, CBNZ: imm19 at bits 5-23.
} FixKind;

typedef struct
{
  uint32_t position;  // Of the branch instruction.
  int target;         // Bytecode offset.
  FixKind kind;
} Fixup;

typedef struct
{
  AotObject* object;
  AotBytes* code;
  const WirFunction* function;
  // What to specialize with (milestone 9f); never NULL here.
  const AotMachineOptions* options;

  int* labels;        // Code position of each bytecode offset, or -1.
  Fixup* fixups;
  int fixupCount;
  int fixupCapacity;

  // Positions of the shared exits.
  uint32_t interpretExit;   // Returns WREN_AOT_INTERPRET.
  uint32_t epilogue;        // Returns W0.
  uint32_t errorExit;       // Returns WREN_AOT_ERROR.

  // In an inline body: whether X10 still holds the callee's fn (until the
  // body's first call; nothing else in a body uses X10).
  bool calleeFnLive;

  const char* error;
} A64;

static uint32_t here(A64* a) { return (uint32_t)a->code->length; }
static void emit(A64* a, uint32_t inst) { aotBytesU32(a->code, inst); }

static uint32_t instAt(A64* a, uint32_t position)
{
  const uint8_t* b = a->code->data + position;
  return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) |
         ((uint32_t)b[3] << 24);
}

// Moves and arithmetic ---------------------------------------------------------------

// rd = value, in as few MOVZ/MOVN/MOVK as the halfwords allow.
static void movImm(A64* a, int rd, uint64_t value)
{
  int zeros = 0, ones = 0;
  for (int i = 0; i < 4; i++)
  {
    uint16_t half = (uint16_t)(value >> (16 * i));
    if (half == 0) zeros++;
    if (half == 0xFFFF) ones++;
  }

  // Start from all zeros (MOVZ) or all ones (MOVN), whichever leaves fewer
  // halfwords to fill in with MOVK.
  bool inverted = ones > zeros;
  uint16_t fill = inverted ? 0xFFFF : 0;
  bool first = true;
  for (int i = 0; i < 4; i++)
  {
    uint16_t half = (uint16_t)(value >> (16 * i));
    if (half == fill) continue;
    if (first)
    {
      uint16_t imm = inverted ? (uint16_t)~half : half;
      emit(a, (inverted ? 0x92800000u : 0xD2800000u) | ((uint32_t)i << 21) |
              ((uint32_t)imm << 5) | (uint32_t)rd);
      first = false;
    }
    else
    {
      emit(a, 0xF2800000u | ((uint32_t)i << 21) | ((uint32_t)half << 5) |
              (uint32_t)rd);
    }
  }
  if (first)
  {
    // All halfwords were the fill value.
    emit(a, (inverted ? 0x92800000u : 0xD2800000u) | (uint32_t)rd);
  }
}

// MOV rd, rm (ORR rd, XZR, rm). Neither may be SP.
static void movReg(A64* a, int rd, int rm)
{
  emit(a, 0xAA0003E0u | ((uint32_t)rm << 16) | (uint32_t)rd);
}

// Data processing with two registers: rd = rn op rm, for the shifted-register
// forms: 0x8B ADD, 0xCB SUB, 0xEB SUBS, 0x8A AND, 0xAA ORR, 0xCA EOR.
static void alu(A64* a, uint32_t op, int rd, int rn, int rm)
{
  emit(a, (op << 24) | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rd);
}

static void cmpReg(A64* a, int rn, int rm) { alu(a, 0xEB, XZR, rn, rm); }

// CMP rn, #imm with 0 <= imm < 4096.
static void cmpImm12(A64* a, int rn, uint32_t imm)
{
  emit(a, 0xF100001Fu | (imm << 10) | ((uint32_t)rn << 5));
}

// rd = rn + imm, for any 32-bit [imm]. rn may be SP only when [imm] fits an
// ADD/SUB immediate.
static void addImm(A64* a, int rd, int rn, int64_t imm)
{
  uint32_t op = imm >= 0 ? 0x91000000u : 0xD1000000u;   // ADD / SUB (immediate)
  uint64_t magnitude = imm >= 0 ? (uint64_t)imm : (uint64_t)-imm;
  if (magnitude < 4096)
  {
    if (magnitude == 0 && rd == rn) return;
    emit(a, op | ((uint32_t)magnitude << 10) | ((uint32_t)rn << 5) | (uint32_t)rd);
  }
  else if ((magnitude & 0xFFF) == 0 && magnitude < (1u << 24))
  {
    emit(a, op | (1u << 22) | ((uint32_t)(magnitude >> 12) << 10) |
            ((uint32_t)rn << 5) | (uint32_t)rd);
  }
  else
  {
    movImm(a, X17, (uint64_t)imm);
    alu(a, 0x8B, rd, rn, X17);
  }
}

// Logical immediates. Only contiguous runs of ones are needed here (the
// object mask, QNAN, the sign bit); anything else goes through X16.
static bool runOfOnes(uint64_t value, uint32_t* immr, uint32_t* imms)
{
  if (value == 0 || value == ~(uint64_t)0) return false;
  int lsb = 0;
  while (((value >> lsb) & 1) == 0) lsb++;
  uint64_t shifted = value >> lsb;
  if ((shifted & (shifted + 1)) != 0) return false;   // Not contiguous.
  int length = 0;
  while ((shifted >> length) & 1) length++;
  *immr = (uint32_t)((64 - lsb) % 64);
  *imms = (uint32_t)(length - 1);
  return true;
}

// rd = rn op value: [op] is 0x92 AND, 0xD2 EOR (immediate); [regOp] is the
// register form for values that aren't a run of ones.
static void logicalImm(A64* a, uint32_t op, uint32_t regOp, int rd, int rn,
                       uint64_t value)
{
  uint32_t immr, imms;
  if (runOfOnes(value, &immr, &imms))
  {
    emit(a, (op << 24) | (1u << 22) | (immr << 16) | (imms << 10) |
            ((uint32_t)rn << 5) | (uint32_t)rd);
  }
  else
  {
    movImm(a, X16, value);
    alu(a, regOp, rd, rn, X16);
  }
}

static void andImm(A64* a, int rd, int rn, uint64_t value) { logicalImm(a, 0x92, 0x8A, rd, rn, value); }
static void eorImm(A64* a, int rd, int rn, uint64_t value) { logicalImm(a, 0xD2, 0xCA, rd, rn, value); }

// Memory -------------------------------------------------------------------------------

typedef struct
{
  uint32_t unsignedImm;   // [rn, #imm * size]
  uint32_t unscaled;      // [rn, #simm9]
  uint32_t registerForm;  // [rn, rm] (LSL #0)
  int size;
} MemOp;

static const MemOp LDR   = { 0xF9400000u, 0xF8400000u, 0xF8606800u, 8 };
static const MemOp STR   = { 0xF9000000u, 0xF8000000u, 0xF8206800u, 8 };
static const MemOp LDRB  = { 0x39400000u, 0x38400000u, 0x38606800u, 1 };
static const MemOp LDRH  = { 0x79400000u, 0x78400000u, 0x78606800u, 2 };
static const MemOp LDRSW = { 0xB9800000u, 0xB8800000u, 0xB8A06800u, 4 };
static const MemOp STRW  = { 0xB9000000u, 0xB8000000u, 0xB8206800u, 4 };
static const MemOp STRB  = { 0x39000000u, 0x38000000u, 0x38206800u, 1 };
static const MemOp LDRD  = { 0xFD400000u, 0xFC400000u, 0xFC606800u, 8 };   // D registers
static const MemOp STRD  = { 0xFD000000u, 0xFC000000u, 0xFC206800u, 8 };

// rt <-> [rn + offset], for any 32-bit [offset]. rn must not be X17.
static void mem(A64* a, const MemOp* op, int rt, int rn, int64_t offset)
{
  if (offset >= 0 && offset % op->size == 0 && offset / op->size < 4096)
  {
    emit(a, op->unsignedImm | ((uint32_t)(offset / op->size) << 10) |
            ((uint32_t)rn << 5) | (uint32_t)rt);
  }
  else if (offset >= -256 && offset < 256)
  {
    emit(a, op->unscaled | (((uint32_t)offset & 0x1FF) << 12) |
            ((uint32_t)rn << 5) | (uint32_t)rt);
  }
  else
  {
    movImm(a, X17, (uint64_t)offset);
    emit(a, op->registerForm | ((uint32_t)X17 << 16) | ((uint32_t)rn << 5) |
            (uint32_t)rt);
  }
}

static void load(A64* a, int rt, int rn, int64_t offset)  { mem(a, &LDR, rt, rn, offset); }
static void store(A64* a, int rn, int64_t offset, int rt) { mem(a, &STR, rt, rn, offset); }

// rt <-> [rn + rm * 8].
static void loadIndexed(A64* a, int rt, int rn, int rm)
{
  emit(a, 0xF8607800u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rt);
}

static void storeIndexed(A64* a, int rn, int rm, int rt)
{
  emit(a, 0xF8207800u | ((uint32_t)rm << 16) | ((uint32_t)rn << 5) | (uint32_t)rt);
}

// rd = the big-endian u16 at [rn + offset], zero-extended.
static void loadU16BigEndian(A64* a, int rd, int rn, int64_t offset)
{
  mem(a, &LDRH, rd, rn, offset);
  emit(a, 0x5AC00400u | ((uint32_t)rd << 5) | (uint32_t)rd);   // REV16 Wd, Wd
}

// Branches -------------------------------------------------------------------------------

// Sets the branch at [position] to go to [target]. Records an error if it is
// out of range (a function over a megabyte of code).
static void patchTo(A64* a, uint32_t position, uint32_t target)
{
  int64_t delta = ((int64_t)target - (int64_t)position) / 4;
  uint32_t inst = instAt(a, position);
  if ((inst & 0x7C000000u) == 0x14000000u)
  {
    // B or BL.
    if (delta < -(1 << 25) || delta >= (1 << 25))
    {
      a->error = "branch out of range";
      return;
    }
    inst = (inst & 0xFC000000u) | ((uint32_t)delta & 0x03FFFFFFu);
  }
  else
  {
    // B.cond, CBZ, CBNZ.
    if (delta < -(1 << 18) || delta >= (1 << 18))
    {
      a->error = "function too large for conditional branches";
      return;
    }
    inst = (inst & 0xFF00001Fu) | (((uint32_t)delta & 0x7FFFFu) << 5);
  }
  aotBytesPatchU32(a->code, position, inst);
}

static void patchHere(A64* a, uint32_t position) { patchTo(a, position, here(a)); }

// Each returns its own position, for patching.
static uint32_t b(A64* a) { uint32_t p = here(a); emit(a, 0x14000000u); return p; }

static uint32_t bcond(A64* a, int cond)
{
  uint32_t p = here(a);
  emit(a, 0x54000000u | (uint32_t)cond);
  return p;
}

// CBZ / CBNZ on a 32-bit register.
static uint32_t cbz32(A64* a, int rt)  { uint32_t p = here(a); emit(a, 0x34000000u | (uint32_t)rt); return p; }
static uint32_t cbnz32(A64* a, int rt) { uint32_t p = here(a); emit(a, 0x35000000u | (uint32_t)rt); return p; }
static uint32_t cbz64(A64* a, int rt)  { uint32_t p = here(a); emit(a, 0xB4000000u | (uint32_t)rt); return p; }

static void bTo(A64* a, uint32_t target) { patchTo(a, b(a), target); }
static void bcondTo(A64* a, int cond, uint32_t target) { patchTo(a, bcond(a, cond), target); }

// Conditional branches reach 1 MB. For a target already emitted (the shared
// exits at the start of the function) that is further away, these branch
// over an unconditional B instead, which reaches 128 MB.
static bool inConditionalRange(A64* a, uint32_t target)
{
  int64_t delta = ((int64_t)target - (int64_t)here(a)) / 4;
  return delta >= -(1 << 18) && delta < (1 << 18);
}

static void bcondFar(A64* a, int cond, uint32_t target)
{
  if (inConditionalRange(a, target))
  {
    bcondTo(a, cond, target);
    return;
  }
  uint32_t skip = bcond(a, cond ^ 1);
  bTo(a, target);
  patchHere(a, skip);
}

static void cbnz32Far(A64* a, int rt, uint32_t target)
{
  if (inConditionalRange(a, target))
  {
    patchTo(a, cbnz32(a, rt), target);
    return;
  }
  uint32_t skip = cbz32(a, rt);
  bTo(a, target);
  patchHere(a, skip);
}

// A branch to the native code for bytecode offset [target].
static void addFixup(A64* a, uint32_t position, int target)
{
  if (a->fixupCount == a->fixupCapacity)
  {
    a->fixupCapacity = a->fixupCapacity == 0 ? 64 : a->fixupCapacity * 2;
    a->fixups = (Fixup*)realloc(a->fixups, sizeof(Fixup) * a->fixupCapacity);
  }
  a->fixups[a->fixupCount].position = position;
  a->fixups[a->fixupCount].target = target;
  a->fixupCount++;
}

static void bLabel(A64* a, int target)               { addFixup(a, b(a), target); }
static void bcondLabel(A64* a, int cond, int target) { addFixup(a, bcond(a, cond), target); }

static void call(A64* a, const char* symbol)
{
  aotObjectReloc(a->object, AOT_SECTION_TEXT, here(a),
                 aotObjectExternal(a->object, symbol), AOT_RELOC_CALL26);
  emit(a, 0x94000000u);   // BL
}

// Floating point ---------------------------------------------------------------------

static void fmovToD(A64* a, int d, int x)   { emit(a, 0x9E670000u | ((uint32_t)x << 5) | (uint32_t)d); }
static void fmovFromD(A64* a, int x, int d) { emit(a, 0x9E660000u | ((uint32_t)d << 5) | (uint32_t)x); }

// Dd = Dn op Dm: 0x1E602800 FADD, 0x1E603800 FSUB, 0x1E600800 FMUL,
// 0x1E601800 FDIV.
static void fop(A64* a, uint32_t op, int d, int n, int m)
{
  emit(a, op | ((uint32_t)m << 16) | ((uint32_t)n << 5) | (uint32_t)d);
}

static void fcmp(A64* a, int n, int m)
{
  emit(a, 0x1E602000u | ((uint32_t)m << 16) | ((uint32_t)n << 5));
}

// rd = cond ? 1 : 0 (CSINC rd, XZR, XZR, !cond).
static void cset(A64* a, int rd, int cond)
{
  emit(a, 0x9A9F07E0u | ((uint32_t)invert(cond) << 12) | (uint32_t)rd);
}

// Frame helpers ------------------------------------------------------------------------

static int64_t slotOffset(int slot) { return (int64_t)slot * 8; }

static void loadSlot(A64* a, int rt, int slot)  { load(a, rt, STACK, slotOffset(slot)); }
static void storeSlot(A64* a, int slot, int rt) { store(a, STACK, slotOffset(slot), rt); }

// frame->ip = code + offset
static void saveIp(A64* a, int offset)
{
  addImm(a, X0, CODE, offset);
  store(a, FRAME, OFF_FRAME_IP, X0);
}

// fiber->stackTop = S + depth
static void syncStack(A64* a, int depth)
{
  addImm(a, X0, STACK, slotOffset(depth));
  store(a, FIBER, OFF_FIBER_STACKTOP, X0);
}

// frame = &fiber->frames[fiber->numFrames - 1]; S = frame->stackStart
static void reloadFrame(A64* a)
{
  load(a, X0, FIBER, OFF_FIBER_FRAMES);
  mem(a, &LDRSW, X1, FIBER, OFF_FIBER_NUMFRAMES);
  movImm(a, X2, SIZE_FRAME);
  // MADD X0, X1, X2, X0
  emit(a, 0x9B000000u | ((uint32_t)X2 << 16) | ((uint32_t)X0 << 10) |
          ((uint32_t)X1 << 5) | (uint32_t)X0);
  addImm(a, FRAME, X0, -(int64_t)SIZE_FRAME);
  load(a, STACK, FRAME, OFF_FRAME_STACKSTART);
}

// Value helpers --------------------------------------------------------------------------

// Branches to [slow] unless the value in [rt] is a Num. QNAN_REG must hold
// QNAN.
static uint32_t branchUnlessNum(A64* a, int rt)
{
  andImm(a, X16, rt, VAL_QNAN);
  cmpReg(a, X16, QNAN_REG);
  return bcond(a, COND_EQ);
}

static void maskObject(A64* a, int rd) { andImm(a, rd, rd, OBJ_MASK); }

static void checkError(A64* a)
{
  // fiber->error != NULL_VAL. NULL_VAL is QNAN | 1 (checked in aotEmitA64).
  load(a, X0, FIBER, OFF_FIBER_ERROR);
  eorImm(a, X0, X0, VAL_QNAN);
  cmpImm12(a, X0, 1);
  bcondFar(a, COND_NE, a->errorExit);
}

static void returnIfStatus(A64* a)
{
  cbnz32Far(a, X0, a->epilogue);
}

static void debugCheck(A64* a)
{
  mem(a, &LDRB, X0, VM, OFF_VM_DEBUGLINEHOOK);
  cbnz32Far(a, X0, a->interpretExit);
}

// Helper call arguments ----------------------------------------------------------------

typedef enum
{
  ARG_REG,         // A pinned register: value = register.
  ARG_IMM,         // An immediate.
  ARG_SLOT,        // S[value].
  ARG_SLOT_ADDR,   // S + value.
  ARG_SLOT_OBJ,    // AS_OBJ(S[value]).
  ARG_CONST,       // K[value].
  ARG_CONST_OBJ,   // AS_OBJ(K[value]).
  ARG_CODE_ADDR,   // code + value.
  ARG_CODE_U16,    // The big-endian u16 at code + value.
  ARG_MODULE,      // fn->module.
  ARG_CALL_CACHE,  // &fn->aotCache[value].
  ARG_LAST_MODULE, // vm->lastModule.
  ARG_CACHE_CLOSURE // fn->aotCache[value].closure.
} ArgKind;

typedef struct
{
  ArgKind kind;
  int64_t value;
} Arg;

static Arg arg(ArgKind kind, int64_t value)
{
  Arg result;
  result.kind = kind;
  result.value = value;
  return result;
}

// Sources are pinned registers or memory addressed from them, never argument
// registers, so arguments can be loaded in any order.
static void loadArg(A64* a, int rd, Arg arg)
{
  switch (arg.kind)
  {
    case ARG_REG:         movReg(a, rd, (int)arg.value); break;
    case ARG_IMM:         movImm(a, rd, (uint64_t)arg.value); break;
    case ARG_SLOT:        loadSlot(a, rd, (int)arg.value); break;
    case ARG_SLOT_ADDR:   addImm(a, rd, STACK, slotOffset((int)arg.value)); break;
    case ARG_SLOT_OBJ:    loadSlot(a, rd, (int)arg.value); maskObject(a, rd); break;
    case ARG_CONST:       load(a, rd, CONSTANTS, arg.value * 8); break;
    case ARG_CONST_OBJ:   load(a, rd, CONSTANTS, arg.value * 8); maskObject(a, rd); break;
    case ARG_CODE_ADDR:   addImm(a, rd, CODE, arg.value); break;
    case ARG_CODE_U16:    loadU16BigEndian(a, rd, CODE, arg.value); break;
    case ARG_MODULE:      load(a, rd, FN, OFF_FN_MODULE); break;
    case ARG_CALL_CACHE:
      load(a, rd, FN, OFF_FN_AOTCACHE);
      addImm(a, rd, rd, (int64_t)arg.value * (int64_t)SIZE_CALL_CACHE);
      break;
    case ARG_LAST_MODULE: load(a, rd, VM, OFF_VM_LASTMODULE); break;
    case ARG_CACHE_CLOSURE:
      load(a, rd, FN, OFF_FN_AOTCACHE);
      load(a, rd, rd, arg.value * (int64_t)SIZE_CALL_CACHE + OFF_CACHE_CLOSURE);
      break;
  }
}

static void callHelper(A64* a, const char* symbol, const Arg* args, int count)
{
  if (count > 8)
  {
    a->error = "helper call with more than eight arguments";
    return;
  }
  for (int i = 0; i < count; i++) loadArg(a, X0 + i, args[i]);
  call(a, symbol);
}

#define VM_ARG     arg(ARG_REG, VM)
#define FIBER_ARG  arg(ARG_REG, FIBER)
#define FRAME_ARG  arg(ARG_REG, FRAME)

// Type facts (milestone 9f) ------------------------------------------------------------

// What the type analysis proves slot [slot] holds before [inst] runs, or
// WIR_KIND_ANY without one. 0 means the code is unreachable.
static WirKind kindAt(const A64* a, const WirInst* inst, int slot)
{
  const WirTypes* types = a->options->types;
  if (types == NULL || slot >= types->slots) return WIR_KIND_ANY;
  return wirKindOf(types, (int)(inst - a->function->insts), slot);
}

static bool knownNum(const A64* a, const WirInst* inst, int slot)
{
  return kindAt(a, inst, slot) == WIR_KIND_NUM;
}

// == or != on a receiver the analysis proves is never a Num and always of a
// class that takes Object's operators.
static bool knownObjectEquality(const A64* a, const WirInst* inst)
{
  if (inst->numOp != WIR_NUM_EQ && inst->numOp != WIR_NUM_NE) return false;
  WirKind kind = kindAt(a, inst, inst->base);
  return a->options->types != NULL && kind != 0 &&
         (kind & ~WIR_KIND_EQUALITY) == 0;
}

// Instructions --------------------------------------------------------------------------

// The condition that is true when [op] holds after FCMP Dreceiver, Dargument.
// Every one of them is false when the operands are unordered (NaN), except
// NE, which is true, as in C.
static int numCondition(WirNumOp op)
{
  switch (op)
  {
    case WIR_NUM_LT: return COND_MI;
    case WIR_NUM_GT: return COND_GT;
    case WIR_NUM_LE: return COND_LS;
    case WIR_NUM_GE: return COND_GE;
    case WIR_NUM_EQ: return COND_EQ;
    default:         return COND_NE;
  }
}

// The fast path for a Num operator, ahead of the normal call. Returns false if
// this backend has none for the operator (it then just makes the call).
// Otherwise leaves a branch to patch to the end of the call in [*done].
// Operands the type analysis proves are Nums aren't tested; when none is
// tested, [*total] is set and there is no slow path, so no call is needed.
static bool emitNumFastPath(A64* a, const WirInst* inst, uint32_t* slow1,
                            uint32_t* slow2, uint32_t* done, bool* total)
{
  int receiver = inst->base;
  *slow1 = 0;
  *slow2 = 0;
  *done = 0;
  bool check1 = !(inst->knownNum & 1) && !knownNum(a, inst, receiver);
  bool check2 = inst->argc == 2 && !(inst->knownNum & 2) &&
                !knownNum(a, inst, receiver + 1);
  *total = !check1 && !check2;

  switch (inst->numOp)
  {
    case WIR_NUM_ADD: case WIR_NUM_SUB: case WIR_NUM_MUL: case WIR_NUM_DIV:
    case WIR_NUM_LT: case WIR_NUM_GT: case WIR_NUM_LE: case WIR_NUM_GE:
    case WIR_NUM_EQ: case WIR_NUM_NE:
      break;

    case WIR_NUM_NEG:
      loadSlot(a, X0, receiver);
      if (check1)
      {
        movImm(a, QNAN_REG, VAL_QNAN);
        *slow1 = branchUnlessNum(a, X0);
      }
      eorImm(a, X0, X0, VAL_SIGN);   // Flip the sign, as C's unary minus does.
      storeSlot(a, receiver, X0);
      if (!*total) *done = b(a);
      return true;

    default:
      *total = false;
      // Bitwise operators and % stay calls, as in the x64 backend.
      return false;
  }

  if (check1 || check2) movImm(a, QNAN_REG, VAL_QNAN);
  loadSlot(a, X0, receiver);
  loadSlot(a, X1, receiver + 1);
  *slow1 = check1 ? branchUnlessNum(a, X0) : 0;
  *slow2 = check2 ? branchUnlessNum(a, X1) : 0;
  fmovToD(a, D0, X0);
  fmovToD(a, D1, X1);

  if (inst->fusedBranch)
  {
    // Branch on the comparison instead of making a Bool for the jump after
    // the call to test. [inst] is in the function's array: the jump follows
    // it, and the instruction after the jump has a label.
    const WirInst* jump = inst + 1;
    bool jumpWhenTrue = jump->op == WIR_JUMP_IF_TRUTHY;
    int cond = numCondition(inst->numOp);
    fcmp(a, D0, D1);
    bcondLabel(a, jumpWhenTrue ? cond : invert(cond), jump->target);
    bLabel(a, inst[2].offset);
    *done = 0;
    return true;
  }

  switch (inst->numOp)
  {
    case WIR_NUM_ADD: fop(a, 0x1E602800u, D0, D0, D1); break;
    case WIR_NUM_SUB: fop(a, 0x1E603800u, D0, D0, D1); break;
    case WIR_NUM_MUL: fop(a, 0x1E600800u, D0, D0, D1); break;
    case WIR_NUM_DIV: fop(a, 0x1E601800u, D0, D0, D1); break;
    default: break;
  }

  if (inst->numOp <= WIR_NUM_DIV)
  {
    fmovFromD(a, X0, D0);
  }
  else
  {
    // TRUE_VAL is FALSE_VAL + 1 (checked in aotEmitA64).
    fcmp(a, D0, D1);
    cset(a, X0, numCondition(inst->numOp));
    movImm(a, X1, VAL_FALSE);
    alu(a, 0x8B, X0, X0, X1);
  }

  storeSlot(a, receiver, X0);
  if (!*total) *done = b(a);
  return true;
}

// == or != through wrenAotQuickEqual or wrenAotQuickNotEqual on a receiver
// that takes Object's operators (see knownObjectEquality): a Bool for the
// receiver slot, or a fused branch on it.
static void emitObjectEquality(A64* a, const WirInst* inst)
{
  Arg args[2] = { VM_ARG, arg(ARG_SLOT_ADDR, inst->base) };
  callHelper(a, inst->numOp == WIR_NUM_EQ ? "wrenAotQuickEqual"
                                          : "wrenAotQuickNotEqual", args, 2);
  if (inst->fusedBranch)
  {
    const WirInst* jump = inst + 1;
    movImm(a, X1, VAL_TRUE);
    cmpReg(a, X0, X1);
    bcondLabel(a, jump->op == WIR_JUMP_IF_TRUTHY ? COND_EQ : COND_NE, jump->target);
    bLabel(a, inst[2].offset);
    return;
  }
  storeSlot(a, inst->base, X0);
}

static void cmpW0(A64* a, int value);

// 32- and 64-bit counters in memory: [rn + offset] += delta, through [rt].
static void addToWord(A64* a, int rt, int rn, int64_t offset, int delta)
{
  mem(a, &LDRSW, rt, rn, offset);
  addImm(a, rt, rt, delta);
  mem(a, &STRW, rt, rn, offset);
}

static void addToDword(A64* a, int rt, int rn, int64_t offset, int delta)
{
  load(a, rt, rn, offset);
  addImm(a, rt, rt, delta);
  store(a, rn, offset, rt);
}

// A call site cache hit, inline: when the receiver is an object of the class
// in the site's cache, calls a cached primitive directly, does a cached
// accessor in place, or pushes the frame of a cached block method and calls
// its entry directly, like wrenAotCallCached in wren_aot.h. Leaves the status in W0 (CONTINUE for a plain return) and
// returns a branch to patch to the status check; any miss falls through to
// the code emitted next. Needs ip saved and stack synced.
static uint32_t emitCachedCall(A64* a, const WirInst* inst)
{
  uint32_t miss[8];
  int misses = 0;

  // Not while the line hook is on: the callee must see it on entry anyway,
  // and accessors would hide their line.
  mem(a, &LDRB, X0, VM, OFF_VM_DEBUGLINEHOOK);
  miss[misses++] = cbnz32(a, X0);

  // X0 = the receiver's Obj, if it is one.
  loadSlot(a, X0, inst->base);
  movImm(a, X1, VAL_QNAN | VAL_SIGN);
  alu(a, 0x8A, X2, X0, X1);                                   // AND
  cmpReg(a, X2, X1);
  miss[misses++] = bcond(a, COND_NE);
  maskObject(a, X0);

  // X1 = &fn->aotCache[site]; compare its class with the receiver's.
  load(a, X1, FN, OFF_FN_AOTCACHE);
  addImm(a, X1, X1, (int64_t)inst->site * (int64_t)SIZE_CALL_CACHE);
  load(a, X2, X0, OFF_OBJ_CLASS);
  load(a, X3, X1, 0);
  cmpReg(a, X2, X3);
  miss[misses++] = bcond(a, COND_NE);

  // No closure: a primitive. primitive(vm, args) returns false after an
  // error or a change of fiber or frames.
  load(a, X9, X1, OFF_CACHE_CLOSURE);
  uint32_t closure = here(a);
  emit(a, 0xB5000000u | (uint32_t)X9);                       // CBNZ X9
  load(a, X12, X1, OFF_CACHE_PRIMITIVE);
  addToDword(a, X2, VM, OFF_VM_CACHEDCALLS, 1);
  addImm(a, X1, STACK, slotOffset(inst->base));
  movReg(a, X0, VM);
  emit(a, 0xD63F0000u | ((uint32_t)X12 << 5));               // BLR X12
  emit(a, 0x53001C00u);                                       // UXTB W0, W0
  uint32_t primitiveFailed = cbz32(a, X0);
  syncStack(a, inst->base + 1);
  movImm(a, X0, 0);
  uint32_t primitiveDone = b(a);
  patchHere(a, primitiveFailed);
  movImm(a, X0, WREN_AOT_FRAME);
  uint32_t primitiveFrame = b(a);
  patchHere(a, closure);

  // X9 = the closure, X10 = its fn.
  load(a, X10, X9, OFF_CLOSURE_FN);
  mem(a, &LDRB, X3, X10, OFF_FN_AOTACCESSOR);
  uint32_t block = cbz32(a, X3);

  // An accessor: the field index is the byte after its first instruction's
  // opcode (getter) or second's (setter), X0 still holds the instance.
  load(a, X8, X10, OFF_FN_CODE);
  addImm(a, X5, X0, OFF_INSTANCE_FIELDS);
  cmpImm12(a, X3, WREN_AOT_ACCESSOR_GETTER);
  uint32_t setter = bcond(a, COND_NE);
  mem(a, &LDRB, X4, X8, 1);
  loadIndexed(a, X6, X5, X4);
  storeSlot(a, inst->base, X6);
  uint32_t accessed = b(a);
  patchHere(a, setter);
  mem(a, &LDRB, X4, X8, 2);
  loadSlot(a, X6, inst->base + 1);
  storeIndexed(a, X5, X4, X6);
  storeSlot(a, inst->base, X6);
  patchHere(a, accessed);
  syncStack(a, inst->base + 1);
  addToDword(a, X1, VM, OFF_VM_CACHEDCALLS, 1);
  movImm(a, X0, 0);
  uint32_t accessorDone = b(a);
  patchHere(a, block);

  // Room for a frame: numFrames < frameCapacity.
  mem(a, &LDRSW, X4, FIBER, OFF_FIBER_NUMFRAMES);
  mem(a, &LDRSW, X5, FIBER, OFF_FIBER_FRAMECAPACITY);
  cmpReg(a, X4, X5);
  miss[misses++] = bcond(a, COND_GE);

  // Room on the stack, in bytes:
  // (stackTop - stack) + maxSlots * 8 <= stackCapacity * 8.
  load(a, X5, FIBER, OFF_FIBER_STACKTOP);
  load(a, X6, FIBER, OFF_FIBER_STACK);
  alu(a, 0xCB, X5, X5, X6);                                   // SUB
  mem(a, &LDRSW, X6, X10, OFF_FN_MAXSLOTS);
  emit(a, 0x8B000C00u | ((uint32_t)X6 << 16) | ((uint32_t)X5 << 5) |
          (uint32_t)X5);                                      // ADD X5, X5, X6, LSL #3
  mem(a, &LDRSW, X6, FIBER, OFF_FIBER_STACKCAPACITY);
  emit(a, 0xEB000C1Fu | ((uint32_t)X6 << 16) | ((uint32_t)X5 << 5)); // CMP X5, X6, LSL #3
  miss[misses++] = bcond(a, COND_GT);

  // Under the direct call depth limit.
  mem(a, &LDRSW, X6, VM, OFF_VM_AOTDIRECTDEPTH);
  cmpImm12(a, X6, WREN_AOT_MAX_DIRECT_DEPTH);
  miss[misses++] = bcond(a, COND_GE);

  // X11 = &fiber->frames[numFrames++] (X4 holds numFrames).
  load(a, X11, FIBER, OFF_FIBER_FRAMES);
  movImm(a, X12, SIZE_FRAME);
  emit(a, 0x9B000000u | ((uint32_t)X12 << 16) | ((uint32_t)X11 << 10) |
          ((uint32_t)X4 << 5) | (uint32_t)X11);               // MADD X11, X4, X12, X11
  addImm(a, X4, X4, 1);
  mem(a, &STRW, X4, FIBER, OFF_FIBER_NUMFRAMES);
  addImm(a, X5, STACK, slotOffset(inst->base));
  store(a, X11, OFF_FRAME_STACKSTART, X5);
  store(a, X11, OFF_FRAME_CLOSURE, X9);
  load(a, X5, X10, OFF_FN_CODE);
  store(a, X11, OFF_FRAME_IP, X5);

  addToDword(a, X5, VM, OFF_VM_CACHEDCALLS, 1);
  addImm(a, X6, X6, 1);
  mem(a, &STRW, X6, VM, OFF_VM_AOTDIRECTDEPTH);

  // entry(vm, fiber, frame).
  load(a, X12, X10, OFF_FN_AOT);
  load(a, X12, X12, OFF_AOTFN_ENTRY);
  movReg(a, X2, X11);
  movReg(a, X0, VM);
  movReg(a, X1, FIBER);
  emit(a, 0xD63F0000u | ((uint32_t)X12 << 5));               // BLR X12

  addToWord(a, X1, VM, OFF_VM_AOTDIRECTDEPTH, -1);
  cmpW0(a, WREN_AOT_RETURN);
  uint32_t keep = bcond(a, COND_NE);
  movImm(a, X0, 0);
  patchHere(a, keep);
  patchHere(a, accessorDone);
  patchHere(a, primitiveDone);
  patchHere(a, primitiveFrame);
  uint32_t done = b(a);

  for (int i = 0; i < misses; i++) patchHere(a, miss[i]);
  return done;
}

// `!` on a Bool in slot [slot], inline: TRUE_VAL and FALSE_VAL are
// consecutive, so their sum minus one gives the other. Returns a branch taken
// when the value isn't a Bool (the caller handles that), or 0 if the type
// analysis proved it is one.
static uint32_t emitBoolNot(A64* a, int slot, bool knownBool)
{
  uint32_t notBool = 0;
  loadSlot(a, X0, slot);
  if (!knownBool)
  {
    movImm(a, X1, VAL_FALSE);
    alu(a, 0xCB, X1, X0, X1);   // SUB
    cmpImm12(a, X1, 1);
    notBool = bcond(a, COND_HI);
  }
  movImm(a, X1, VAL_FALSE + VAL_TRUE);
  alu(a, 0xCB, X0, X1, X0);     // SUB
  storeSlot(a, slot, X0);
  return notBool;
}

// Guarded inlining (milestone 9f) ----------------------------------------------------------
//
// As in the x64 backend: at a call site whose cache holds one of the module's
// small methods, its body runs here on the caller's stack, known by its
// record in the module's table; anything the inline code doesn't do bails,
// pushing the callee's frame at that instruction.

typedef struct
{
  uint32_t position;
  int target;   // Callee bytecode offset, or -1 once patched.
} InlineJump;

typedef struct
{
  InlineJump* jumps;
  int count;
  int capacity;
} InlineJumps;

static void inlineJump(InlineJumps* list, uint32_t position, int target)
{
  if (list->count == list->capacity)
  {
    list->capacity = list->capacity == 0 ? 16 : list->capacity * 2;
    list->jumps = (InlineJump*)realloc(list->jumps, sizeof(InlineJump) * list->capacity);
  }
  list->jumps[list->count].position = position;
  list->jumps[list->count].target = target;
  list->count++;
}

// Branches to where the call's result is ready, after its generic code.
typedef struct
{
  uint32_t* positions;
  int count;
  int capacity;
} InlineReturns;

static void inlineReturn(InlineReturns* list, uint32_t position)
{
  if (list->count == list->capacity)
  {
    list->capacity = list->capacity == 0 ? 16 : list->capacity * 2;
    list->positions = (uint32_t*)realloc(list->positions, sizeof(uint32_t) * list->capacity);
  }
  list->positions[list->count++] = position;
}

static void emitInlineBail(A64* a, const WirInst* call, const WirInst* inst,
                           InlineReturns* returns)
{
  a->calleeFnLive = false;
  saveIp(a, call->next);
  Arg args[6] = {
    VM_ARG, FIBER_ARG, arg(ARG_CACHE_CLOSURE, call->site),
    arg(ARG_SLOT_ADDR, call->base), arg(ARG_IMM, inst->offset),
    arg(ARG_IMM, inst->depth)
  };
  callHelper(a, "wrenAotInlineBailCall", args, 6);
  returnIfStatus(a);
  reloadFrame(a);
  debugCheck(a);
  inlineReturn(returns, b(a));
}

// rd = the callee's bytecode, at run time (binding a method patches it).
static void loadCalleeCode(A64* a, const WirInst* call, int rd)
{
  if (a->calleeFnLive)
  {
    load(a, rd, X10, OFF_FN_CODE);
    return;
  }
  load(a, rd, FN, OFF_FN_AOTCACHE);
  load(a, rd, rd, (int64_t)call->site * (int64_t)SIZE_CALL_CACHE + OFF_CACHE_CLOSURE);
  load(a, rd, rd, OFF_CLOSURE_FN);
  load(a, rd, rd, OFF_FN_CODE);
}

// The body of [callee] inline for [call], on the caller's slots from
// call->base. Everything is boxed and every operand tested.
static void emitInlineBody(A64* a, const WirInst* call, const WirFunction* callee,
                           InlineReturns* returns)
{
  int base0 = call->base;
  InlineJumps jumps = { NULL, 0, 0 };

  for (int i = 0; i < callee->count; i++)
  {
    const WirInst* inst = &callee->insts[i];
    for (int k = 0; k < jumps.count; k++)
    {
      if (jumps.jumps[k].target == inst->offset)
      {
        patchHere(a, jumps.jumps[k].position);
        jumps.jumps[k].target = -1;
      }
    }

    switch (inst->op)
    {
      case WIR_CONSTANT:
      {
        Value constant = callee->fn->constants.data[inst->index];
        if (IS_OBJ(constant))
        {
          // An object only exists at run time: the callee's constants.
          if (a->calleeFnLive)
          {
            load(a, X0, X10, OFF_FN_CONSTANTS);
          }
          else
          {
            load(a, X0, FN, OFF_FN_AOTCACHE);
            load(a, X0, X0, (int64_t)call->site * (int64_t)SIZE_CALL_CACHE + OFF_CACHE_CLOSURE);
            load(a, X0, X0, OFF_CLOSURE_FN);
            load(a, X0, X0, OFF_FN_CONSTANTS);
          }
          load(a, X0, X0, (int64_t)inst->index * 8);
        }
        else
        {
          movImm(a, X0, (uint64_t)constant);
        }
        storeSlot(a, base0 + inst->dst, X0);
        break;
      }

      case WIR_NULL:
      case WIR_FALSE:
      case WIR_TRUE:
        movImm(a, X0, inst->op == WIR_NULL ? VAL_NULL
                    : inst->op == WIR_FALSE ? VAL_FALSE : VAL_TRUE);
        storeSlot(a, base0 + inst->dst, X0);
        break;

      case WIR_MOVE:
        loadSlot(a, X0, base0 + inst->src);
        storeSlot(a, base0 + inst->dst, X0);
        break;

      case WIR_LOAD_FIELD:
      case WIR_STORE_FIELD:
        loadCalleeCode(a, call, X1);
        mem(a, &LDRB, X1, X1, inst->operand);
        loadSlot(a, X2, base0);
        maskObject(a, X2);
        addImm(a, X2, X2, OFF_INSTANCE_FIELDS);
        if (inst->op == WIR_LOAD_FIELD)
        {
          loadIndexed(a, X0, X2, X1);
          storeSlot(a, base0 + inst->dst, X0);
        }
        else
        {
          loadSlot(a, X0, base0 + inst->src);
          storeIndexed(a, X2, X1, X0);
        }
        break;

      case WIR_LOAD_MODULE_VAR:
      case WIR_STORE_MODULE_VAR:
        // The callee is in this function's module.
        loadCalleeCode(a, call, X1);
        loadU16BigEndian(a, X1, X1, inst->operand);
        load(a, X2, FN, OFF_FN_MODULE);
        load(a, X2, X2, OFF_MODULE_VARIABLES);
        if (inst->op == WIR_LOAD_MODULE_VAR)
        {
          loadIndexed(a, X0, X2, X1);
          storeSlot(a, base0 + inst->dst, X0);
        }
        else
        {
          loadSlot(a, X0, base0 + inst->src);
          storeIndexed(a, X2, X1, X0);
        }
        break;

      case WIR_JUMP:
        inlineJump(&jumps, b(a), inst->target);
        break;

      case WIR_JUMP_IF_FALSY:
      case WIR_JUMP_IF_TRUTHY:
        loadSlot(a, X0, base0 + inst->src);
        eorImm(a, X0, X0, VAL_QNAN);
        addImm(a, X0, X0, -1);
        cmpImm12(a, X0, 1);
        inlineJump(&jumps, bcond(a, inst->op == WIR_JUMP_IF_FALSY ? COND_LS : COND_HI),
                   inst->target);
        break;

      case WIR_CALL:
      {
        int base = base0 + inst->base;
        bool simple = inst->numOp >= WIR_NUM_ADD && inst->numOp <= WIR_NUM_NE &&
                      inst->numOp != WIR_NUM_MOD;
        if (simple && inst->argc == 2)
        {
          movImm(a, QNAN_REG, VAL_QNAN);
          loadSlot(a, X0, base);
          loadSlot(a, X1, base + 1);
          uint32_t notNum1 = branchUnlessNum(a, X0);
          uint32_t notNum2 = branchUnlessNum(a, X1);
          fmovToD(a, D0, X0);
          fmovToD(a, D1, X1);
          if (inst->fusedBranch)
          {
            const WirInst* jump = inst + 1;
            int cond = numCondition(inst->numOp);
            fcmp(a, D0, D1);
            inlineJump(&jumps, bcond(a, jump->op == WIR_JUMP_IF_TRUTHY ? cond : invert(cond)),
                       jump->target);
            inlineJump(&jumps, b(a), inst[2].offset);
          }
          else
          {
            switch (inst->numOp)
            {
              case WIR_NUM_ADD: fop(a, 0x1E602800u, D0, D0, D1); break;
              case WIR_NUM_SUB: fop(a, 0x1E603800u, D0, D0, D1); break;
              case WIR_NUM_MUL: fop(a, 0x1E600800u, D0, D0, D1); break;
              case WIR_NUM_DIV: fop(a, 0x1E601800u, D0, D0, D1); break;
              default: break;
            }
            if (inst->numOp <= WIR_NUM_DIV)
            {
              fmovFromD(a, X0, D0);
            }
            else
            {
              fcmp(a, D0, D1);
              cset(a, X0, numCondition(inst->numOp));
              movImm(a, X1, VAL_FALSE);
              alu(a, 0x8B, X0, X0, X1);
            }
            storeSlot(a, base, X0);
          }
          uint32_t over = b(a);
          patchHere(a, notNum1);
          patchHere(a, notNum2);
          emitInlineBail(a, call, inst, returns);
          patchHere(a, over);
          if (inst->fusedBranch) i++;   // The jump is done (both ways).
        }
        else if (inst->numOp == WIR_NUM_NEG)
        {
          movImm(a, QNAN_REG, VAL_QNAN);
          loadSlot(a, X0, base);
          uint32_t notNum = branchUnlessNum(a, X0);
          eorImm(a, X0, X0, VAL_SIGN);
          storeSlot(a, base, X0);
          uint32_t over = b(a);
          patchHere(a, notNum);
          emitInlineBail(a, call, inst, returns);
          patchHere(a, over);
        }
        else if (inst->quickOp != WIR_QUICK_NONE)
        {
          uint32_t boolDone = 0;
          if (inst->quickOp == WIR_QUICK_NOT)
          {
            uint32_t notBool = emitBoolNot(a, base, false);
            boolDone = b(a);
            patchHere(a, notBool);
          }
          a->calleeFnLive = false;
          Arg quickArgs[2] = { VM_ARG, arg(ARG_SLOT_ADDR, base) };
          callHelper(a, wirQuickHelper(inst->quickOp), quickArgs, 2);
          movImm(a, X1, VAL_UNDEFINED);
          cmpReg(a, X0, X1);
          uint32_t miss = bcond(a, COND_EQ);
          storeSlot(a, base, X0);
          uint32_t over = b(a);
          patchHere(a, miss);
          emitInlineBail(a, call, inst, returns);
          patchHere(a, over);
          if (boolDone) patchHere(a, boolDone);
        }
        else
        {
          emitInlineBail(a, call, inst, returns);
        }
        break;
      }

      case WIR_SUPER:
        emitInlineBail(a, call, inst, returns);
        break;

      case WIR_RETURN:
        if (inst->src != 0)
        {
          loadSlot(a, X0, base0 + inst->src);
          storeSlot(a, base0, X0);
        }
        inlineReturn(returns, b(a));
        break;

      default:
        break;
    }
  }

  for (int k = 0; k < jumps.count; k++)
  {
    if (jumps.jumps[k].target >= 0) a->error = "inline: jump past the end of the body";
  }
  free(jumps.jumps);
}

static bool emitInlineCandidates(A64* a, const WirInst* call, InlineReturns* returns)
{
  const AotMachineOptions* options = a->options;
  const AotCModule* module = options->module;
  int candidates[AOT_MAX_INLINE_CANDIDATES];
  int count = aotInlineCandidates(module, options->self, a->function, call, candidates);
  if (count == 0) return false;

  uint32_t miss[8];
  int misses = 0;

  // Not while the line hook is on.
  mem(a, &LDRB, X0, VM, OFF_VM_DEBUGLINEHOOK);
  miss[misses++] = cbnz32(a, X0);

  // X0 = the receiver's Obj, if it is one.
  loadSlot(a, X0, call->base);
  movImm(a, X1, VAL_QNAN | VAL_SIGN);
  alu(a, 0x8A, X2, X0, X1);                                   // AND
  cmpReg(a, X2, X1);
  miss[misses++] = bcond(a, COND_NE);
  maskObject(a, X0);

  // Its class is the cache's, and the cache holds a closure (X9, fn X10).
  load(a, X1, FN, OFF_FN_AOTCACHE);
  addImm(a, X1, X1, (int64_t)call->site * (int64_t)SIZE_CALL_CACHE);
  load(a, X2, X0, OFF_OBJ_CLASS);
  load(a, X3, X1, 0);
  cmpReg(a, X2, X3);
  miss[misses++] = bcond(a, COND_NE);
  load(a, X9, X1, OFF_CACHE_CLOSURE);
  miss[misses++] = cbz64(a, X9);
  load(a, X10, X9, OFF_CLOSURE_FN);

  // Room for the frame a bail would push.
  mem(a, &LDRSW, X4, FIBER, OFF_FIBER_NUMFRAMES);
  mem(a, &LDRSW, X5, FIBER, OFF_FIBER_FRAMECAPACITY);
  cmpReg(a, X4, X5);
  miss[misses++] = bcond(a, COND_GE);
  // In bytes: (S + base - stack) + maxSlots * 8 <= stackCapacity * 8.
  addImm(a, X5, STACK, slotOffset(call->base));
  load(a, X6, FIBER, OFF_FIBER_STACK);
  alu(a, 0xCB, X5, X5, X6);                                   // SUB
  mem(a, &LDRSW, X6, X10, OFF_FN_MAXSLOTS);
  emit(a, 0x8B000C00u | ((uint32_t)X6 << 16) | ((uint32_t)X5 << 5) |
          (uint32_t)X5);                                      // ADD X5, X5, X6, LSL #3
  mem(a, &LDRSW, X6, FIBER, OFF_FIBER_STACKCAPACITY);
  emit(a, 0xEB000C1Fu | ((uint32_t)X6 << 16) | ((uint32_t)X5 << 5)); // CMP X5, X6, LSL #3
  miss[misses++] = bcond(a, COND_GT);

  // Which candidate, by its record.
  load(a, X11, X10, OFF_FN_AOT);
  load(a, X12, FN, OFF_FN_AOT);
  uint32_t found[AOT_MAX_INLINE_CANDIDATES];
  for (int c = 0; c < count; c++)
  {
    addImm(a, X0, X12, (int64_t)(candidates[c] - options->self) * (int64_t)SIZE_AOTFN);
    cmpReg(a, X11, X0);
    found[c] = bcond(a, COND_EQ);
  }
  miss[misses++] = b(a);

  for (int c = 0; c < count; c++)
  {
    patchHere(a, found[c]);
    addToDword(a, X0, VM, OFF_VM_INLINECALLS, 1);
    a->calleeFnLive = true;   // X10, from the guard.
    emitInlineBody(a, call, &module->functions[candidates[c]], returns);
    a->calleeFnLive = false;
  }
  for (int i = 0; i < misses; i++) patchHere(a, miss[i]);
  return true;
}

static void emitCall(A64* a, const WirInst* inst)
{
  if (inst->op == WIR_CALL && knownObjectEquality(a, inst))
  {
    emitObjectEquality(a, inst);
    return;
  }
  if (inst->op == WIR_CALL && inst->quickOp == WIR_QUICK_ITERATOR_VALUE &&
      kindAt(a, inst, inst->base) == WIR_KIND_RANGE)
  {
    // A Range's iteratorValue(_) is the iterator itself.
    loadSlot(a, X0, inst->base + 1);
    storeSlot(a, inst->base, X0);
    return;
  }

  uint32_t slow1 = 0, slow2 = 0, done = 0;
  bool total = false;
  bool fast = inst->op == WIR_CALL && inst->numOp != WIR_NUM_NONE &&
              emitNumFastPath(a, inst, &slow1, &slow2, &done, &total);
  if (fast && total) return;
  if (fast)
  {
    if (slow1) patchHere(a, slow1);
    if (slow2) patchHere(a, slow2);
  }

  // The quick helper first: it neither allocates nor changes frames, so it
  // needs no saved ip, synced stack or reload. == and != that aren't on Nums
  // try Object's operators the same way, as in the x64 backend.
  const char* quick = NULL;
  if (inst->op == WIR_CALL && inst->quickOp != WIR_QUICK_NONE)
  {
    quick = wirQuickHelper(inst->quickOp);
  }
  else if (inst->op == WIR_CALL &&
           (inst->numOp == WIR_NUM_EQ || inst->numOp == WIR_NUM_NE))
  {
    WirKind kind = kindAt(a, inst, inst->base);
    if (kind == 0 || (kind & WIR_KIND_EQUALITY) != 0)
    {
      quick = inst->numOp == WIR_NUM_EQ ? "wrenAotQuickEqual" : "wrenAotQuickNotEqual";
    }
  }
  uint32_t quickDone = 0;
  uint32_t boolDone = 0;
  if (inst->op == WIR_CALL && inst->quickOp == WIR_QUICK_NOT)
  {
    WirKind kind = kindAt(a, inst, inst->base);
    bool knownBool = a->options->types != NULL && kind != 0 &&
                     (kind & ~WIR_KIND_BOOL) == 0;
    uint32_t notBool = emitBoolNot(a, inst->base, knownBool);
    if (knownBool) return;
    boolDone = b(a);
    patchHere(a, notBool);
  }
  if (quick != NULL)
  {
    Arg quickArgs[2] = { VM_ARG, arg(ARG_SLOT_ADDR, inst->base) };
    callHelper(a, quick, quickArgs, 2);
    movImm(a, X1, VAL_UNDEFINED);
    cmpReg(a, X0, X1);
    uint32_t miss = bcond(a, COND_EQ);
    storeSlot(a, inst->base, X0);
    quickDone = b(a);
    patchHere(a, miss);
  }

  // A small method of the module inline, ahead of the call.
  InlineReturns inlineReturns = { NULL, 0, 0 };
  if (quick == NULL && !fast) emitInlineCandidates(a, inst, &inlineReturns);

  saveIp(a, inst->next);
  syncStack(a, inst->depth);
  Arg args[6] = {
    VM_ARG, FIBER_ARG, arg(ARG_SLOT_ADDR, inst->base), arg(ARG_IMM, inst->argc),
    arg(ARG_CODE_U16, inst->operand),
    inst->op == WIR_SUPER ? arg(ARG_CONST_OBJ, inst->index)
    : inst->useCache      ? arg(ARG_CALL_CACHE, inst->site)
                          : arg(ARG_IMM, 0)
  };
  // A miss goes straight to wrenAotCallFill, which looks the method up once.
  uint32_t cachedDone = inst->useCache ? emitCachedCall(a, inst) : 0;
  callHelper(a, inst->useCache ? "wrenAotCallFill" : "wrenAotCall", args, 6);
  if (cachedDone) patchHere(a, cachedDone);
  returnIfStatus(a);
  reloadFrame(a);
  debugCheck(a);

  if (fast && done) patchHere(a, done);
  if (quickDone) patchHere(a, quickDone);
  if (boolDone) patchHere(a, boolDone);
  for (int i = 0; i < inlineReturns.count; i++) patchHere(a, inlineReturns.positions[i]);
  free(inlineReturns.positions);
}

// Returns S[src] from the frame. The common case inline: a frame that is not
// the fiber's last, with no open upvalue at or above S. Anything else goes to
// wrenAotReturn.
static void emitReturn(A64* a, int src)
{
  load(a, X0, FIBER, OFF_FIBER_OPENUPVALUES);
  uint32_t noUpvalues = cbz64(a, X0);
  load(a, X0, X0, OFF_UPVALUE_VALUE);
  cmpReg(a, X0, STACK);
  uint32_t slowUpvalue = bcond(a, COND_HS);
  patchHere(a, noUpvalues);
  mem(a, &LDRSW, X1, FIBER, OFF_FIBER_NUMFRAMES);
  cmpImm12(a, X1, 2);
  uint32_t slowLast = bcond(a, COND_LT);
  addImm(a, X1, X1, -1);
  mem(a, &STRW, X1, FIBER, OFF_FIBER_NUMFRAMES);
  loadSlot(a, X0, src);
  storeSlot(a, 0, X0);
  syncStack(a, 1);
  movImm(a, X0, WREN_AOT_RETURN);
  bTo(a, a->epilogue);
  patchHere(a, slowUpvalue);
  patchHere(a, slowLast);
  Arg args[3] = { VM_ARG, FIBER_ARG, arg(ARG_SLOT, src) };
  callHelper(a, "wrenAotReturn", args, 3);
  bTo(a, a->epilogue);
}

static void emitInst(A64* a, const WirInst* inst)
{
  int d = inst->depth;

  switch (inst->op)
  {
    case WIR_CONSTANT:
      load(a, X0, CONSTANTS, (int64_t)inst->index * 8);
      storeSlot(a, inst->dst, X0);
      break;

    case WIR_NULL:
    case WIR_FALSE:
    case WIR_TRUE:
      movImm(a, X0, inst->op == WIR_NULL ? VAL_NULL
                  : inst->op == WIR_FALSE ? VAL_FALSE : VAL_TRUE);
      storeSlot(a, inst->dst, X0);
      break;

    case WIR_MOVE:
      loadSlot(a, X0, inst->src);
      storeSlot(a, inst->dst, X0);
      break;

    case WIR_LOAD_UPVALUE:
      load(a, X0, UPVALUES, (int64_t)inst->index * 8);
      load(a, X0, X0, OFF_UPVALUE_VALUE);
      load(a, X0, X0, 0);
      storeSlot(a, inst->dst, X0);
      break;

    case WIR_STORE_UPVALUE:
      load(a, X1, UPVALUES, (int64_t)inst->index * 8);
      load(a, X1, X1, OFF_UPVALUE_VALUE);
      loadSlot(a, X0, inst->src);
      store(a, X1, 0, X0);
      break;

    case WIR_LOAD_MODULE_VAR:
      loadU16BigEndian(a, X1, CODE, inst->operand);
      load(a, X2, FN, OFF_FN_MODULE);
      load(a, X2, X2, OFF_MODULE_VARIABLES);
      loadIndexed(a, X0, X2, X1);
      storeSlot(a, inst->dst, X0);
      break;

    case WIR_STORE_MODULE_VAR:
      loadU16BigEndian(a, X1, CODE, inst->operand);
      load(a, X2, FN, OFF_FN_MODULE);
      load(a, X2, X2, OFF_MODULE_VARIABLES);
      loadSlot(a, X0, inst->src);
      storeIndexed(a, X2, X1, X0);
      break;

    case WIR_LOAD_FIELD:
      loadSlot(a, X2, inst->base);
      maskObject(a, X2);
      mem(a, &LDRB, X1, CODE, inst->operand);
      addImm(a, X2, X2, OFF_INSTANCE_FIELDS);
      loadIndexed(a, X0, X2, X1);
      storeSlot(a, inst->dst, X0);
      break;

    case WIR_STORE_FIELD:
      loadSlot(a, X2, inst->base);
      maskObject(a, X2);
      mem(a, &LDRB, X1, CODE, inst->operand);
      addImm(a, X2, X2, OFF_INSTANCE_FIELDS);
      loadSlot(a, X0, inst->src);
      storeIndexed(a, X2, X1, X0);
      break;

    case WIR_JUMP:
      bLabel(a, inst->target);
      break;

    case WIR_JUMP_IF_FALSY:
    case WIR_JUMP_IF_TRUTHY:
    {
      // A value the analysis proves is never falsy (or always is) needs no
      // test.
      WirKind kind = kindAt(a, inst, inst->src);
      const WirKind falsy = WIR_KIND_FALSE | WIR_KIND_NULL;
      bool jumpIfFalsy = inst->op == WIR_JUMP_IF_FALSY;
      if (a->options->types != NULL && kind != 0 && (kind & falsy) == 0)
      {
        if (!jumpIfFalsy) bLabel(a, inst->target);
        break;
      }
      if (a->options->types != NULL && kind != 0 && (kind & ~falsy) == 0)
      {
        if (jumpIfFalsy) bLabel(a, inst->target);
        break;
      }
      // Falsy means null or false, which are QNAN | 1 and QNAN | 2 (checked
      // in aotEmitA64): flip QNAN off, and they are the only values that
      // become 1 or 2.
      loadSlot(a, X0, inst->src);
      eorImm(a, X0, X0, VAL_QNAN);
      addImm(a, X0, X0, -1);
      cmpImm12(a, X0, 1);
      bcondLabel(a, jumpIfFalsy ? COND_LS : COND_HI, inst->target);
      break;
    }

    case WIR_CALL:
    case WIR_SUPER:
      emitCall(a, inst);
      break;

    case WIR_CLOSE_UPVALUE:
    {
      Arg args[2] = { FIBER_ARG, arg(ARG_SLOT_ADDR, inst->src) };
      callHelper(a, "wrenAotCloseUpvalues", args, 2);
      break;
    }

    case WIR_RETURN:
      emitReturn(a, inst->src);
      break;

    case WIR_CONSTRUCT:
    {
      syncStack(a, d);
      Arg args[2] = { VM_ARG, arg(ARG_SLOT_OBJ, 0) };
      callHelper(a, "wrenNewInstance", args, 2);
      storeSlot(a, 0, X0);
      break;
    }

    case WIR_FOREIGN_CONSTRUCT:
    {
      saveIp(a, inst->next);
      syncStack(a, d);
      Arg args[3] = { VM_ARG, FIBER_ARG, arg(ARG_REG, STACK) };
      callHelper(a, "wrenAotForeignConstruct", args, 3);
      reloadFrame(a);
      checkError(a);
      break;
    }

    case WIR_CLOSURE:
    {
      syncStack(a, d);
      Arg args[6] = {
        VM_ARG, FIBER_ARG, FRAME_ARG, arg(ARG_SLOT_ADDR, inst->dst),
        arg(ARG_CONST_OBJ, inst->index), arg(ARG_CODE_ADDR, inst->operand)
      };
      callHelper(a, "wrenAotMakeClosure", args, 6);
      break;
    }

    case WIR_CLASS:
    case WIR_FOREIGN_CLASS:
    {
      saveIp(a, inst->next);
      syncStack(a, d);
      Arg args[3] = {
        VM_ARG,
        arg(ARG_IMM, inst->op == WIR_CLASS ? inst->index : 0xFFFFFFFF),
        inst->op == WIR_CLASS ? arg(ARG_IMM, 0) : arg(ARG_MODULE, 0)
      };
      callHelper(a, "wrenAotCreateClass", args, 3);
      checkError(a);
      break;
    }

    case WIR_END_CLASS:
    {
      saveIp(a, inst->next);
      syncStack(a, d);
      Arg args[1] = { VM_ARG };
      callHelper(a, "wrenAotEndClass", args, 1);
      checkError(a);
      break;
    }

    case WIR_METHOD:
    {
      saveIp(a, inst->next);
      syncStack(a, d);
      Arg args[6] = {
        VM_ARG, arg(ARG_IMM, inst->index), arg(ARG_CODE_U16, inst->operand),
        arg(ARG_MODULE, 0), arg(ARG_SLOT_OBJ, d - 1), arg(ARG_SLOT, d - 2)
      };
      callHelper(a, "wrenAotBindMethod", args, 6);
      checkError(a);
      break;
    }

    case WIR_END_MODULE:
      load(a, X0, FN, OFF_FN_MODULE);
      store(a, VM, OFF_VM_LASTMODULE, X0);
      movImm(a, X0, VAL_NULL);
      storeSlot(a, inst->dst, X0);
      break;

    case WIR_IMPORT_MODULE:
    {
      saveIp(a, inst->next);
      syncStack(a, d);
      Arg importArgs[2] = { VM_ARG, arg(ARG_CONST, inst->index) };
      callHelper(a, "wrenAotImportModule", importArgs, 2);
      storeSlot(a, inst->dst, X0);
      checkError(a);
      Arg finishArgs[3] = { VM_ARG, FIBER_ARG, arg(ARG_SLOT_ADDR, inst->dst) };
      callHelper(a, "wrenAotFinishImport", finishArgs, 3);
      returnIfStatus(a);
      break;
    }

    case WIR_IMPORT_VARIABLE:
    {
      saveIp(a, inst->next);
      syncStack(a, d);
      Arg args[3] = { VM_ARG, arg(ARG_LAST_MODULE, 0), arg(ARG_CONST, inst->index) };
      callHelper(a, "wrenAotGetModuleVariable", args, 3);
      storeSlot(a, inst->dst, X0);
      checkError(a);
      break;
    }

    case WIR_INTERPRET:
      saveIp(a, inst->offset);
      bTo(a, a->interpretExit);
      break;

    case WIR_NOP:
      break;
  }
}

// CMP W0, #value for any non-negative 32-bit [value].
static void cmpW0(A64* a, int value)
{
  if (value < 4096)
  {
    emit(a, 0x7100001Fu | ((uint32_t)value << 10));   // CMP W0, #imm
  }
  else
  {
    movImm(a, X1, (uint32_t)value);
    emit(a, 0x6B01001Fu);                             // CMP W0, W1
  }
}

// B.EQ to a resume point, which may be more than 1 MB further on in a large
// function: an inverted branch over an unconditional B. Only re-entries pay
// for it; a fresh call tests offset 0 first.
static void beqLabelFar(A64* a, int target)
{
  uint32_t skip = bcond(a, COND_NE);
  bLabel(a, target);
  patchHere(a, skip);
}

// Entry dispatch: W0 holds frame->ip - code. Branches to the matching resume
// point, or to the interpreter exit if there is none.
static void emitDispatch(A64* a, const int* offsets, int count)
{
  if (count <= 4)
  {
    for (int i = 0; i < count; i++)
    {
      cmpW0(a, offsets[i]);
      beqLabelFar(a, offsets[i]);
    }
    bTo(a, a->interpretExit);
    return;
  }

  int mid = count / 2;
  cmpW0(a, offsets[mid]);
  beqLabelFar(a, offsets[mid]);
  uint32_t toLeft = bcond(a, COND_LT);
  emitDispatch(a, offsets + mid + 1, count - mid - 1);
  patchHere(a, toLeft);
  emitDispatch(a, offsets, mid);
}

// The frame layout --------------------------------------------------------------------------

// STP / LDP of 64-bit registers: [base + offset].
static void stp(A64* a, int rt1, int rt2, int offset)
{
  emit(a, 0xA9000000u | (((uint32_t)(offset / 8) & 0x7F) << 15) |
          ((uint32_t)rt2 << 10) | ((uint32_t)SP << 5) | (uint32_t)rt1);
}

static void ldp(A64* a, int rt1, int rt2, int offset)
{
  emit(a, 0xA9400000u | (((uint32_t)(offset / 8) & 0x7F) << 15) |
          ((uint32_t)rt2 << 10) | ((uint32_t)SP << 5) | (uint32_t)rt1);
}

// The callee-saved pairs below X29/X30, at [sp + 16], [sp + 32]...
static const int savedPairs[4][2] = {
  { X19, X20 }, { X21, X22 }, { X23, X24 }, { X25, X26 }
};

typedef struct
{
  // Ends of the prologue instructions, from the function start: the STP of
  // X29/X30, MOV X29, SP, then one per saved pair.
  uint32_t prolog[6];

  // Where the shared epilogue starts, and the ends of its instructions: one
  // LDP per saved pair (last pair first), the LDP of X29/X30, RET.
  uint32_t epilogueStart;
  uint32_t epilogue[6];
} Prolog;

static void emitPrologue(A64* a, Prolog* prolog, uint32_t start)
{
  // STP X29, X30, [SP, #-FRAME_SIZE]!
  emit(a, 0xA9800000u | (((uint32_t)(-FRAME_SIZE / 8) & 0x7F) << 15) |
          ((uint32_t)LR << 10) | ((uint32_t)SP << 5) | (uint32_t)FP);
  prolog->prolog[0] = here(a) - start;
  emit(a, 0x910003FDu);   // MOV X29, SP
  prolog->prolog[1] = here(a) - start;
  for (int i = 0; i < 4; i++)
  {
    stp(a, savedPairs[i][0], savedPairs[i][1], 16 + 16 * i);
    prolog->prolog[2 + i] = here(a) - start;
  }
}

static void emitEpilogue(A64* a, Prolog* prolog, uint32_t start)
{
  prolog->epilogueStart = here(a) - start;
  int n = 0;
  for (int i = 3; i >= 0; i--)
  {
    ldp(a, savedPairs[i][0], savedPairs[i][1], 16 + 16 * i);
    prolog->epilogue[n++] = here(a) - start;
  }
  // LDP X29, X30, [SP], #FRAME_SIZE
  emit(a, 0xA8C00000u | (((uint32_t)(FRAME_SIZE / 8) & 0x7F) << 15) |
          ((uint32_t)LR << 10) | ((uint32_t)SP << 5) | (uint32_t)FP);
  prolog->epilogue[n++] = here(a) - start;
  emit(a, 0xD65F03C0u);   // RET
  prolog->epilogue[n++] = here(a) - start;
}

// DWARF call frame information (.eh_frame) ------------------------------------------
//
// One CIE for the whole object, written with the first function, then an FDE
// per function. DWARF register numbers are X0-X30 = 0-30, SP = 31. The code
// alignment factor is 4, so advances count instructions.

#define DW_CFA_advance_loc      0x40
#define DW_CFA_offset           0x80
#define DW_CFA_restore          0xC0
#define DW_CFA_advance_loc1     0x02
#define DW_CFA_advance_loc2     0x03
#define DW_CFA_advance_loc4     0x04
#define DW_CFA_remember_state   0x0A
#define DW_CFA_restore_state    0x0B
#define DW_CFA_def_cfa          0x0C
#define DW_CFA_def_cfa_offset   0x0E
#define DW_EH_PE_pcrel_sdata4   0x1B

static void uleb(AotBytes* bytes, uint32_t value)
{
  do
  {
    uint8_t byte = value & 0x7F;
    value >>= 7;
    if (value != 0) byte |= 0x80;
    aotBytesByte(bytes, byte);
  } while (value != 0);
}

// Advances the CFI location to byte offset [to].
static void advanceTo(AotBytes* cfi, uint32_t* at, uint32_t to)
{
  uint32_t delta = (to - *at) / 4;
  *at = to;
  if (delta == 0) return;
  if (delta < 64) aotBytesByte(cfi, (uint8_t)(DW_CFA_advance_loc | delta));
  else if (delta < 256) { aotBytesByte(cfi, DW_CFA_advance_loc1); aotBytesByte(cfi, (uint8_t)delta); }
  else if (delta < 65536) { aotBytesByte(cfi, DW_CFA_advance_loc2); aotBytesU16(cfi, (uint16_t)delta); }
  else { aotBytesByte(cfi, DW_CFA_advance_loc4); aotBytesU32(cfi, delta); }
}

static void defCfaOffset(AotBytes* cfi, uint32_t offset)
{
  aotBytesByte(cfi, DW_CFA_def_cfa_offset);
  uleb(cfi, offset);
}

// Register [reg] is saved at CFA - [below].
static void savedAt(AotBytes* cfi, int reg, uint32_t below)
{
  aotBytesByte(cfi, (uint8_t)(DW_CFA_offset | reg));
  uleb(cfi, below / 8);
}

// Pads a CIE or FDE that starts at [start] to a multiple of 8 bytes with
// DW_CFA_nop, then fills in its length.
static void finishEntry(AotBytes* eh, size_t start)
{
  while ((eh->length - start) % 8 != 0) aotBytesByte(eh, 0);
  aotBytesPatchU32(eh, start, (uint32_t)(eh->length - start - 4));
}

// The CIE, once per object, then the start of an FDE for the function at
// [start, end); returns the FDE's offset for finishEntry.
static size_t beginFde(A64* a, uint32_t start, uint32_t end)
{
  AotBytes* eh = &a->object->sections[AOT_SECTION_EH_FRAME].bytes;

  if (eh->length == 0)
  {
    // CIE: CFA = SP, return address in X30.
    aotBytesU32(eh, 0);                     // Length, patched.
    aotBytesU32(eh, 0);                     // CIE id.
    aotBytesByte(eh, 1);                    // Version.
    aotBytesPut(eh, "zR", 3);               // Augmentation.
    uleb(eh, 4);                            // Code alignment.
    aotBytesByte(eh, 0x78);                 // Data alignment: sleb -8.
    uleb(eh, LR);                           // Return address column.
    uleb(eh, 1);                            // Augmentation data length.
    aotBytesByte(eh, DW_EH_PE_pcrel_sdata4); // FDE address encoding.
    aotBytesByte(eh, DW_CFA_def_cfa); uleb(eh, SP); uleb(eh, 0);
    finishEntry(eh, 0);
  }

  size_t fde = eh->length;
  aotBytesU32(eh, 0);                       // Length, patched.
  aotBytesU32(eh, (uint32_t)(eh->length));  // Back to the CIE at offset 0.
  aotObjectReloc(a->object, AOT_SECTION_EH_FRAME, (uint32_t)eh->length,
                 a->object->sections[AOT_SECTION_TEXT].symbol, AOT_RELOC_PC32);
  aotBytesU32(eh, start);                   // PC begin (addend: the offset).
  aotBytesU32(eh, end - start);             // PC range.
  uleb(eh, 0);                              // No augmentation data.
  return fde;
}

static void emitEhFrame(A64* a, const Prolog* prolog, uint32_t start,
                        uint32_t end)
{
  AotBytes* eh = &a->object->sections[AOT_SECTION_EH_FRAME].bytes;
  size_t fde = beginFde(a, start, end);

  uint32_t at = 0;
  advanceTo(eh, &at, prolog->prolog[0]);
  defCfaOffset(eh, FRAME_SIZE);
  savedAt(eh, FP, FRAME_SIZE);
  savedAt(eh, LR, FRAME_SIZE - 8);
  for (int i = 0; i < 4; i++)
  {
    advanceTo(eh, &at, prolog->prolog[2 + i]);
    savedAt(eh, savedPairs[i][0], FRAME_SIZE - 16 - 16 * i);
    savedAt(eh, savedPairs[i][1], FRAME_SIZE - 24 - 16 * i);
  }

  // The shared epilogue sits in the middle of the function: unwind its
  // steps, then restore the body's rules for the code after the RET.
  advanceTo(eh, &at, prolog->epilogueStart);
  aotBytesByte(eh, DW_CFA_remember_state);
  int n = 0;
  for (int i = 3; i >= 0; i--)
  {
    advanceTo(eh, &at, prolog->epilogue[n++]);
    aotBytesByte(eh, (uint8_t)(DW_CFA_restore | savedPairs[i][0]));
    aotBytesByte(eh, (uint8_t)(DW_CFA_restore | savedPairs[i][1]));
  }
  advanceTo(eh, &at, prolog->epilogue[n++]);
  defCfaOffset(eh, 0);
  aotBytesByte(eh, (uint8_t)(DW_CFA_restore | FP));
  aotBytesByte(eh, (uint8_t)(DW_CFA_restore | LR));
  advanceTo(eh, &at, prolog->epilogue[n++]);
  aotBytesByte(eh, DW_CFA_restore_state);

  finishEntry(eh, fde);
}

// Unboxed variants (milestone 9f) ---------------------------------------------------------
//
// As in the x64 backend: the variant is a local function ahead of the generic
// entry, with its slots as doubles in its own frame, and a convention of its
// own used only by the guard and by itself:
//
//   X1   the address of the caller's slots: argument a is at [X1 + 8a]
//   X2   the recursion depth
//   W0   on return: 0 with the result in D0, or 1 if the variant gave up
//
// Its frame: X29 and X30, then a slot per WIR slot, then the depth. It keeps
// nothing in registers across a call, so it saves nothing else.

static int64_t variantSlot(int slot) { return 16 + 8 * (int64_t)slot; }

static int variantHelperOp(WirNumOp op)
{
  switch (op)
  {
    case WIR_NUM_MOD: return WREN_AOT_NUM_MOD;
    case WIR_NUM_AND: return WREN_AOT_NUM_AND;
    case WIR_NUM_OR:  return WREN_AOT_NUM_OR;
    case WIR_NUM_XOR: return WREN_AOT_NUM_XOR;
    case WIR_NUM_SHL: return WREN_AOT_NUM_SHL;
    case WIR_NUM_SHR: return WREN_AOT_NUM_SHR;
    case WIR_NUM_NOT: return WREN_AOT_NUM_NOT;
    default:          return -1;
  }
}

// BL to a position already emitted.
static void blTo(A64* a, uint32_t target)
{
  uint32_t position = here(a);
  emit(a, 0x94000000u);
  patchTo(a, position, target);
}

// Emits the variant of [a->function] as the local function [name]__v and
// returns its start, or -1 if this backend can't (then there is no guard).
static int64_t emitVariant(A64* a, const char* name, const WirVariant* v)
{
  const WirFunction* f = a->function;
  const WirTypes* types = &v->types;
  int slots = types->slots;

  int64_t depthAt = variantSlot(slots);
  int64_t size = (depthAt + 8 + 15) & ~(int64_t)15;
  if (size >= 4096) return -1;

  // Its own labels and fixups: the generic entry's come after.
  A64 va = *a;
  va.labels = (int*)malloc(sizeof(int) * (f->fn->code.count + 1));
  for (int i = 0; i <= f->fn->code.count; i++) va.labels[i] = -1;
  va.fixups = NULL;
  va.fixupCount = 0;
  va.fixupCapacity = 0;
  va.error = NULL;

  while (va.code->length % 16 != 0) emit(&va, 0xD4200000u);
  uint32_t start = here(&va);
  char vName[176];
  snprintf(vName, sizeof(vName), "%s__v", name);
  int symbol = aotObjectDefine(va.object, vName, AOT_SECTION_TEXT, start, false, true);

  addImm(&va, SP, SP, -size);
  uint32_t allocated = here(&va);
  stp(&va, FP, LR, 0);
  uint32_t saved = here(&va);
  emit(&va, 0x910003FDu);                         // MOV X29, SP
  uint32_t overEpilogue = b(&va);
  uint32_t epilogue = here(&va);
  ldp(&va, FP, LR, 0);
  uint32_t restored = here(&va);
  addImm(&va, SP, SP, size);
  uint32_t freed = here(&va);
  emit(&va, 0xD65F03C0u);                         // RET
  uint32_t epilogueEnd = here(&va);
  patchHere(&va, overEpilogue);

  // Too deep for the native stack: give up.
  cmpImm12(&va, X2, WREN_AOT_VARIANT_MAX_DEPTH);
  uint32_t shallow = bcond(&va, COND_LE);
  movImm(&va, X0, 1);
  bTo(&va, epilogue);
  patchHere(&va, shallow);
  store(&va, SP, depthAt, X2);
  for (int arg = 1; arg <= v->arity; arg++)
  {
    load(&va, X0, X1, 8 * arg);
    store(&va, SP, variantSlot(arg), X0);
  }

  for (int i = 0; i < f->count; i++)
  {
    const WirInst* inst = &f->insts[i];
    va.labels[inst->offset] = (int)here(&va);

    bool live = false;
    for (int s = 0; s < inst->depth && s < slots; s++)
    {
      if (wirKindOf(types, i, s) != 0) live = true;
    }
    if (!live) continue;

    switch (inst->op)
    {
      case WIR_CONSTANT:
        movImm(&va, X0, (uint64_t)f->fn->constants.data[inst->index]);
        store(&va, SP, variantSlot(inst->dst), X0);
        break;

      case WIR_MOVE:
        if (!v->isSelf[i * slots + inst->src])
        {
          load(&va, X0, SP, variantSlot(inst->src));
          store(&va, SP, variantSlot(inst->dst), X0);
        }
        break;

      case WIR_JUMP:
      case WIR_JUMP_IF_TRUTHY:   // A Num is always truthy.
        bLabel(&va, inst->target);
        break;

      case WIR_JUMP_IF_FALSY:    // ...and never falsy.
        break;

      case WIR_CALL:
      {
        int base = inst->base;
        if (inst->numOp == WIR_NUM_NONE)
        {
          // A self call.
          addImm(&va, X1, SP, variantSlot(base));
          load(&va, X2, SP, depthAt);
          addImm(&va, X2, X2, 1);
          blTo(&va, start);
          cbnz32Far(&va, X0, epilogue);                 // W0 is already 1.
          mem(&va, &STRD, D0, SP, variantSlot(base));
          break;
        }
        if (inst->fusedBranch)
        {
          const WirInst* jump = inst + 1;
          int cond = numCondition(inst->numOp);
          mem(&va, &LDRD, D0, SP, variantSlot(base));
          mem(&va, &LDRD, D1, SP, variantSlot(base + 1));
          fcmp(&va, D0, D1);
          bcondLabel(&va, jump->op == WIR_JUMP_IF_TRUTHY ? cond : invert(cond),
                     jump->target);
          bLabel(&va, inst[2].offset);
          i++;   // The jump is done.
          break;
        }
        switch (inst->numOp)
        {
          case WIR_NUM_ADD: case WIR_NUM_SUB: case WIR_NUM_MUL: case WIR_NUM_DIV:
          {
            uint32_t op = inst->numOp == WIR_NUM_ADD ? 0x1E602800u
                        : inst->numOp == WIR_NUM_SUB ? 0x1E603800u
                        : inst->numOp == WIR_NUM_MUL ? 0x1E600800u : 0x1E601800u;
            mem(&va, &LDRD, D0, SP, variantSlot(base));
            mem(&va, &LDRD, D1, SP, variantSlot(base + 1));
            fop(&va, op, D0, D0, D1);
            mem(&va, &STRD, D0, SP, variantSlot(base));
            break;
          }
          case WIR_NUM_NEG:
            load(&va, X0, SP, variantSlot(base));
            eorImm(&va, X0, X0, VAL_SIGN);
            store(&va, SP, variantSlot(base), X0);
            break;
          default:
            movImm(&va, X0, (uint64_t)variantHelperOp(inst->numOp));
            load(&va, X1, SP, variantSlot(base));
            load(&va, X2, SP, variantSlot(inst->argc == 2 ? base + 1 : base));
            call(&va, "wrenAotVariantNumOp");
            store(&va, SP, variantSlot(base), X0);
            break;
        }
        break;
      }

      case WIR_RETURN:
        mem(&va, &LDRD, D0, SP, variantSlot(inst->src));
        movImm(&va, X0, 0);
        bTo(&va, epilogue);
        break;

      default:
        break;
    }
  }
  movImm(&va, X0, 1);   // Not reached; give up if it is.
  bTo(&va, epilogue);
  uint32_t end = here(&va);

  for (int i = 0; i < va.fixupCount && va.error == NULL; i++)
  {
    int target = va.labels[va.fixups[i].target];
    if (target < 0) va.error = "variant: jump to an instruction with no code";
    else patchTo(&va, va.fixups[i].position, (uint32_t)target);
  }
  free(va.labels);
  free(va.fixups);
  if (va.error != NULL)
  {
    a->error = va.error;
    return -1;
  }
  aotObjectSetSize(va.object, symbol, end - start);

  AotBytes* eh = &va.object->sections[AOT_SECTION_EH_FRAME].bytes;
  size_t fde = beginFde(&va, start, end);
  uint32_t at = 0;
  advanceTo(eh, &at, allocated - start);
  defCfaOffset(eh, (uint32_t)size);
  advanceTo(eh, &at, saved - start);
  savedAt(eh, FP, (uint32_t)size);
  savedAt(eh, LR, (uint32_t)size - 8);
  advanceTo(eh, &at, epilogue - start);
  aotBytesByte(eh, DW_CFA_remember_state);
  advanceTo(eh, &at, restored - start);
  aotBytesByte(eh, (uint8_t)(DW_CFA_restore | FP));
  aotBytesByte(eh, (uint8_t)(DW_CFA_restore | LR));
  advanceTo(eh, &at, freed - start);
  defCfaOffset(eh, 0);
  advanceTo(eh, &at, epilogueEnd - start);
  aotBytesByte(eh, DW_CFA_restore_state);
  finishEntry(eh, fde);
  return start;
}

// At a fresh call of the generic entry: if the guesses hold, the variant at
// [variantStart] does the whole call; otherwise, or if it gave up, the
// generic code runs from offset 0. A variant that gave up is not tried again
// for this function (ObjFn.aotVariantOff).
static void emitVariantGuard(A64* a, const WirVariant* v, uint32_t variantStart)
{
  const WirFunction* f = a->function;

  mem(a, &LDRB, X0, FN, OFF_FN_AOTVARIANTOFF);
  addFixup(a, cbnz32(a, X0), 0);

  movImm(a, QNAN_REG, VAL_QNAN);
  for (int arg = 1; arg <= v->arity; arg++)
  {
    loadSlot(a, X0, arg);
    addFixup(a, branchUnlessNum(a, X0), 0);
  }

  // One check per method name the body calls on `this`.
  const uint8_t* code = f->fn->code.data;
  for (int i = 0; i < f->count; i++)
  {
    if (!v->selfCall[i]) continue;
    int operand = f->insts[i].operand;
    bool seen = false;
    for (int j = 0; j < i; j++)
    {
      int other = f->insts[j].operand;
      if (v->selfCall[j] && code[other] == code[operand] &&
          code[other + 1] == code[operand + 1])
      {
        seen = true;
      }
    }
    if (seen) continue;
    Arg args[4] = { VM_ARG, arg(ARG_SLOT, 0), arg(ARG_CODE_U16, operand),
                    arg(ARG_REG, FN) };
    callHelper(a, "wrenAotIsSelfMethodCall", args, 4);
    emit(a, 0x53001C00u);                         // UXTB W0, W0: a bool.
    addFixup(a, cbz32(a, X0), 0);
  }

  movReg(a, X1, STACK);
  movImm(a, X2, 0);
  blTo(a, variantStart);
  uint32_t gaveUp = cbnz32(a, X0);
  addToDword(a, X1, VM, OFF_VM_VARIANTCALLS, 1);
  mem(a, &STRD, D0, STACK, slotOffset(0));
  emitReturn(a, 0);

  patchHere(a, gaveUp);
  movImm(a, X0, 1);
  mem(a, &STRB, X0, FN, OFF_FN_AOTVARIANTOFF);
  bLabel(a, 0);
}

bool aotEmitA64(AotObject* object, const char* name,
                const WirFunction* function, const AotMachineOptions* options,
                const char** error)
{
  // Facts the generated code relies on.
  if (VAL_TRUE != VAL_FALSE + 1 || VAL_FALSE != VAL_NULL + 1 ||
      VAL_NULL != (VAL_QNAN | 1))
  {
    *error = "unexpected value encoding";
    return false;
  }

  A64 a;
  memset(&a, 0, sizeof(a));
  a.object = object;
  a.code = &object->sections[AOT_SECTION_TEXT].bytes;
  a.function = function;
  AotMachineOptions noOptions;
  memset(&noOptions, 0, sizeof(noOptions));
  a.options = options != NULL ? options : &noOptions;

  ObjFn* fn = function->fn;
  a.labels = (int*)malloc(sizeof(int) * (fn->code.count + 1));
  for (int i = 0; i <= fn->code.count; i++) a.labels[i] = -1;

  // The variant first, so the entry's code is one range.
  const WirVariant* variant = a.options->variant;
  int64_t variantStart = variant != NULL ? emitVariant(&a, name, variant) : -1;
  if (a.error != NULL)
  {
    free(a.labels);
    *error = a.error;
    return false;
  }

  // BRK #0 between functions.
  while (a.code->length % 16 != 0) emit(&a, 0xD4200000u);
  uint32_t start = here(&a);
  int symbol = aotObjectDefine(object, name, AOT_SECTION_TEXT, start, true, true);

  Prolog prolog;
  memset(&prolog, 0, sizeof(prolog));
  emitPrologue(&a, &prolog, start);

  // Pin the arguments and the frame's values.
  movReg(&a, VM, X0);
  movReg(&a, FIBER, X1);
  movReg(&a, FRAME, X2);
  load(&a, X0, FRAME, OFF_FRAME_CLOSURE);
  addImm(&a, UPVALUES, X0, OFF_CLOSURE_UPVALUES);
  load(&a, FN, X0, OFF_CLOSURE_FN);
  load(&a, CODE, FN, OFF_FN_CODE);
  load(&a, CONSTANTS, FN, OFF_FN_CONSTANTS);
  load(&a, STACK, FRAME, OFF_FRAME_STACKSTART);

  // The shared exits come first so the body only ever branches back to them.
  uint32_t overExits = b(&a);
  a.interpretExit = here(&a);
  movImm(&a, X0, WREN_AOT_INTERPRET);
  a.epilogue = here(&a);
  emitEpilogue(&a, &prolog, start);
  a.errorExit = here(&a);
  movImm(&a, X0, WREN_AOT_ERROR);
  bTo(&a, a.epilogue);
  patchHere(&a, overExits);

  // While the debugger's line hook is on, the interpreter runs the frame.
  debugCheck(&a);

  // Enter at the resume point frame->ip names.
  load(&a, X0, FRAME, OFF_FRAME_IP);
  alu(&a, 0xCB, X0, X0, CODE);
  int* resumes = (int*)malloc(sizeof(int) * (function->count + 1));
  int resumeCount = 0;
  // An inlinable function also needs an entry at each call, where an inline
  // copy of it can bail to.
  bool bailEntries = a.options->module != NULL &&
                     a.options->module->inlinable[a.options->self];
  for (int i = 0; i < function->count; i++)
  {
    const WirInst* inst = &function->insts[i];
    if (inst->isResume ||
        (bailEntries && (inst->op == WIR_CALL || inst->op == WIR_SUPER)))
    {
      resumes[resumeCount++] = inst->offset;
    }
  }
  // A fresh call starts at offset 0: test that before the search.
  if (resumeCount > 0 && resumes[0] == 0)
  {
    if (variantStart >= 0)
    {
      uint32_t toGuard = cbz32(&a, X0);
      emitDispatch(&a, resumes + 1, resumeCount - 1);
      patchHere(&a, toGuard);
      emitVariantGuard(&a, variant, (uint32_t)variantStart);
    }
    else
    {
      addFixup(&a, cbz32(&a, X0), 0);
      emitDispatch(&a, resumes + 1, resumeCount - 1);
    }
  }
  else
  {
    emitDispatch(&a, resumes, resumeCount);
  }
  free(resumes);

  for (int i = 0; i < function->count; i++)
  {
    const WirInst* inst = &function->insts[i];
    a.labels[inst->offset] = (int)here(&a);
    emitInst(&a, inst);
  }
  // Every path ends in a return or a branch, but stay safe.
  bTo(&a, a.interpretExit);
  uint32_t end = here(&a);

  for (int i = 0; i < a.fixupCount && a.error == NULL; i++)
  {
    int target = a.labels[a.fixups[i].target];
    if (target < 0)
    {
      a.error = "jump to an instruction with no code";
      break;
    }
    patchTo(&a, a.fixups[i].position, (uint32_t)target);
  }

  if (a.error == NULL)
  {
    aotObjectSetSize(object, symbol, end - start);
    emitEhFrame(&a, &prolog, start, end);
  }

  free(a.labels);
  free(a.fixups);
  if (a.error != NULL)
  {
    *error = a.error;
    return false;
  }
  return true;
}

#else // !WREN_NAN_TAGGING

bool aotEmitA64(AotObject* object, const char* name,
                const WirFunction* function, const AotMachineOptions* options,
                const char** error)
{
  (void)object; (void)name; (void)function; (void)options;
  *error = "wren_aot was built without WREN_NAN_TAGGING";
  return false;
}

void aotA64WriteLayoutCheck(AotBuffer* out, const char* table)
{
  aotWriteLayoutCheck(out, "1", "", table);
}

#endif
