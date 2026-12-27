#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wren_aot_x64.h"
#include "wren_aot.h"
#include "wren_vm.h"
#include "wren_aot_layout.h"

// The machine code works on NaN-tagged values. A wren_aot built without NaN
// tagging still compiles, but this backend then refuses every function.
#if WREN_NAN_TAGGING

// Registers ----------------------------------------------------------------------

enum
{
  RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI,
  R8, R9, R10, R11, R12, R13, R14, R15
};

enum { XMM0 = 0, XMM1 = 1 };

// Condition codes for Jcc and SETcc.
enum
{
  CC_B = 0x2, CC_AE = 0x3, CC_E = 0x4, CC_NE = 0x5, CC_BE = 0x6, CC_A = 0x7,
  CC_P = 0xA, CC_NP = 0xB, CC_L = 0xC, CC_GE = 0xD, CC_LE = 0xE, CC_G = 0xF
};

// What differs between x64 calling conventions. Native code keeps the values
// it uses everywhere in callee-saved registers ("pinned"); RAX, RCX, RDX, R10
// and R11 are scratch, and never hold anything across a call.
//
// A convention with too few callee-saved registers keeps the least used
// values in spill slots in the native frame instead: SPILL(n) is [rsp +
// spillBase + 8n]. Only values that never change after entry may be spilled,
// and vm, fiber, frame and stack must be registers (they are passed as
// ARG_PINNED and used as bases everywhere).
#define SPILL(n) (16 + (n))
#define IS_SPILL(pin) ((pin) >= 16)

typedef struct
{
  int argRegs[6];
  int numArgRegs;
  int shadowSpace;     // Bytes the caller reserves above the stack arguments.
  int maxStackArgs;    // Stack argument slots reserved above the shadow space.
  int saved[8];        // Callee-saved registers pushed by the prologue.
  int numSaved;
  int frameAlloc;      // Bytes the prologue subtracts from RSP after pushing.
  int spillBase;       // Offset from RSP of SPILL(0).

  // Pinned values: registers, or SPILL(n).
  int vm, fiber, frame, stack, code, constants, upvalues, fn;
} Abi;

static const Abi win64 = {
  { RCX, RDX, R8, R9 }, 4,
  32, 2,
  { RBX, RBP, RDI, RSI, R12, R13, R14, R15 }, 8,
  // 8 pushes leave RSP 8 bytes off 16-byte alignment; 56 bytes realigns it
  // and leaves room for the shadow space and two stack arguments.
  56, 48,
  RBX, RSI, RDI, R12, R13, R14, R15, RBP
};

// System V has six callee-saved registers; RSI and RDI carry arguments.
static const Abi sysv = {
  { RDI, RSI, RDX, RCX, R8, R9 }, 6,
  0, 0,
  { RBX, RBP, R12, R13, R14, R15 }, 6,
  // 6 pushes leave RSP 8 bytes off 16-byte alignment; 24 bytes realigns it
  // and holds the two spill slots.
  24, 0,
  RBX, R12, R13, R14, R15, RBP, SPILL(1), SPILL(0)
};

// VM layout ------------------------------------------------------------------------
//
// The offsets and values the machine code depends on are in wren_aot_layout.h.

void aotX64WriteLayoutCheck(AotBuffer* out, AotX64Target target,
                            const char* table)
{
  if (target != AOT_X64_SYSV)
  {
    aotWriteLayoutCheck(out,
      "defined(_WIN64) && (defined(_M_X64) || defined(__x86_64__))",
      "Windows x64", table);
  }
  else
  {
    aotWriteLayoutCheck(out,
      "!defined(_WIN32) && defined(__x86_64__) && !defined(__ILP32__)",
      "x86-64 System V", table);
  }
}

// Encoder ----------------------------------------------------------------------------

typedef struct
{
  uint32_t position;  // Of the rel32 field.
  int target;         // Bytecode offset.
} Fixup;

typedef struct
{
  AotObject* object;
  AotBytes* code;
  AotX64Target target;
  const Abi* abi;
  const WirFunction* function;
  // What to specialize with (milestone 9f); never NULL here.
  const AotMachineOptions* options;

  int* labels;        // Code position of each bytecode offset, or -1.
  Fixup* fixups;
  int fixupCount;
  int fixupCapacity;

  // Positions of the shared exits.
  uint32_t interpretExit;   // Returns WREN_AOT_INTERPRET.
  uint32_t epilogue;        // Returns EAX.
  uint32_t errorExit;       // Returns WREN_AOT_ERROR.

  // In an inline body: whether R9 still holds the callee's fn (until the
  // body's first call; nothing else in a body uses R9).
  bool calleeFnLive;

  const char* error;
} X64;

static uint32_t here(X64* x) { return (uint32_t)x->code->length; }
static void emit8(X64* x, uint8_t value) { aotBytesByte(x->code, value); }
static void emit32(X64* x, uint32_t value) { aotBytesU32(x->code, value); }

static void emitRex(X64* x, int w, int reg, int index, int base)
{
  uint8_t rex = (uint8_t)(0x40 | (w << 3) | (((reg >> 3) & 1) << 2) |
                          (((index >> 3) & 1) << 1) | ((base >> 3) & 1));
  if (rex != 0x40) emit8(x, rex);
}

// ModRM (and SIB and displacement) for [base + index * 8 + disp], with no
// index when [index] is -1.
static void emitMem(X64* x, int reg, int base, int index, int32_t disp)
{
  bool sib = index >= 0 || (base & 7) == RSP;
  int mod = (disp == 0 && (base & 7) != RBP) ? 0
          : (disp >= -128 && disp <= 127) ? 1 : 2;
  emit8(x, (uint8_t)((mod << 6) | ((reg & 7) << 3) | (sib ? 4 : (base & 7))));
  if (sib)
  {
    int scale = index >= 0 ? 3 : 0;
    int idx = index >= 0 ? (index & 7) : 4;
    emit8(x, (uint8_t)((scale << 6) | (idx << 3) | (base & 7)));
  }
  if (mod == 1) emit8(x, (uint8_t)disp);
  else if (mod == 2) emit32(x, (uint32_t)disp);
}

// An instruction with a memory operand: [prefix] REX opcode ModRM...
static void opMem(X64* x, int prefix, int w, int op1, int op2, int reg,
                  int base, int index, int32_t disp)
{
  if (prefix) emit8(x, (uint8_t)prefix);
  emitRex(x, w, reg, index < 0 ? 0 : index, base);
  emit8(x, (uint8_t)op1);
  if (op2 >= 0) emit8(x, (uint8_t)op2);
  emitMem(x, reg, base, index, disp);
}

// An instruction with two register operands (ModRM mod = 11).
static void opReg(X64* x, int prefix, int w, int op1, int op2, int reg, int rm)
{
  if (prefix) emit8(x, (uint8_t)prefix);
  emitRex(x, w, reg, 0, rm);
  emit8(x, (uint8_t)op1);
  if (op2 >= 0) emit8(x, (uint8_t)op2);
  emit8(x, (uint8_t)(0xC0 | ((reg & 7) << 3) | (rm & 7)));
}

static void load(X64* x, int reg, int base, int32_t disp)
{
  opMem(x, 0, 1, 0x8B, -1, reg, base, -1, disp);
}

static void loadIndexed(X64* x, int reg, int base, int index, int32_t disp)
{
  opMem(x, 0, 1, 0x8B, -1, reg, base, index, disp);
}

static void store(X64* x, int base, int32_t disp, int reg)
{
  opMem(x, 0, 1, 0x89, -1, reg, base, -1, disp);
}

static void storeIndexed(X64* x, int base, int index, int32_t disp, int reg)
{
  opMem(x, 0, 1, 0x89, -1, reg, base, index, disp);
}

static void lea(X64* x, int reg, int base, int32_t disp)
{
  opMem(x, 0, 1, 0x8D, -1, reg, base, -1, disp);
}

static void movReg(X64* x, int dst, int src)
{
  opReg(x, 0, 1, 0x89, -1, src, dst);
}

static void movImm(X64* x, int reg, uint64_t value)
{
  if (value <= 0xFFFFFFFFu)
  {
    // mov r32, imm32 zero-extends.
    emitRex(x, 0, 0, 0, reg);
    emit8(x, (uint8_t)(0xB8 + (reg & 7)));
    emit32(x, (uint32_t)value);
  }
  else
  {
    emitRex(x, 1, 0, 0, reg);
    emit8(x, (uint8_t)(0xB8 + (reg & 7)));
    aotBytesU64(x->code, value);
  }
}

// ALU op on two 64-bit registers: dst = dst op src. [op] is the "r/m, reg"
// opcode: 0x01 add, 0x09 or, 0x21 and, 0x29 sub, 0x31 xor, 0x39 cmp.
static void alu(X64* x, int op, int dst, int src)
{
  opReg(x, 0, 1, op, -1, src, dst);
}

static void cmpImm8(X64* x, int reg, int8_t value)
{
  opReg(x, 0, 1, 0x83, -1, 7, reg);
  emit8(x, (uint8_t)value);
}

static void cmp32Imm(X64* x, int reg, int32_t value)
{
  opReg(x, 0, 0, 0x81, -1, 7, reg);
  emit32(x, (uint32_t)value);
}

static void test32(X64* x, int a, int b)
{
  opReg(x, 0, 0, 0x85, -1, b, a);
}

static void movzx8(X64* x, int reg, int base, int32_t disp)
{
  opMem(x, 0, 0, 0x0F, 0xB6, reg, base, -1, disp);
}

// reg = the big-endian u16 at [base + disp], zero-extended.
static void loadU16BigEndian(X64* x, int reg, int base, int32_t disp)
{
  opMem(x, 0, 0, 0x0F, 0xB7, reg, base, -1, disp);   // movzx r32, word
  opReg(x, 0x66, 0, 0xC1, -1, 0, reg);                // rol r16, 8
  emit8(x, 8);
}

// Jumps. Each returns the position of its rel32 field for patching.
static uint32_t jcc(X64* x, int cc)
{
  emit8(x, 0x0F);
  emit8(x, (uint8_t)(0x80 + cc));
  uint32_t position = here(x);
  emit32(x, 0);
  return position;
}

static uint32_t jmp(X64* x)
{
  emit8(x, 0xE9);
  uint32_t position = here(x);
  emit32(x, 0);
  return position;
}

static void patchTo(X64* x, uint32_t position, uint32_t target)
{
  aotBytesPatchU32(x->code, position, target - (position + 4));
}

static void patchHere(X64* x, uint32_t position)
{
  patchTo(x, position, here(x));
}

static void jccTo(X64* x, int cc, uint32_t target)
{
  patchTo(x, jcc(x, cc), target);
}

static void jmpTo(X64* x, uint32_t target)
{
  patchTo(x, jmp(x), target);
}

// A jump to the native code for bytecode offset [target].
static void addFixup(X64* x, uint32_t position, int target)
{
  if (x->fixupCount == x->fixupCapacity)
  {
    x->fixupCapacity = x->fixupCapacity == 0 ? 64 : x->fixupCapacity * 2;
    x->fixups = (Fixup*)realloc(x->fixups, sizeof(Fixup) * x->fixupCapacity);
  }
  x->fixups[x->fixupCount].position = position;
  x->fixups[x->fixupCount].target = target;
  x->fixupCount++;
}

static void jccLabel(X64* x, int cc, int target) { addFixup(x, jcc(x, cc), target); }
static void jmpLabel(X64* x, int target)         { addFixup(x, jmp(x), target); }

#define SYSV_TEST_SUFFIX "__sysv"

static void call(X64* x, const char* symbol)
{
  char thunk[128];
  if (x->target == AOT_X64_SYSV_TEST)
  {
    // Through the helper's thunk; aotX64FinishObject defines it.
    snprintf(thunk, sizeof(thunk), "%s" SYSV_TEST_SUFFIX, symbol);
    symbol = thunk;
  }
  emit8(x, 0xE8);
  uint32_t position = here(x);
  emit32(x, 0);
  aotObjectReloc(x->object, AOT_SECTION_TEXT, position,
                 aotObjectExternal(x->object, symbol), AOT_RELOC_REL32);
}

static void push(X64* x, int reg)
{
  emitRex(x, 0, 0, 0, reg);
  emit8(x, (uint8_t)(0x50 + (reg & 7)));
}

static void pop(X64* x, int reg)
{
  emitRex(x, 0, 0, 0, reg);
  emit8(x, (uint8_t)(0x58 + (reg & 7)));
}

// SSE2 scalar double ops.
static void movqToXmm(X64* x, int xmm, int reg)   { opReg(x, 0x66, 1, 0x0F, 0x6E, xmm, reg); }
static void movqFromXmm(X64* x, int reg, int xmm) { opReg(x, 0x66, 1, 0x0F, 0x7E, xmm, reg); }
static void sd(X64* x, int op, int dst, int src)  { opReg(x, 0xF2, 0, 0x0F, op, dst, src); }
static void ucomisd(X64* x, int a, int b)         { opReg(x, 0x66, 0, 0x0F, 0x2E, a, b); }
static void setcc(X64* x, int cc, int reg8)       { opReg(x, 0, 0, 0x0F, 0x90 + cc, 0, reg8); }

// Frame helpers ------------------------------------------------------------------------

static int32_t slotDisp(int slot) { return slot * 8; }

static void loadSlot(X64* x, int reg, int slot)
{
  load(x, reg, x->abi->stack, slotDisp(slot));
}

static void storeSlot(X64* x, int slot, int reg)
{
  store(x, x->abi->stack, slotDisp(slot), reg);
}

static int32_t spillDisp(X64* x, int pin)
{
  return x->abi->spillBase + 8 * (pin - SPILL(0));
}

// Returns a register holding the pinned value [pin]: its own register, or
// [scratch] loaded from its spill slot.
static int pinned(X64* x, int pin, int scratch)
{
  if (!IS_SPILL(pin)) return pin;
  load(x, scratch, RSP, spillDisp(x, pin));
  return scratch;
}

// Sets the pinned value [pin] from [reg].
static void setPinned(X64* x, int pin, int reg)
{
  if (IS_SPILL(pin)) store(x, RSP, spillDisp(x, pin), reg);
  else if (pin != reg) movReg(x, pin, reg);
}

// frame->ip = code + offset
static void saveIp(X64* x, int offset)
{
  lea(x, RAX, x->abi->code, offset);
  store(x, x->abi->frame, OFF_FRAME_IP, RAX);
}

// fiber->stackTop = S + depth
static void syncStack(X64* x, int depth)
{
  lea(x, RAX, x->abi->stack, slotDisp(depth));
  store(x, x->abi->fiber, OFF_FIBER_STACKTOP, RAX);
}

// frame = &fiber->frames[fiber->numFrames - 1]; S = frame->stackStart
static void reloadFrame(X64* x)
{
  const Abi* abi = x->abi;
  load(x, RAX, abi->fiber, OFF_FIBER_FRAMES);
  opMem(x, 0, 1, 0x63, -1, RCX, abi->fiber, -1, OFF_FIBER_NUMFRAMES); // movsxd
  opReg(x, 0, 1, 0x69, -1, RCX, RCX);                                 // imul
  emit32(x, (uint32_t)SIZE_FRAME);
  alu(x, 0x01, RAX, RCX);
  lea(x, abi->frame, RAX, -(int32_t)SIZE_FRAME);
  load(x, abi->stack, abi->frame, OFF_FRAME_STACKSTART);
}

// Value helpers --------------------------------------------------------------------------

// Jumps to [slow] unless the value in [reg] is a Num. R10 must hold QNAN.
static uint32_t jumpUnlessNum(X64* x, int reg)
{
  movReg(x, R11, reg);
  alu(x, 0x21, R11, R10);   // and r11, r10
  alu(x, 0x39, R11, R10);   // cmp r11, r10
  return jcc(x, CC_E);
}

static void maskObject(X64* x, int reg)
{
  movImm(x, R11, OBJ_MASK);
  alu(x, 0x21, reg, R11);
}

static void checkError(X64* x)
{
  load(x, RAX, x->abi->fiber, OFF_FIBER_ERROR);
  movImm(x, RCX, VAL_NULL);
  alu(x, 0x39, RAX, RCX);
  jccTo(x, CC_NE, x->errorExit);
}

static void returnIfStatus(X64* x)
{
  test32(x, RAX, RAX);
  jccTo(x, CC_NE, x->epilogue);
}

static void debugCheck(X64* x)
{
  opMem(x, 0, 0, 0x80, -1, 7, x->abi->vm, -1, OFF_VM_DEBUGLINEHOOK); // cmp byte
  emit8(x, 0);
  jccTo(x, CC_NE, x->interpretExit);
}

// Helper call arguments ----------------------------------------------------------------

typedef enum
{
  ARG_PINNED,      // A pinned register: value = register.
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
  ARG_FN,          // fn.
  ARG_CACHE_CLOSURE // fn->aotCache[value].closure.
} ArgKind;

typedef struct
{
  ArgKind kind;
  int64_t value;
} Arg;

static Arg arg(ArgKind kind, int64_t value)
{
  Arg a;
  a.kind = kind;
  a.value = value;
  return a;
}

// Sources are pinned registers or memory addressed from them, never argument
// registers, so arguments can be loaded in any order.
static void loadArg(X64* x, int reg, Arg a)
{
  const Abi* abi = x->abi;
  switch (a.kind)
  {
    case ARG_PINNED:      movReg(x, reg, (int)a.value); break;
    case ARG_IMM:         movImm(x, reg, (uint64_t)a.value); break;
    case ARG_SLOT:        loadSlot(x, reg, (int)a.value); break;
    case ARG_SLOT_ADDR:   lea(x, reg, abi->stack, slotDisp((int)a.value)); break;
    case ARG_SLOT_OBJ:    loadSlot(x, reg, (int)a.value); maskObject(x, reg); break;
    case ARG_CONST:       load(x, reg, pinned(x, abi->constants, reg), (int32_t)a.value * 8); break;
    case ARG_CONST_OBJ:
      load(x, reg, pinned(x, abi->constants, reg), (int32_t)a.value * 8);
      maskObject(x, reg);
      break;
    case ARG_CODE_ADDR:   lea(x, reg, abi->code, (int32_t)a.value); break;
    case ARG_CODE_U16:    loadU16BigEndian(x, reg, abi->code, (int32_t)a.value); break;
    case ARG_MODULE:      load(x, reg, pinned(x, abi->fn, reg), OFF_FN_MODULE); break;
    case ARG_CALL_CACHE:
      load(x, reg, pinned(x, abi->fn, reg), OFF_FN_AOTCACHE);
      lea(x, reg, reg, (int32_t)(a.value * SIZE_CALL_CACHE));
      break;
    case ARG_LAST_MODULE: load(x, reg, abi->vm, OFF_VM_LASTMODULE); break;
    case ARG_FN:
    {
      int from = pinned(x, abi->fn, reg);
      if (from != reg) movReg(x, reg, from);
      break;
    }
    case ARG_CACHE_CLOSURE:
      load(x, reg, pinned(x, abi->fn, reg), OFF_FN_AOTCACHE);
      load(x, reg, reg, (int32_t)(a.value * SIZE_CALL_CACHE + OFF_CACHE_CLOSURE));
      break;
  }
}

static void callHelper(X64* x, const char* symbol, const Arg* args, int count)
{
  const Abi* abi = x->abi;
  if (count - abi->numArgRegs > abi->maxStackArgs)
  {
    x->error = "helper call needs more stack arguments than the frame has";
    return;
  }
  for (int i = abi->numArgRegs; i < count; i++)
  {
    loadArg(x, RAX, args[i]);
    store(x, RSP, abi->shadowSpace + 8 * (i - abi->numArgRegs), RAX);
  }
  for (int i = 0; i < count && i < abi->numArgRegs; i++)
  {
    loadArg(x, abi->argRegs[i], args[i]);
  }
  call(x, symbol);
}

#define VM_ARG     arg(ARG_PINNED, x->abi->vm)
#define FIBER_ARG  arg(ARG_PINNED, x->abi->fiber)
#define FRAME_ARG  arg(ARG_PINNED, x->abi->frame)

// Type facts (milestone 9f) ------------------------------------------------------------

// What the type analysis proves slot [slot] holds before [inst] runs, or
// WIR_KIND_ANY without one. 0 means the code is unreachable.
static WirKind kindAt(const X64* x, const WirInst* inst, int slot)
{
  const WirTypes* types = x->options->types;
  if (types == NULL || slot >= types->slots) return WIR_KIND_ANY;
  return wirKindOf(types, (int)(inst - x->function->insts), slot);
}

static bool knownNum(const X64* x, const WirInst* inst, int slot)
{
  return kindAt(x, inst, slot) == WIR_KIND_NUM;
}

// == or != on a receiver the analysis proves is never a Num and always of a
// class that takes Object's operators.
static bool knownObjectEquality(const X64* x, const WirInst* inst)
{
  if (inst->numOp != WIR_NUM_EQ && inst->numOp != WIR_NUM_NE) return false;
  WirKind kind = kindAt(x, inst, inst->base);
  return x->options->types != NULL && kind != 0 &&
         (kind & ~WIR_KIND_EQUALITY) == 0;
}

// Instructions --------------------------------------------------------------------------

// The fast path for a Num operator, ahead of the normal call. Returns false if
// this backend has none for the operator (it then just makes the call).
// Otherwise leaves a jump to patch to the end of the call in [*done]. Operands
// the type analysis proves are Nums aren't tested; when none is tested,
// [*total] is set and there is no slow path, so no call is needed.
static bool emitNumFastPath(X64* x, const WirInst* inst, uint32_t* slow1,
                            uint32_t* slow2, uint32_t* done, bool* total)
{
  int receiver = inst->base;
  *slow1 = 0;
  *slow2 = 0;
  *done = 0;
  bool check1 = !(inst->knownNum & 1) && !knownNum(x, inst, receiver);
  bool check2 = inst->argc == 2 && !(inst->knownNum & 2) &&
                !knownNum(x, inst, receiver + 1);
  *total = !check1 && !check2;

  switch (inst->numOp)
  {
    case WIR_NUM_ADD: case WIR_NUM_SUB: case WIR_NUM_MUL: case WIR_NUM_DIV:
    case WIR_NUM_LT: case WIR_NUM_GT: case WIR_NUM_LE: case WIR_NUM_GE:
    case WIR_NUM_EQ: case WIR_NUM_NE:
      break;

    case WIR_NUM_NEG:
      loadSlot(x, RAX, receiver);
      if (check1)
      {
        movImm(x, R10, VAL_QNAN);
        *slow1 = jumpUnlessNum(x, RAX);
      }
      movImm(x, RCX, VAL_SIGN);
      alu(x, 0x31, RAX, RCX);  // xor: flip the sign, as C's unary minus does.
      storeSlot(x, receiver, RAX);
      if (!*total) *done = jmp(x);
      return true;

    default:
      *total = false;
      // Bitwise operators and % stay calls: their C conversions and fmod are
      // the compiler's business, and the call gives exactly the core result.
      return false;
  }

  if (check1 || check2) movImm(x, R10, VAL_QNAN);
  loadSlot(x, RAX, receiver);
  loadSlot(x, RDX, receiver + 1);
  *slow1 = check1 ? jumpUnlessNum(x, RAX) : 0;
  *slow2 = check2 ? jumpUnlessNum(x, RDX) : 0;
  movqToXmm(x, XMM0, RAX);
  movqToXmm(x, XMM1, RDX);

  if (inst->fusedBranch)
  {
    // Branch on the comparison instead of making a Bool for the jump after
    // the call to test. [inst] is in the function's array: the jump follows
    // it, and the instruction after the jump has a label.
    const WirInst* jump = inst + 1;
    bool jumpWhenTrue = jump->op == WIR_JUMP_IF_TRUTHY;
    int cc;
    switch (inst->numOp)
    {
      case WIR_NUM_LT: ucomisd(x, XMM1, XMM0); cc = CC_A; break;
      case WIR_NUM_GT: ucomisd(x, XMM0, XMM1); cc = CC_A; break;
      case WIR_NUM_LE: ucomisd(x, XMM1, XMM0); cc = CC_AE; break;
      case WIR_NUM_GE: ucomisd(x, XMM0, XMM1); cc = CC_AE; break;
      default:         ucomisd(x, XMM0, XMM1); cc = -1; break;   // == and !=
    }

    if (cc == CC_A || cc == CC_AE)
    {
      // Unordered (NaN) sets CF and ZF, so A and AE are false for it.
      int inverse = cc == CC_A ? CC_BE : CC_B;
      jccLabel(x, jumpWhenTrue ? cc : inverse, jump->target);
    }
    else
    {
      // == is ZF and not PF; != is not ZF or PF.
      bool jumpOnEqual = (inst->numOp == WIR_NUM_EQ) == jumpWhenTrue;
      if (jumpOnEqual)
      {
        uint32_t unordered = jcc(x, CC_P);
        jccLabel(x, CC_E, jump->target);
        patchHere(x, unordered);
      }
      else
      {
        jccLabel(x, CC_P, jump->target);
        jccLabel(x, CC_NE, jump->target);
      }
    }
    jmpLabel(x, inst[2].offset);
    *done = 0;
    return true;
  }

  switch (inst->numOp)
  {
    case WIR_NUM_ADD: sd(x, 0x58, XMM0, XMM1); break;
    case WIR_NUM_SUB: sd(x, 0x5C, XMM0, XMM1); break;
    case WIR_NUM_MUL: sd(x, 0x59, XMM0, XMM1); break;
    case WIR_NUM_DIV: sd(x, 0x5E, XMM0, XMM1); break;
    default: break;
  }

  if (inst->numOp <= WIR_NUM_DIV)
  {
    movqFromXmm(x, RAX, XMM0);
  }
  else
  {
    // A comparison. NaN compares unordered, which must give false for
    // < > <= >= == and true for !=, as in C.
    switch (inst->numOp)
    {
      case WIR_NUM_LT: ucomisd(x, XMM1, XMM0); setcc(x, CC_A, RAX); break;
      case WIR_NUM_GT: ucomisd(x, XMM0, XMM1); setcc(x, CC_A, RAX); break;
      case WIR_NUM_LE: ucomisd(x, XMM1, XMM0); setcc(x, CC_AE, RAX); break;
      case WIR_NUM_GE: ucomisd(x, XMM0, XMM1); setcc(x, CC_AE, RAX); break;
      case WIR_NUM_EQ:
        ucomisd(x, XMM0, XMM1);
        setcc(x, CC_E, RAX);
        setcc(x, CC_NP, RCX);
        opReg(x, 0, 0, 0x20, -1, RCX, RAX);   // and al, cl
        break;
      case WIR_NUM_NE:
        ucomisd(x, XMM0, XMM1);
        setcc(x, CC_NE, RAX);
        setcc(x, CC_P, RCX);
        opReg(x, 0, 0, 0x08, -1, RCX, RAX);   // or al, cl
        break;
      default: break;
    }
    // TRUE_VAL is FALSE_VAL + 1 (checked in aotEmitX64).
    opReg(x, 0, 0, 0x0F, 0xB6, RAX, RAX);   // movzx eax, al
    movImm(x, RCX, VAL_FALSE);
    alu(x, 0x01, RAX, RCX);
  }

  storeSlot(x, receiver, RAX);
  if (!*total) *done = jmp(x);
  return true;
}

// == or != through wrenAotQuickEqual or wrenAotQuickNotEqual on a receiver
// that takes Object's operators (see knownObjectEquality): a Bool for the
// receiver slot, or a fused branch on it.
static void emitObjectEquality(X64* x, const WirInst* inst)
{
  Arg args[2] = { VM_ARG, arg(ARG_SLOT_ADDR, inst->base) };
  callHelper(x, inst->numOp == WIR_NUM_EQ ? "wrenAotQuickEqual"
                                          : "wrenAotQuickNotEqual", args, 2);
  if (inst->fusedBranch)
  {
    const WirInst* jump = inst + 1;
    movImm(x, RCX, VAL_TRUE);
    alu(x, 0x39, RAX, RCX);
    jccLabel(x, jump->op == WIR_JUMP_IF_TRUTHY ? CC_E : CC_NE, jump->target);
    jmpLabel(x, inst[2].offset);
    return;
  }
  storeSlot(x, inst->base, RAX);
}

// A call site cache hit, inline: when the receiver is an object of the class
// in the site's cache, calls a cached primitive directly, does a cached
// accessor in place, or pushes the frame of a cached block method and calls
// its entry directly, like wrenAotCallCached in wren_aot.h. Leaves the status in EAX (CONTINUE for a
// plain return) and returns a jump to patch to the status check; any miss
// falls through to the code emitted next. Needs ip saved and stack synced.
static uint32_t emitCachedCall(X64* x, const WirInst* inst)
{
  const Abi* abi = x->abi;
  int vm = abi->vm, fiber = abi->fiber;
  uint32_t miss[8];
  int misses = 0;

  // Not while the line hook is on: the callee must see it on entry anyway,
  // and accessors would hide their line.
  opMem(x, 0, 0, 0x80, -1, 7, vm, -1, OFF_VM_DEBUGLINEHOOK);  // cmp byte, 0
  emit8(x, 0);
  miss[misses++] = jcc(x, CC_NE);

  // RAX = the receiver's Obj, if it is one.
  loadSlot(x, RAX, inst->base);
  movImm(x, RCX, VAL_QNAN | VAL_SIGN);
  movReg(x, RDX, RAX);
  alu(x, 0x21, RDX, RCX);                                     // and
  alu(x, 0x39, RDX, RCX);                                     // cmp
  miss[misses++] = jcc(x, CC_NE);
  maskObject(x, RAX);

  // RCX = &fn->aotCache[site]; compare its class with the receiver's.
  load(x, RCX, pinned(x, abi->fn, RCX), OFF_FN_AOTCACHE);
  lea(x, RCX, RCX, (int32_t)(inst->site * SIZE_CALL_CACHE));
  load(x, R8, RAX, OFF_OBJ_CLASS);
  load(x, RDX, RCX, 0);
  alu(x, 0x39, R8, RDX);
  miss[misses++] = jcc(x, CC_NE);

  // No closure: a primitive. primitive(vm, args) returns false after an
  // error or a change of fiber or frames.
  load(x, R9, RCX, OFF_CACHE_CLOSURE);
  alu(x, 0x85, R9, R9);                                        // test
  uint32_t closure = jcc(x, CC_NE);
  load(x, RAX, RCX, OFF_CACHE_PRIMITIVE);
  opMem(x, 0, 1, 0xFF, -1, 0, vm, -1, OFF_VM_CACHEDCALLS);     // inc qword
  lea(x, abi->argRegs[1], abi->stack, slotDisp(inst->base));
  movReg(x, abi->argRegs[0], vm);
  opReg(x, 0, 0, 0xFF, -1, 2, RAX);                            // call rax
  opReg(x, 0, 0, 0x0F, 0xB6, RAX, RAX);                        // movzx eax, al
  test32(x, RAX, RAX);
  uint32_t primitiveFailed = jcc(x, CC_E);
  syncStack(x, inst->base + 1);
  opReg(x, 0, 0, 0x31, -1, RAX, RAX);                          // xor eax, eax
  uint32_t primitiveDone = jmp(x);
  patchHere(x, primitiveFailed);
  movImm(x, RAX, WREN_AOT_FRAME);
  uint32_t primitiveFrame = jmp(x);
  patchHere(x, closure);

  // R9 = the closure, R10 = its fn.
  load(x, R10, R9, OFF_CLOSURE_FN);
  movzx8(x, RDX, R10, OFF_FN_AOTACCESSOR);
  test32(x, RDX, RDX);
  uint32_t block = jcc(x, CC_E);

  // An accessor: the field index is the byte after its first instruction's
  // opcode (getter) or second's (setter), RAX still holds the instance.
  load(x, R8, R10, OFF_FN_CODE);
  cmp32Imm(x, RDX, WREN_AOT_ACCESSOR_GETTER);
  uint32_t setter = jcc(x, CC_NE);
  movzx8(x, RDX, R8, 1);
  loadIndexed(x, RCX, RAX, RDX, OFF_INSTANCE_FIELDS);
  storeSlot(x, inst->base, RCX);
  uint32_t accessed = jmp(x);
  patchHere(x, setter);
  movzx8(x, RDX, R8, 2);
  loadSlot(x, RCX, inst->base + 1);
  storeIndexed(x, RAX, RDX, OFF_INSTANCE_FIELDS, RCX);
  storeSlot(x, inst->base, RCX);
  patchHere(x, accessed);
  syncStack(x, inst->base + 1);
  opMem(x, 0, 1, 0xFF, -1, 0, vm, -1, OFF_VM_CACHEDCALLS);     // inc qword
  opReg(x, 0, 0, 0x31, -1, RAX, RAX);                          // xor eax, eax
  uint32_t accessorDone = jmp(x);
  patchHere(x, block);

  // Room for a frame: numFrames < frameCapacity.
  opMem(x, 0, 0, 0x8B, -1, RAX, fiber, -1, OFF_FIBER_NUMFRAMES);
  opMem(x, 0, 0, 0x3B, -1, RAX, fiber, -1, OFF_FIBER_FRAMECAPACITY);
  miss[misses++] = jcc(x, CC_GE);

  // Room on the stack: (stackTop - stack) + maxSlots <= stackCapacity.
  load(x, RDX, fiber, OFF_FIBER_STACKTOP);
  opMem(x, 0, 1, 0x2B, -1, RDX, fiber, -1, OFF_FIBER_STACK);  // sub
  opReg(x, 0, 1, 0xC1, -1, 7, RDX);                            // sar 3
  emit8(x, 3);
  opMem(x, 0, 1, 0x63, -1, R8, R10, -1, OFF_FN_MAXSLOTS);      // movsxd
  alu(x, 0x01, RDX, R8);
  opMem(x, 0, 1, 0x63, -1, R8, fiber, -1, OFF_FIBER_STACKCAPACITY);
  alu(x, 0x39, RDX, R8);
  miss[misses++] = jcc(x, CC_G);

  // Under the direct call depth limit.
  opMem(x, 0, 0, 0x81, -1, 7, vm, -1, OFF_VM_AOTDIRECTDEPTH);  // cmp dword
  emit32(x, (uint32_t)WREN_AOT_MAX_DIRECT_DEPTH);
  miss[misses++] = jcc(x, CC_GE);

  // R11 = &fiber->frames[numFrames++] (EAX still holds numFrames).
  load(x, R11, fiber, OFF_FIBER_FRAMES);
  opReg(x, 0, 1, 0x69, -1, RAX, RAX);                          // imul
  emit32(x, (uint32_t)SIZE_FRAME);
  alu(x, 0x01, R11, RAX);
  opMem(x, 0, 0, 0xFF, -1, 0, fiber, -1, OFF_FIBER_NUMFRAMES); // inc dword
  lea(x, RAX, abi->stack, slotDisp(inst->base));
  store(x, R11, OFF_FRAME_STACKSTART, RAX);
  store(x, R11, OFF_FRAME_CLOSURE, R9);
  load(x, RAX, R10, OFF_FN_CODE);
  store(x, R11, OFF_FRAME_IP, RAX);

  opMem(x, 0, 1, 0xFF, -1, 0, vm, -1, OFF_VM_CACHEDCALLS);     // inc qword
  opMem(x, 0, 0, 0xFF, -1, 0, vm, -1, OFF_VM_AOTDIRECTDEPTH);  // inc dword

  // entry(vm, fiber, frame). R11 is no argument register in either ABI.
  load(x, RAX, R10, OFF_FN_AOT);
  load(x, RAX, RAX, OFF_AOTFN_ENTRY);
  movReg(x, abi->argRegs[2], R11);
  movReg(x, abi->argRegs[0], vm);
  movReg(x, abi->argRegs[1], fiber);
  opReg(x, 0, 0, 0xFF, -1, 2, RAX);                            // call rax

  opMem(x, 0, 0, 0xFF, -1, 1, vm, -1, OFF_VM_AOTDIRECTDEPTH);  // dec dword
  cmp32Imm(x, RAX, WREN_AOT_RETURN);
  uint32_t keep = jcc(x, CC_NE);
  opReg(x, 0, 0, 0x31, -1, RAX, RAX);                          // xor eax, eax
  patchHere(x, keep);
  patchHere(x, accessorDone);
  patchHere(x, primitiveDone);
  patchHere(x, primitiveFrame);
  uint32_t done = jmp(x);

  for (int i = 0; i < misses; i++) patchHere(x, miss[i]);
  return done;
}

// `!` on a Bool in slot [slot], inline: TRUE_VAL and FALSE_VAL are
// consecutive, so their sum minus one gives the other. Returns a jump taken
// when the value isn't a Bool (the caller handles that), or 0 if the type
// analysis proved it is one.
static uint32_t emitBoolNot(X64* x, int slot, bool knownBool)
{
  uint32_t notBool = 0;
  loadSlot(x, RAX, slot);
  if (!knownBool)
  {
    movImm(x, RCX, VAL_FALSE);
    movReg(x, RDX, RAX);
    alu(x, 0x29, RDX, RCX);   // sub
    cmpImm8(x, RDX, 1);
    notBool = jcc(x, CC_A);
  }
  movImm(x, RCX, VAL_FALSE + VAL_TRUE);
  alu(x, 0x29, RCX, RAX);     // sub
  storeSlot(x, slot, RCX);
  return notBool;
}

// Guarded inlining (milestone 9f) ----------------------------------------------------------
//
// The machine-code form of the C backend's inlining (wren_aot_variant.h): at
// a call site whose cache holds one of the module's small methods, its body
// runs here on the caller's stack, from the call's base, with no frame. The
// guard knows the method by its record in the module's table: the function
// the cache holds is candidate j when its fn->aot is this function's own plus
// (j - self) records. Anything the inline code doesn't do bails: the callee's
// frame is pushed at that instruction and its native code runs from there.

// Forward jumps inside an inline body, to patch when their target's code is
// emitted.
typedef struct
{
  uint32_t position;
  int target;   // Callee bytecode offset.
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

// Jumps to where the call's result is ready, after its generic code.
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

// The code at a bail point: push the callee's frame as it is before callee
// instruction [inst] and run it from there.
static void emitInlineBail(X64* x, const WirInst* call, const WirInst* inst,
                           InlineReturns* returns)
{
  x->calleeFnLive = false;
  saveIp(x, call->next);
  Arg args[6] = {
    VM_ARG, FIBER_ARG, arg(ARG_CACHE_CLOSURE, call->site),
    arg(ARG_SLOT_ADDR, call->base), arg(ARG_IMM, inst->offset),
    arg(ARG_IMM, inst->depth)
  };
  callHelper(x, "wrenAotInlineBailCall", args, 6);
  returnIfStatus(x);
  reloadFrame(x);
  debugCheck(x);
  inlineReturn(returns, jmp(x));
}

// reg = the callee's bytecode, at run time: binding a method patches it (the
// field indexes of a subclass's methods move past its superclass's fields),
// so the compile-time copy can differ.
static void loadCalleeCode(X64* x, const WirInst* call, int reg)
{
  if (x->calleeFnLive)
  {
    load(x, reg, R9, OFF_FN_CODE);
    return;
  }
  load(x, reg, pinned(x, x->abi->fn, reg), OFF_FN_AOTCACHE);
  load(x, reg, reg, (int32_t)(call->site * SIZE_CALL_CACHE + OFF_CACHE_CLOSURE));
  load(x, reg, reg, OFF_CLOSURE_FN);
  load(x, reg, reg, OFF_FN_CODE);
}

// The body of [callee] inline for [call]. The callee's slot s is the caller's
// slot call->base + s. Everything is boxed and every operand tested: the body
// is short, and has no type facts of its own here.
static void emitInlineBody(X64* x, const WirInst* call, const WirFunction* callee,
                           InlineReturns* returns)
{
  const Abi* abi = x->abi;
  int b = call->base;
  InlineJumps jumps = { NULL, 0, 0 };

  for (int i = 0; i < callee->count; i++)
  {
    const WirInst* inst = &callee->insts[i];
    for (int k = 0; k < jumps.count; k++)
    {
      if (jumps.jumps[k].target == inst->offset)
      {
        patchHere(x, jumps.jumps[k].position);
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
          if (x->calleeFnLive)
          {
            load(x, RAX, R9, OFF_FN_CONSTANTS);
          }
          else
          {
            load(x, RAX, pinned(x, abi->fn, RAX), OFF_FN_AOTCACHE);
            load(x, RAX, RAX, (int32_t)(call->site * SIZE_CALL_CACHE + OFF_CACHE_CLOSURE));
            load(x, RAX, RAX, OFF_CLOSURE_FN);
            load(x, RAX, RAX, OFF_FN_CONSTANTS);
          }
          load(x, RAX, RAX, inst->index * 8);
        }
        else
        {
          movImm(x, RAX, (uint64_t)constant);
        }
        storeSlot(x, b + inst->dst, RAX);
        break;
      }

      case WIR_NULL:
      case WIR_FALSE:
      case WIR_TRUE:
        movImm(x, RAX, inst->op == WIR_NULL ? VAL_NULL
                     : inst->op == WIR_FALSE ? VAL_FALSE : VAL_TRUE);
        storeSlot(x, b + inst->dst, RAX);
        break;

      case WIR_MOVE:
        loadSlot(x, RAX, b + inst->src);
        storeSlot(x, b + inst->dst, RAX);
        break;

      case WIR_LOAD_FIELD:
        loadCalleeCode(x, call, RCX);
        movzx8(x, RCX, RCX, inst->operand);
        loadSlot(x, RDX, b);
        maskObject(x, RDX);
        loadIndexed(x, RAX, RDX, RCX, OFF_INSTANCE_FIELDS);
        storeSlot(x, b + inst->dst, RAX);
        break;

      case WIR_STORE_FIELD:
        loadCalleeCode(x, call, RCX);
        movzx8(x, RCX, RCX, inst->operand);
        loadSlot(x, RDX, b);
        maskObject(x, RDX);
        loadSlot(x, RAX, b + inst->src);
        storeIndexed(x, RDX, RCX, OFF_INSTANCE_FIELDS, RAX);
        break;

      case WIR_LOAD_MODULE_VAR:
      case WIR_STORE_MODULE_VAR:
        // The callee is in this function's module (its record is in the same
        // table).
        loadCalleeCode(x, call, RCX);
        loadU16BigEndian(x, RCX, RCX, inst->operand);
        load(x, RDX, pinned(x, abi->fn, RDX), OFF_FN_MODULE);
        load(x, RDX, RDX, OFF_MODULE_VARIABLES);
        if (inst->op == WIR_LOAD_MODULE_VAR)
        {
          loadIndexed(x, RAX, RDX, RCX, 0);
          storeSlot(x, b + inst->dst, RAX);
        }
        else
        {
          loadSlot(x, RAX, b + inst->src);
          storeIndexed(x, RDX, RCX, 0, RAX);
        }
        break;

      case WIR_JUMP:
        inlineJump(&jumps, jmp(x), inst->target);
        break;

      case WIR_JUMP_IF_FALSY:
      case WIR_JUMP_IF_TRUTHY:
        loadSlot(x, RAX, b + inst->src);
        movImm(x, RCX, VAL_NULL);
        alu(x, 0x29, RAX, RCX);   // sub
        cmpImm8(x, RAX, 1);
        inlineJump(&jumps, jcc(x, inst->op == WIR_JUMP_IF_FALSY ? CC_BE : CC_A),
                   inst->target);
        break;

      case WIR_CALL:
      {
        int base = b + inst->base;
        bool simple = inst->numOp >= WIR_NUM_ADD && inst->numOp <= WIR_NUM_NE &&
                      inst->numOp != WIR_NUM_MOD;
        if (simple && inst->argc == 2)
        {
          movImm(x, R10, VAL_QNAN);
          loadSlot(x, RAX, base);
          loadSlot(x, RDX, base + 1);
          uint32_t notNum1 = jumpUnlessNum(x, RAX);
          uint32_t notNum2 = jumpUnlessNum(x, RDX);
          movqToXmm(x, XMM0, RAX);
          movqToXmm(x, XMM1, RDX);
          if (inst->fusedBranch)
          {
            const WirInst* jump = inst + 1;
            // As emitDoubleBranch, but to callee offsets.
            bool jumpWhenTrue = jump->op == WIR_JUMP_IF_TRUTHY;
            int cc;
            switch (inst->numOp)
            {
              case WIR_NUM_LT: ucomisd(x, XMM1, XMM0); cc = CC_A; break;
              case WIR_NUM_GT: ucomisd(x, XMM0, XMM1); cc = CC_A; break;
              case WIR_NUM_LE: ucomisd(x, XMM1, XMM0); cc = CC_AE; break;
              case WIR_NUM_GE: ucomisd(x, XMM0, XMM1); cc = CC_AE; break;
              default:         ucomisd(x, XMM0, XMM1); cc = -1; break;
            }
            if (cc == CC_A || cc == CC_AE)
            {
              int inverse = cc == CC_A ? CC_BE : CC_B;
              inlineJump(&jumps, jcc(x, jumpWhenTrue ? cc : inverse), jump->target);
            }
            else if ((inst->numOp == WIR_NUM_EQ) == jumpWhenTrue)
            {
              uint32_t unordered = jcc(x, CC_P);
              inlineJump(&jumps, jcc(x, CC_E), jump->target);
              patchHere(x, unordered);
            }
            else
            {
              inlineJump(&jumps, jcc(x, CC_P), jump->target);
              inlineJump(&jumps, jcc(x, CC_NE), jump->target);
            }
            inlineJump(&jumps, jmp(x), inst[2].offset);
          }
          else
          {
            switch (inst->numOp)
            {
              case WIR_NUM_ADD: sd(x, 0x58, XMM0, XMM1); break;
              case WIR_NUM_SUB: sd(x, 0x5C, XMM0, XMM1); break;
              case WIR_NUM_MUL: sd(x, 0x59, XMM0, XMM1); break;
              case WIR_NUM_DIV: sd(x, 0x5E, XMM0, XMM1); break;
              default: break;
            }
            if (inst->numOp <= WIR_NUM_DIV)
            {
              movqFromXmm(x, RAX, XMM0);
            }
            else
            {
              switch (inst->numOp)
              {
                case WIR_NUM_LT: ucomisd(x, XMM1, XMM0); setcc(x, CC_A, RAX); break;
                case WIR_NUM_GT: ucomisd(x, XMM0, XMM1); setcc(x, CC_A, RAX); break;
                case WIR_NUM_LE: ucomisd(x, XMM1, XMM0); setcc(x, CC_AE, RAX); break;
                case WIR_NUM_GE: ucomisd(x, XMM0, XMM1); setcc(x, CC_AE, RAX); break;
                case WIR_NUM_EQ:
                  ucomisd(x, XMM0, XMM1);
                  setcc(x, CC_E, RAX);
                  setcc(x, CC_NP, RCX);
                  opReg(x, 0, 0, 0x20, -1, RCX, RAX);   // and al, cl
                  break;
                default:   // !=
                  ucomisd(x, XMM0, XMM1);
                  setcc(x, CC_NE, RAX);
                  setcc(x, CC_P, RCX);
                  opReg(x, 0, 0, 0x08, -1, RCX, RAX);   // or al, cl
                  break;
              }
              opReg(x, 0, 0, 0x0F, 0xB6, RAX, RAX);   // movzx eax, al
              movImm(x, RCX, VAL_FALSE);
              alu(x, 0x01, RAX, RCX);
            }
            storeSlot(x, base, RAX);
          }
          uint32_t over = jmp(x);
          patchHere(x, notNum1);
          patchHere(x, notNum2);
          emitInlineBail(x, call, inst, returns);
          patchHere(x, over);
          if (inst->fusedBranch) i++;   // The jump is done (both ways).
        }
        else if (inst->numOp == WIR_NUM_NEG)
        {
          movImm(x, R10, VAL_QNAN);
          loadSlot(x, RAX, base);
          uint32_t notNum = jumpUnlessNum(x, RAX);
          movImm(x, RCX, VAL_SIGN);
          alu(x, 0x31, RAX, RCX);
          storeSlot(x, base, RAX);
          uint32_t over = jmp(x);
          patchHere(x, notNum);
          emitInlineBail(x, call, inst, returns);
          patchHere(x, over);
        }
        else if (inst->quickOp != WIR_QUICK_NONE)
        {
          uint32_t boolDone = 0;
          if (inst->quickOp == WIR_QUICK_NOT)
          {
            uint32_t notBool = emitBoolNot(x, base, false);
            boolDone = jmp(x);
            patchHere(x, notBool);
          }
          x->calleeFnLive = false;
          Arg quickArgs[2] = { VM_ARG, arg(ARG_SLOT_ADDR, base) };
          callHelper(x, wirQuickHelper(inst->quickOp), quickArgs, 2);
          movImm(x, RCX, VAL_UNDEFINED);
          alu(x, 0x39, RAX, RCX);
          uint32_t miss = jcc(x, CC_E);
          storeSlot(x, base, RAX);
          uint32_t over = jmp(x);
          patchHere(x, miss);
          emitInlineBail(x, call, inst, returns);
          patchHere(x, over);
          if (boolDone) patchHere(x, boolDone);
        }
        else
        {
          emitInlineBail(x, call, inst, returns);
        }
        break;
      }

      case WIR_SUPER:
        emitInlineBail(x, call, inst, returns);
        break;

      case WIR_RETURN:
        if (inst->src != 0)
        {
          loadSlot(x, RAX, b + inst->src);
          storeSlot(x, b, RAX);
        }
        inlineReturn(returns, jmp(x));
        break;

      default:
        // wirInlinable lets nothing else through.
        break;
    }
  }

  for (int k = 0; k < jumps.count; k++)
  {
    if (jumps.jumps[k].target >= 0) x->error = "inline: jump past the end of the body";
  }
  free(jumps.jumps);
}

// Before the generic call [call]: if its cache holds one of the module's
// inlinable methods with this name, runs the body here. Returns whether it
// wrote anything; jumps that end the call are added to [returns].
static bool emitInlineCandidates(X64* x, const WirInst* call, InlineReturns* returns)
{
  const AotMachineOptions* options = x->options;
  const AotCModule* module = options->module;
  int candidates[AOT_MAX_INLINE_CANDIDATES];
  int count = aotInlineCandidates(module, options->self, x->function, call, candidates);
  if (count == 0) return false;

  const Abi* abi = x->abi;
  int vm = abi->vm, fiber = abi->fiber;
  uint32_t miss[8];
  int misses = 0;

  // Not while the line hook is on.
  opMem(x, 0, 0, 0x80, -1, 7, vm, -1, OFF_VM_DEBUGLINEHOOK);  // cmp byte, 0
  emit8(x, 0);
  miss[misses++] = jcc(x, CC_NE);

  // RAX = the receiver's Obj, if it is one.
  loadSlot(x, RAX, call->base);
  movImm(x, RCX, VAL_QNAN | VAL_SIGN);
  movReg(x, RDX, RAX);
  alu(x, 0x21, RDX, RCX);
  alu(x, 0x39, RDX, RCX);
  miss[misses++] = jcc(x, CC_NE);
  maskObject(x, RAX);

  // Its class is the cache's, and the cache holds a closure (R9, fn R10).
  load(x, RCX, pinned(x, abi->fn, RCX), OFF_FN_AOTCACHE);
  lea(x, RCX, RCX, (int32_t)(call->site * SIZE_CALL_CACHE));
  load(x, R8, RAX, OFF_OBJ_CLASS);
  load(x, RDX, RCX, 0);
  alu(x, 0x39, R8, RDX);
  miss[misses++] = jcc(x, CC_NE);
  load(x, R9, RCX, OFF_CACHE_CLOSURE);
  alu(x, 0x85, R9, R9);
  miss[misses++] = jcc(x, CC_E);
  load(x, R10, R9, OFF_CLOSURE_FN);

  // Room for the frame a bail would push.
  opMem(x, 0, 0, 0x8B, -1, RAX, fiber, -1, OFF_FIBER_NUMFRAMES);
  opMem(x, 0, 0, 0x3B, -1, RAX, fiber, -1, OFF_FIBER_FRAMECAPACITY);
  miss[misses++] = jcc(x, CC_GE);
  lea(x, RDX, abi->stack, slotDisp(call->base));
  opMem(x, 0, 1, 0x2B, -1, RDX, fiber, -1, OFF_FIBER_STACK);   // sub
  opReg(x, 0, 1, 0xC1, -1, 7, RDX);                             // sar 3
  emit8(x, 3);
  opMem(x, 0, 1, 0x63, -1, R8, R10, -1, OFF_FN_MAXSLOTS);       // movsxd
  alu(x, 0x01, RDX, R8);
  opMem(x, 0, 1, 0x63, -1, R8, fiber, -1, OFF_FIBER_STACKCAPACITY);
  alu(x, 0x39, RDX, R8);
  miss[misses++] = jcc(x, CC_G);

  // Which candidate, by its record.
  load(x, R11, R10, OFF_FN_AOT);
  load(x, RDX, pinned(x, abi->fn, RDX), OFF_FN_AOT);
  uint32_t found[AOT_MAX_INLINE_CANDIDATES];
  for (int c = 0; c < count; c++)
  {
    lea(x, RAX, RDX, (int32_t)((candidates[c] - options->self) * (int)SIZE_AOTFN));
    alu(x, 0x39, R11, RAX);
    found[c] = jcc(x, CC_E);
  }
  miss[misses++] = jmp(x);

  for (int c = 0; c < count; c++)
  {
    patchHere(x, found[c]);
    opMem(x, 0, 1, 0xFF, -1, 0, vm, -1, OFF_VM_INLINECALLS);    // inc qword
    movReg(x, R9, R10);                                          // The callee's fn.
    x->calleeFnLive = true;
    emitInlineBody(x, call, &module->functions[candidates[c]], returns);
    x->calleeFnLive = false;
  }
  for (int i = 0; i < misses; i++) patchHere(x, miss[i]);
  return true;
}

static void emitCall(X64* x, const WirInst* inst)
{
  if (inst->op == WIR_CALL && knownObjectEquality(x, inst))
  {
    emitObjectEquality(x, inst);
    return;
  }
  if (inst->op == WIR_CALL && inst->quickOp == WIR_QUICK_ITERATOR_VALUE &&
      kindAt(x, inst, inst->base) == WIR_KIND_RANGE)
  {
    // A Range's iteratorValue(_) is the iterator itself.
    loadSlot(x, RAX, inst->base + 1);
    storeSlot(x, inst->base, RAX);
    return;
  }

  uint32_t slow1 = 0, slow2 = 0, done = 0;
  bool total = false;
  bool fast = inst->op == WIR_CALL && inst->numOp != WIR_NUM_NONE &&
              emitNumFastPath(x, inst, &slow1, &slow2, &done, &total);
  if (fast && total) return;
  if (fast)
  {
    if (slow1) patchHere(x, slow1);
    if (slow2) patchHere(x, slow2);
  }

  // The quick helper first: it neither allocates nor changes frames, so it
  // needs no saved ip, synced stack or reload. == and != that aren't on Nums
  // try Object's operators the same way: a receiver that may be a Bool,
  // Null, String or Range usually is one.
  const char* quick = NULL;
  if (inst->op == WIR_CALL && inst->quickOp != WIR_QUICK_NONE)
  {
    quick = wirQuickHelper(inst->quickOp);
  }
  else if (inst->op == WIR_CALL &&
           (inst->numOp == WIR_NUM_EQ || inst->numOp == WIR_NUM_NE))
  {
    WirKind kind = kindAt(x, inst, inst->base);
    if (kind == 0 || (kind & WIR_KIND_EQUALITY) != 0)
    {
      quick = inst->numOp == WIR_NUM_EQ ? "wrenAotQuickEqual" : "wrenAotQuickNotEqual";
    }
  }
  uint32_t quickDone = 0;
  uint32_t boolDone = 0;
  if (inst->op == WIR_CALL && inst->quickOp == WIR_QUICK_NOT)
  {
    WirKind kind = kindAt(x, inst, inst->base);
    bool knownBool = x->options->types != NULL && kind != 0 &&
                     (kind & ~WIR_KIND_BOOL) == 0;
    uint32_t notBool = emitBoolNot(x, inst->base, knownBool);
    if (knownBool) return;
    boolDone = jmp(x);
    patchHere(x, notBool);
  }
  if (quick != NULL)
  {
    Arg quickArgs[2] = { VM_ARG, arg(ARG_SLOT_ADDR, inst->base) };
    callHelper(x, quick, quickArgs, 2);
    movImm(x, RCX, VAL_UNDEFINED);
    alu(x, 0x39, RAX, RCX);
    uint32_t miss = jcc(x, CC_E);
    storeSlot(x, inst->base, RAX);
    quickDone = jmp(x);
    patchHere(x, miss);
  }

  // A small method of the module inline, ahead of the call.
  InlineReturns inlineReturns = { NULL, 0, 0 };
  if (quick == NULL && !fast) emitInlineCandidates(x, inst, &inlineReturns);

  saveIp(x, inst->next);
  syncStack(x, inst->depth);
  Arg args[6] = {
    VM_ARG, FIBER_ARG, arg(ARG_SLOT_ADDR, inst->base), arg(ARG_IMM, inst->argc),
    arg(ARG_CODE_U16, inst->operand),
    inst->op == WIR_SUPER ? arg(ARG_CONST_OBJ, inst->index)
    : inst->useCache      ? arg(ARG_CALL_CACHE, inst->site)
                          : arg(ARG_IMM, 0)
  };
  // Under the System V test target, entries are Win64 thunks, so it always
  // takes the helper.
  // A miss goes straight to wrenAotCallFill, which looks the method up once.
  uint32_t cachedDone = 0;
  const char* helper = "wrenAotCall";
  if (inst->useCache && x->target != AOT_X64_SYSV_TEST)
  {
    cachedDone = emitCachedCall(x, inst);
    helper = "wrenAotCallFill";
  }
  else if (inst->useCache)
  {
    helper = "wrenAotCallSite";
  }
  callHelper(x, helper, args, 6);
  if (cachedDone) patchHere(x, cachedDone);
  returnIfStatus(x);
  reloadFrame(x);
  debugCheck(x);

  if (fast && done) patchHere(x, done);
  if (quickDone) patchHere(x, quickDone);
  if (boolDone) patchHere(x, boolDone);
  for (int i = 0; i < inlineReturns.count; i++) patchHere(x, inlineReturns.positions[i]);
  free(inlineReturns.positions);
}

// Returns S[src] from the frame. The common case inline: a frame that is not
// the fiber's last, with no open upvalue at or above S. Anything else goes to
// wrenAotReturn.
static void emitReturn(X64* x, int src)
{
  int stack = x->abi->stack, fiber = x->abi->fiber;
  load(x, RAX, fiber, OFF_FIBER_OPENUPVALUES);
  alu(x, 0x85, RAX, RAX);                               // test
  uint32_t noUpvalues = jcc(x, CC_E);
  load(x, RAX, RAX, OFF_UPVALUE_VALUE);
  alu(x, 0x39, RAX, stack);                             // cmp value, S
  uint32_t slowUpvalue = jcc(x, CC_AE);
  patchHere(x, noUpvalues);
  opMem(x, 0, 0, 0x8B, -1, RCX, fiber, -1, OFF_FIBER_NUMFRAMES);
  cmp32Imm(x, RCX, 2);
  uint32_t slowLast = jcc(x, CC_L);
  opReg(x, 0, 0, 0x83, -1, 5, RCX);                     // sub ecx, 1
  emit8(x, 1);
  opMem(x, 0, 0, 0x89, -1, RCX, fiber, -1, OFF_FIBER_NUMFRAMES);
  loadSlot(x, RAX, src);
  storeSlot(x, 0, RAX);
  syncStack(x, 1);
  movImm(x, RAX, WREN_AOT_RETURN);
  jmpTo(x, x->epilogue);
  patchHere(x, slowUpvalue);
  patchHere(x, slowLast);
  Arg args[3] = { VM_ARG, FIBER_ARG, arg(ARG_SLOT, src) };
  callHelper(x, "wrenAotReturn", args, 3);
  jmpTo(x, x->epilogue);
}

static void emitInst(X64* x, const WirInst* inst)
{
  const Abi* abi = x->abi;
  int d = inst->depth;

  switch (inst->op)
  {
    case WIR_CONSTANT:
      load(x, RAX, pinned(x, abi->constants, RAX), inst->index * 8);
      storeSlot(x, inst->dst, RAX);
      break;

    case WIR_NULL:
    case WIR_FALSE:
    case WIR_TRUE:
      movImm(x, RAX, inst->op == WIR_NULL ? VAL_NULL
                   : inst->op == WIR_FALSE ? VAL_FALSE : VAL_TRUE);
      storeSlot(x, inst->dst, RAX);
      break;

    case WIR_MOVE:
      loadSlot(x, RAX, inst->src);
      storeSlot(x, inst->dst, RAX);
      break;

    case WIR_LOAD_UPVALUE:
      load(x, RAX, pinned(x, abi->upvalues, RAX), inst->index * 8);
      load(x, RAX, RAX, OFF_UPVALUE_VALUE);
      load(x, RAX, RAX, 0);
      storeSlot(x, inst->dst, RAX);
      break;

    case WIR_STORE_UPVALUE:
      load(x, RCX, pinned(x, abi->upvalues, RCX), inst->index * 8);
      load(x, RCX, RCX, OFF_UPVALUE_VALUE);
      loadSlot(x, RAX, inst->src);
      store(x, RCX, 0, RAX);
      break;

    case WIR_LOAD_MODULE_VAR:
      loadU16BigEndian(x, RCX, abi->code, inst->operand);
      load(x, RDX, pinned(x, abi->fn, RDX), OFF_FN_MODULE);
      load(x, RDX, RDX, OFF_MODULE_VARIABLES);
      loadIndexed(x, RAX, RDX, RCX, 0);
      storeSlot(x, inst->dst, RAX);
      break;

    case WIR_STORE_MODULE_VAR:
      loadU16BigEndian(x, RCX, abi->code, inst->operand);
      load(x, RDX, pinned(x, abi->fn, RDX), OFF_FN_MODULE);
      load(x, RDX, RDX, OFF_MODULE_VARIABLES);
      loadSlot(x, RAX, inst->src);
      storeIndexed(x, RDX, RCX, 0, RAX);
      break;

    case WIR_LOAD_FIELD:
      loadSlot(x, RDX, inst->base);
      maskObject(x, RDX);
      movzx8(x, RCX, abi->code, inst->operand);
      loadIndexed(x, RAX, RDX, RCX, OFF_INSTANCE_FIELDS);
      storeSlot(x, inst->dst, RAX);
      break;

    case WIR_STORE_FIELD:
      loadSlot(x, RDX, inst->base);
      maskObject(x, RDX);
      movzx8(x, RCX, abi->code, inst->operand);
      loadSlot(x, RAX, inst->src);
      storeIndexed(x, RDX, RCX, OFF_INSTANCE_FIELDS, RAX);
      break;

    case WIR_JUMP:
      jmpLabel(x, inst->target);
      break;

    case WIR_JUMP_IF_FALSY:
    case WIR_JUMP_IF_TRUTHY:
    {
      // A value the analysis proves is never falsy (or always is) needs no
      // test.
      WirKind kind = kindAt(x, inst, inst->src);
      const WirKind falsy = WIR_KIND_FALSE | WIR_KIND_NULL;
      bool jumpIfFalsy = inst->op == WIR_JUMP_IF_FALSY;
      if (x->options->types != NULL && kind != 0 && (kind & falsy) == 0)
      {
        if (!jumpIfFalsy) jmpLabel(x, inst->target);
        break;
      }
      if (x->options->types != NULL && kind != 0 && (kind & ~falsy) == 0)
      {
        if (jumpIfFalsy) jmpLabel(x, inst->target);
        break;
      }
      // Falsy means null or false, which are NULL_VAL and NULL_VAL + 1
      // (checked in aotEmitX64): one unsigned compare.
      loadSlot(x, RAX, inst->src);
      movImm(x, RCX, VAL_NULL);
      alu(x, 0x29, RAX, RCX);   // sub
      cmpImm8(x, RAX, 1);
      jccLabel(x, jumpIfFalsy ? CC_BE : CC_A, inst->target);
      break;
    }

    case WIR_CALL:
    case WIR_SUPER:
      emitCall(x, inst);
      break;

    case WIR_CLOSE_UPVALUE:
    {
      Arg args[2] = { FIBER_ARG, arg(ARG_SLOT_ADDR, inst->src) };
      callHelper(x, "wrenAotCloseUpvalues", args, 2);
      break;
    }

    case WIR_RETURN:
      emitReturn(x, inst->src);
      break;

    case WIR_CONSTRUCT:
    {
      syncStack(x, d);
      Arg args[2] = { VM_ARG, arg(ARG_SLOT_OBJ, 0) };
      callHelper(x, "wrenNewInstance", args, 2);
      storeSlot(x, 0, RAX);
      break;
    }

    case WIR_FOREIGN_CONSTRUCT:
    {
      saveIp(x, inst->next);
      syncStack(x, d);
      Arg args[3] = { VM_ARG, FIBER_ARG, arg(ARG_PINNED, abi->stack) };
      callHelper(x, "wrenAotForeignConstruct", args, 3);
      reloadFrame(x);
      checkError(x);
      break;
    }

    case WIR_CLOSURE:
    {
      syncStack(x, d);
      Arg args[6] = {
        VM_ARG, FIBER_ARG, FRAME_ARG, arg(ARG_SLOT_ADDR, inst->dst),
        arg(ARG_CONST_OBJ, inst->index), arg(ARG_CODE_ADDR, inst->operand)
      };
      callHelper(x, "wrenAotMakeClosure", args, 6);
      break;
    }

    case WIR_CLASS:
    case WIR_FOREIGN_CLASS:
    {
      saveIp(x, inst->next);
      syncStack(x, d);
      Arg args[3] = {
        VM_ARG,
        arg(ARG_IMM, inst->op == WIR_CLASS ? inst->index : 0xFFFFFFFF),
        inst->op == WIR_CLASS ? arg(ARG_IMM, 0) : arg(ARG_MODULE, 0)
      };
      callHelper(x, "wrenAotCreateClass", args, 3);
      checkError(x);
      break;
    }

    case WIR_END_CLASS:
    {
      saveIp(x, inst->next);
      syncStack(x, d);
      Arg args[1] = { VM_ARG };
      callHelper(x, "wrenAotEndClass", args, 1);
      checkError(x);
      break;
    }

    case WIR_METHOD:
    {
      saveIp(x, inst->next);
      syncStack(x, d);
      Arg args[6] = {
        VM_ARG, arg(ARG_IMM, inst->index), arg(ARG_CODE_U16, inst->operand),
        arg(ARG_MODULE, 0), arg(ARG_SLOT_OBJ, d - 1), arg(ARG_SLOT, d - 2)
      };
      callHelper(x, "wrenAotBindMethod", args, 6);
      checkError(x);
      break;
    }

    case WIR_END_MODULE:
      load(x, RAX, pinned(x, abi->fn, RAX), OFF_FN_MODULE);
      store(x, abi->vm, OFF_VM_LASTMODULE, RAX);
      movImm(x, RAX, VAL_NULL);
      storeSlot(x, inst->dst, RAX);
      break;

    case WIR_IMPORT_MODULE:
    {
      saveIp(x, inst->next);
      syncStack(x, d);
      Arg importArgs[2] = { VM_ARG, arg(ARG_CONST, inst->index) };
      callHelper(x, "wrenAotImportModule", importArgs, 2);
      storeSlot(x, inst->dst, RAX);
      checkError(x);
      Arg finishArgs[3] = { VM_ARG, FIBER_ARG, arg(ARG_SLOT_ADDR, inst->dst) };
      callHelper(x, "wrenAotFinishImport", finishArgs, 3);
      returnIfStatus(x);
      break;
    }

    case WIR_IMPORT_VARIABLE:
    {
      saveIp(x, inst->next);
      syncStack(x, d);
      Arg args[3] = { VM_ARG, arg(ARG_LAST_MODULE, 0), arg(ARG_CONST, inst->index) };
      callHelper(x, "wrenAotGetModuleVariable", args, 3);
      storeSlot(x, inst->dst, RAX);
      checkError(x);
      break;
    }

    case WIR_INTERPRET:
      saveIp(x, inst->offset);
      jmpTo(x, x->interpretExit);
      break;

    case WIR_NOP:
      break;
  }
}

// Entry dispatch: EAX holds frame->ip - code. Jumps to the matching resume
// point, or falls out of the end for the caller to handle.
static void emitDispatch(X64* x, const int* offsets, int count)
{
  if (count <= 4)
  {
    for (int i = 0; i < count; i++)
    {
      cmp32Imm(x, RAX, offsets[i]);
      jccLabel(x, CC_E, offsets[i]);
    }
    jmpTo(x, x->interpretExit);
    return;
  }

  int mid = count / 2;
  cmp32Imm(x, RAX, offsets[mid]);
  jccLabel(x, CC_E, offsets[mid]);
  uint32_t toLeft = jcc(x, CC_L);
  emitDispatch(x, offsets + mid + 1, count - mid - 1);
  patchHere(x, toLeft);
  emitDispatch(x, offsets, mid);
}


// The frame layout --------------------------------------------------------------------------

typedef struct
{
  uint8_t prologSize;
  uint8_t codeOffsets[9];   // End of each prologue instruction.

  // For DWARF CFI: where the shared epilogue starts, the end of each of its
  // instructions (add rsp, the pops, ret), all from the function start.
  uint32_t epilogueStart;
  uint32_t epilogueOffsets[10];
} Prolog;

static void emitPrologue(X64* x, Prolog* prolog)
{
  const Abi* abi = x->abi;
  uint32_t start = here(x);
  for (int i = 0; i < abi->numSaved; i++)
  {
    push(x, abi->saved[i]);
    prolog->codeOffsets[i] = (uint8_t)(here(x) - start);
  }
  // sub rsp, imm8
  emit8(x, 0x48); emit8(x, 0x83); emit8(x, 0xEC); emit8(x, (uint8_t)abi->frameAlloc);
  prolog->codeOffsets[abi->numSaved] = (uint8_t)(here(x) - start);
  prolog->prologSize = prolog->codeOffsets[abi->numSaved];
}

static void emitEpilogue(X64* x, Prolog* prolog, uint32_t start)
{
  const Abi* abi = x->abi;
  int n = 0;
  prolog->epilogueStart = here(x) - start;
  // add rsp, imm8
  emit8(x, 0x48); emit8(x, 0x83); emit8(x, 0xC4); emit8(x, (uint8_t)abi->frameAlloc);
  prolog->epilogueOffsets[n++] = here(x) - start;
  for (int i = abi->numSaved - 1; i >= 0; i--)
  {
    pop(x, abi->saved[i]);
    prolog->epilogueOffsets[n++] = here(x) - start;
  }
  emit8(x, 0xC3);
  prolog->epilogueOffsets[n++] = here(x) - start;
}

// Windows x64 unwind info (.xdata) and function table entry (.pdata).
static void emitUnwind(X64* x, const Prolog* prolog, uint32_t start,
                       uint32_t end)
{
  const Abi* abi = x->abi;
  AotBytes* xdata = &x->object->sections[AOT_SECTION_XDATA].bytes;
  AotBytes* pdata = &x->object->sections[AOT_SECTION_PDATA].bytes;
  aotBytesAlign(xdata, 4, 0);
  uint32_t unwindOffset = (uint32_t)xdata->length;

  int codes = abi->numSaved + 1;
  aotBytesByte(xdata, 1);                    // Version 1, no flags.
  aotBytesByte(xdata, prolog->prologSize);
  aotBytesByte(xdata, (uint8_t)codes);
  aotBytesByte(xdata, 0);                    // No frame register.

  // Unwind codes, last prologue instruction first.
  aotBytesByte(xdata, prolog->codeOffsets[abi->numSaved]);
  aotBytesByte(xdata, (uint8_t)(2 | (((abi->frameAlloc - 8) / 8) << 4))); // ALLOC_SMALL
  for (int i = abi->numSaved - 1; i >= 0; i--)
  {
    aotBytesByte(xdata, prolog->codeOffsets[i]);
    aotBytesByte(xdata, (uint8_t)(0 | (abi->saved[i] << 4)));           // PUSH_NONVOL
  }
  if (codes % 2 != 0) aotBytesU16(xdata, 0);  // Keep the array DWORD-aligned.

  int textSymbol = x->object->sections[AOT_SECTION_TEXT].symbol;
  int xdataSymbol = x->object->sections[AOT_SECTION_XDATA].symbol;
  uint32_t entry = (uint32_t)pdata->length;
  aotBytesU32(pdata, start);
  aotBytesU32(pdata, end);
  aotBytesU32(pdata, unwindOffset);
  aotObjectReloc(x->object, AOT_SECTION_PDATA, entry, textSymbol, AOT_RELOC_ADDR32NB);
  aotObjectReloc(x->object, AOT_SECTION_PDATA, entry + 4, textSymbol, AOT_RELOC_ADDR32NB);
  aotObjectReloc(x->object, AOT_SECTION_PDATA, entry + 8, xdataSymbol, AOT_RELOC_ADDR32NB);
}

// DWARF call frame information (.eh_frame) ------------------------------------------
//
// One CIE for the whole object, written with the first function, then an FDE
// per function. See the x86-64 psABI and the LSB's .eh_frame description.

#define DW_CFA_advance_loc      0x40
#define DW_CFA_offset           0x80
#define DW_CFA_advance_loc1     0x02
#define DW_CFA_advance_loc2     0x03
#define DW_CFA_advance_loc4     0x04
#define DW_CFA_remember_state   0x0A
#define DW_CFA_restore_state    0x0B
#define DW_CFA_def_cfa          0x0C
#define DW_CFA_def_cfa_offset   0x0E
#define DW_EH_PE_pcrel_sdata4   0x1B

// DWARF numbers of the registers, in this file's register order.
static const uint8_t dwarfRegister[16] = {
  0, 2, 1, 3, 7, 6, 4, 5, 8, 9, 10, 11, 12, 13, 14, 15
};

static void uleb(AotBytes* bytes, uint32_t value)
{
  do
  {
    uint8_t b = value & 0x7F;
    value >>= 7;
    if (value != 0) b |= 0x80;
    aotBytesByte(bytes, b);
  } while (value != 0);
}

static void advanceTo(AotBytes* cfi, uint32_t* at, uint32_t to)
{
  uint32_t delta = to - *at;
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

// Pads a CIE or FDE that starts at [start] to a multiple of 8 bytes with
// DW_CFA_nop, then fills in its length.
static void finishEntry(AotBytes* eh, size_t start)
{
  while ((eh->length - start) % 8 != 0) aotBytesByte(eh, 0);
  aotBytesPatchU32(eh, start, (uint32_t)(eh->length - start - 4));
}

// The CIE, once per object, ahead of the first FDE.
static void ensureCie(X64* x)
{
  AotBytes* eh = &x->object->sections[AOT_SECTION_EH_FRAME].bytes;
  if (eh->length == 0)
  {
    // CIE: CFA = rsp + 8, return address at CFA - 8.
    aotBytesU32(eh, 0);                     // Length, patched.
    aotBytesU32(eh, 0);                     // CIE id.
    aotBytesByte(eh, 1);                    // Version.
    aotBytesPut(eh, "zR", 3);               // Augmentation.
    uleb(eh, 1);                            // Code alignment.
    aotBytesByte(eh, 0x78);                 // Data alignment: sleb -8.
    uleb(eh, 16);                           // Return address column (RIP).
    uleb(eh, 1);                            // Augmentation data length.
    aotBytesByte(eh, DW_EH_PE_pcrel_sdata4); // FDE address encoding.
    aotBytesByte(eh, DW_CFA_def_cfa); uleb(eh, dwarfRegister[RSP]); uleb(eh, 8);
    aotBytesByte(eh, DW_CFA_offset | 16); uleb(eh, 1);
    finishEntry(eh, 0);
  }
}

// Starts the FDE for the function at [start, end); returns its offset for
// finishEntry.
static size_t beginFde(X64* x, uint32_t start, uint32_t end)
{
  ensureCie(x);
  AotBytes* eh = &x->object->sections[AOT_SECTION_EH_FRAME].bytes;
  size_t fde = eh->length;
  aotBytesU32(eh, 0);                       // Length, patched.
  aotBytesU32(eh, (uint32_t)(eh->length));  // Back to the CIE at offset 0.
  aotObjectReloc(x->object, AOT_SECTION_EH_FRAME, (uint32_t)eh->length,
                 x->object->sections[AOT_SECTION_TEXT].symbol, AOT_RELOC_PC32);
  aotBytesU32(eh, start);                   // PC begin (addend: the offset).
  aotBytesU32(eh, end - start);             // PC range.
  uleb(eh, 0);                              // No augmentation data.
  return fde;
}

static void emitEhFrame(X64* x, const Prolog* prolog, uint32_t start,
                        uint32_t end)
{
  const Abi* abi = x->abi;
  AotBytes* eh = &x->object->sections[AOT_SECTION_EH_FRAME].bytes;
  size_t fde = beginFde(x, start, end);

  uint32_t at = 0;
  uint32_t cfa = 8;
  for (int i = 0; i < abi->numSaved; i++)
  {
    advanceTo(eh, &at, prolog->codeOffsets[i]);
    cfa += 8;
    defCfaOffset(eh, cfa);
    aotBytesByte(eh, (uint8_t)(DW_CFA_offset | dwarfRegister[abi->saved[i]]));
    uleb(eh, cfa / 8);
  }
  advanceTo(eh, &at, prolog->codeOffsets[abi->numSaved]);
  uint32_t body = cfa + (uint32_t)abi->frameAlloc;
  defCfaOffset(eh, body);

  // The shared epilogue sits in the middle of the function: unwind its
  // steps, then restore the body's rule for the code after the ret.
  advanceTo(eh, &at, prolog->epilogueStart);
  aotBytesByte(eh, DW_CFA_remember_state);
  int n = 0;
  advanceTo(eh, &at, prolog->epilogueOffsets[n++]);
  defCfaOffset(eh, cfa);
  for (int i = abi->numSaved - 1; i >= 0; i--)
  {
    advanceTo(eh, &at, prolog->epilogueOffsets[n++]);
    cfa -= 8;
    defCfaOffset(eh, cfa);
  }
  advanceTo(eh, &at, prolog->epilogueOffsets[n++]);
  aotBytesByte(eh, DW_CFA_restore_state);

  finishEntry(eh, fde);
}

// Unboxed variants (milestone 9f) ---------------------------------------------------------
//
// The machine-code form of the C backend's variants (wren_aot_variant.h): a
// local function, emitted ahead of the generic entry, whose slots are doubles
// in its own native frame. It has a calling convention of its own, used only
// by the guard at the generic entry and by itself, the same under every ABI:
//
//   R8   the address of the caller's slots: argument a is at [R8 + 8a]
//   R9D  the recursion depth
//   EAX  on return: 0 with the result in XMM0, or 1 if the variant gave up
//
// It uses only scratch registers (RAX, RCX, RDX, R8, R9, XMM0 and XMM1 and the
// helper's argument registers), so it saves nothing. Its frame: 32 bytes of
// shadow space for helper calls, then a slot per WIR slot, then the depth.

static int32_t variantSlot(int slot) { return 32 + 8 * slot; }

// movsd xmm, [rsp + disp] / movsd [rsp + disp], xmm / op xmm, [rsp + disp].
static void movsdLoad(X64* x, int xmm, int32_t disp)  { opMem(x, 0xF2, 0, 0x0F, 0x10, xmm, RSP, -1, disp); }
static void movsdStore(X64* x, int32_t disp, int xmm) { opMem(x, 0xF2, 0, 0x0F, 0x11, xmm, RSP, -1, disp); }
static void sdMem(X64* x, int op, int xmm, int32_t disp) { opMem(x, 0xF2, 0, 0x0F, op, xmm, RSP, -1, disp); }

// The helper's operator for the Num operators variants don't do inline, or -1.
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

// Jumps to [target] if XMM0 [op] XMM1 is [jumpWhenTrue], as the generic fused
// branch does (NaN makes every comparison false except !=).
static void emitDoubleBranch(X64* x, WirNumOp op, bool jumpWhenTrue, int target)
{
  int cc;
  switch (op)
  {
    case WIR_NUM_LT: ucomisd(x, XMM1, XMM0); cc = CC_A; break;
    case WIR_NUM_GT: ucomisd(x, XMM0, XMM1); cc = CC_A; break;
    case WIR_NUM_LE: ucomisd(x, XMM1, XMM0); cc = CC_AE; break;
    case WIR_NUM_GE: ucomisd(x, XMM0, XMM1); cc = CC_AE; break;
    default:         ucomisd(x, XMM0, XMM1); cc = -1; break;   // == and !=
  }
  if (cc == CC_A || cc == CC_AE)
  {
    int inverse = cc == CC_A ? CC_BE : CC_B;
    jccLabel(x, jumpWhenTrue ? cc : inverse, target);
    return;
  }
  bool jumpOnEqual = (op == WIR_NUM_EQ) == jumpWhenTrue;
  if (jumpOnEqual)
  {
    uint32_t unordered = jcc(x, CC_P);
    jccLabel(x, CC_E, target);
    patchHere(x, unordered);
  }
  else
  {
    jccLabel(x, CC_P, target);
    jccLabel(x, CC_NE, target);
  }
}

static void subRsp(X64* x, int32_t size)
{
  if (size < 128) { emit8(x, 0x48); emit8(x, 0x83); emit8(x, 0xEC); emit8(x, (uint8_t)size); }
  else { emit8(x, 0x48); emit8(x, 0x81); emit8(x, 0xEC); emit32(x, (uint32_t)size); }
}

static void addRsp(X64* x, int32_t size)
{
  if (size < 128) { emit8(x, 0x48); emit8(x, 0x83); emit8(x, 0xC4); emit8(x, (uint8_t)size); }
  else { emit8(x, 0x48); emit8(x, 0x81); emit8(x, 0xC4); emit32(x, (uint32_t)size); }
}

// Unwind info for a function whose only prologue instruction is sub rsp,
// [size] (ending at [prologEnd]), with its epilogue (add rsp, ret) at
// [epilogue, epilogueEnd) and the body after it.
static void emitVariantUnwind(X64* x, uint32_t start, uint32_t end,
                              uint32_t prologEnd, uint32_t epilogue,
                              uint32_t addEnd, uint32_t epilogueEnd,
                              int32_t size)
{
  if (x->target == AOT_X64_WIN64)
  {
    AotBytes* xdata = &x->object->sections[AOT_SECTION_XDATA].bytes;
    AotBytes* pdata = &x->object->sections[AOT_SECTION_PDATA].bytes;
    aotBytesAlign(xdata, 4, 0);
    uint32_t unwindOffset = (uint32_t)xdata->length;
    bool small = size <= 128;
    aotBytesByte(xdata, 1);                          // Version 1, no flags.
    aotBytesByte(xdata, (uint8_t)(prologEnd - start));
    aotBytesByte(xdata, (uint8_t)(small ? 1 : 2));   // Unwind code slots.
    aotBytesByte(xdata, 0);                          // No frame register.
    aotBytesByte(xdata, (uint8_t)(prologEnd - start));
    if (small)
    {
      aotBytesByte(xdata, (uint8_t)(2 | (((size - 8) / 8) << 4)));  // ALLOC_SMALL
      aotBytesU16(xdata, 0);                         // Keep it DWORD-aligned.
    }
    else
    {
      aotBytesByte(xdata, 1);                        // ALLOC_LARGE, size / 8.
      aotBytesU16(xdata, (uint16_t)(size / 8));
    }
    int textSymbol = x->object->sections[AOT_SECTION_TEXT].symbol;
    int xdataSymbol = x->object->sections[AOT_SECTION_XDATA].symbol;
    uint32_t entry = (uint32_t)pdata->length;
    aotBytesU32(pdata, start);
    aotBytesU32(pdata, end);
    aotBytesU32(pdata, unwindOffset);
    aotObjectReloc(x->object, AOT_SECTION_PDATA, entry, textSymbol, AOT_RELOC_ADDR32NB);
    aotObjectReloc(x->object, AOT_SECTION_PDATA, entry + 4, textSymbol, AOT_RELOC_ADDR32NB);
    aotObjectReloc(x->object, AOT_SECTION_PDATA, entry + 8, xdataSymbol, AOT_RELOC_ADDR32NB);
  }
  else if (x->target == AOT_X64_SYSV)
  {
    AotBytes* eh = &x->object->sections[AOT_SECTION_EH_FRAME].bytes;
    size_t fde = beginFde(x, start, end);
    uint32_t at = 0;
    advanceTo(eh, &at, prologEnd - start);
    defCfaOffset(eh, 8 + (uint32_t)size);
    advanceTo(eh, &at, epilogue - start);
    aotBytesByte(eh, DW_CFA_remember_state);
    advanceTo(eh, &at, addEnd - start);
    defCfaOffset(eh, 8);
    advanceTo(eh, &at, epilogueEnd - start);
    aotBytesByte(eh, DW_CFA_restore_state);
    finishEntry(eh, fde);
  }
}

// Emits the variant of [x->function] as the local function [name]__v and
// returns its start, or -1 if this backend can't (then there is no guard).
static int64_t emitVariant(X64* x, const char* name, const WirVariant* v)
{
  const WirFunction* f = x->function;
  const WirTypes* types = &v->types;
  int slots = types->slots;
  for (int i = 0; i < f->count; i++)
  {
    if (f->insts[i].op == WIR_CALL && f->insts[i].numOp != WIR_NUM_NONE &&
        f->insts[i].numOp > WIR_NUM_NE && f->insts[i].numOp != WIR_NUM_NEG &&
        variantHelperOp(f->insts[i].numOp) < 0)
    {
      return -1;
    }
  }

  // Its own labels and fixups: the generic entry's come after.
  X64 vx = *x;
  vx.labels = (int*)malloc(sizeof(int) * (f->fn->code.count + 1));
  for (int i = 0; i <= f->fn->code.count; i++) vx.labels[i] = -1;
  vx.fixups = NULL;
  vx.fixupCount = 0;
  vx.fixupCapacity = 0;
  vx.error = NULL;

  // 8 bytes off 16 on entry; keep RSP 16-byte aligned at helper calls.
  int32_t depthAt = variantSlot(slots);
  int32_t size = depthAt + 8;
  if (size % 16 != 8) size += 8;

  aotBytesAlign(vx.code, 16, 0xCC);
  uint32_t start = here(&vx);
  char vName[176];
  snprintf(vName, sizeof(vName), "%s__v", name);
  int symbol = aotObjectDefine(vx.object, vName, AOT_SECTION_TEXT, start, false, true);

  subRsp(&vx, size);
  uint32_t prologEnd = here(&vx);
  uint32_t overEpilogue = jmp(&vx);
  uint32_t epilogue = here(&vx);
  addRsp(&vx, size);
  uint32_t addEnd = here(&vx);
  emit8(&vx, 0xC3);
  uint32_t epilogueEnd = here(&vx);
  patchHere(&vx, overEpilogue);

  // Too deep for the native stack: give up.
  opReg(&vx, 0, 0, 0x81, -1, 7, R9);                  // cmp r9d, imm32
  emit32(&vx, (uint32_t)WREN_AOT_VARIANT_MAX_DEPTH);
  uint32_t shallow = jcc(&vx, CC_LE);
  movImm(&vx, RAX, 1);
  jmpTo(&vx, epilogue);
  patchHere(&vx, shallow);
  store(&vx, RSP, depthAt, R9);
  for (int a = 1; a <= v->arity; a++)
  {
    load(&vx, RAX, R8, 8 * a);
    store(&vx, RSP, variantSlot(a), RAX);
  }

  for (int i = 0; i < f->count; i++)
  {
    const WirInst* inst = &f->insts[i];
    vx.labels[inst->offset] = (int)here(&vx);

    bool live = false;
    for (int s = 0; s < inst->depth && s < slots; s++)
    {
      if (wirKindOf(types, i, s) != 0) live = true;
    }
    if (!live) continue;

    switch (inst->op)
    {
      case WIR_CONSTANT:
      {
        Value constant = f->fn->constants.data[inst->index];
        movImm(&vx, RAX, (uint64_t)constant);
        store(&vx, RSP, variantSlot(inst->dst), RAX);
        break;
      }

      case WIR_MOVE:
        if (!v->isSelf[i * slots + inst->src])
        {
          load(&vx, RAX, RSP, variantSlot(inst->src));
          store(&vx, RSP, variantSlot(inst->dst), RAX);
        }
        break;

      case WIR_JUMP:
      case WIR_JUMP_IF_TRUTHY:   // A Num is always truthy.
        jmpLabel(&vx, inst->target);
        break;

      case WIR_JUMP_IF_FALSY:    // ...and never falsy.
        break;

      case WIR_CALL:
      {
        int b = inst->base;
        if (inst->numOp == WIR_NUM_NONE)
        {
          // A self call.
          lea(&vx, R8, RSP, variantSlot(b));
          load(&vx, R9, RSP, depthAt);
          opReg(&vx, 0, 1, 0x83, -1, 0, R9);            // add r9, 1
          emit8(&vx, 1);
          emit8(&vx, 0xE8);
          emit32(&vx, start - (here(&vx) + 4));
          test32(&vx, RAX, RAX);
          jccTo(&vx, CC_NE, epilogue);                  // EAX is already 1.
          movsdStore(&vx, variantSlot(b), XMM0);
          break;
        }
        if (inst->fusedBranch)
        {
          const WirInst* jump = inst + 1;
          movsdLoad(&vx, XMM0, variantSlot(b));
          movsdLoad(&vx, XMM1, variantSlot(b + 1));
          emitDoubleBranch(&vx, inst->numOp, jump->op == WIR_JUMP_IF_TRUTHY,
                           jump->target);
          jmpLabel(&vx, inst[2].offset);
          i++;   // The jump is done.
          break;
        }
        switch (inst->numOp)
        {
          case WIR_NUM_ADD: case WIR_NUM_SUB: case WIR_NUM_MUL: case WIR_NUM_DIV:
          {
            int op = inst->numOp == WIR_NUM_ADD ? 0x58 : inst->numOp == WIR_NUM_SUB ? 0x5C
                   : inst->numOp == WIR_NUM_MUL ? 0x59 : 0x5E;
            movsdLoad(&vx, XMM0, variantSlot(b));
            sdMem(&vx, op, XMM0, variantSlot(b + 1));
            movsdStore(&vx, variantSlot(b), XMM0);
            break;
          }
          case WIR_NUM_NEG:
            load(&vx, RAX, RSP, variantSlot(b));
            movImm(&vx, RCX, VAL_SIGN);
            alu(&vx, 0x31, RAX, RCX);
            store(&vx, RSP, variantSlot(b), RAX);
            break;
          default:
          {
            const Abi* abi = vx.abi;
            movImm(&vx, abi->argRegs[0], (uint64_t)variantHelperOp(inst->numOp));
            load(&vx, abi->argRegs[1], RSP, variantSlot(b));
            load(&vx, abi->argRegs[2], RSP, variantSlot(inst->argc == 2 ? b + 1 : b));
            call(&vx, "wrenAotVariantNumOp");
            store(&vx, RSP, variantSlot(b), RAX);
            break;
          }
        }
        break;
      }

      case WIR_RETURN:
        movsdLoad(&vx, XMM0, variantSlot(inst->src));
        opReg(&vx, 0, 0, 0x31, -1, RAX, RAX);            // xor eax, eax
        jmpTo(&vx, epilogue);
        break;

      default:
        break;
    }
  }
  movImm(&vx, RAX, 1);   // Not reached; give up if it is.
  jmpTo(&vx, epilogue);
  uint32_t end = here(&vx);

  for (int i = 0; i < vx.fixupCount && vx.error == NULL; i++)
  {
    int target = vx.labels[vx.fixups[i].target];
    if (target < 0) vx.error = "variant: jump to an instruction with no code";
    else patchTo(&vx, vx.fixups[i].position, (uint32_t)target);
  }
  free(vx.labels);
  free(vx.fixups);
  if (vx.error != NULL)
  {
    x->error = vx.error;
    return -1;
  }
  aotObjectSetSize(vx.object, symbol, end - start);
  emitVariantUnwind(&vx, start, end, prologEnd, epilogue, addEnd, epilogueEnd, size);
  return start;
}

// At a fresh call of the generic entry: if the guesses hold, the variant at
// [variantStart] does the whole call; otherwise, or if it gave up, the
// generic code runs from offset 0. A variant that gave up is not tried again
// for this function (ObjFn.aotVariantOff).
static void emitVariantGuard(X64* x, const WirVariant* v, uint32_t variantStart)
{
  const Abi* abi = x->abi;
  const WirFunction* f = x->function;

  movzx8(x, RAX, pinned(x, abi->fn, RCX), OFF_FN_AOTVARIANTOFF);
  test32(x, RAX, RAX);
  jccLabel(x, CC_NE, 0);

  movImm(x, R10, VAL_QNAN);
  for (int a = 1; a <= v->arity; a++)
  {
    loadSlot(x, RAX, a);
    addFixup(x, jumpUnlessNum(x, RAX), 0);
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
                    arg(ARG_FN, 0) };
    callHelper(x, "wrenAotIsSelfMethodCall", args, 4);
    opReg(x, 0, 0, 0x0F, 0xB6, RAX, RAX);                       // movzx eax, al
    test32(x, RAX, RAX);
    jccLabel(x, CC_E, 0);
  }

  lea(x, R8, abi->stack, 0);
  opReg(x, 0, 0, 0x31, -1, R9, R9);                             // xor r9d, r9d
  emit8(x, 0xE8);
  emit32(x, variantStart - (here(x) + 4));
  test32(x, RAX, RAX);
  uint32_t gaveUp = jcc(x, CC_NE);
  opMem(x, 0, 1, 0xFF, -1, 0, abi->vm, -1, OFF_VM_VARIANTCALLS); // inc qword
  movqFromXmm(x, RAX, XMM0);
  storeSlot(x, 0, RAX);
  emitReturn(x, 0);

  patchHere(x, gaveUp);
  opMem(x, 0, 0, 0xC6, -1, 0, pinned(x, abi->fn, RCX), -1, OFF_FN_AOTVARIANTOFF);
  emit8(x, 1);                                                  // mov byte, 1
  jmpLabel(x, 0);
}

bool aotEmitX64(AotObject* object, AotX64Target target, const char* name,
                const WirFunction* function, const AotMachineOptions* options,
                const char** error)
{
  // Facts the generated code relies on.
  if (VAL_TRUE != VAL_FALSE + 1 || VAL_FALSE != VAL_NULL + 1)
  {
    *error = "unexpected value encoding";
    return false;
  }

  X64 x;
  memset(&x, 0, sizeof(x));
  x.object = object;
  x.code = &object->sections[AOT_SECTION_TEXT].bytes;
  x.target = target;
  x.abi = target == AOT_X64_WIN64 ? &win64 : &sysv;
  x.function = function;
  AotMachineOptions noOptions;
  memset(&noOptions, 0, sizeof(noOptions));
  x.options = options != NULL ? options : &noOptions;
  const Abi* abi = x.abi;

  ObjFn* fn = function->fn;
  x.labels = (int*)malloc(sizeof(int) * (fn->code.count + 1));
  for (int i = 0; i <= fn->code.count; i++) x.labels[i] = -1;

  // The variant first, so the entry's code is one range.
  const WirVariant* variant = x.options->variant;
  int64_t variantStart = variant != NULL ? emitVariant(&x, name, variant) : -1;
  if (x.error != NULL)
  {
    free(x.labels);
    *error = x.error;
    return false;
  }

  aotBytesAlign(x.code, 16, 0xCC);
  uint32_t start = here(&x);
  // Under AOT_X64_SYSV_TEST the body is local and the entry thunk after it
  // takes the name.
  char bodyName[160];
  bool test = target == AOT_X64_SYSV_TEST;
  snprintf(bodyName, sizeof(bodyName), "%s%s", name, test ? "__body" : "");
  int symbol = aotObjectDefine(object, bodyName, AOT_SECTION_TEXT, start, !test, true);

  Prolog prolog;
  memset(&prolog, 0, sizeof(prolog));
  emitPrologue(&x, &prolog);

  // Pin the arguments and the frame's values.
  movReg(&x, abi->vm, abi->argRegs[0]);
  movReg(&x, abi->fiber, abi->argRegs[1]);
  movReg(&x, abi->frame, abi->argRegs[2]);
  load(&x, RAX, abi->frame, OFF_FRAME_CLOSURE);
  lea(&x, RCX, RAX, OFF_CLOSURE_UPVALUES);
  setPinned(&x, abi->upvalues, RCX);
  load(&x, RCX, RAX, OFF_CLOSURE_FN);
  setPinned(&x, abi->fn, RCX);
  load(&x, RAX, RCX, OFF_FN_CODE);
  setPinned(&x, abi->code, RAX);
  load(&x, RAX, RCX, OFF_FN_CONSTANTS);
  setPinned(&x, abi->constants, RAX);
  load(&x, abi->stack, abi->frame, OFF_FRAME_STACKSTART);

  // The shared exits come first so the body only ever jumps back to them.
  uint32_t overExits = jmp(&x);
  x.interpretExit = here(&x);
  movImm(&x, RAX, WREN_AOT_INTERPRET);
  x.epilogue = here(&x);
  emitEpilogue(&x, &prolog, start);
  x.errorExit = here(&x);
  movImm(&x, RAX, WREN_AOT_ERROR);
  jmpTo(&x, x.epilogue);
  patchHere(&x, overExits);

  // While the debugger's line hook is on, the interpreter runs the frame.
  debugCheck(&x);

  // Enter at the resume point frame->ip names.
  load(&x, RAX, abi->frame, OFF_FRAME_IP);
  alu(&x, 0x29, RAX, abi->code);
  int* resumes = (int*)malloc(sizeof(int) * (function->count + 1));
  int resumeCount = 0;
  // An inlinable function also needs an entry at each call, where an inline
  // copy of it can bail to.
  bool bailEntries = x.options->module != NULL &&
                     x.options->module->inlinable[x.options->self];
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
    test32(&x, RAX, RAX);
    if (variantStart >= 0)
    {
      uint32_t toGuard = jcc(&x, CC_E);
      emitDispatch(&x, resumes + 1, resumeCount - 1);
      patchHere(&x, toGuard);
      emitVariantGuard(&x, variant, (uint32_t)variantStart);
    }
    else
    {
      jccLabel(&x, CC_E, 0);
      emitDispatch(&x, resumes + 1, resumeCount - 1);
    }
  }
  else
  {
    emitDispatch(&x, resumes, resumeCount);
  }
  free(resumes);

  for (int i = 0; i < function->count; i++)
  {
    const WirInst* inst = &function->insts[i];
    x.labels[inst->offset] = (int)here(&x);
    emitInst(&x, inst);
  }
  // Every path ends in a return or a jump, but stay safe.
  jmpTo(&x, x.interpretExit);
  uint32_t end = here(&x);

  for (int i = 0; i < x.fixupCount; i++)
  {
    int target = x.labels[x.fixups[i].target];
    if (target < 0)
    {
      x.error = "jump to an instruction with no code";
      break;
    }
    patchTo(&x, x.fixups[i].position, (uint32_t)target);
  }

  if (x.error == NULL)
  {
    aotObjectSetSize(object, symbol, end - start);
    if (target == AOT_X64_WIN64) emitUnwind(&x, &prolog, start, end);
    else if (target == AOT_X64_SYSV) emitEhFrame(&x, &prolog, start, end);
    else
    {
      // Entry thunk: Win64 caller, System V callee. RSI and RDI are
      // callee-saved in Win64 but not in System V. Our code uses no XMM
      // register above XMM1, so XMM6-15 need no saving.
      aotBytesAlign(x.code, 16, 0xCC);
      aotObjectDefine(object, name, AOT_SECTION_TEXT, here(&x), true, true);
      push(&x, RSI);
      push(&x, RDI);
      emit8(&x, 0x48); emit8(&x, 0x83); emit8(&x, 0xEC); emit8(&x, 8); // sub rsp, 8
      movReg(&x, RDI, RCX);
      movReg(&x, RSI, RDX);
      movReg(&x, RDX, R8);
      emit8(&x, 0xE8);
      emit32(&x, start - (here(&x) + 4));
      emit8(&x, 0x48); emit8(&x, 0x83); emit8(&x, 0xC4); emit8(&x, 8); // add rsp, 8
      pop(&x, RDI);
      pop(&x, RSI);
      emit8(&x, 0xC3);
    }
  }

  free(x.labels);
  free(x.fixups);
  if (x.error != NULL)
  {
    *error = x.error;
    return false;
  }
  return true;
}

void aotX64FinishObject(AotObject* object, AotX64Target target)
{
  if (target != AOT_X64_SYSV_TEST) return;

  X64 x;
  memset(&x, 0, sizeof(x));
  x.object = object;
  x.code = &object->sections[AOT_SECTION_TEXT].bytes;
  x.target = AOT_X64_WIN64;   // So call() reaches the real helper.
  x.abi = &win64;

  // Helper thunks: System V caller, Win64 callee. Up to six arguments; the
  // fifth and sixth go on the stack above the shadow space. Win64 preserves
  // everything System V does.
  size_t suffixLength = strlen(SYSV_TEST_SUFFIX);
  int count = object->symbolCount;
  for (int i = 0; i < count; i++)
  {
    AotSymbol* symbol = &object->symbols[i];
    size_t length = strlen(symbol->name);
    if (symbol->section != -1 || length <= suffixLength ||
        strcmp(symbol->name + length - suffixLength, SYSV_TEST_SUFFIX) != 0)
    {
      continue;
    }

    char helper[128];
    snprintf(helper, sizeof(helper), "%.*s", (int)(length - suffixLength),
             symbol->name);

    aotBytesAlign(x.code, 16, 0xCC);
    symbol->section = AOT_SECTION_TEXT;
    symbol->value = here(&x);
    symbol->global = false;

    emit8(&x, 0x48); emit8(&x, 0x83); emit8(&x, 0xEC); emit8(&x, 56); // sub rsp, 56
    store(&x, RSP, 32, R8);
    store(&x, RSP, 40, R9);
    movReg(&x, R9, RCX);
    movReg(&x, R8, RDX);
    movReg(&x, RDX, RSI);
    movReg(&x, RCX, RDI);
    call(&x, helper);   // May grow the symbol table: [symbol] is stale now.
    emit8(&x, 0x48); emit8(&x, 0x83); emit8(&x, 0xC4); emit8(&x, 56); // add rsp, 56
    emit8(&x, 0xC3);
  }
}

#else // !WREN_NAN_TAGGING

bool aotEmitX64(AotObject* object, AotX64Target target, const char* name,
                const WirFunction* function, const AotMachineOptions* options,
                const char** error)
{
  (void)object; (void)target; (void)name; (void)function; (void)options;
  *error = "wren_aot was built without WREN_NAN_TAGGING";
  return false;
}

void aotX64FinishObject(AotObject* object, AotX64Target target)
{
  (void)object; (void)target;
}

void aotX64WriteLayoutCheck(AotBuffer* out, AotX64Target target,
                            const char* table)
{
  (void)target;
  aotWriteLayoutCheck(out, "1", "", table);
}

#endif
