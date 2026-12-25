#include "wren_aot_c.h"

// Each WIR op becomes a few lines of C using the WREN_AOT_* building blocks in
// wren_aot.h, which match what the interpreter does for the same instruction.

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
      aotBufferPrintf(out, "  WREN_AOT_CALL(%d, %d, %d, %d, %d, NULL);\n",
                      inst->next, d, inst->base, inst->argc, inst->operand);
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
      aotBufferPrintf(out, "  return wrenAotReturn(vm, fiber, S[%d]);\n",
                      inst->src);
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

void aotEmitC(AotBuffer* out, const char* name, const WirFunction* function)
{
  aotBufferPrintf(out,
                  "static int %s(WrenVM* vm, ObjFiber* fiber, CallFrame* frame)\n"
                  "{\n"
                  "  WREN_AOT_BEGIN();\n"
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
    if (inst->isLinePoint)
    {
      aotBufferPrintf(out, "  WREN_AOT_LINE(%d, %d);\n", inst->offset, inst->depth);
    }
    aotBufferPrintf(out, "  // %d: %s (line %d)\n",
                    inst->offset, wirOpcodeName(inst->op), inst->line);
    emitInst(out, inst);
  }

  // Every path ends in a return or a jump; this keeps compilers quiet.
  aotBufferPrintf(out, "  return WREN_AOT_INTERPRET;\n}\n\n");
}
