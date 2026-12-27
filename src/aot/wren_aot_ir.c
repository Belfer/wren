#include <stdlib.h>
#include <string.h>

#include "wren_aot_ir.h"
#include "wren_aot.h"
#include "wren_vm.h"

// How each instruction changes the stack depth, from wren_opcodes.h.
static const int stackEffects[] = {
  #define OPCODE(_, effect) effect,
  #include "wren_opcodes.h"
  #undef OPCODE
};

static const char* const wirNames[] = {
  "CONSTANT", "NULL", "FALSE", "TRUE", "MOVE", "LOAD_UPVALUE", "STORE_UPVALUE",
  "LOAD_MODULE_VAR", "STORE_MODULE_VAR", "LOAD_FIELD", "STORE_FIELD", "JUMP",
  "JUMP_IF_FALSY", "JUMP_IF_TRUTHY", "CALL", "SUPER", "CLOSE_UPVALUE",
  "RETURN", "CONSTRUCT", "FOREIGN_CONSTRUCT", "CLOSURE", "CLASS",
  "FOREIGN_CLASS", "END_CLASS", "METHOD", "END_MODULE", "IMPORT_MODULE",
  "IMPORT_VARIABLE", "INTERPRET", "NOP"
};

const char* wirOpcodeName(WirOpcode op)
{
  return wirNames[op];
}

// Decoded bytecode and what the analysis learns about it.
typedef struct
{
  ObjFn* fn;
  const uint8_t* code;

  int count;      // Instructions.
  int* offsets;   // Offset of each instruction.
  int* indexOf;   // Instruction index at each byte offset, or -1.
  int* depth;     // Stack depth before each instruction, or -1 if unreachable.
  bool* isTarget;
  bool* isResume;

  const char* error;
} Analysis;

static int u8(Analysis* a, int offset)  { return a->code[offset]; }
static int u16(Analysis* a, int offset)
{
  return (a->code[offset] << 8) | a->code[offset + 1];
}


static bool isCall(Code op)  { return op >= CODE_CALL_0 && op <= CODE_CALL_16; }
static bool isSuper(Code op) { return op >= CODE_SUPER_0 && op <= CODE_SUPER_16; }

// The receiver plus the parameters. Methods don't record their arity in the
// ObjFn, but the compiler declares every parameter as a local before it emits
// any code, so the debug info's locals that start at offset 0 are exactly the
// parameters. The exception is the stub the compiler makes for each
// constructor (createConstructor), which has no locals: it is CONSTRUCT then
// CALL_n of the initializer with the same arguments.
static int entryDepth(ObjFn* fn)
{
  const uint8_t* code = fn->code.data;
  if (fn->code.count >= 2 &&
      (code[0] == CODE_CONSTRUCT || code[0] == CODE_FOREIGN_CONSTRUCT) &&
      isCall((Code)code[1]))
  {
    return code[1] - CODE_CALL_0 + 1;
  }

  int params = 0;
  for (int i = 0; i < fn->debug->numLocals; i++)
  {
    if (fn->debug->locals[i].start == 0) params++;
  }
  if (fn->arity > params) params = fn->arity;
  return params + 1;
}

static bool decode(Analysis* a)
{
  ObjFn* fn = a->fn;
  int length = fn->code.count;

  a->offsets = (int*)malloc(sizeof(int) * (length + 1));
  a->indexOf = (int*)malloc(sizeof(int) * (length + 1));
  for (int i = 0; i <= length; i++) a->indexOf[i] = -1;

  int ip = 0;
  a->count = 0;
  while (ip < length)
  {
    a->indexOf[ip] = a->count;
    a->offsets[a->count++] = ip;
    if ((Code)a->code[ip] == CODE_END) break;

    ip += wrenAotInstructionSize(fn, ip);
    if (ip > length)
    {
      a->error = "instruction runs past the end of the code";
      return false;
    }
  }

  if (a->count == 0)
  {
    a->error = "empty function";
    return false;
  }

  a->depth = (int*)malloc(sizeof(int) * a->count);
  a->isTarget = (bool*)calloc(a->count, sizeof(bool));
  a->isResume = (bool*)calloc(a->count, sizeof(bool));
  for (int i = 0; i < a->count; i++) a->depth[i] = -1;
  return true;
}

// Jump target of the instruction at [offset] (JUMP/LOOP/JUMP_IF/AND/OR).
static int jumpTarget(Analysis* a, int offset)
{
  int next = offset + 3;
  int distance = u16(a, offset + 1);
  return (Code)a->code[offset] == CODE_LOOP ? next - distance : next + distance;
}

// Records that instruction [index] is reached with [depth]. Returns false (and
// sets the error) if another path reaches it with a different depth.
static bool reach(Analysis* a, int offset, int depth, int* worklist,
                  int* worklistCount)
{
  if (offset < 0 || offset > a->fn->code.count || a->indexOf[offset] < 0)
  {
    a->error = "jump to the middle of an instruction";
    return false;
  }

  int index = a->indexOf[offset];
  if (a->depth[index] == -1)
  {
    a->depth[index] = depth;
    worklist[(*worklistCount)++] = index;
    return true;
  }

  if (a->depth[index] != depth)
  {
    a->error = "paths reach an instruction with different stack depths";
    return false;
  }
  return true;
}

static bool analyse(Analysis* a)
{
  ObjFn* fn = a->fn;
  int* worklist = (int*)malloc(sizeof(int) * a->count);
  int worklistCount = 0;
  bool ok = true;

  int start = entryDepth(fn);
  a->depth[0] = start;

  // The compiler's maxSlots doesn't count the parameters: wrenCallFunction
  // makes room for maxSlots beyond the arguments already on the stack.
  int limit = fn->maxSlots + start;
  worklist[worklistCount++] = 0;

  while (ok && worklistCount > 0)
  {
    int index = worklist[--worklistCount];
    int offset = a->offsets[index];
    int depth = a->depth[index];
    Code op = (Code)a->code[offset];
    int next = offset + wrenAotInstructionSize(fn, offset);
    int after = depth + stackEffects[op];

    if (after < 0 || after > limit || depth > limit)
    {
      a->error = "stack depth out of range";
      ok = false;
      break;
    }

    switch (op)
    {
      case CODE_RETURN:
      case CODE_END:
        break;

      case CODE_JUMP:
      case CODE_LOOP:
      {
        int target = jumpTarget(a, offset);
        ok = reach(a, target, after, worklist, &worklistCount);
        if (ok) a->isTarget[a->indexOf[target]] = true;
        break;
      }

      case CODE_JUMP_IF:
      {
        int target = jumpTarget(a, offset);
        ok = reach(a, target, after, worklist, &worklistCount) &&
             reach(a, next, after, worklist, &worklistCount);
        if (ok) a->isTarget[a->indexOf[target]] = true;
        break;
      }

      case CODE_AND:
      case CODE_OR:
      {
        // The jump keeps the condition on the stack; falling through pops it.
        int target = jumpTarget(a, offset);
        ok = reach(a, target, depth, worklist, &worklistCount) &&
             reach(a, next, after, worklist, &worklistCount);
        if (ok) a->isTarget[a->indexOf[target]] = true;
        break;
      }

      default:
        ok = reach(a, next, after, worklist, &worklistCount);

        // Calls can change frames; native code is re-entered after them.
        if (ok && (isCall(op) || isSuper(op) || op == CODE_IMPORT_MODULE))
        {
          a->isResume[a->indexOf[next]] = true;
        }
        break;
    }
  }

  a->isResume[0] = true;
  free(worklist);
  return ok;
}

// Which Num operator, if any, a call of [symbol] with [argc] slots (receiver
// included) is.
static WirNumOp classifyNumOp(const WirOptions* options, int symbol, int argc)
{
  static const struct { const char* name; int argc; WirNumOp op; } ops[] = {
    { "+(_)", 2, WIR_NUM_ADD }, { "-(_)", 2, WIR_NUM_SUB },
    { "*(_)", 2, WIR_NUM_MUL }, { "/(_)", 2, WIR_NUM_DIV },
    { "%(_)", 2, WIR_NUM_MOD }, { "<(_)", 2, WIR_NUM_LT },
    { ">(_)", 2, WIR_NUM_GT }, { "<=(_)", 2, WIR_NUM_LE },
    { ">=(_)", 2, WIR_NUM_GE }, { "==(_)", 2, WIR_NUM_EQ },
    { "!=(_)", 2, WIR_NUM_NE }, { "&(_)", 2, WIR_NUM_AND },
    { "|(_)", 2, WIR_NUM_OR }, { "^(_)", 2, WIR_NUM_XOR },
    { "<<(_)", 2, WIR_NUM_SHL }, { ">>(_)", 2, WIR_NUM_SHR },
    { "-", 1, WIR_NUM_NEG }, { "~", 1, WIR_NUM_NOT },
  };

  if (options->vm == NULL) return WIR_NUM_NONE;
  SymbolTable* names = &options->vm->methodNames;
  if (symbol < 0 || symbol >= names->count) return WIR_NUM_NONE;
  const char* name = names->data[symbol]->value;

  for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++)
  {
    if (ops[i].argc == argc && strcmp(ops[i].name, name) == 0) return ops[i].op;
  }
  return WIR_NUM_NONE;
}

// Which quick helper, if any, a call of [symbol] with [argc] slots has.
static WirQuickOp classifyQuickOp(const WirOptions* options, int symbol,
                                  int argc)
{
  static const struct { const char* name; int argc; WirQuickOp op; } ops[] = {
    { "[_]", 2, WIR_QUICK_SUBSCRIPT },
    { "[_]=(_)", 3, WIR_QUICK_SUBSCRIPT_SETTER },
    { "count", 1, WIR_QUICK_COUNT },
    { "iterate(_)", 2, WIR_QUICK_ITERATE },
    { "iteratorValue(_)", 2, WIR_QUICK_ITERATOR_VALUE },
    { "!", 1, WIR_QUICK_NOT },
  };

  if (options->vm == NULL) return WIR_QUICK_NONE;
  SymbolTable* names = &options->vm->methodNames;
  if (symbol < 0 || symbol >= names->count) return WIR_QUICK_NONE;
  const char* name = names->data[symbol]->value;

  for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++)
  {
    if (ops[i].argc == argc && strcmp(ops[i].name, name) == 0) return ops[i].op;
  }
  return WIR_QUICK_NONE;
}

const char* wirQuickHelper(WirQuickOp op)
{
  switch (op)
  {
    case WIR_QUICK_SUBSCRIPT:        return "wrenAotQuickSubscript";
    case WIR_QUICK_SUBSCRIPT_SETTER: return "wrenAotQuickSubscriptSetter";
    case WIR_QUICK_COUNT:            return "wrenAotQuickCount";
    case WIR_QUICK_ITERATE:          return "wrenAotQuickIterate";
    case WIR_QUICK_ITERATOR_VALUE:   return "wrenAotQuickIteratorValue";
    case WIR_QUICK_NOT:              return "wrenAotQuickNot";
    case WIR_QUICK_NONE:             break;
  }
  return NULL;
}

static WirInst* add(WirFunction* f, WirOpcode op)
{
  if (f->count == f->capacity)
  {
    f->capacity = f->capacity == 0 ? 64 : f->capacity * 2;
    f->insts = (WirInst*)realloc(f->insts, sizeof(WirInst) * f->capacity);
  }
  WirInst* inst = &f->insts[f->count++];
  memset(inst, 0, sizeof(*inst));
  inst->op = op;
  return inst;
}

static bool checkSlot(Analysis* a, int slot, int depth)
{
  if (slot >= 0 && slot < depth) return true;
  a->error = "local slot out of range";
  return false;
}

static bool lower(Analysis* a, const WirOptions* options, WirFunction* f)
{
  ObjFn* fn = a->fn;

  // Unreachable calls still take a site number, so the numbering matches
  // wrenAotCountCallSites().
  int site = 0;
  for (int index = 0; index < a->count; index++)
  {
    int depth = a->depth[index];
    int offset = a->offsets[index];
    Code op = (Code)a->code[offset];
    int callSite = isCall(op) ? site++ : -1;
    if (depth < 0) continue; // Unreachable.

    int line = offset < fn->debug->sourceLines.count
             ? fn->debug->sourceLines.data[offset] : 0;


    WirInst* inst;
    if (op >= CODE_LOAD_LOCAL_0 && op <= CODE_LOAD_LOCAL_8)
    {
      inst = add(f, WIR_MOVE);
      inst->dst = depth;
      inst->src = op - CODE_LOAD_LOCAL_0;
      if (!checkSlot(a, inst->src, depth)) return false;
    }
    else if (isCall(op) || isSuper(op))
    {
      int argc = (isCall(op) ? op - CODE_CALL_0 : op - CODE_SUPER_0) + 1;
      inst = add(f, isCall(op) ? WIR_CALL : WIR_SUPER);
      inst->base = depth - argc;
      inst->argc = argc;
      inst->operand = offset + 1;
      inst->site = callSite;
      if (isSuper(op)) inst->index = u16(a, offset + 3);
      else
      {
        inst->numOp = classifyNumOp(options, u16(a, offset + 1), argc);
        inst->useCache = inst->numOp == WIR_NUM_NONE;
        inst->quickOp = classifyQuickOp(options, u16(a, offset + 1), argc);
      }
    }
    else
    {
      switch (op)
      {
        case CODE_CONSTANT:
          inst = add(f, WIR_CONSTANT);
          inst->dst = depth;
          inst->index = u16(a, offset + 1);
          break;

        case CODE_NULL:  inst = add(f, WIR_NULL);  inst->dst = depth; break;
        case CODE_FALSE: inst = add(f, WIR_FALSE); inst->dst = depth; break;
        case CODE_TRUE:  inst = add(f, WIR_TRUE);  inst->dst = depth; break;

        case CODE_LOAD_LOCAL:
          inst = add(f, WIR_MOVE);
          inst->dst = depth;
          inst->src = u8(a, offset + 1);
          if (!checkSlot(a, inst->src, depth)) return false;
          break;

        case CODE_STORE_LOCAL:
          inst = add(f, WIR_MOVE);
          inst->dst = u8(a, offset + 1);
          inst->src = depth - 1;
          if (!checkSlot(a, inst->dst, depth)) return false;
          break;

        case CODE_LOAD_UPVALUE:
          inst = add(f, WIR_LOAD_UPVALUE);
          inst->dst = depth;
          inst->index = u8(a, offset + 1);
          break;

        case CODE_STORE_UPVALUE:
          inst = add(f, WIR_STORE_UPVALUE);
          inst->src = depth - 1;
          inst->index = u8(a, offset + 1);
          break;

        case CODE_LOAD_MODULE_VAR:
          inst = add(f, WIR_LOAD_MODULE_VAR);
          inst->dst = depth;
          inst->operand = offset + 1;
          break;

        case CODE_STORE_MODULE_VAR:
          inst = add(f, WIR_STORE_MODULE_VAR);
          inst->src = depth - 1;
          inst->operand = offset + 1;
          break;

        case CODE_LOAD_FIELD_THIS:
          inst = add(f, WIR_LOAD_FIELD);
          inst->dst = depth;
          inst->base = 0;
          inst->operand = offset + 1;
          break;

        case CODE_STORE_FIELD_THIS:
          inst = add(f, WIR_STORE_FIELD);
          inst->base = 0;
          inst->src = depth - 1;
          inst->operand = offset + 1;
          break;

        case CODE_LOAD_FIELD:
          inst = add(f, WIR_LOAD_FIELD);
          inst->dst = depth - 1;
          inst->base = depth - 1;
          inst->operand = offset + 1;
          break;

        case CODE_STORE_FIELD:
          inst = add(f, WIR_STORE_FIELD);
          inst->base = depth - 1;
          inst->src = depth - 2;
          inst->operand = offset + 1;
          break;

        case CODE_POP:
        case CODE_END:
          inst = add(f, WIR_NOP);
          break;

        case CODE_JUMP:
        case CODE_LOOP:
          inst = add(f, WIR_JUMP);
          inst->target = jumpTarget(a, offset);
          break;

        case CODE_JUMP_IF:
        case CODE_AND:
          inst = add(f, WIR_JUMP_IF_FALSY);
          inst->src = depth - 1;
          inst->target = jumpTarget(a, offset);
          break;

        case CODE_OR:
          inst = add(f, WIR_JUMP_IF_TRUTHY);
          inst->src = depth - 1;
          inst->target = jumpTarget(a, offset);
          break;

        case CODE_CLOSE_UPVALUE:
          inst = add(f, WIR_CLOSE_UPVALUE);
          inst->src = depth - 1;
          break;

        case CODE_RETURN:
          inst = add(f, WIR_RETURN);
          inst->src = depth - 1;
          break;

        case CODE_CONSTRUCT:
          inst = add(f, WIR_CONSTRUCT);
          break;

        case CODE_FOREIGN_CONSTRUCT:
          inst = add(f, WIR_FOREIGN_CONSTRUCT);
          break;

        case CODE_CLOSURE:
          inst = add(f, WIR_CLOSURE);
          inst->dst = depth;
          inst->index = u16(a, offset + 1);
          inst->operand = offset + 3;
          break;

        case CODE_CLASS:
          inst = add(f, WIR_CLASS);
          inst->index = u8(a, offset + 1);
          break;

        case CODE_FOREIGN_CLASS:
          inst = add(f, WIR_FOREIGN_CLASS);
          break;

        case CODE_END_CLASS:
          inst = add(f, WIR_END_CLASS);
          break;

        case CODE_METHOD_INSTANCE:
        case CODE_METHOD_STATIC:
          inst = add(f, WIR_METHOD);
          inst->index = op == CODE_METHOD_STATIC ? 1 : 0;
          inst->operand = offset + 1;
          break;

        case CODE_END_MODULE:
          inst = add(f, WIR_END_MODULE);
          inst->dst = depth;
          break;

        case CODE_IMPORT_MODULE:
          inst = add(f, WIR_IMPORT_MODULE);
          inst->dst = depth;
          inst->index = u16(a, offset + 1);
          break;

        case CODE_IMPORT_VARIABLE:
          inst = add(f, WIR_IMPORT_VARIABLE);
          inst->dst = depth;
          inst->index = u16(a, offset + 1);
          break;

        default:
          inst = add(f, WIR_INTERPRET);
          break;
      }
    }

    inst->offset = offset;
    inst->next = offset + wrenAotInstructionSize(fn, offset);
    inst->line = line;
    inst->depth = depth;
    inst->isTarget = a->isTarget[index];
    inst->isResume = a->isResume[index];
  }

  return true;
}

// Whether slot [slot] certainly holds a Num constant when instruction [i]
// runs: the last write to it in the straight-line code before [i] is a
// CONSTANT with a Num, and nothing can jump or resume in between.
static bool slotIsNumConstant(const WirFunction* f, int i, int slot)
{
  for (int j = i - 1; j >= 0; j--)
  {
    const WirInst* later = &f->insts[j + 1];
    if (later->isTarget || later->isResume) return false;

    const WirInst* inst = &f->insts[j];
    switch (inst->op)
    {
      case WIR_CONSTANT:
        if (inst->dst == slot) return IS_NUM(f->fn->constants.data[inst->index]);
        break;
      case WIR_MOVE:
      case WIR_NULL:
      case WIR_FALSE:
      case WIR_TRUE:
        if (inst->dst == slot) return false;
        break;
      default:
        return false;
    }
  }
  return false;
}

static bool isComparison(WirNumOp op)
{
  return op == WIR_NUM_LT || op == WIR_NUM_GT || op == WIR_NUM_LE ||
         op == WIR_NUM_GE || op == WIR_NUM_EQ || op == WIR_NUM_NE;
}

// Facts about Num calls that let backends do less on the fast path.
static void markNumFacts(WirFunction* f)
{
  for (int i = 0; i < f->count; i++)
  {
    WirInst* inst = &f->insts[i];
    if (inst->op != WIR_CALL || inst->numOp == WIR_NUM_NONE) continue;

    if (slotIsNumConstant(f, i, inst->base)) inst->knownNum |= 1;
    if (inst->argc == 2 && slotIsNumConstant(f, i, inst->base + 1))
    {
      inst->knownNum |= 2;
    }

    // CODE_AND and CODE_OR lower to the same WIR jumps but keep the value
    // on one path, so only CODE_JUMP_IF fuses.
    if (isComparison(inst->numOp) && i + 2 < f->count)
    {
      WirInst* jump = &f->insts[i + 1];
      if ((jump->op == WIR_JUMP_IF_FALSY || jump->op == WIR_JUMP_IF_TRUTHY) &&
          jump->src == inst->base &&
          f->fn->code.data[jump->offset] == CODE_JUMP_IF)
      {
        inst->fusedBranch = true;
        f->insts[i + 2].isTarget = true;
      }
    }
  }
}

void wirLower(ObjFn* fn, const WirOptions* options, WirFunction* result)
{
  memset(result, 0, sizeof(*result));
  result->fn = fn;

  Analysis a;
  memset(&a, 0, sizeof(a));
  a.fn = fn;
  a.code = fn->code.data;

  if (decode(&a) && analyse(&a)) lower(&a, options, result);
  if (a.error != NULL) result->error = a.error;
  if (result->error == NULL) markNumFacts(result);

  free(a.offsets);
  free(a.indexOf);
  free(a.depth);
  free(a.isTarget);
  free(a.isResume);
}

void wirFree(WirFunction* function)
{
  free(function->insts);
  memset(function, 0, sizeof(*function));
}
