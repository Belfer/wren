#include "wren_aot_c.h"

// Each WIR op becomes a few lines of C using the WREN_AOT_* building blocks in
// wren_aot.h, which match what the interpreter does for the same instruction.

// The C expression each Num operator computes from x (the receiver) and y
// (the argument), matching the core primitive.
static const char* numExpression(WirNumOp op)
{
  switch (op)
  {
    case WIR_NUM_ADD: return "NUM_VAL(x + y)";
    case WIR_NUM_SUB: return "NUM_VAL(x - y)";
    case WIR_NUM_MUL: return "NUM_VAL(x * y)";
    case WIR_NUM_DIV: return "NUM_VAL(x / y)";
    case WIR_NUM_MOD: return "NUM_VAL(fmod(x, y))";
    case WIR_NUM_LT:  return "BOOL_VAL(x < y)";
    case WIR_NUM_GT:  return "BOOL_VAL(x > y)";
    case WIR_NUM_LE:  return "BOOL_VAL(x <= y)";
    case WIR_NUM_GE:  return "BOOL_VAL(x >= y)";
    case WIR_NUM_EQ:  return "BOOL_VAL(x == y)";
    case WIR_NUM_NE:  return "BOOL_VAL(x != y)";
    case WIR_NUM_AND: return "NUM_VAL((uint32_t)x & (uint32_t)y)";
    case WIR_NUM_OR:  return "NUM_VAL((uint32_t)x | (uint32_t)y)";
    case WIR_NUM_XOR: return "NUM_VAL((uint32_t)x ^ (uint32_t)y)";
    case WIR_NUM_SHL: return "NUM_VAL((uint32_t)x << (uint32_t)y)";
    case WIR_NUM_SHR: return "NUM_VAL((uint32_t)x >> (uint32_t)y)";
    case WIR_NUM_NEG: return "NUM_VAL(-x)";
    case WIR_NUM_NOT: return "NUM_VAL(~(uint32_t)x)";
    case WIR_NUM_NONE: break;
  }
  return NULL;
}

// Emits "if (operands are Nums) { result } else" ahead of the normal call, so
// the call only runs when the fast path doesn't apply.
// The C condition for a Num comparison, for fused branches.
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

// [inst] is in an array of instructions: a fused branch reads the two after it.
static void emitNumFastPath(AotBuffer* out, const WirInst* inst)
{
  const char* expression = numExpression(inst->numOp);
  int receiver = inst->base;

  if (inst->argc == 2)
  {
    char test[96];
    if (inst->knownNum == 3) snprintf(test, sizeof(test), "1");
    else if (inst->knownNum == 1) snprintf(test, sizeof(test), "IS_NUM(S[%d])", receiver + 1);
    else if (inst->knownNum == 2) snprintf(test, sizeof(test), "IS_NUM(S[%d])", receiver);
    else snprintf(test, sizeof(test), "IS_NUM(S[%d]) && IS_NUM(S[%d])", receiver, receiver + 1);

    if (inst->fusedBranch)
    {
      // Branch on the comparison; the jump instruction after the call only
      // runs after the slow path.
      const WirInst* jump = inst + 1;
      aotBufferPrintf(out,
                      "  if (%s)\n"
                      "  {\n"
                      "    double x = WREN_AOT_NUM(%d), y = WREN_AOT_NUM(%d);\n"
                      "    if (%s(%s)) goto L%d;\n"
                      "    goto L%d;\n"
                      "  }\n"
                      "  else\n",
                      test, receiver, receiver + 1,
                      jump->op == WIR_JUMP_IF_FALSY ? "!" : "",
                      numCondition(inst->numOp), jump->target, inst[2].offset);
      return;
    }

    aotBufferPrintf(out,
                    "  if (%s)\n"
                    "  {\n"
                    "    double x = WREN_AOT_NUM(%d), y = WREN_AOT_NUM(%d);\n"
                    "    S[%d] = %s;\n"
                    "  }\n"
                    "  else\n",
                    test, receiver, receiver + 1, receiver, expression);
  }
  else
  {
    aotBufferPrintf(out,
                    "  if (IS_NUM(S[%d]))\n"
                    "  {\n"
                    "    double x = WREN_AOT_NUM(%d);\n"
                    "    S[%d] = %s;\n"
                    "  }\n"
                    "  else\n",
                    receiver, receiver, receiver, expression);
  }
}

static void emitInst(AotBuffer* out, const WirInst* inst)
{
  int d = inst->depth;

  switch (inst->op)
  {
    case WIR_CONSTANT:
      aotBufferPrintf(out, "  S[%d] = K[%d];\n", inst->dst, inst->index);
      break;

    case WIR_NULL:
      aotBufferPrintf(out, "  S[%d] = NULL_VAL;\n", inst->dst);
      break;

    case WIR_FALSE:
      aotBufferPrintf(out, "  S[%d] = FALSE_VAL;\n", inst->dst);
      break;

    case WIR_TRUE:
      aotBufferPrintf(out, "  S[%d] = TRUE_VAL;\n", inst->dst);
      break;

    case WIR_MOVE:
      aotBufferPrintf(out, "  S[%d] = S[%d];\n", inst->dst, inst->src);
      break;

    case WIR_LOAD_UPVALUE:
      aotBufferPrintf(out, "  S[%d] = *UV[%d]->value;\n", inst->dst, inst->index);
      break;

    case WIR_STORE_UPVALUE:
      aotBufferPrintf(out, "  *UV[%d]->value = S[%d];\n", inst->index, inst->src);
      break;

    case WIR_LOAD_MODULE_VAR:
      aotBufferPrintf(out, "  S[%d] = WREN_AOT_MODVARS()[WREN_AOT_U16(%d)];\n",
                      inst->dst, inst->operand);
      break;

    case WIR_STORE_MODULE_VAR:
      aotBufferPrintf(out, "  WREN_AOT_MODVARS()[WREN_AOT_U16(%d)] = S[%d];\n",
                      inst->operand, inst->src);
      break;

    case WIR_LOAD_FIELD:
      aotBufferPrintf(out,
                      "  S[%d] = WREN_AOT_FIELDS(S[%d])[WREN_AOT_U8(%d)];\n",
                      inst->dst, inst->base, inst->operand);
      break;

    case WIR_STORE_FIELD:
      aotBufferPrintf(out,
                      "  WREN_AOT_FIELDS(S[%d])[WREN_AOT_U8(%d)] = S[%d];\n",
                      inst->base, inst->operand, inst->src);
      break;

    case WIR_JUMP:
      aotBufferPrintf(out, "  goto L%d;\n", inst->target);
      break;

    case WIR_JUMP_IF_FALSY:
      aotBufferPrintf(out, "  if (wrenIsFalsyValue(S[%d])) goto L%d;\n",
                      inst->src, inst->target);
      break;

    case WIR_JUMP_IF_TRUTHY:
      aotBufferPrintf(out, "  if (!wrenIsFalsyValue(S[%d])) goto L%d;\n",
                      inst->src, inst->target);
      break;

    case WIR_CALL:
      if (inst->numOp != WIR_NUM_NONE)
      {
        emitNumFastPath(out, inst);
      }
      else if (inst->quickOp != WIR_QUICK_NONE)
      {
        // The quick helper first; the call only if it misses.
        aotBufferPrintf(out,
                        "  {\n"
                        "  Value quick_ = %s(vm, S + %d);\n"
                        "  if (!IS_UNDEFINED(quick_)) S[%d] = quick_;\n"
                        "  else\n",
                        wirQuickHelper(inst->quickOp), inst->base, inst->base);
      }
      if (inst->useCache)
      {
        aotBufferPrintf(out, "  WREN_AOT_CALL_CACHED(%d, %d, %d, %d, %d, %d);\n",
                        inst->next, d, inst->base, inst->argc, inst->operand,
                        inst->site);
      }
      else
      {
        aotBufferPrintf(out, "  WREN_AOT_CALL(%d, %d, %d, %d, %d, NULL);\n",
                        inst->next, d, inst->base, inst->argc, inst->operand);
      }
      if (inst->numOp == WIR_NUM_NONE && inst->quickOp != WIR_QUICK_NONE)
      {
        aotBufferPrintf(out, "  }\n");
      }
      break;

    case WIR_SUPER:
      aotBufferPrintf(out,
                      "  WREN_AOT_CALL(%d, %d, %d, %d, %d, AS_CLASS(K[%d]));\n",
                      inst->next, d, inst->base, inst->argc, inst->operand,
                      inst->index);
      break;

    case WIR_CLOSE_UPVALUE:
      aotBufferPrintf(out, "  wrenAotCloseUpvalues(fiber, S + %d);\n", inst->src);
      break;

    case WIR_RETURN:
      aotBufferPrintf(out, "  WREN_AOT_RETURN_VALUE(S[%d]);\n", inst->src);
      break;

    case WIR_CONSTRUCT:
      aotBufferPrintf(out,
                      "  {\n"
                      "    Value v_;\n"
                      "    WREN_AOT_SYNC(%d);\n"
                      "    v_ = wrenNewInstance(vm, AS_CLASS(S[0]));\n"
                      "    S[0] = v_;\n"
                      "  }\n", d);
      break;

    case WIR_FOREIGN_CONSTRUCT:
      aotBufferPrintf(out,
                      "  WREN_AOT_SAVE(%d);\n"
                      "  WREN_AOT_SYNC(%d);\n"
                      "  wrenAotForeignConstruct(vm, fiber, S);\n"
                      "  WREN_AOT_RELOAD();\n"
                      "  WREN_AOT_CHECK_ERROR();\n", inst->next, d);
      break;

    case WIR_CLOSURE:
      aotBufferPrintf(out,
                      "  WREN_AOT_SYNC(%d);\n"
                      "  wrenAotMakeClosure(vm, fiber, frame, S + %d, "
                      "AS_FN(K[%d]), code + %d);\n",
                      d, inst->dst, inst->index, inst->operand);
      break;

    case WIR_CLASS:
    case WIR_FOREIGN_CLASS:
      aotBufferPrintf(out,
                      "  WREN_AOT_SAVE(%d);\n"
                      "  WREN_AOT_SYNC(%d);\n"
                      "  wrenAotCreateClass(vm, %d, %s);\n"
                      "  WREN_AOT_CHECK_ERROR();\n",
                      inst->next, d,
                      inst->op == WIR_CLASS ? inst->index : -1,
                      inst->op == WIR_CLASS ? "NULL" : "fn->module");
      break;

    case WIR_END_CLASS:
      aotBufferPrintf(out,
                      "  WREN_AOT_SAVE(%d);\n"
                      "  WREN_AOT_SYNC(%d);\n"
                      "  wrenAotEndClass(vm);\n"
                      "  WREN_AOT_CHECK_ERROR();\n", inst->next, d);
      break;

    case WIR_METHOD:
      aotBufferPrintf(out,
                      "  WREN_AOT_SAVE(%d);\n"
                      "  WREN_AOT_SYNC(%d);\n"
                      "  wrenAotBindMethod(vm, %s, WREN_AOT_U16(%d), fn->module, "
                      "AS_CLASS(S[%d]), S[%d]);\n"
                      "  WREN_AOT_CHECK_ERROR();\n",
                      inst->next, d, inst->index ? "true" : "false",
                      inst->operand, d - 1, d - 2);
      break;

    case WIR_END_MODULE:
      aotBufferPrintf(out,
                      "  vm->lastModule = fn->module;\n"
                      "  S[%d] = NULL_VAL;\n", inst->dst);
      break;

    case WIR_IMPORT_MODULE:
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
      break;

    case WIR_IMPORT_VARIABLE:
      aotBufferPrintf(out,
                      "  WREN_AOT_SAVE(%d);\n"
                      "  WREN_AOT_SYNC(%d);\n"
                      "  {\n"
                      "    Value v_ = wrenAotGetModuleVariable(vm, vm->lastModule, "
                      "K[%d]);\n"
                      "    WREN_AOT_CHECK_ERROR();\n"
                      "    S[%d] = v_;\n"
                      "  }\n", inst->next, d, inst->index, inst->dst);
      break;

    case WIR_INTERPRET:
      aotBufferPrintf(out,
                      "  WREN_AOT_SAVE(%d);\n"
                      "  return WREN_AOT_INTERPRET;\n", inst->offset);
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

void aotEmitC(AotBuffer* out, const char* name, const WirFunction* function,
              const WirTypes* checkTypes)
{
  aotBufferPrintf(out,
                  "static int %s(WrenVM* vm, ObjFiber* fiber, CallFrame* frame)\n"
                  "{\n"
                  "  WREN_AOT_BEGIN();\n"
                  "  WREN_AOT_DEBUG_CHECK();\n"
                  "  switch (WREN_AOT_IP())\n"
                  "  {\n", name);

  for (int i = 0; i < function->count; i++)
  {
    const WirInst* inst = &function->insts[i];
    if (inst->isResume)
    {
      aotBufferPrintf(out, "    case %d: goto L%d;\n", inst->offset, inst->offset);
    }
  }

  aotBufferPrintf(out,
                  "    default: return WREN_AOT_INTERPRET;\n"
                  "  }\n\n");

  for (int i = 0; i < function->count; i++)
  {
    const WirInst* inst = &function->insts[i];
    if (inst->isTarget || inst->isResume)
    {
      aotBufferPrintf(out, "L%d:;\n", inst->offset);
    }
    aotBufferPrintf(out, "  // %d: %s (line %d)\n",
                    inst->offset, wirOpcodeName(inst->op), inst->line);
    for (int s = 0; checkTypes != NULL && s < inst->depth && s < checkTypes->slots; s++)
    {
      WirKind kind = wirKindOf(checkTypes, i, s);
      if (kind == 0 || kind == WIR_KIND_ANY) continue;
      if (!factMayChange(function, checkTypes, i, s)) continue;
      aotBufferPrintf(out, "  WREN_AOT_CHECK_KIND(%d, 0x%02x, %d);\n", s, kind, inst->offset);
    }
    emitInst(out, inst);
  }

  // Every path ends in a return or a jump; this keeps compilers quiet.
  aotBufferPrintf(out, "  return WREN_AOT_INTERPRET;\n}\n\n");
}
