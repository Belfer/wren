#include <math.h>

#include "wren_aot_c.h"
#include "wren_vm.h"

// Each WIR op becomes a few lines of C using the WREN_AOT_* building blocks in
// wren_aot.h, which match what the interpreter does for the same instruction.
//
// Unboxed Nums (milestone 9b, doc/aot/DESIGN.md section 22). A slot the type
// analysis proves is a Num, and that no closure captures, is kept in a C
// double, N<slot>, while the code runs between handover points. The emitter
// tracks, for every slot, which copies are current: the boxed value in S[slot],
// the double, or both. The rules:
//
// - Before each instruction, a slot that is unboxable there has its double
//   current; any other live slot has S current. Edges convert as needed (the
//   conversion code goes on the edge: before a goto, or between instructions).
// - At labels and resume points nothing more is assumed, so every edge into
//   one agrees. A resume point entered through the IP switch unboxes from S,
//   which holds the value because the interpreter ran the same bytecode (the
//   facts are proofs).
// - Before anything that can hand over (a call that isn't done inline, an
//   allocation, the interpreter), every live slot is boxed, so the GC, the
//   debugger and the interpreter see the stack exactly as they always have.
//   A call can only change slots from its base up, so the doubles below the
//   base stay current after it.

typedef struct
{
  AotBuffer* out;
  const WirFunction* function;
  // NULL: no unboxing and no checks (the plain M8 code).
  const WirTypes* types;
  bool check;
  bool unbox;

  // Which copies of each slot are current; [slots] entries each.
  int slots;
  bool* validS;
  bool* validN;
  // Saved states for branches.
  bool* savedS;
  bool* savedN;
  bool* fastS;
  bool* fastN;

  // The instruction index for each bytecode offset, or -1.
  int* indexOf;
  int codeLength;

  // Set by an instruction whose code never reaches the next one.
  bool ends;

  const AotCOptions* options;
} Emitter;

static WirKind kindAt(const Emitter* e, int index, int slot)
{
  if (e->types == NULL || slot >= e->types->slots) return WIR_KIND_ANY;
  return wirKindOf(e->types, index, slot);
}

// Whether [slot] lives in its double before instruction [index].
static bool unboxable(const Emitter* e, int index, int slot)
{
  return e->unbox && slot < e->types->slots &&
         wirKindOf(e->types, index, slot) == WIR_KIND_NUM &&
         !e->types->captured[slot];
}

static bool knownNum(const Emitter* e, int index, int slot)
{
  return kindAt(e, index, slot) == WIR_KIND_NUM;
}

// The instruction that [index] falls through to, or -1.
static int successor(const Emitter* e, int index)
{
  const WirInst* inst = &e->function->insts[index];
  if (index + 1 >= e->function->count) return -1;
  if (e->function->insts[index + 1].offset != inst->next) return -1;
  return index + 1;
}

static int indexOfOffset(const Emitter* e, int offset)
{
  if (offset < 0 || offset >= e->codeLength) return -1;
  return e->indexOf[offset];
}

// Whether the result written to [slot] by instruction [index] should go in the
// double, because the next instruction wants it there.
static bool wantUnboxed(const Emitter* e, int index, int slot)
{
  int next = successor(e, index);
  return next >= 0 && unboxable(e, next, slot);
}

static void saveState(Emitter* e, bool* s, bool* n)
{
  memcpy(s, e->validS, sizeof(bool) * e->slots);
  memcpy(n, e->validN, sizeof(bool) * e->slots);
}

static void loadState(Emitter* e, const bool* s, const bool* n)
{
  memcpy(e->validS, s, sizeof(bool) * e->slots);
  memcpy(e->validN, n, sizeof(bool) * e->slots);
}

// The state on entry to a label or resume point [index].
static void resetState(Emitter* e, int index)
{
  for (int s = 0; s < e->slots; s++)
  {
    e->validN[s] = unboxable(e, index, s);
    e->validS[s] = !e->validN[s];
  }
}

// Which copy a slot was just written to.
static void wrote(Emitter* e, int slot, bool unboxed)
{
  if (slot < 0 || slot >= e->slots) return;
  e->validN[slot] = unboxed;
  e->validS[slot] = !unboxed;
}

// Writes the code that takes the current state to what instruction [index]
// expects, and updates the state.
static void emitEdge(Emitter* e, int index, const char* indent)
{
  if (!e->unbox || index < 0) return;
  const WirInst* target = &e->function->insts[index];
  for (int s = 0; s < target->depth && s < e->slots; s++)
  {
    WirKind kind = kindAt(e, index, s);
    if (kind == 0) continue;
    if (unboxable(e, index, s))
    {
      if (!e->validN[s])
      {
        if (e->check)
        {
          aotBufferPrintf(e->out, "%sWREN_AOT_CHECK_KIND(%d, 0x01, %d);\n",
                          indent, s, target->offset);
        }
        aotBufferPrintf(e->out, "%sN%d = AS_NUM(S[%d]);\n", indent, s, s);
        e->validN[s] = true;
      }
    }
    else if (!e->validS[s])
    {
      aotBufferPrintf(e->out, "%sS[%d] = NUM_VAL(N%d);\n", indent, s, s);
      e->validS[s] = true;
    }
  }
}

// A goto to [offset], with the edge's conversions. The state is left as it was.
static void emitGoto(Emitter* e, int offset, const char* indent)
{
  if (e->unbox)
  {
    bool* s = (bool*)malloc(sizeof(bool) * e->slots * 2);
    saveState(e, s, s + e->slots);
    emitEdge(e, indexOfOffset(e, offset), indent);
    loadState(e, s, s + e->slots);
    free(s);
  }
  aotBufferPrintf(e->out, "%sgoto L%d;\n", indent, offset);
}

// Boxes every live slot whose double is the only current copy.
static void boxAll(Emitter* e, int depth, const char* indent)
{
  for (int s = 0; s < depth && s < e->slots; s++)
  {
    if (e->validN[s] && !e->validS[s])
    {
      aotBufferPrintf(e->out, "%sS[%d] = NUM_VAL(N%d);\n", indent, s, s);
      e->validS[s] = true;
    }
  }
}

// After a handover: everything is in S.
static void allBoxed(Emitter* e)
{
  for (int s = 0; s < e->slots; s++)
  {
    e->validS[s] = true;
    e->validN[s] = false;
  }
}

// A C expression for the boxed value of [slot].
static const char* valueOf(const Emitter* e, int slot, char* buffer, int size)
{
  if (slot < e->slots && !e->validS[slot]) snprintf(buffer, size, "NUM_VAL(N%d)", slot);
  else snprintf(buffer, size, "S[%d]", slot);
  return buffer;
}

// A C expression for the double in [slot], which must hold a Num.
static const char* numberOf(const Emitter* e, int slot, char* buffer, int size)
{
  if (slot < e->slots && e->validN[slot]) snprintf(buffer, size, "N%d", slot);
  else snprintf(buffer, size, "AS_NUM(S[%d])", slot);
  return buffer;
}

// The double each Num operator computes from x (the receiver) and y (the
// argument), matching the core primitive, or NULL for comparisons.
static const char* numExpression(WirNumOp op)
{
  switch (op)
  {
    case WIR_NUM_ADD: return "x + y";
    case WIR_NUM_SUB: return "x - y";
    case WIR_NUM_MUL: return "x * y";
    case WIR_NUM_DIV: return "x / y";
    case WIR_NUM_MOD: return "fmod(x, y)";
    case WIR_NUM_AND: return "(double)((uint32_t)x & (uint32_t)y)";
    case WIR_NUM_OR:  return "(double)((uint32_t)x | (uint32_t)y)";
    case WIR_NUM_XOR: return "(double)((uint32_t)x ^ (uint32_t)y)";
    case WIR_NUM_SHL: return "(double)((uint32_t)x << (uint32_t)y)";
    case WIR_NUM_SHR: return "(double)((uint32_t)x >> (uint32_t)y)";
    case WIR_NUM_NEG: return "-x";
    case WIR_NUM_NOT: return "(double)(~(uint32_t)x)";
    default: return NULL;
  }
}

// The C condition for a Num comparison.
static const char* numCondition(WirNumOp op)
{
  switch (op)
  {
    case WIR_NUM_LT: return "x < y";
    case WIR_NUM_GT: return "x > y";
    case WIR_NUM_LE: return "x <= y";
    case WIR_NUM_GE: return "x >= y";
    case WIR_NUM_EQ: return "x == y";
    case WIR_NUM_NE: return "x != y";
    default: return NULL;
  }
}

// The quick helper C code calls: for List and Range, the inline version in
// wren_aot.h, which the C compiler can fold into the loop around it.
static const char* quickHelperC(WirQuickOp op)
{
  switch (op)
  {
    case WIR_QUICK_SUBSCRIPT:        return "wrenAotQuickSubscriptInline";
    case WIR_QUICK_SUBSCRIPT_SETTER: return "wrenAotQuickSubscriptSetterInline";
    case WIR_QUICK_COUNT:            return "wrenAotQuickCountInline";
    case WIR_QUICK_ITERATE:          return "wrenAotQuickIterateInline";
    case WIR_QUICK_ITERATOR_VALUE:   return "wrenAotQuickIteratorValueInline";
    default:                         return wirQuickHelper(op);
  }
}

static void emitCallMacro(Emitter* e, const WirInst* inst, const char* indent)
{
  if (inst->useCache)
  {
    aotBufferPrintf(e->out, "%sWREN_AOT_CALL_CACHED(%d, %d, %d, %d, %d, %d);\n",
                    indent, inst->next, inst->depth, inst->base, inst->argc,
                    inst->operand, inst->site);
  }
  else
  {
    aotBufferPrintf(e->out, "%sWREN_AOT_CALL(%d, %d, %d, %d, %d, NULL);\n",
                    indent, inst->next, inst->depth, inst->base, inst->argc,
                    inst->operand);
  }
}

// Kinds whose class takes == and != from Object, which compares with
// wrenValuesEqual. Core classes can't be subclassed or reopened, so these never
// change.
#define EQUALITY_KINDS ((WirKind)(WIR_KIND_BOOL | WIR_KIND_NULL | \
                                  WIR_KIND_STRING | WIR_KIND_RANGE))

static bool isEqualityOp(WirNumOp op)
{
  return op == WIR_NUM_EQ || op == WIR_NUM_NE;
}

// The body of == or != through wrenValuesEqual: a fused branch jumps, otherwise
// the receiver slot gets the Bool.
static void emitValuesEqual(Emitter* e, int index, const char* indent)
{
  const WirInst* inst = &e->function->insts[index];
  int receiver = inst->base;
  char a[32], b[32];
  valueOf(e, receiver, a, sizeof(a));
  valueOf(e, receiver + 1, b, sizeof(b));
  bool negate = inst->numOp == WIR_NUM_NE;
  if (inst->fusedBranch)
  {
    const WirInst* jump = inst + 1;
    // Jump when the comparison is false (JUMP_IF_FALSY) or true.
    bool jumpWhenEqual = (jump->op == WIR_JUMP_IF_FALSY) == negate;
    char inner[16];
    snprintf(inner, sizeof(inner), "%s  ", indent);
    aotBufferPrintf(e->out, "%sif (%swrenValuesEqual(%s, %s))\n%s{\n",
                    indent, jumpWhenEqual ? "" : "!", a, b, indent);
    emitGoto(e, jump->target, inner);
    aotBufferPrintf(e->out, "%s}\n", indent);
    emitGoto(e, inst[2].offset, indent);
    return;
  }
  aotBufferPrintf(e->out, "%sS[%d] = BOOL_VAL(%swrenValuesEqual(%s, %s));\n",
                  indent, receiver, negate ? "!" : "", a, b);
  wrote(e, receiver, false);
}

// A call to a Num operator: the operator inline when the operands are Nums,
// the call otherwise. Operands the analysis proves are Nums aren't tested, and
// when all are, there is no call at all. [index] is the instruction's index: a
// fused branch reads the two after it.
static void emitNumCall(Emitter* e, int index)
{
  const WirInst* inst = &e->function->insts[index];
  int receiver = inst->base;
  int argument = receiver + 1;
  bool binary = inst->argc == 2;

  bool knownReceiver = knownNum(e, index, receiver) || (inst->knownNum & 1);
  bool knownArgument = !binary || knownNum(e, index, argument) ||
                       (inst->knownNum & 2);
  bool total = knownReceiver && knownArgument;

  // == and != on a receiver that is never a Num: no Num path at all.
  WirKind receiverKind = kindAt(e, index, receiver);
  if (isEqualityOp(inst->numOp) && e->types != NULL && receiverKind != 0 &&
      (receiverKind & ~EQUALITY_KINDS) == 0)
  {
    aotBufferPrintf(e->out, "  {\n");
    emitValuesEqual(e, index, "    ");
    aotBufferPrintf(e->out, "  }\n");
    e->ends = inst->fusedBranch;
    return;
  }
  // Otherwise, when the receiver isn't known to be a Num, those classes get a
  // path of their own before the call.
  bool equalityPath = isEqualityOp(inst->numOp) && !knownReceiver &&
                      (e->types == NULL || receiverKind == 0 ||
                       (receiverKind & EQUALITY_KINDS) != 0);

  char test[96] = "";
  if (!knownReceiver)
  {
    snprintf(test, sizeof(test), "IS_NUM(S[%d])", receiver);
  }
  if (!knownArgument)
  {
    size_t length = strlen(test);
    snprintf(test + length, sizeof(test) - length, "%sIS_NUM(S[%d])",
             length > 0 ? " && " : "", argument);
  }

  char x[32], y[32];
  numberOf(e, receiver, x, sizeof(x));
  if (binary) numberOf(e, argument, y, sizeof(y));

  saveState(e, e->savedS, e->savedN);

  const char* indent = total ? "  " : "    ";
  if (total) aotBufferPrintf(e->out, "  {\n");
  else aotBufferPrintf(e->out, "  if (%s)\n  {\n", test);

  if (binary) aotBufferPrintf(e->out, "%sdouble x = %s, y = %s;\n", indent, x, y);
  else aotBufferPrintf(e->out, "%sdouble x = %s;\n", indent, x);

  const char* condition = numCondition(inst->numOp);
  bool fallsThrough = true;
  if (inst->fusedBranch)
  {
    // Branch on the comparison; the jump instruction after the call only runs
    // after the slow path.
    const WirInst* jump = inst + 1;
    char inner[16];
    snprintf(inner, sizeof(inner), "%s  ", indent);
    aotBufferPrintf(e->out, "%sif (%s(%s))\n%s{\n",
                    indent, jump->op == WIR_JUMP_IF_FALSY ? "!" : "",
                    condition, indent);
    emitGoto(e, jump->target, inner);
    aotBufferPrintf(e->out, "%s}\n", indent);
    emitGoto(e, inst[2].offset, indent);
    fallsThrough = false;
  }
  else if (condition != NULL)
  {
    aotBufferPrintf(e->out, "%sS[%d] = BOOL_VAL(%s);\n", indent, receiver, condition);
    wrote(e, receiver, false);
  }
  else if (wantUnboxed(e, index, receiver))
  {
    aotBufferPrintf(e->out, "%sN%d = %s;\n", indent, receiver,
                    numExpression(inst->numOp));
    wrote(e, receiver, true);
  }
  else
  {
    aotBufferPrintf(e->out, "%sS[%d] = NUM_VAL(%s);\n", indent, receiver,
                    numExpression(inst->numOp));
    wrote(e, receiver, false);
  }
  aotBufferPrintf(e->out, "  }\n");

  if (total)
  {
    e->ends = !fallsThrough;
    return;
  }

  saveState(e, e->fastS, e->fastN);
  loadState(e, e->savedS, e->savedN);

  if (equalityPath)
  {
    aotBufferPrintf(e->out,
                    "  else if (IS_STRING(S[%d]) || IS_BOOL(S[%d]) || "
                    "IS_NULL(S[%d]) || IS_RANGE(S[%d]))\n  {\n",
                    receiver, receiver, receiver, receiver);
    emitValuesEqual(e, index, "    ");
    aotBufferPrintf(e->out, "  }\n");
    if (fallsThrough)
    {
      // Fold this path's state into the fast path's.
      for (int s = 0; s < e->slots; s++)
      {
        e->fastS[s] = e->fastS[s] && e->validS[s];
        e->fastN[s] = e->fastN[s] && e->validN[s];
      }
    }
    loadState(e, e->savedS, e->savedN);
  }

  // The slow path: a real call, so everything is boxed first.
  aotBufferPrintf(e->out, "  else\n  {\n");
  boxAll(e, inst->depth, "    ");
  emitCallMacro(e, inst, "    ");
  wrote(e, receiver, false);
  if (!inst->fusedBranch && wantUnboxed(e, index, receiver))
  {
    // A Num operator on a Num receiver returns a Num, and the analysis proved
    // the result is one.
    aotBufferPrintf(e->out, "    N%d = AS_NUM(S[%d]);\n", receiver, receiver);
    e->validN[receiver] = true;
  }
  aotBufferPrintf(e->out, "  }\n");

  // Both paths reach the next instruction: only what is current on both is
  // current after.
  if (fallsThrough)
  {
    for (int s = 0; s < e->slots; s++)
    {
      e->validS[s] = e->validS[s] && e->fastS[s];
      e->validN[s] = e->validN[s] && e->fastN[s];
    }
  }
}

static void doubleLiteral(double value, char* out, int size);

static void emitConstant(Emitter* e, int index)
{
  const WirInst* inst = &e->function->insts[index];
  Value constant = e->function->fn->constants.data[inst->index];
  if (e->unbox && IS_NUM(constant) && isfinite(AS_NUM(constant)) &&
      wantUnboxed(e, index, inst->dst))
  {
    char literal[64];
    doubleLiteral(AS_NUM(constant), literal, sizeof(literal));
    aotBufferPrintf(e->out, "  N%d = %s;\n", inst->dst, literal);
    wrote(e, inst->dst, true);
    return;
  }
  aotBufferPrintf(e->out, "  S[%d] = K[%d];\n", inst->dst, inst->index);
  wrote(e, inst->dst, false);
}

static void emitMove(Emitter* e, int index)
{
  const WirInst* inst = &e->function->insts[index];
  char value[32];
  if (e->unbox && inst->src < e->slots && e->validN[inst->src] &&
      wantUnboxed(e, index, inst->dst))
  {
    aotBufferPrintf(e->out, "  N%d = N%d;\n", inst->dst, inst->src);
    wrote(e, inst->dst, true);
    return;
  }
  aotBufferPrintf(e->out, "  S[%d] = %s;\n", inst->dst,
                  valueOf(e, inst->src, value, sizeof(value)));
  wrote(e, inst->dst, false);
}

// JUMP_IF_FALSY / JUMP_IF_TRUTHY. A value the analysis proves is never falsy
// (or always is) needs no test.
static void emitConditionalJump(Emitter* e, int index)
{
  const WirInst* inst = &e->function->insts[index];
  WirKind kind = kindAt(e, index, inst->src);
  const WirKind falsy = WIR_KIND_FALSE | WIR_KIND_NULL;
  bool jumpIfFalsy = inst->op == WIR_JUMP_IF_FALSY;

  if (e->types != NULL && kind != 0 && (kind & falsy) == 0)
  {
    if (!jumpIfFalsy)
    {
      emitGoto(e, inst->target, "  ");
      e->ends = true;
    }
    return;
  }
  if (e->types != NULL && kind != 0 && (kind & ~falsy) == 0)
  {
    if (jumpIfFalsy)
    {
      emitGoto(e, inst->target, "  ");
      e->ends = true;
    }
    return;
  }

  char value[32];
  aotBufferPrintf(e->out, "  if (%swrenIsFalsyValue(%s))\n  {\n",
                  jumpIfFalsy ? "" : "!",
                  valueOf(e, inst->src, value, sizeof(value)));
  emitGoto(e, inst->target, "    ");
  aotBufferPrintf(e->out, "  }\n");
}

// Guarded inlining (milestone 9e) ---------------------------------------------

#define MAX_INLINE_CANDIDATES 2

static const char* calledName(const Emitter* e, const WirInst* inst)
{
  const AotCModule* module = e->options->module;
  if (module == NULL || module->vm == NULL) return NULL;
  const uint8_t* code = e->function->fn->code.data;
  int symbol = (code[inst->operand] << 8) | code[inst->operand + 1];
  if (symbol < 0 || symbol >= module->vm->methodNames.count) return NULL;
  return module->vm->methodNames.data[symbol]->value;
}

// Whether instruction [index] of this function is a place an inline copy of
// it can bail to: then it needs an entry of its own in the IP switch, so the
// frame carries on natively from there.
static bool isBailEntry(const Emitter* e, int index)
{
  const AotCModule* module = e->options->module;
  if (module == NULL || !module->inlinable[e->options->self]) return false;
  WirOpcode op = e->function->insts[index].op;
  return op == WIR_CALL || op == WIR_SUPER;
}

// The code at a bail point of an inline body: push the callee's frame as it is
// before callee instruction [inst] and run it from there.
static void emitInlineBail(Emitter* e, const WirInst* call, const WirInst* inst,
                           const char* indent)
{
  aotBufferPrintf(e->out,
                  "%s{\n"
                  "%s  int st_;\n"
                  "%s  WREN_AOT_SAVE(%d);\n"
                  "%s  st_ = wrenAotInlineBail(vm, fiber, icl_, IV, %d, %d);\n"
                  "%s  if (st_ != WREN_AOT_CONTINUE) return st_;\n"
                  "%s  WREN_AOT_RELOAD();\n"
                  "%s  WREN_AOT_DEBUG_CHECK();\n"
                  "%s  goto IA%d;\n"
                  "%s}\n",
                  indent, indent, indent, call->next, indent, inst->offset,
                  inst->depth, indent, indent, indent, indent, call->offset,
                  indent);
}

// The body of [callee] inline, for the call [call]. The callee's slots are IV
// (the caller's slots from the call's base), its bytecode IC and constants IK.
// Everything is boxed: the body is short, and the C compiler keeps what it
// can in registers.
static void emitInlineBody(Emitter* e, const WirInst* call,
                           const WirFunction* callee, int candidate)
{
  AotBuffer* out = e->out;
  for (int i = 0; i < callee->count; i++)
  {
    const WirInst* inst = &callee->insts[i];
    if (inst->isTarget)
    {
      aotBufferPrintf(out, "      I%d_%d_%d:;\n", call->offset, candidate, inst->offset);
    }
    switch (inst->op)
    {
      case WIR_CONSTANT:
        aotBufferPrintf(out, "      IV[%d] = IK[%d];\n", inst->dst, inst->index);
        break;
      case WIR_NULL:
        aotBufferPrintf(out, "      IV[%d] = NULL_VAL;\n", inst->dst);
        break;
      case WIR_FALSE:
        aotBufferPrintf(out, "      IV[%d] = FALSE_VAL;\n", inst->dst);
        break;
      case WIR_TRUE:
        aotBufferPrintf(out, "      IV[%d] = TRUE_VAL;\n", inst->dst);
        break;
      case WIR_MOVE:
        aotBufferPrintf(out, "      IV[%d] = IV[%d];\n", inst->dst, inst->src);
        break;
      case WIR_LOAD_FIELD:
        aotBufferPrintf(out, "      IV[%d] = AS_INSTANCE(IV[0])->fields[IC[%d]];\n",
                        inst->dst, inst->operand);
        break;
      case WIR_STORE_FIELD:
        aotBufferPrintf(out, "      AS_INSTANCE(IV[0])->fields[IC[%d]] = IV[%d];\n",
                        inst->operand, inst->src);
        break;
      case WIR_LOAD_MODULE_VAR:
        aotBufferPrintf(out,
                        "      IV[%d] = WREN_AOT_MODVARS()[(IC[%d] << 8) | IC[%d]];\n",
                        inst->dst, inst->operand, inst->operand + 1);
        break;
      case WIR_STORE_MODULE_VAR:
        aotBufferPrintf(out,
                        "      WREN_AOT_MODVARS()[(IC[%d] << 8) | IC[%d]] = IV[%d];\n",
                        inst->operand, inst->operand + 1, inst->src);
        break;
      case WIR_JUMP:
        aotBufferPrintf(out, "      goto I%d_%d_%d;\n", call->offset, candidate, inst->target);
        break;
      case WIR_JUMP_IF_FALSY:
      case WIR_JUMP_IF_TRUTHY:
        aotBufferPrintf(out, "      if (%swrenIsFalsyValue(IV[%d])) goto I%d_%d_%d;\n",
                        inst->op == WIR_JUMP_IF_FALSY ? "" : "!", inst->src,
                        call->offset, candidate, inst->target);
        break;
      case WIR_CALL:
        if (inst->numOp != WIR_NUM_NONE)
        {
          int b = inst->base;
          const char* condition = numCondition(inst->numOp);
          if (inst->argc == 2)
          {
            aotBufferPrintf(out,
                            "      if (IS_NUM(IV[%d]) && IS_NUM(IV[%d]))\n"
                            "      {\n"
                            "        double x = AS_NUM(IV[%d]), y = AS_NUM(IV[%d]);\n",
                            b, b + 1, b, b + 1);
          }
          else
          {
            aotBufferPrintf(out,
                            "      if (IS_NUM(IV[%d]))\n"
                            "      {\n"
                            "        double x = AS_NUM(IV[%d]);\n", b, b);
          }
          if (inst->fusedBranch)
          {
            const WirInst* jump = inst + 1;
            aotBufferPrintf(out,
                            "        if (%s(%s)) goto I%d_%d_%d;\n"
                            "        goto I%d_%d_%d;\n",
                            jump->op == WIR_JUMP_IF_FALSY ? "!" : "", condition,
                            call->offset, candidate, jump->target,
                            call->offset, candidate, inst[2].offset);
          }
          else if (condition != NULL)
          {
            aotBufferPrintf(out, "        IV[%d] = BOOL_VAL(%s);\n", b, condition);
          }
          else
          {
            aotBufferPrintf(out, "        IV[%d] = NUM_VAL(%s);\n", b,
                            numExpression(inst->numOp));
          }
          aotBufferPrintf(out, "      }\n      else\n");
          emitInlineBail(e, call, inst, "      ");
        }
        else if (inst->quickOp != WIR_QUICK_NONE)
        {
          aotBufferPrintf(out,
                          "      {\n"
                          "        Value q_ = %s(vm, IV + %d);\n"
                          "        if (!IS_UNDEFINED(q_)) IV[%d] = q_;\n"
                          "        else\n",
                          quickHelperC(inst->quickOp), inst->base, inst->base);
          emitInlineBail(e, call, inst, "        ");
          aotBufferPrintf(out, "      }\n");
        }
        else
        {
          emitInlineBail(e, call, inst, "      ");
        }
        break;
      case WIR_SUPER:
        emitInlineBail(e, call, inst, "      ");
        break;
      case WIR_RETURN:
        aotBufferPrintf(out, "      S[%d] = IV[%d];\n      goto IA%d;\n",
                        call->base, inst->src, call->offset);
        break;
      case WIR_NOP:
        break;
      default:
        // wirInlinable lets nothing else through.
        aotBufferPrintf(out, "      #error \"inline: unexpected instruction\"\n");
        break;
    }
  }
}

// Before the generic call [call]: if the call site's cache holds one of the
// module's inlinable methods with this name, run its body here. Returns
// whether it wrote anything (then the call needs the IA label after it).
static bool emitInlineCandidates(Emitter* e, const WirInst* call)
{
  const AotCModule* module = e->options->module;
  if (module == NULL || !call->useCache) return false;
  if (call->numOp != WIR_NUM_NONE || call->quickOp != WIR_QUICK_NONE) return false;
  const char* name = calledName(e, call);
  if (name == NULL) return false;

  int candidates[MAX_INLINE_CANDIDATES];
  int count = 0;
  for (int j = 0; j < module->count && count < MAX_INLINE_CANDIDATES; j++)
  {
    if (j == e->options->self || !module->inlinable[j] || module->names[j] == NULL) continue;
    const ObjFn* fn = module->functions[j].fn;
    if (fn->debug == NULL || fn->debug->name == NULL) continue;
    if (strcmp(fn->debug->name, name) != 0) continue;
    candidates[count++] = j;
  }
  if (count == 0) return false;

  int b = call->base;
  aotBufferPrintf(e->out,
                  "  {\n"
                  "    WrenAotCallCache* ic_ = &fn->aotCache[%d];\n"
                  "    if (IS_OBJ(S[%d]) && AS_OBJ(S[%d])->classObj == ic_->classObj &&\n"
                  "        ic_->closure != NULL && ic_->closure->fn->aot != NULL &&\n"
                  "        !vm->debugLineHook &&\n"
                  "        fiber->numFrames < fiber->frameCapacity &&\n"
                  "        fiber->stackCapacity >= (int)(S + %d - fiber->stack) +\n"
                  "                                ic_->closure->fn->maxSlots)\n"
                  "    {\n"
                  "      ObjClosure* icl_ = ic_->closure;\n"
                  "      WrenAotEntryFn ie_ = icl_->fn->aot->entry;\n"
                  "      const uint8_t* IC = icl_->fn->code.data;\n"
                  "      Value* IK = icl_->fn->constants.data;\n"
                  "      Value* IV = S + %d;\n"
                  "      (void)IC; (void)IK;\n",
                  call->site, b, b, b, b);
  for (int c = 0; c < count; c++)
  {
    int j = candidates[c];
    aotBufferPrintf(e->out,
                    "      %sif (ie_ == %s)\n"
                    "      {\n"
                    "      vm->aotStats.inlineCalls++;\n",
                    c > 0 ? "else " : "", module->names[j]);
    emitInlineBody(e, call, &module->functions[j], c);
    aotBufferPrintf(e->out, "      }\n");
  }
  aotBufferPrintf(e->out, "    }\n  }\n");
  return true;
}

static void emitInst(Emitter* e, int index)
{
  const WirInst* inst = &e->function->insts[index];
  AotBuffer* out = e->out;
  int d = inst->depth;
  char a[32], b[32];

  switch (inst->op)
  {
    case WIR_CONSTANT:
      emitConstant(e, index);
      break;

    case WIR_NULL:
      aotBufferPrintf(out, "  S[%d] = NULL_VAL;\n", inst->dst);
      wrote(e, inst->dst, false);
      break;

    case WIR_FALSE:
      aotBufferPrintf(out, "  S[%d] = FALSE_VAL;\n", inst->dst);
      wrote(e, inst->dst, false);
      break;

    case WIR_TRUE:
      aotBufferPrintf(out, "  S[%d] = TRUE_VAL;\n", inst->dst);
      wrote(e, inst->dst, false);
      break;

    case WIR_MOVE:
      emitMove(e, index);
      break;

    case WIR_LOAD_UPVALUE:
      aotBufferPrintf(out, "  S[%d] = *UV[%d]->value;\n", inst->dst, inst->index);
      wrote(e, inst->dst, false);
      break;

    case WIR_STORE_UPVALUE:
      aotBufferPrintf(out, "  *UV[%d]->value = %s;\n", inst->index,
                      valueOf(e, inst->src, a, sizeof(a)));
      break;

    case WIR_LOAD_MODULE_VAR:
      aotBufferPrintf(out, "  S[%d] = WREN_AOT_MODVARS()[WREN_AOT_U16(%d)];\n",
                      inst->dst, inst->operand);
      wrote(e, inst->dst, false);
      break;

    case WIR_STORE_MODULE_VAR:
      aotBufferPrintf(out, "  WREN_AOT_MODVARS()[WREN_AOT_U16(%d)] = %s;\n",
                      inst->operand, valueOf(e, inst->src, a, sizeof(a)));
      break;

    case WIR_LOAD_FIELD:
      aotBufferPrintf(out,
                      "  S[%d] = WREN_AOT_FIELDS(%s)[WREN_AOT_U8(%d)];\n",
                      inst->dst, valueOf(e, inst->base, a, sizeof(a)),
                      inst->operand);
      wrote(e, inst->dst, false);
      break;

    case WIR_STORE_FIELD:
      aotBufferPrintf(out,
                      "  WREN_AOT_FIELDS(%s)[WREN_AOT_U8(%d)] = %s;\n",
                      valueOf(e, inst->base, a, sizeof(a)), inst->operand,
                      valueOf(e, inst->src, b, sizeof(b)));
      break;

    case WIR_JUMP:
      emitGoto(e, inst->target, "  ");
      e->ends = true;
      break;

    case WIR_JUMP_IF_FALSY:
    case WIR_JUMP_IF_TRUTHY:
      emitConditionalJump(e, index);
      break;

    case WIR_CALL:
      if (inst->numOp != WIR_NUM_NONE)
      {
        emitNumCall(e, index);
        break;
      }
      if (inst->quickOp == WIR_QUICK_ITERATOR_VALUE &&
          kindAt(e, index, inst->base) == WIR_KIND_RANGE)
      {
        // A Range's iteratorValue(_) is the iterator itself.
        int b = inst->base;
        if (e->unbox && b + 1 < e->slots && e->validN[b + 1] &&
            wantUnboxed(e, index, b))
        {
          aotBufferPrintf(out, "  N%d = N%d;\n", b, b + 1);
          wrote(e, b, true);
        }
        else
        {
          char value[32];
          aotBufferPrintf(out, "  S[%d] = %s;\n", b,
                          valueOf(e, b + 1, value, sizeof(value)));
          wrote(e, b, false);
        }
        break;
      }
      boxAll(e, d, "  ");
      if (inst->quickOp == WIR_QUICK_NOT)
      {
        // The common case inline: C can't inline the helper.
        aotBufferPrintf(out,
                        "  if (IS_BOOL(S[%d])) S[%d] = BOOL_VAL(!AS_BOOL(S[%d]));\n"
                        "  else\n",
                        inst->base, inst->base, inst->base);
      }
      if (inst->quickOp != WIR_QUICK_NONE)
      {
        // The quick helper first; the call only if it misses.
        aotBufferPrintf(out,
                        "  {\n"
                        "  Value quick_ = %s(vm, S + %d);\n"
                        "  if (!IS_UNDEFINED(quick_)) S[%d] = quick_;\n"
                        "  else\n",
                        quickHelperC(inst->quickOp), inst->base, inst->base);
      }
      bool inlined = inst->quickOp == WIR_QUICK_NONE && emitInlineCandidates(e, inst);
      emitCallMacro(e, inst, "  ");
      if (inst->quickOp != WIR_QUICK_NONE) aotBufferPrintf(out, "  }\n");
      if (inlined) aotBufferPrintf(out, "IA%d:;\n", inst->offset);
      wrote(e, inst->base, false);
      break;

    case WIR_SUPER:
      boxAll(e, d, "  ");
      aotBufferPrintf(out,
                      "  WREN_AOT_CALL(%d, %d, %d, %d, %d, AS_CLASS(K[%d]));\n",
                      inst->next, d, inst->base, inst->argc, inst->operand,
                      inst->index);
      wrote(e, inst->base, false);
      break;

    case WIR_CLOSE_UPVALUE:
      // Only captured slots have open upvalues, and those are never unboxed.
      aotBufferPrintf(out, "  wrenAotCloseUpvalues(fiber, S + %d);\n", inst->src);
      break;

    case WIR_RETURN:
      aotBufferPrintf(out, "  WREN_AOT_RETURN_VALUE(%s);\n",
                      valueOf(e, inst->src, a, sizeof(a)));
      e->ends = true;
      break;

    case WIR_CONSTRUCT:
      boxAll(e, d, "  ");
      aotBufferPrintf(out,
                      "  {\n"
                      "    Value v_;\n"
                      "    WREN_AOT_SYNC(%d);\n"
                      "    v_ = wrenNewInstance(vm, AS_CLASS(S[0]));\n"
                      "    S[0] = v_;\n"
                      "  }\n", d);
      allBoxed(e);
      break;

    case WIR_FOREIGN_CONSTRUCT:
      boxAll(e, d, "  ");
      aotBufferPrintf(out,
                      "  WREN_AOT_SAVE(%d);\n"
                      "  WREN_AOT_SYNC(%d);\n"
                      "  wrenAotForeignConstruct(vm, fiber, S);\n"
                      "  WREN_AOT_RELOAD();\n"
                      "  WREN_AOT_CHECK_ERROR();\n", inst->next, d);
      allBoxed(e);
      break;

    case WIR_CLOSURE:
      boxAll(e, d, "  ");
      aotBufferPrintf(out,
                      "  WREN_AOT_SYNC(%d);\n"
                      "  wrenAotMakeClosure(vm, fiber, frame, S + %d, "
                      "AS_FN(K[%d]), code + %d);\n",
                      d, inst->dst, inst->index, inst->operand);
      allBoxed(e);
      break;

    case WIR_CLASS:
    case WIR_FOREIGN_CLASS:
      boxAll(e, d, "  ");
      aotBufferPrintf(out,
                      "  WREN_AOT_SAVE(%d);\n"
                      "  WREN_AOT_SYNC(%d);\n"
                      "  wrenAotCreateClass(vm, %d, %s);\n"
                      "  WREN_AOT_CHECK_ERROR();\n",
                      inst->next, d,
                      inst->op == WIR_CLASS ? inst->index : -1,
                      inst->op == WIR_CLASS ? "NULL" : "fn->module");
      allBoxed(e);
      break;

    case WIR_END_CLASS:
      boxAll(e, d, "  ");
      aotBufferPrintf(out,
                      "  WREN_AOT_SAVE(%d);\n"
                      "  WREN_AOT_SYNC(%d);\n"
                      "  wrenAotEndClass(vm);\n"
                      "  WREN_AOT_CHECK_ERROR();\n", inst->next, d);
      allBoxed(e);
      break;

    case WIR_METHOD:
      boxAll(e, d, "  ");
      aotBufferPrintf(out,
                      "  WREN_AOT_SAVE(%d);\n"
                      "  WREN_AOT_SYNC(%d);\n"
                      "  wrenAotBindMethod(vm, %s, WREN_AOT_U16(%d), fn->module, "
                      "AS_CLASS(S[%d]), S[%d]);\n"
                      "  WREN_AOT_CHECK_ERROR();\n",
                      inst->next, d, inst->index ? "true" : "false",
                      inst->operand, d - 1, d - 2);
      allBoxed(e);
      break;

    case WIR_END_MODULE:
      aotBufferPrintf(out,
                      "  vm->lastModule = fn->module;\n"
                      "  S[%d] = NULL_VAL;\n", inst->dst);
      wrote(e, inst->dst, false);
      break;

    case WIR_IMPORT_MODULE:
      boxAll(e, d, "  ");
      aotBufferPrintf(out,
                      "  WREN_AOT_SAVE(%d);\n"
                      "  WREN_AOT_SYNC(%d);\n"
                      "  {\n"
                      "    Value v_ = wrenAotImportModule(vm, K[%d]);\n"
                      "    S[%d] = v_;\n"
                      "  }\n"
                      "  WREN_AOT_CHECK_ERROR();\n"
                      "  if (IS_CLOSURE(S[%d]))\n"
                      "  {\n"
                      "    WREN_AOT_SYNC(%d);\n"
                      "    wrenCallFunction(vm, fiber, AS_CLOSURE(S[%d]), 1);\n"
                      "    return WREN_AOT_FRAME;\n"
                      "  }\n"
                      "  vm->lastModule = AS_MODULE(S[%d]);\n",
                      inst->next, d, inst->index, inst->dst, inst->dst,
                      inst->dst + 1, inst->dst, inst->dst);
      allBoxed(e);
      break;

    case WIR_IMPORT_VARIABLE:
      boxAll(e, d, "  ");
      aotBufferPrintf(out,
                      "  WREN_AOT_SAVE(%d);\n"
                      "  WREN_AOT_SYNC(%d);\n"
                      "  {\n"
                      "    Value v_ = wrenAotGetModuleVariable(vm, vm->lastModule, "
                      "K[%d]);\n"
                      "    WREN_AOT_CHECK_ERROR();\n"
                      "    S[%d] = v_;\n"
                      "  }\n", inst->next, d, inst->index, inst->dst);
      allBoxed(e);
      break;

    case WIR_INTERPRET:
      boxAll(e, d, "  ");
      aotBufferPrintf(out,
                      "  WREN_AOT_SAVE(%d);\n"
                      "  return WREN_AOT_INTERPRET;\n", inst->offset);
      e->ends = true;
      break;

    case WIR_NOP:
      break;
  }
}

// Whether instruction [i] is the first place where the fact about slot [s]
// can differ from the one checked before: a label or resume point, a slot the
// previous instruction wrote, or a kind that changed. Elsewhere the slot holds
// the value already checked, so --check-types can skip it there.
static bool factMayChange(const WirFunction* function, const WirTypes* types,
                          int i, int s)
{
  const WirInst* inst = &function->insts[i];
  if (i == 0 || inst->isTarget || inst->isResume) return true;

  const WirInst* prev = &function->insts[i - 1];
  if (prev->next != inst->offset) return true;
  if (wirKindOf(types, i - 1, s) != wirKindOf(types, i, s)) return true;

  switch (prev->op)
  {
    case WIR_CALL:
    case WIR_SUPER:
      return s >= prev->base;
    case WIR_CONSTRUCT:
    case WIR_FOREIGN_CONSTRUCT:
      return s == 0;
    case WIR_CLASS:
    case WIR_FOREIGN_CLASS:
      return s == prev->depth - 2;
    case WIR_INTERPRET:
      return true;
    case WIR_STORE_UPVALUE:
    case WIR_STORE_MODULE_VAR:
    case WIR_STORE_FIELD:
    case WIR_JUMP:
    case WIR_JUMP_IF_FALSY:
    case WIR_JUMP_IF_TRUTHY:
    case WIR_CLOSE_UPVALUE:
    case WIR_RETURN:
    case WIR_END_CLASS:
    case WIR_METHOD:
    case WIR_NOP:
      return false;
    default:
      return s == prev->dst;
  }
}

// A double literal for a finite constant: %.17g gives back the same double, and
// needs a '.' or exponent to be a double literal.
static void doubleLiteral(double value, char* out, int size)
{
  if (!isfinite(value))
  {
    snprintf(out, size, "%s", value > 0 ? "HUGE_VAL" : "-HUGE_VAL");
    return;
  }
  snprintf(out, size, "%.17g", value);
  if (strpbrk(out, ".e") == NULL) strcat(out, ".0");
}

// The unboxed variant: parameters and every slot are doubles, `this` and its
// copies have no representation (they are only receivers of self calls), and
// a self call is a C call. See wren_aot_variant.h.
static void emitVariant(AotBuffer* out, const char* name,
                        const WirFunction* f, const WirVariant* v)
{
  const WirTypes* types = &v->types;
  int slots = types->slots;

  aotBufferPrintf(out, "static double %s_v(", name);
  for (int a = 1; a <= v->arity; a++) aotBufferPrintf(out, "double N%d, ", a);
  aotBufferPrintf(out, "int depth, bool* bail)\n{\n");

  bool* declared = (bool*)calloc(slots + 1, sizeof(bool));
  for (int a = 0; a <= v->arity && a < slots; a++) declared[a] = true;
  for (int i = 0; i < f->count; i++)
  {
    const WirInst* inst = &f->insts[i];
    int dst = -1;
    if (inst->op == WIR_CONSTANT) dst = inst->dst;
    else if (inst->op == WIR_MOVE && !v->isSelf[i * slots + inst->src]) dst = inst->dst;
    else if (inst->op == WIR_CALL) dst = inst->base;
    if (dst >= 0 && dst < slots && !declared[dst])
    {
      aotBufferPrintf(out, "  double N%d = 0;\n", dst);
      declared[dst] = true;
    }
  }
  free(declared);

  aotBufferPrintf(out,
                  "  if (depth > WREN_AOT_VARIANT_MAX_DEPTH)\n"
                  "  {\n"
                  "    *bail = true;\n"
                  "    return 0;\n"
                  "  }\n");

  for (int i = 0; i < f->count; i++)
  {
    const WirInst* inst = &f->insts[i];
    if (inst->isTarget) aotBufferPrintf(out, "L%d:;\n", inst->offset);

    bool live = false;
    for (int s = 0; s < inst->depth && s < slots; s++)
    {
      if (wirKindOf(types, i, s) != 0) live = true;
    }
    if (!live) continue;

    char literal[64];
    switch (inst->op)
    {
      case WIR_CONSTANT:
        doubleLiteral(AS_NUM(f->fn->constants.data[inst->index]), literal,
                      sizeof(literal));
        aotBufferPrintf(out, "  N%d = %s;\n", inst->dst, literal);
        break;

      case WIR_MOVE:
        if (!v->isSelf[i * slots + inst->src])
        {
          aotBufferPrintf(out, "  N%d = N%d;\n", inst->dst, inst->src);
        }
        break;

      case WIR_JUMP:
        aotBufferPrintf(out, "  goto L%d;\n", inst->target);
        break;

      case WIR_JUMP_IF_FALSY:
        // A Num is never falsy.
        break;

      case WIR_JUMP_IF_TRUTHY:
        aotBufferPrintf(out, "  goto L%d;\n", inst->target);
        break;

      case WIR_CALL:
        if (inst->numOp != WIR_NUM_NONE)
        {
          if (inst->argc == 2)
          {
            aotBufferPrintf(out, "  {\n  double x = N%d, y = N%d;\n",
                            inst->base, inst->base + 1);
          }
          else
          {
            aotBufferPrintf(out, "  {\n  double x = N%d;\n", inst->base);
          }
          if (inst->fusedBranch)
          {
            const WirInst* jump = inst + 1;
            aotBufferPrintf(out, "  if (%s(%s)) goto L%d;\n  goto L%d;\n  }\n",
                            jump->op == WIR_JUMP_IF_FALSY ? "!" : "",
                            numCondition(inst->numOp), jump->target,
                            inst[2].offset);
            // The jump is done.
            i++;
          }
          else
          {
            aotBufferPrintf(out, "  N%d = %s;\n  }\n", inst->base,
                            numExpression(inst->numOp));
          }
          break;
        }
        aotBufferPrintf(out, "  N%d = %s_v(", inst->base, name);
        for (int a = 1; a < inst->argc; a++)
        {
          aotBufferPrintf(out, "N%d, ", inst->base + a);
        }
        aotBufferPrintf(out, "depth + 1, bail);\n  if (*bail) return 0;\n");
        break;

      case WIR_RETURN:
        aotBufferPrintf(out, "  return N%d;\n", inst->src);
        break;

      default:
        break;
    }
  }

  aotBufferPrintf(out, "  return 0;\n}\n\n");
}

// At the generic entry (offset 0): if the guesses hold, the variant does the
// whole call. A variant that gave up (too deep) is not tried again for this
// function: the generic code below it would only call it again one level
// down.
static void emitVariantGuard(AotBuffer* out, const char* name,
                             const WirFunction* f, const WirVariant* v)
{
  aotBufferPrintf(out, "      if (!%s_off", name);
  for (int a = 1; a <= v->arity; a++) aotBufferPrintf(out, " && IS_NUM(S[%d])", a);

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
    aotBufferPrintf(out, " &&\n          wrenAotIsSelfMethod(vm, S[0], WREN_AOT_U16(%d), fn)",
                    operand);
  }
  aotBufferPrintf(out,
                  ")\n"
                  "      {\n"
                  "        bool bail_ = false;\n"
                  "        double result_ = %s_v(", name);
  for (int a = 1; a <= v->arity; a++) aotBufferPrintf(out, "AS_NUM(S[%d]), ", a);
  aotBufferPrintf(out,
                  "0, &bail_);\n"
                  "        if (!bail_)\n"
                  "        {\n"
                  "          vm->aotStats.variantCalls++;\n"
                  "          WREN_AOT_RETURN_VALUE(NUM_VAL(result_));\n"
                  "        }\n"
                  "        %s_off = true;\n"
                  "      }\n", name);
}

void aotEmitC(AotBuffer* out, const char* name, const WirFunction* function,
              const WirTypes* types, const WirVariant* variant,
              const AotCOptions* options)
{
  if (variant != NULL && variant->ok)
  {
    aotBufferPrintf(out, "static bool %s_off;\n", name);
    emitVariant(out, name, function, variant);
  }

  Emitter e;
  memset(&e, 0, sizeof(e));
  e.out = out;
  e.function = function;
  e.types = types;
  e.check = types != NULL && options->checkTypes;
  e.unbox = types != NULL && options->unbox;
  e.slots = types != NULL ? types->slots : 0;
  e.options = options;

  int n = e.slots > 0 ? e.slots : 1;
  bool* states = (bool*)calloc((size_t)n * 6, sizeof(bool));
  e.validS = states;
  e.validN = states + n;
  e.savedS = states + n * 2;
  e.savedN = states + n * 3;
  e.fastS = states + n * 4;
  e.fastN = states + n * 5;

  e.codeLength = function->fn->code.count;
  e.indexOf = (int*)malloc(sizeof(int) * (e.codeLength > 0 ? e.codeLength : 1));
  for (int i = 0; i < e.codeLength; i++) e.indexOf[i] = -1;
  for (int i = 0; i < function->count; i++)
  {
    e.indexOf[function->insts[i].offset] = i;
  }

  aotBufferPrintf(out,
                  "static int %s(WrenVM* vm, ObjFiber* fiber, CallFrame* frame)\n"
                  "{\n"
                  "  WREN_AOT_BEGIN();\n", name);

  // A double for every slot that is unboxed anywhere.
  if (e.unbox)
  {
    for (int s = 0; s < e.slots; s++)
    {
      for (int i = 0; i < function->count; i++)
      {
        if (s < function->insts[i].depth && unboxable(&e, i, s))
        {
          aotBufferPrintf(out, "  double N%d = 0;\n", s);
          break;
        }
      }
    }
  }

  aotBufferPrintf(out,
                  "  WREN_AOT_DEBUG_CHECK();\n"
                  "  switch (WREN_AOT_IP())\n"
                  "  {\n");

  // Entering at a resume point: S holds every slot, so the doubles are loaded
  // from it.
  for (int i = 0; i < function->count; i++)
  {
    const WirInst* inst = &function->insts[i];
    if (!inst->isResume && !isBailEntry(&e, i)) continue;
    aotBufferPrintf(out, "    case %d:\n", inst->offset);
    if (inst->offset == 0 && variant != NULL && variant->ok)
    {
      emitVariantGuard(out, name, function, variant);
    }
    for (int s = 0; s < inst->depth && s < e.slots; s++)
    {
      if (!unboxable(&e, i, s)) continue;
      if (e.check)
      {
        aotBufferPrintf(out, "      WREN_AOT_CHECK_KIND(%d, 0x01, %d);\n",
                        s, inst->offset);
      }
      aotBufferPrintf(out, "      N%d = AS_NUM(S[%d]);\n", s, s);
    }
    aotBufferPrintf(out, "      goto L%d;\n", inst->offset);
  }

  aotBufferPrintf(out,
                  "    default: return WREN_AOT_INTERPRET;\n"
                  "  }\n\n");

  for (int i = 0; i < function->count; i++)
  {
    const WirInst* inst = &function->insts[i];
    if (inst->isTarget || inst->isResume || isBailEntry(&e, i))
    {
      aotBufferPrintf(out, "L%d:;\n", inst->offset);
      resetState(&e, i);
    }
    aotBufferPrintf(out, "  // %d: %s (line %d)\n",
                    inst->offset, wirOpcodeName(inst->op), inst->line);
    for (int s = 0; e.check && s < inst->depth && s < e.slots; s++)
    {
      WirKind kind = wirKindOf(types, i, s);
      if (kind == 0 || kind == WIR_KIND_ANY) continue;
      // A slot held only in its double was checked when it was unboxed.
      if (!e.validS[s]) continue;
      if (!factMayChange(function, types, i, s)) continue;
      aotBufferPrintf(out, "  WREN_AOT_CHECK_KIND(%d, 0x%02x, %d);\n", s, kind, inst->offset);
    }
    e.ends = false;
    emitInst(&e, i);

    // Into the next instruction.
    int next = successor(&e, i);
    if (next >= 0 && !e.ends) emitEdge(&e, next, "  ");
  }

  // Every path ends in a return or a jump; this keeps compilers quiet.
  aotBufferPrintf(out, "  return WREN_AOT_INTERPRET;\n}\n\n");

  free(states);
  free(e.indexOf);
}
