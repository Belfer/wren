#include <stdlib.h>
#include <string.h>

#include "wren_aot_variant.h"
#include "wren_vm.h"

// The longest function considered. Variants are for small hot functions.
#define MAX_VARIANT_INSTS 1000
#define MAX_VARIANT_ARITY 8

// The name of the method [inst] calls, or NULL without a VM.
static const char* calledName(const WirFunction* f, const WirOptions* options,
                              const WirInst* inst)
{
  WrenVM* vm = options != NULL ? options->vm : NULL;
  if (vm == NULL) return NULL;
  const uint8_t* code = f->fn->code.data;
  int symbol = (code[inst->operand] << 8) | code[inst->operand + 1];
  if (symbol < 0 || symbol >= vm->methodNames.count) return NULL;
  return vm->methodNames.data[symbol]->value;
}

static int indexOfOffset(const WirFunction* f, const int* indexOf, int offset)
{
  if (offset < 0 || offset > f->fn->code.count) return -1;
  return indexOf[offset];
}

// Which slots hold `this`, before each instruction: a forward dataflow where a
// slot holds `this` only if it does on every path. Only the instructions a
// variant may contain are modelled; the caller has checked there are no
// others.
static void findSelf(const WirFunction* f, const int* indexOf, int slots,
                     bool* isSelf)
{
  bool* visited = (bool*)calloc(f->count, sizeof(bool));
  int* worklist = (int*)malloc(sizeof(int) * f->count);
  bool* queued = (bool*)calloc(f->count, sizeof(bool));
  bool* state = (bool*)malloc(sizeof(bool) * slots);
  int count = 0;

  // On entry only slot 0 is `this`.
  for (int s = 0; s < slots; s++) isSelf[s] = s == 0;
  visited[0] = true;
  worklist[count++] = 0;
  queued[0] = true;

  while (count > 0)
  {
    int index = worklist[--count];
    queued[index] = false;
    const WirInst* inst = &f->insts[index];
    memcpy(state, &isSelf[index * slots], sizeof(bool) * slots);

    int successors[2];
    int successorCount = 0;
    int next = indexOfOffset(f, indexOf, inst->next);

    switch (inst->op)
    {
      case WIR_MOVE:
        state[inst->dst] = state[inst->src];
        successors[successorCount++] = next;
        break;
      case WIR_CONSTANT:
        state[inst->dst] = false;
        successors[successorCount++] = next;
        break;
      case WIR_CALL:
        for (int s = inst->base; s < slots; s++) state[s] = false;
        successors[successorCount++] = next;
        break;
      case WIR_JUMP:
        successors[successorCount++] = indexOfOffset(f, indexOf, inst->target);
        break;
      case WIR_JUMP_IF_FALSY:
      case WIR_JUMP_IF_TRUTHY:
        successors[successorCount++] = indexOfOffset(f, indexOf, inst->target);
        successors[successorCount++] = next;
        break;
      case WIR_RETURN:
        break;
      default:
        successors[successorCount++] = next;
        break;
    }

    for (int k = 0; k < successorCount; k++)
    {
      int to = successors[k];
      if (to < 0) continue;
      bool* row = &isSelf[to * slots];
      bool changed = false;
      if (!visited[to])
      {
        memcpy(row, state, sizeof(bool) * slots);
        visited[to] = true;
        changed = true;
      }
      else
      {
        for (int s = 0; s < slots; s++)
        {
          if (row[s] && !state[s])
          {
            row[s] = false;
            changed = true;
          }
        }
      }
      if (changed && !queued[to])
      {
        queued[to] = true;
        worklist[count++] = to;
      }
    }
  }

  free(visited);
  free(worklist);
  free(queued);
  free(state);
}

static bool reachable(const WirTypes* types, const WirInst* inst, int index)
{
  for (int s = 0; s < inst->depth && s < types->slots; s++)
  {
    if (wirKindOf(types, index, s) != 0) return true;
  }
  return false;
}

static bool isNum(const WirTypes* types, int index, int slot)
{
  return slot < types->slots && wirKindOf(types, index, slot) == WIR_KIND_NUM;
}

static bool isNumComparison(WirNumOp op)
{
  return op >= WIR_NUM_LT && op <= WIR_NUM_NE;
}

// Whether every reachable instruction is one a variant can do on doubles,
// under the guessed types. Returns the reason if not.
static const char* checkBody(const WirFunction* f, const WirVariant* v)
{
  const WirTypes* types = &v->types;
  for (int i = 0; i < f->count; i++)
  {
    const WirInst* inst = &f->insts[i];
    if (!reachable(types, inst, i)) continue;
    const bool* self = &v->isSelf[i * types->slots];

    switch (inst->op)
    {
      case WIR_CONSTANT:
        if (!IS_NUM(f->fn->constants.data[inst->index])) return "constant not a Num";
        break;

      case WIR_MOVE:
        if (!self[inst->src] && !isNum(types, i, inst->src)) return "move of a non-Num";
        break;

      case WIR_NOP:
      case WIR_JUMP:
        break;

      case WIR_JUMP_IF_FALSY:
      case WIR_JUMP_IF_TRUTHY:
        // A Num is always truthy.
        if (!isNum(types, i, inst->src)) return "test of a non-Num";
        break;

      case WIR_CALL:
        if (inst->numOp != WIR_NUM_NONE)
        {
          if (!isNum(types, i, inst->base)) return "operator on a non-Num";
          if (inst->argc == 2 && !isNum(types, i, inst->base + 1))
          {
            return "operator on a non-Num";
          }
          if (isNumComparison(inst->numOp))
          {
            if (!inst->fusedBranch) return "comparison result kept";
            // The jump that tests the result is done by the comparison.
            i++;
          }
          break;
        }
        if (!v->selfCall[i]) return "call to another method";
        for (int a = 1; a < inst->argc; a++)
        {
          if (!isNum(types, i, inst->base + a)) return "self call with a non-Num";
        }
        break;

      case WIR_RETURN:
        if (!isNum(types, i, inst->src)) return "returns a non-Num";
        break;

      default:
        return "instruction a variant can't do";
    }
  }
  return NULL;
}

void wirFindVariant(const WirFunction* f, const WirOptions* options,
                    WirVariant* result)
{
  memset(result, 0, sizeof(*result));
  ObjFn* fn = f->fn;

  if (f->error != NULL || f->count == 0) { result->reason = "not compiled"; return; }

  // ObjFn.arity is only set for block functions, so the parameters are
  // counted from the stack on entry: the receiver, then one slot each.
  int arity = f->insts[0].depth - 1;
  result->arity = arity;
  if (arity < 1 || arity > MAX_VARIANT_ARITY) { result->reason = "arity"; return; }
  if (f->count > MAX_VARIANT_INSTS) { result->reason = "too long"; return; }

  // A quick look first: only these instructions can be in a variant.
  for (int i = 0; i < f->count; i++)
  {
    switch (f->insts[i].op)
    {
      case WIR_CONSTANT: case WIR_MOVE: case WIR_NOP: case WIR_JUMP:
      case WIR_JUMP_IF_FALSY: case WIR_JUMP_IF_TRUTHY: case WIR_CALL:
      case WIR_RETURN:
        break;
      default:
        result->reason = "instruction a variant can't do";
        return;
    }
  }

  int slots = 1;
  for (int i = 0; i < f->count; i++)
  {
    if (f->insts[i].depth + 1 > slots) slots = f->insts[i].depth + 1;
  }
  if (slots < arity + 1) slots = arity + 1;

  int* indexOf = (int*)malloc(sizeof(int) * (fn->code.count + 1));
  for (int i = 0; i <= fn->code.count; i++) indexOf[i] = -1;
  for (int i = 0; i < f->count; i++) indexOf[f->insts[i].offset] = i;

  result->isSelf = (bool*)calloc((size_t)f->count * slots, sizeof(bool));
  result->selfCall = (bool*)calloc(f->count, sizeof(bool));
  findSelf(f, indexOf, slots, result->isSelf);
  free(indexOf);

  // Calls on `this` to the function's own name are the self calls the guard
  // checks. A call to another name can't be one (and the guard would only
  // fail). The name is the method's signature, which includes the arity.
  const char* ownName = fn->debug != NULL ? fn->debug->name : NULL;
  WirKind* callResults = (WirKind*)calloc(f->count, sizeof(WirKind));
  for (int i = 0; i < f->count; i++)
  {
    const WirInst* inst = &f->insts[i];
    if (inst->op != WIR_CALL || inst->numOp != WIR_NUM_NONE) continue;
    const char* name = calledName(f, options, inst);
    if (inst->base < slots && result->isSelf[i * slots + inst->base] &&
        inst->argc - 1 == arity && name != NULL && ownName != NULL &&
        strcmp(name, ownName) == 0)
    {
      result->selfCall[i] = true;
      callResults[i] = WIR_KIND_NUM;
    }
  }

  // The guesses: parameters are Nums, and so is what each self call returns.
  // If the body then returns only Nums, the guess about returns holds too
  // (by induction on the depth of the recursion).
  WirKind entry[MAX_VARIANT_ARITY + 1];
  entry[0] = WIR_KIND_ANY;
  for (int a = 1; a <= arity; a++) entry[a] = WIR_KIND_NUM;
  WirAssumptions assume = { entry, arity + 1, callResults };
  wirInferTypesAssuming(f, options, &assume, &result->types);
  free(callResults);

  // The types may use more slots than counted above; isSelf must match.
  if (result->types.slots != slots)
  {
    bool* resized = (bool*)calloc((size_t)f->count * result->types.slots, sizeof(bool));
    int common = slots < result->types.slots ? slots : result->types.slots;
    for (int i = 0; i < f->count; i++)
    {
      memcpy(&resized[i * result->types.slots], &result->isSelf[i * slots],
             sizeof(bool) * common);
    }
    free(result->isSelf);
    result->isSelf = resized;
  }

  result->reason = checkBody(f, result);
  if (result->reason != NULL)
  {
    wirFreeVariant(result);
    return;
  }
  result->ok = true;
}

void wirFreeVariant(WirVariant* variant)
{
  const char* reason = variant->reason;
  int arity = variant->arity;
  wirFreeTypes(&variant->types);
  free(variant->selfCall);
  free(variant->isSelf);
  memset(variant, 0, sizeof(*variant));
  variant->reason = reason;
  variant->arity = arity;
}
