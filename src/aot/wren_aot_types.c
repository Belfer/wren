#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wren_aot_types.h"
#include "wren_vm.h"

// What a core method returns, by receiver kind and method name. Only core
// classes that can't be subclassed or reopened appear, so the method is always
// the core one. A method that fails (a wrong argument type) raises a runtime
// error and produces no value, so the result kind only has to hold when it
// returns. RESULT_ARG means "whatever the argument is" (Range.iteratorValue
// returns its argument unchecked).
#define RESULT_ARG ((WirKind)0x80)

typedef struct
{
  WirKind receiver;
  const char* name;
  WirKind result;
} CoreResult;

static const CoreResult coreResults[] = {
  // Num: every operator and math method gives a Num or a Bool.
  { WIR_KIND_NUM, "+(_)", WIR_KIND_NUM },   { WIR_KIND_NUM, "-(_)", WIR_KIND_NUM },
  { WIR_KIND_NUM, "*(_)", WIR_KIND_NUM },   { WIR_KIND_NUM, "/(_)", WIR_KIND_NUM },
  { WIR_KIND_NUM, "%(_)", WIR_KIND_NUM },   { WIR_KIND_NUM, "&(_)", WIR_KIND_NUM },
  { WIR_KIND_NUM, "|(_)", WIR_KIND_NUM },   { WIR_KIND_NUM, "^(_)", WIR_KIND_NUM },
  { WIR_KIND_NUM, "<<(_)", WIR_KIND_NUM },  { WIR_KIND_NUM, ">>(_)", WIR_KIND_NUM },
  { WIR_KIND_NUM, "-", WIR_KIND_NUM },      { WIR_KIND_NUM, "~", WIR_KIND_NUM },
  { WIR_KIND_NUM, "abs", WIR_KIND_NUM },    { WIR_KIND_NUM, "acos", WIR_KIND_NUM },
  { WIR_KIND_NUM, "asin", WIR_KIND_NUM },   { WIR_KIND_NUM, "atan", WIR_KIND_NUM },
  { WIR_KIND_NUM, "atan(_)", WIR_KIND_NUM },{ WIR_KIND_NUM, "cbrt", WIR_KIND_NUM },
  { WIR_KIND_NUM, "ceil", WIR_KIND_NUM },   { WIR_KIND_NUM, "cos", WIR_KIND_NUM },
  { WIR_KIND_NUM, "floor", WIR_KIND_NUM },  { WIR_KIND_NUM, "fraction", WIR_KIND_NUM },
  { WIR_KIND_NUM, "log", WIR_KIND_NUM },    { WIR_KIND_NUM, "log2", WIR_KIND_NUM },
  { WIR_KIND_NUM, "exp", WIR_KIND_NUM },    { WIR_KIND_NUM, "pow(_)", WIR_KIND_NUM },
  { WIR_KIND_NUM, "round", WIR_KIND_NUM },  { WIR_KIND_NUM, "sign", WIR_KIND_NUM },
  { WIR_KIND_NUM, "sin", WIR_KIND_NUM },    { WIR_KIND_NUM, "sqrt", WIR_KIND_NUM },
  { WIR_KIND_NUM, "tan", WIR_KIND_NUM },    { WIR_KIND_NUM, "truncate", WIR_KIND_NUM },
  { WIR_KIND_NUM, "min(_)", WIR_KIND_NUM }, { WIR_KIND_NUM, "max(_)", WIR_KIND_NUM },
  { WIR_KIND_NUM, "clamp(_,_)", WIR_KIND_NUM },
  { WIR_KIND_NUM, "<(_)", WIR_KIND_BOOL },  { WIR_KIND_NUM, ">(_)", WIR_KIND_BOOL },
  { WIR_KIND_NUM, "<=(_)", WIR_KIND_BOOL }, { WIR_KIND_NUM, ">=(_)", WIR_KIND_BOOL },
  { WIR_KIND_NUM, "isInteger", WIR_KIND_BOOL },
  { WIR_KIND_NUM, "isNan", WIR_KIND_BOOL },
  { WIR_KIND_NUM, "isInfinity", WIR_KIND_BOOL },
  { WIR_KIND_NUM, "..(_)", WIR_KIND_RANGE },
  { WIR_KIND_NUM, "...(_)", WIR_KIND_RANGE },
  { WIR_KIND_NUM, "toString", WIR_KIND_STRING },

  // String.
  { WIR_KIND_STRING, "+(_)", WIR_KIND_STRING },
  { WIR_KIND_STRING, "[_]", WIR_KIND_STRING },
  { WIR_KIND_STRING, "toString", WIR_KIND_STRING },
  { WIR_KIND_STRING, "count", WIR_KIND_NUM },
  { WIR_KIND_STRING, "byteCount_", WIR_KIND_NUM },
  { WIR_KIND_STRING, "indexOf(_)", WIR_KIND_NUM },
  { WIR_KIND_STRING, "contains(_)", WIR_KIND_BOOL },
  { WIR_KIND_STRING, "startsWith(_)", WIR_KIND_BOOL },
  { WIR_KIND_STRING, "endsWith(_)", WIR_KIND_BOOL },

  // Range.
  { WIR_KIND_RANGE, "from", WIR_KIND_NUM },
  { WIR_KIND_RANGE, "to", WIR_KIND_NUM },
  { WIR_KIND_RANGE, "min", WIR_KIND_NUM },
  { WIR_KIND_RANGE, "max", WIR_KIND_NUM },
  { WIR_KIND_RANGE, "isInclusive", WIR_KIND_BOOL },
  { WIR_KIND_RANGE, "iterate(_)", WIR_KIND_NUM | WIR_KIND_FALSE },
  { WIR_KIND_RANGE, "iteratorValue(_)", RESULT_ARG },
  { WIR_KIND_RANGE, "toString", WIR_KIND_STRING },

  // Bool and Null.
  { WIR_KIND_BOOL, "toString", WIR_KIND_STRING },
  { WIR_KIND_NULL, "toString", WIR_KIND_STRING },
};

// Methods every core kind gets from Object (or overrides with the same result
// kind): none of these classes can redefine them.
static const char* const objectBoolMethods[] = { "!", "==(_)", "!=(_)", "is(_)" };

#define CORE_KINDS (WIR_KIND_NUM | WIR_KIND_BOOL | WIR_KIND_NULL | \
                    WIR_KIND_STRING | WIR_KIND_RANGE)

// What one core kind's method [name] returns, or 0 if it isn't known.
static WirKind coreResult(WirKind receiver, const char* name, WirKind arg)
{
  for (size_t i = 0; i < sizeof(objectBoolMethods) / sizeof(objectBoolMethods[0]); i++)
  {
    if (strcmp(objectBoolMethods[i], name) == 0) return WIR_KIND_BOOL;
  }

  for (size_t i = 0; i < sizeof(coreResults) / sizeof(coreResults[0]); i++)
  {
    if ((coreResults[i].receiver & receiver) && strcmp(coreResults[i].name, name) == 0)
    {
      return coreResults[i].result == RESULT_ARG ? arg : coreResults[i].result;
    }
  }
  return 0;
}

// What a call of [name] can return, given what the receiver and first argument
// can be.
static WirKind callResult(WirKind receiver, WirKind arg, const char* name)
{
  if (name == NULL || receiver == 0 || (receiver & ~CORE_KINDS)) return WIR_KIND_ANY;

  static const WirKind kinds[] = {
    WIR_KIND_NUM, WIR_KIND_BOOL, WIR_KIND_NULL, WIR_KIND_STRING, WIR_KIND_RANGE
  };
  WirKind result = 0;
  for (size_t i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++)
  {
    if (!(receiver & kinds[i])) continue;
    WirKind one = coreResult(kinds[i], name, arg);
    if (one == 0) return WIR_KIND_ANY;
    result |= one;
  }
  return result == 0 ? WIR_KIND_ANY : result;
}

void wirKindName(WirKind kind, char* out, int size)
{
  if (kind == 0) { snprintf(out, size, "-"); return; }
  if (kind == WIR_KIND_ANY) { snprintf(out, size, "any"); return; }

  static const struct { WirKind kind; const char* name; } names[] = {
    { WIR_KIND_NUM, "num" }, { WIR_KIND_BOOL, "bool" },
    { WIR_KIND_TRUE, "true" }, { WIR_KIND_FALSE, "false" },
    { WIR_KIND_NULL, "null" }, { WIR_KIND_STRING, "string" },
    { WIR_KIND_RANGE, "range" }, { WIR_KIND_OTHER, "other" },
  };

  int length = 0;
  out[0] = '\0';
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
  {
    if ((kind & names[i].kind) != names[i].kind) continue;
    kind &= (WirKind)~names[i].kind;
    length += snprintf(out + length, size - length, "%s%s",
                       length > 0 ? "|" : "", names[i].name);
    if (length >= size) break;
  }
}

// The analysis state at one program point: a kind per slot, and for each slot
// the slot it was copied from (and still equals), or -1. Copies let a branch
// on a temporary also narrow the local it was loaded from.
typedef struct
{
  WirKind* kinds;
  int* copyOf;
} State;

typedef struct
{
  const WirFunction* f;
  const WirOptions* options;
  int slots;
  int* indexAt;      // WIR index at each bytecode offset, or -1.
  bool* visited;
  int* copyOf;       // count * slots, the copy part of each instruction's state.
  int* worklist;
  bool* queued;
  int worklistCount;
  State scratch;     // For the taken side of a branch.
  const WirAssumptions* assume;
  WirTypes* out;
} Context;

static void setSlot(State* s, int slots, int slot, WirKind kind)
{
  s->kinds[slot] = kind;
  s->copyOf[slot] = -1;
  for (int i = 0; i < slots; i++)
  {
    if (s->copyOf[i] == slot) s->copyOf[i] = -1;
  }
}

// Narrows [slot], and every slot known to hold the same value, to [mask].
static void narrow(State* s, int slots, int slot, WirKind mask)
{
  int root = s->copyOf[slot] >= 0 ? s->copyOf[slot] : slot;
  for (int i = 0; i < slots; i++)
  {
    if (i == root || i == slot || s->copyOf[i] == root) s->kinds[i] &= mask;
  }
}

static const char* methodName(Context* c, const WirInst* inst)
{
  WrenVM* vm = c->options != NULL ? c->options->vm : NULL;
  if (vm == NULL) return NULL;
  const uint8_t* code = c->f->fn->code.data;
  int symbol = (code[inst->operand] << 8) | code[inst->operand + 1];
  if (symbol < 0 || symbol >= vm->methodNames.count) return NULL;
  return vm->methodNames.data[symbol]->value;
}

static void killCaptured(Context* c, State* s, int below)
{
  for (int i = 0; i < below && i < c->slots; i++)
  {
    if (c->out->captured[i]) setSlot(s, c->slots, i, WIR_KIND_ANY);
  }
}

// Merges [s] into the state before instruction [index] (whose depth limits the
// live slots) and queues it if that changed anything.
static void flowTo(Context* c, int index, const State* s)
{
  if (index < 0 || index >= c->f->count) return;
  int depth = c->f->insts[index].depth;
  WirKind* kinds = &c->out->kinds[index * c->slots];
  int* copyOf = &c->copyOf[index * c->slots];
  bool changed = false;

  if (!c->visited[index])
  {
    c->visited[index] = true;
    changed = true;
    for (int i = 0; i < c->slots; i++)
    {
      bool live = i < depth;
      kinds[i] = live ? s->kinds[i] : 0;
      copyOf[i] = live && s->copyOf[i] < depth ? s->copyOf[i] : -1;
    }
  }
  else
  {
    for (int i = 0; i < depth && i < c->slots; i++)
    {
      WirKind merged = (WirKind)(kinds[i] | s->kinds[i]);
      if (merged != kinds[i]) { kinds[i] = merged; changed = true; }
      if (copyOf[i] != -1 && copyOf[i] != s->copyOf[i])
      {
        copyOf[i] = -1;
        changed = true;
      }
    }
  }

  if (changed && !c->queued[index])
  {
    c->queued[index] = true;
    c->worklist[c->worklistCount++] = index;
  }
}

static int targetIndex(Context* c, int offset)
{
  if (offset < 0 || offset > c->f->fn->code.count) return -1;
  return c->indexAt[offset];
}

// Runs instruction [index] on a copy of its input state and passes the result
// to its successors.
static void step(Context* c, int index, State* s)
{
  const WirInst* inst = &c->f->insts[index];
  const Value* constants = c->f->fn->constants.data;
  int slots = c->slots;
  bool fallsThrough = true;

  switch (inst->op)
  {
    case WIR_CONSTANT:
    {
      // Mostly Nums and Strings, but class attributes also store null and
      // Bools as constants.
      Value value = constants[inst->index];
      WirKind kind = IS_NUM(value) ? WIR_KIND_NUM
                   : IS_BOOL(value) ? (AS_BOOL(value) ? WIR_KIND_TRUE : WIR_KIND_FALSE)
                   : IS_NULL(value) ? WIR_KIND_NULL
                   : IS_STRING(value) ? WIR_KIND_STRING
                   : IS_RANGE(value) ? WIR_KIND_RANGE
                   : WIR_KIND_OTHER;
      setSlot(s, slots, inst->dst, kind);
      break;
    }

    case WIR_NULL:  setSlot(s, slots, inst->dst, WIR_KIND_NULL);  break;
    case WIR_FALSE: setSlot(s, slots, inst->dst, WIR_KIND_FALSE); break;
    case WIR_TRUE:  setSlot(s, slots, inst->dst, WIR_KIND_TRUE);  break;

    case WIR_MOVE:
    {
      if (inst->dst == inst->src) break;
      WirKind kind = s->kinds[inst->src];
      int root = s->copyOf[inst->src] >= 0 ? s->copyOf[inst->src] : inst->src;
      setSlot(s, slots, inst->dst, kind);
      if (root != inst->dst && !c->out->captured[root] && !c->out->captured[inst->dst])
      {
        s->copyOf[inst->dst] = root;
      }
      break;
    }

    case WIR_LOAD_UPVALUE:
    case WIR_LOAD_MODULE_VAR:
    case WIR_LOAD_FIELD:
    case WIR_IMPORT_VARIABLE:
      setSlot(s, slots, inst->dst, WIR_KIND_ANY);
      break;

    case WIR_CALL:
    {
      WirKind receiver = s->kinds[inst->base];
      WirKind arg = inst->argc > 1 ? s->kinds[inst->base + 1] : 0;
      WirKind result = callResult(receiver, arg, methodName(c, inst));
      if (c->assume != NULL && c->assume->callResults != NULL &&
          c->assume->callResults[index] != 0)
      {
        result = c->assume->callResults[index];
      }
      for (int i = inst->base; i < slots; i++) setSlot(s, slots, i, 0);
      setSlot(s, slots, inst->base, result);
      killCaptured(c, s, inst->base);
      break;
    }

    case WIR_SUPER:
      for (int i = inst->base; i < slots; i++) setSlot(s, slots, i, 0);
      setSlot(s, slots, inst->base, WIR_KIND_ANY);
      killCaptured(c, s, inst->base);
      break;

    case WIR_IMPORT_MODULE:
      setSlot(s, slots, inst->dst, WIR_KIND_ANY);
      killCaptured(c, s, inst->dst);
      break;

    case WIR_CONSTRUCT:
    case WIR_FOREIGN_CONSTRUCT:
      setSlot(s, slots, 0, WIR_KIND_OTHER);
      break;

    case WIR_CLOSURE:
      setSlot(s, slots, inst->dst, WIR_KIND_OTHER);
      break;

    case WIR_CLASS:
    case WIR_FOREIGN_CLASS:
      // Name and superclass become the class.
      if (inst->depth >= 2) setSlot(s, slots, inst->depth - 2, WIR_KIND_OTHER);
      break;

    case WIR_END_MODULE:
      setSlot(s, slots, inst->dst, WIR_KIND_NULL);
      break;

    case WIR_INTERPRET:
      // The interpreter runs an instruction WIR doesn't model.
      for (int i = 0; i < slots; i++) setSlot(s, slots, i, WIR_KIND_ANY);
      break;

    case WIR_JUMP:
      flowTo(c, targetIndex(c, inst->target), s);
      fallsThrough = false;
      break;

    case WIR_JUMP_IF_FALSY:
    case WIR_JUMP_IF_TRUTHY:
    {
      // Falsy is exactly false and null.
      WirKind falsy = WIR_KIND_FALSE | WIR_KIND_NULL;
      WirKind kind = s->kinds[inst->src];
      bool jumpsOnFalsy = inst->op == WIR_JUMP_IF_FALSY;
      WirKind jumpMask = jumpsOnFalsy ? falsy : (WirKind)~falsy;

      // The jump target (only if the value can be what makes it jump).
      if (kind & jumpMask)
      {
        State taken = { c->scratch.kinds, c->scratch.copyOf };
        memcpy(taken.kinds, s->kinds, sizeof(WirKind) * slots);
        memcpy(taken.copyOf, s->copyOf, sizeof(int) * slots);
        narrow(&taken, slots, inst->src, jumpMask);
        flowTo(c, targetIndex(c, inst->target), &taken);
      }

      if (kind & (WirKind)~jumpMask) narrow(s, slots, inst->src, (WirKind)~jumpMask);
      else fallsThrough = false;
      break;
    }

    case WIR_RETURN:
      fallsThrough = false;
      break;

    default:
      // Stores, CLOSE_UPVALUE, END_CLASS, METHOD and NOP change no slot that
      // stays live.
      break;
  }

  if (fallsThrough) flowTo(c, targetIndex(c, inst->next), s);
}

static void findCaptured(const WirFunction* f, bool* captured, int slots)
{
  const uint8_t* code = f->fn->code.data;
  for (int i = 0; i < f->count; i++)
  {
    const WirInst* inst = &f->insts[i];
    if (inst->op != WIR_CLOSURE) continue;
    ObjFn* inner = AS_FN(f->fn->constants.data[inst->index]);
    for (int u = 0; u < inner->numUpvalues; u++)
    {
      int isLocal = code[inst->operand + u * 2];
      int slot = code[inst->operand + u * 2 + 1];
      if (isLocal && slot < slots) captured[slot] = true;
    }
  }
}

void wirInferTypes(const WirFunction* f, const WirOptions* options,
                   WirTypes* result)
{
  wirInferTypesAssuming(f, options, NULL, result);
}

void wirInferTypesAssuming(const WirFunction* f, const WirOptions* options,
                           const WirAssumptions* assume, WirTypes* result)
{
  memset(result, 0, sizeof(*result));

  // Slots in use: every instruction's depth, plus the one a push writes.
  int slots = 1;
  for (int i = 0; i < f->count; i++)
  {
    if (f->insts[i].depth + 1 > slots) slots = f->insts[i].depth + 1;
  }

  result->slots = slots;
  result->kinds = (WirKind*)calloc((size_t)f->count * slots + 1, sizeof(WirKind));
  result->captured = (bool*)calloc(slots, sizeof(bool));
  if (f->count == 0) return;
  findCaptured(f, result->captured, slots);

  Context c;
  memset(&c, 0, sizeof(c));
  c.f = f;
  c.options = options;
  c.slots = slots;
  c.out = result;
  c.assume = assume;
  c.indexAt = (int*)malloc(sizeof(int) * (f->fn->code.count + 1));
  for (int i = 0; i <= f->fn->code.count; i++) c.indexAt[i] = -1;
  for (int i = 0; i < f->count; i++) c.indexAt[f->insts[i].offset] = i;
  c.visited = (bool*)calloc(f->count, sizeof(bool));
  c.queued = (bool*)calloc(f->count, sizeof(bool));
  c.copyOf = (int*)malloc(sizeof(int) * (size_t)f->count * slots);
  c.worklist = (int*)malloc(sizeof(int) * f->count);

  WirKind* kinds = (WirKind*)malloc(sizeof(WirKind) * slots);
  int* copyOf = (int*)malloc(sizeof(int) * slots);
  c.scratch.kinds = (WirKind*)malloc(sizeof(WirKind) * slots);
  c.scratch.copyOf = (int*)malloc(sizeof(int) * slots);

  // On entry the receiver and parameters are unknown.
  State s = { kinds, copyOf };
  for (int i = 0; i < slots; i++) { kinds[i] = WIR_KIND_ANY; copyOf[i] = -1; }
  if (assume != NULL && assume->entry != NULL)
  {
    for (int i = 0; i < assume->entrySlots && i < slots; i++) kinds[i] = assume->entry[i];
  }
  flowTo(&c, 0, &s);

  while (c.worklistCount > 0)
  {
    int index = c.worklist[--c.worklistCount];
    c.queued[index] = false;
    memcpy(kinds, &result->kinds[index * slots], sizeof(WirKind) * slots);
    memcpy(copyOf, &c.copyOf[index * slots], sizeof(int) * slots);
    step(&c, index, &s);
  }

  free(kinds);
  free(copyOf);
  free(c.scratch.kinds);
  free(c.scratch.copyOf);
  free(c.indexAt);
  free(c.visited);
  free(c.queued);
  free(c.copyOf);
  free(c.worklist);
}

void wirFreeTypes(WirTypes* types)
{
  free(types->kinds);
  free(types->captured);
  memset(types, 0, sizeof(*types));
}
