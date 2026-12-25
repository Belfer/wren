#include <stddef.h>
#include <stdlib.h>
#include <string.h>

#include "wren_aot_x64.h"
#include "wren_aot.h"
#include "wren_vm.h"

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
  CC_P = 0xA, CC_NP = 0xB, CC_L = 0xC
};

// What differs between x64 calling conventions. Native code keeps the values
// it uses everywhere in callee-saved registers ("pinned"); RAX, RCX, RDX, R10
// and R11 are scratch, and never hold anything across a call.
typedef struct
{
  int argRegs[6];
  int numArgRegs;
  int shadowSpace;     // Bytes the caller reserves above the stack arguments.
  int saved[8];        // Callee-saved registers pushed by the prologue.
  int numSaved;
  int frameAlloc;      // Bytes the prologue subtracts from RSP after pushing.

  // Pinned registers.
  int vm, fiber, frame, stack, code, constants, upvalues, fn;
} Abi;

static const Abi win64 = {
  { RCX, RDX, R8, R9 }, 4,
  32,
  { RBX, RBP, RDI, RSI, R12, R13, R14, R15 }, 8,
  // 8 pushes leave RSP 8 bytes off 16-byte alignment; 56 bytes realigns it
  // and leaves room for the shadow space and two stack arguments.
  56,
  RBX, RSI, RDI, R12, R13, R14, R15, RBP
};

// VM layout ------------------------------------------------------------------------
//
// Offsets and values the machine code depends on. aotX64WriteLayoutCheck makes
// the host's compiler confirm them.

#define OFF_FRAME_IP          offsetof(CallFrame, ip)
#define OFF_FRAME_CLOSURE     offsetof(CallFrame, closure)
#define OFF_FRAME_STACKSTART  offsetof(CallFrame, stackStart)
#define SIZE_FRAME            sizeof(CallFrame)
#define OFF_FIBER_STACKTOP    offsetof(ObjFiber, stackTop)
#define OFF_FIBER_FRAMES      offsetof(ObjFiber, frames)
#define OFF_FIBER_NUMFRAMES   offsetof(ObjFiber, numFrames)
#define OFF_FIBER_ERROR       offsetof(ObjFiber, error)
#define OFF_CLOSURE_FN        offsetof(ObjClosure, fn)
#define OFF_CLOSURE_UPVALUES  offsetof(ObjClosure, upvalues)
#define OFF_FN_CODE           (offsetof(ObjFn, code) + offsetof(ByteBuffer, data))
#define OFF_FN_CONSTANTS      (offsetof(ObjFn, constants) + offsetof(ValueBuffer, data))
#define OFF_FN_MODULE         offsetof(ObjFn, module)
#define OFF_MODULE_VARIABLES  (offsetof(ObjModule, variables) + offsetof(ValueBuffer, data))
#define OFF_UPVALUE_VALUE     offsetof(ObjUpvalue, value)
#define OFF_INSTANCE_FIELDS   offsetof(ObjInstance, fields)
#define OFF_VM_DEBUGLINEHOOK  offsetof(WrenVM, debugLineHook)
#define OFF_VM_LASTMODULE     offsetof(WrenVM, lastModule)

#define VAL_NULL   ((uint64_t)NULL_VAL)
#define VAL_FALSE  ((uint64_t)FALSE_VAL)
#define VAL_TRUE   ((uint64_t)TRUE_VAL)
#define VAL_QNAN   ((uint64_t)QNAN)
#define VAL_SIGN   ((uint64_t)SIGN_BIT)
#define OBJ_MASK   (~(uint64_t)(SIGN_BIT | QNAN))

void aotX64WriteLayoutCheck(AotBuffer* out, const char* table)
{
  aotBufferPrintf(out,
    "#include <stddef.h>\n"
    "\n"
    "#if !WREN_NAN_TAGGING\n"
    "  #error \"The x64 AOT code needs WREN_NAN_TAGGING.\"\n"
    "#endif\n"
    "\n"
    "// Fails to compile if the VM's layout differs from the one wren_aot\n"
    "// generated the machine code for.\n"
    "typedef char %s_layoutCheck[(\n"
    "    offsetof(CallFrame, ip) == %u && offsetof(CallFrame, closure) == %u &&\n"
    "    offsetof(CallFrame, stackStart) == %u && sizeof(CallFrame) == %u &&\n"
    "    offsetof(ObjFiber, stackTop) == %u && offsetof(ObjFiber, frames) == %u &&\n"
    "    offsetof(ObjFiber, numFrames) == %u && offsetof(ObjFiber, error) == %u &&\n"
    "    offsetof(ObjClosure, fn) == %u && offsetof(ObjClosure, upvalues) == %u &&\n"
    "    offsetof(ObjFn, code) + offsetof(ByteBuffer, data) == %u &&\n"
    "    offsetof(ObjFn, constants) + offsetof(ValueBuffer, data) == %u &&\n"
    "    offsetof(ObjFn, module) == %u &&\n"
    "    offsetof(ObjModule, variables) + offsetof(ValueBuffer, data) == %u &&\n"
    "    offsetof(ObjUpvalue, value) == %u && offsetof(ObjInstance, fields) == %u &&\n"
    "    offsetof(WrenVM, debugLineHook) == %u && offsetof(WrenVM, lastModule) == %u &&\n"
    "    (uint64_t)NULL_VAL == 0x%016llxULL && (uint64_t)FALSE_VAL == 0x%016llxULL &&\n"
    "    (uint64_t)TRUE_VAL == 0x%016llxULL && (uint64_t)QNAN == 0x%016llxULL &&\n"
    "    (uint64_t)SIGN_BIT == 0x%016llxULL &&\n"
    "    WREN_AOT_CONTINUE == %d && WREN_AOT_ERROR == %d && WREN_AOT_INTERPRET == %d\n"
    "  ) ? 1 : -1];\n\n",
    table,
    (unsigned)OFF_FRAME_IP, (unsigned)OFF_FRAME_CLOSURE,
    (unsigned)OFF_FRAME_STACKSTART, (unsigned)SIZE_FRAME,
    (unsigned)OFF_FIBER_STACKTOP, (unsigned)OFF_FIBER_FRAMES,
    (unsigned)OFF_FIBER_NUMFRAMES, (unsigned)OFF_FIBER_ERROR,
    (unsigned)OFF_CLOSURE_FN, (unsigned)OFF_CLOSURE_UPVALUES,
    (unsigned)OFF_FN_CODE, (unsigned)OFF_FN_CONSTANTS, (unsigned)OFF_FN_MODULE,
    (unsigned)OFF_MODULE_VARIABLES, (unsigned)OFF_UPVALUE_VALUE,
    (unsigned)OFF_INSTANCE_FIELDS, (unsigned)OFF_VM_DEBUGLINEHOOK,
    (unsigned)OFF_VM_LASTMODULE,
    (unsigned long long)VAL_NULL, (unsigned long long)VAL_FALSE,
    (unsigned long long)VAL_TRUE, (unsigned long long)VAL_QNAN,
    (unsigned long long)VAL_SIGN,
    WREN_AOT_CONTINUE, WREN_AOT_ERROR, WREN_AOT_INTERPRET);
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
  const Abi* abi;
  const WirFunction* function;

  int* labels;        // Code position of each bytecode offset, or -1.
  Fixup* fixups;
  int fixupCount;
  int fixupCapacity;

  // Positions of the shared exits.
  uint32_t interpretExit;   // Returns WREN_AOT_INTERPRET.
  uint32_t epilogue;        // Returns EAX.
  uint32_t errorExit;       // Returns WREN_AOT_ERROR.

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

static void call(X64* x, const char* symbol)
{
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
  ARG_LAST_MODULE  // vm->lastModule.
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
    case ARG_CONST:       load(x, reg, abi->constants, (int32_t)a.value * 8); break;
    case ARG_CONST_OBJ:
      load(x, reg, abi->constants, (int32_t)a.value * 8);
      maskObject(x, reg);
      break;
    case ARG_CODE_ADDR:   lea(x, reg, abi->code, (int32_t)a.value); break;
    case ARG_CODE_U16:    loadU16BigEndian(x, reg, abi->code, (int32_t)a.value); break;
    case ARG_MODULE:      load(x, reg, abi->fn, OFF_FN_MODULE); break;
    case ARG_LAST_MODULE: load(x, reg, abi->vm, OFF_VM_LASTMODULE); break;
  }
}

static void callHelper(X64* x, const char* symbol, const Arg* args, int count)
{
  const Abi* abi = x->abi;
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

// Instructions --------------------------------------------------------------------------

// The fast path for a Num operator, ahead of the normal call. Returns false if
// this backend has none for the operator (it then just makes the call).
// Otherwise leaves a jump to patch to the end of the call in [*done].
static bool emitNumFastPath(X64* x, const WirInst* inst, uint32_t* slow1,
                            uint32_t* slow2, uint32_t* done)
{
  int receiver = inst->base;
  *slow2 = 0;

  switch (inst->numOp)
  {
    case WIR_NUM_ADD: case WIR_NUM_SUB: case WIR_NUM_MUL: case WIR_NUM_DIV:
    case WIR_NUM_LT: case WIR_NUM_GT: case WIR_NUM_LE: case WIR_NUM_GE:
    case WIR_NUM_EQ: case WIR_NUM_NE:
      break;

    case WIR_NUM_NEG:
      movImm(x, R10, VAL_QNAN);
      loadSlot(x, RAX, receiver);
      *slow1 = jumpUnlessNum(x, RAX);
      movImm(x, RCX, VAL_SIGN);
      alu(x, 0x31, RAX, RCX);  // xor: flip the sign, as C's unary minus does.
      storeSlot(x, receiver, RAX);
      *done = jmp(x);
      return true;

    default:
      // Bitwise operators and % stay calls: their C conversions and fmod are
      // the compiler's business, and the call gives exactly the core result.
      return false;
  }

  movImm(x, R10, VAL_QNAN);
  loadSlot(x, RAX, receiver);
  loadSlot(x, RDX, receiver + 1);
  *slow1 = jumpUnlessNum(x, RAX);
  *slow2 = jumpUnlessNum(x, RDX);
  movqToXmm(x, XMM0, RAX);
  movqToXmm(x, XMM1, RDX);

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
  *done = jmp(x);
  return true;
}

static void emitCall(X64* x, const WirInst* inst)
{
  uint32_t slow1 = 0, slow2 = 0, done = 0;
  bool fast = inst->op == WIR_CALL && inst->numOp != WIR_NUM_NONE &&
              emitNumFastPath(x, inst, &slow1, &slow2, &done);
  if (fast)
  {
    patchHere(x, slow1);
    if (slow2) patchHere(x, slow2);
  }

  saveIp(x, inst->next);
  syncStack(x, inst->depth);
  Arg args[6] = {
    VM_ARG, FIBER_ARG, arg(ARG_SLOT_ADDR, inst->base), arg(ARG_IMM, inst->argc),
    arg(ARG_CODE_U16, inst->operand),
    inst->op == WIR_SUPER ? arg(ARG_CONST_OBJ, inst->index) : arg(ARG_IMM, 0)
  };
  callHelper(x, "wrenAotCall", args, 6);
  returnIfStatus(x);
  reloadFrame(x);
  debugCheck(x);

  if (fast) patchHere(x, done);
}

static void emitInst(X64* x, const WirInst* inst)
{
  const Abi* abi = x->abi;
  int d = inst->depth;

  switch (inst->op)
  {
    case WIR_CONSTANT:
      load(x, RAX, abi->constants, inst->index * 8);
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
      load(x, RAX, abi->upvalues, inst->index * 8);
      load(x, RAX, RAX, OFF_UPVALUE_VALUE);
      load(x, RAX, RAX, 0);
      storeSlot(x, inst->dst, RAX);
      break;

    case WIR_STORE_UPVALUE:
      load(x, RCX, abi->upvalues, inst->index * 8);
      load(x, RCX, RCX, OFF_UPVALUE_VALUE);
      loadSlot(x, RAX, inst->src);
      store(x, RCX, 0, RAX);
      break;

    case WIR_LOAD_MODULE_VAR:
      loadU16BigEndian(x, RCX, abi->code, inst->operand);
      load(x, RDX, abi->fn, OFF_FN_MODULE);
      load(x, RDX, RDX, OFF_MODULE_VARIABLES);
      loadIndexed(x, RAX, RDX, RCX, 0);
      storeSlot(x, inst->dst, RAX);
      break;

    case WIR_STORE_MODULE_VAR:
      loadU16BigEndian(x, RCX, abi->code, inst->operand);
      load(x, RDX, abi->fn, OFF_FN_MODULE);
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
      // Falsy means null or false, which are NULL_VAL and NULL_VAL + 1
      // (checked in aotEmitX64): one unsigned compare.
      loadSlot(x, RAX, inst->src);
      movImm(x, RCX, VAL_NULL);
      alu(x, 0x29, RAX, RCX);   // sub
      cmpImm8(x, RAX, 1);
      jccLabel(x, inst->op == WIR_JUMP_IF_FALSY ? CC_BE : CC_A, inst->target);
      break;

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
    {
      Arg args[3] = { VM_ARG, FIBER_ARG, arg(ARG_SLOT, inst->src) };
      callHelper(x, "wrenAotReturn", args, 3);
      jmpTo(x, x->epilogue);
      break;
    }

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
      load(x, RAX, abi->fn, OFF_FN_MODULE);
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

static void emitEpilogue(X64* x)
{
  const Abi* abi = x->abi;
  // add rsp, imm8
  emit8(x, 0x48); emit8(x, 0x83); emit8(x, 0xC4); emit8(x, (uint8_t)abi->frameAlloc);
  for (int i = abi->numSaved - 1; i >= 0; i--) pop(x, abi->saved[i]);
  emit8(x, 0xC3);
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

bool aotEmitX64(AotObject* object, AotX64Target target, const char* name,
                const WirFunction* function, const char** error)
{
  (void)target;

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
  x.abi = &win64;
  x.function = function;
  const Abi* abi = x.abi;

  ObjFn* fn = function->fn;
  x.labels = (int*)malloc(sizeof(int) * (fn->code.count + 1));
  for (int i = 0; i <= fn->code.count; i++) x.labels[i] = -1;

  aotBytesAlign(x.code, 16, 0xCC);
  uint32_t start = here(&x);
  aotObjectDefine(object, name, AOT_SECTION_TEXT, start, true, true);

  Prolog prolog;
  memset(&prolog, 0, sizeof(prolog));
  emitPrologue(&x, &prolog);

  // Pin the arguments and the frame's values.
  movReg(&x, abi->vm, abi->argRegs[0]);
  movReg(&x, abi->fiber, abi->argRegs[1]);
  movReg(&x, abi->frame, abi->argRegs[2]);
  load(&x, RAX, abi->frame, OFF_FRAME_CLOSURE);
  lea(&x, abi->upvalues, RAX, OFF_CLOSURE_UPVALUES);
  load(&x, abi->fn, RAX, OFF_CLOSURE_FN);
  load(&x, abi->code, abi->fn, OFF_FN_CODE);
  load(&x, abi->constants, abi->fn, OFF_FN_CONSTANTS);
  load(&x, abi->stack, abi->frame, OFF_FRAME_STACKSTART);

  // The shared exits come first so the body only ever jumps back to them.
  uint32_t overExits = jmp(&x);
  x.interpretExit = here(&x);
  movImm(&x, RAX, WREN_AOT_INTERPRET);
  x.epilogue = here(&x);
  emitEpilogue(&x);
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
  for (int i = 0; i < function->count; i++)
  {
    if (function->insts[i].isResume) resumes[resumeCount++] = function->insts[i].offset;
  }
  emitDispatch(&x, resumes, resumeCount);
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

  if (x.error == NULL) emitUnwind(&x, &prolog, start, end);

  free(x.labels);
  free(x.fixups);
  if (x.error != NULL)
  {
    *error = x.error;
    return false;
  }
  return true;
}

#else // !WREN_NAN_TAGGING

bool aotEmitX64(AotObject* object, AotX64Target target, const char* name,
                const WirFunction* function, const char** error)
{
  (void)object; (void)target; (void)name; (void)function;
  *error = "wren_aot was built without WREN_NAN_TAGGING";
  return false;
}

void aotX64WriteLayoutCheck(AotBuffer* out, const char* table)
{
  (void)table;
  aotBufferPrintf(out, "#error \"wren_aot was built without WREN_NAN_TAGGING.\"\n");
}

#endif
