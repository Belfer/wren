#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wren.h"
#include "wren_aot.h"

#if WREN_AOT

#include "wren_vm.h"

// Instructions ----------------------------------------------------------------

int wrenAotInstructionSize(ObjFn* fn, int ip)
{
  const uint8_t* code = fn->code.data;
  Code instruction = (Code)code[ip];

  if (instruction >= CODE_CALL_0 && instruction <= CODE_CALL_16) return 3;
  if (instruction >= CODE_SUPER_0 && instruction <= CODE_SUPER_16) return 5;

  switch (instruction)
  {
    case CODE_LOAD_LOCAL:
    case CODE_STORE_LOCAL:
    case CODE_LOAD_UPVALUE:
    case CODE_STORE_UPVALUE:
    case CODE_LOAD_FIELD_THIS:
    case CODE_STORE_FIELD_THIS:
    case CODE_LOAD_FIELD:
    case CODE_STORE_FIELD:
    case CODE_CLASS:
      return 2;

    case CODE_CONSTANT:
    case CODE_LOAD_MODULE_VAR:
    case CODE_STORE_MODULE_VAR:
    case CODE_JUMP:
    case CODE_LOOP:
    case CODE_JUMP_IF:
    case CODE_AND:
    case CODE_OR:
    case CODE_METHOD_INSTANCE:
    case CODE_METHOD_STATIC:
    case CODE_IMPORT_MODULE:
    case CODE_IMPORT_VARIABLE:
      return 3;

    case CODE_CLOSURE:
    {
      int constant = (code[ip + 1] << 8) | code[ip + 2];
      ObjFn* loaded = AS_FN(fn->constants.data[constant]);
      return 3 + loaded->numUpvalues * 2;
    }

    default:
      return 1;
  }
}

// Hashing ----------------------------------------------------------------------

#define FNV_OFFSET 14695981039346656037ULL
#define FNV_PRIME  1099511628211ULL

static unsigned long long hashBytes(unsigned long long hash,
                                    const void* data, size_t length)
{
  const uint8_t* bytes = (const uint8_t*)data;
  for (size_t i = 0; i < length; i++)
  {
    hash ^= bytes[i];
    hash *= FNV_PRIME;
  }
  return hash;
}

static unsigned long long hashInt(unsigned long long hash, int value)
{
  uint32_t v = (uint32_t)value;
  return hashBytes(hash, &v, sizeof(v));
}

unsigned long long wrenAotHashSource(const char* source, int length)
{
  return hashBytes(FNV_OFFSET, source, (size_t)length);
}

// True if the 2 bytes after [instruction] differ between VMs: method symbols
// and module variable indices.
static bool hasVmSpecificOperand(Code instruction)
{
  if (instruction >= CODE_CALL_0 && instruction <= CODE_CALL_16) return true;
  if (instruction >= CODE_SUPER_0 && instruction <= CODE_SUPER_16) return true;
  return instruction == CODE_LOAD_MODULE_VAR ||
         instruction == CODE_STORE_MODULE_VAR ||
         instruction == CODE_METHOD_INSTANCE ||
         instruction == CODE_METHOD_STATIC;
}

unsigned long long wrenAotHashFn(ObjFn* fn)
{
  unsigned long long hash = FNV_OFFSET;
  hash = hashInt(hash, fn->code.count);
  hash = hashInt(hash, fn->maxSlots);
  hash = hashInt(hash, fn->numUpvalues);
  hash = hashInt(hash, fn->arity);
  hash = hashInt(hash, fn->constants.count);

  const uint8_t* code = fn->code.data;
  int ip = 0;
  while (ip < fn->code.count)
  {
    Code instruction = (Code)code[ip];
    int size = wrenAotInstructionSize(fn, ip);
    if (ip + size > fn->code.count) size = fn->code.count - ip;

    if (hasVmSpecificOperand(instruction))
    {
      hash = hashBytes(hash, &code[ip], 1);
      if (size > 3) hash = hashBytes(hash, &code[ip + 3], (size_t)size - 3);
    }
    else
    {
      hash = hashBytes(hash, &code[ip], (size_t)size);
    }

    if (instruction == CODE_END) break;
    ip += size;
  }

  for (int i = 0; i < fn->constants.count; i++)
  {
    Value constant = fn->constants.data[i];
    if (IS_NUM(constant))
    {
      double number = AS_NUM(constant);
      hash = hashInt(hash, 1);
      hash = hashBytes(hash, &number, sizeof(number));
    }
    else if (IS_STRING(constant))
    {
      ObjString* string = AS_STRING(constant);
      hash = hashInt(hash, 2);
      hash = hashBytes(hash, string->value, string->length);
    }
    else if (IS_OBJ(constant))
    {
      hash = hashInt(hash, 3 + (int)AS_OBJ(constant)->type);
    }
    else
    {
      hash = hashInt(hash, IS_NULL(constant) ? 100 :
                           IS_FALSE(constant) ? 101 :
                           IS_BOOL(constant) ? 102 : 103);
    }
  }

  return hash;
}

int wrenAotCollectFunctions(ObjFn* fn, ObjFn** out, int capacity)
{
  int count = 0;
  if (count < capacity) out[count] = fn;
  count++;

  for (int i = 0; i < fn->constants.count; i++)
  {
    Value constant = fn->constants.data[i];
    if (!IS_FN(constant)) continue;
    int remaining = capacity > count ? capacity - count : 0;
    count += wrenAotCollectFunctions(AS_FN(constant),
                                     remaining > 0 ? out + count : NULL,
                                     remaining);
  }

  return count;
}

// Attaching ---------------------------------------------------------------------

// Whether [fn] is a method that only reads or writes one field of `this`.
static WrenAotAccessor classifyAccessor(ObjFn* fn)
{
  const uint8_t* code = fn->code.data;
  int count = fn->code.count;
  if (count >= 3 && code[0] == CODE_LOAD_FIELD_THIS && code[2] == CODE_RETURN)
  {
    return WREN_AOT_ACCESSOR_GETTER;
  }
  if (count >= 4 && code[0] == CODE_LOAD_LOCAL_1 &&
      code[1] == CODE_STORE_FIELD_THIS && code[3] == CODE_RETURN)
  {
    return WREN_AOT_ACCESSOR_SETTER;
  }
  return WREN_AOT_ACCESSOR_NONE;
}

int wrenAotCountCallSites(ObjFn* fn)
{
  int sites = 0;
  int ip = 0;
  while (ip < fn->code.count)
  {
    Code op = (Code)fn->code.data[ip];
    if (op == CODE_END) break;
    if (op >= CODE_CALL_0 && op <= CODE_CALL_16) sites++;
    ip += wrenAotInstructionSize(fn, ip);
  }
  return sites;
}

// Gives [fn] its call site caches. Allocated straight from the host's
// allocator, not wrenReallocate, so attaching never starts a collection while
// the new functions aren't rooted yet. The GC still counts them (blackenFn).
static void allocateCallCache(WrenVM* vm, ObjFn* fn)
{
  int sites = wrenAotCountCallSites(fn);
  if (sites == 0) return;
  size_t size = sizeof(WrenAotCallCache) * (size_t)sites;
  fn->aotCache = (WrenAotCallCache*)vm->config.reallocateFn(NULL, size,
                                                            vm->config.userData);
  if (fn->aotCache == NULL) return;
  memset(fn->aotCache, 0, size);
  fn->aotCacheCount = sites;
}

// Walks [fn] and its nested functions in wrenAotCollectFunctions() order.
// Checks each against [module]'s records, and attaches them when [attach] is
// true. Returns false on the first mismatch.
static bool walkModule(WrenVM* vm, ObjFn* fn, const WrenAotModule* module,
                       int* index, bool attach)
{
  if (*index >= module->numFunctions) return false;
  const WrenAotFunction* record = &module->functions[*index];
  (*index)++;

  if (attach)
  {
    fn->aot = record->entry != NULL ? record : NULL;
    fn->aotAccessor = (uint8_t)classifyAccessor(fn);
    if (fn->aot != NULL) allocateCallCache(vm, fn);
  }
  else if (record->entry != NULL && record->shapeHash != wrenAotHashFn(fn))
  {
    return false;
  }

  for (int i = 0; i < fn->constants.count; i++)
  {
    Value constant = fn->constants.data[i];
    if (IS_FN(constant) && !walkModule(vm, AS_FN(constant), module, index, attach))
    {
      return false;
    }
  }

  return true;
}

void wrenAotAttach(WrenVM* vm, ObjFn* fn, const char* source)
{
  if (vm->aotModuleCount == 0 || source == NULL) return;

  int length = (int)strlen(source);
  unsigned long long hash = wrenAotHashSource(source, length);

  for (int i = 0; i < vm->aotModuleCount; i++)
  {
    const WrenAotModule* module = vm->aotModules[i];
    if (module->sourceHash != hash || module->sourceLength != length) continue;

    int index = 0;
    if (!walkModule(vm, fn, module, &index, false) ||
        index != module->numFunctions)
    {
      vm->aotStats.modulesRejected++;
      continue;
    }

    index = 0;
    walkModule(vm, fn, module, &index, true);

    vm->aotStats.modulesAttached++;
    for (int f = 0; f < module->numFunctions; f++)
    {
      if (module->functions[f].entry != NULL) vm->aotStats.functionsAttached++;
    }
    return;
  }
}

#endif // WREN_AOT

// Public API ---------------------------------------------------------------------
//
// Defined even when WREN_AOT is off, so hosts link either way.

void wrenAotRegister(WrenVM* vm, const WrenAotModule* module)
{
#if WREN_AOT
  if (module == NULL || module->abiVersion != WREN_AOT_ABI_VERSION) return;

  if (vm->aotModuleCount == vm->aotModuleCapacity)
  {
    int capacity = vm->aotModuleCapacity == 0 ? 16 : vm->aotModuleCapacity * 2;
    // Registration happens before any code runs, so a GC here is harmless,
    // but use the raw allocator anyway so this never triggers one.
    vm->aotModules = (const WrenAotModule**)vm->config.reallocateFn(
        (void*)vm->aotModules, sizeof(WrenAotModule*) * capacity,
        vm->config.userData);
    vm->aotModuleCapacity = capacity;
  }

  vm->aotModules[vm->aotModuleCount++] = module;
#else
  (void)vm;
  (void)module;
#endif
}

void wrenAotKindFail(ObjFn* fn, int offset, int slot, int mask, int kind)
{
  fprintf(stderr, "wren_aot --check-types: %s at offset %d: slot %d has kind "
          "0x%02x, analysis said 0x%02x\n",
          fn->debug->name != NULL ? fn->debug->name : "?", offset, slot, kind, mask);
  abort();
}

void wrenAotGetStats(WrenVM* vm, WrenAotStats* stats)
{
#if WREN_AOT
  *stats = vm->aotStats;
#else
  (void)vm;
  memset(stats, 0, sizeof(*stats));
#endif
}

// Quick helpers -----------------------------------------------------------------
//
// Each mirrors a core primitive in wren_core.c for the cases it takes, and
// returns WREN_AOT_QUICK_MISS for everything else, so the primitive itself
// handles negative indexes, ranges, wrong types and every error message.

// The index [value] means in a sequence of [count] elements, when it is a
// whole number in [0, count). Otherwise -1.
static int64_t plainIndex(Value value, uint32_t count)
{
  if (!IS_NUM(value)) return -1;
  double index = AS_NUM(value);
  if (!(index >= 0 && index < (double)count)) return -1;
  uint32_t i = (uint32_t)index;
  return (double)i == index ? (int64_t)i : -1;
}

Value wrenAotQuickSubscript(WrenVM* vm, Value* args)
{
  if (!IS_OBJ(args[0])) return WREN_AOT_QUICK_MISS;

  if (IS_LIST(args[0]))
  {
    ObjList* list = AS_LIST(args[0]);
    int64_t index = plainIndex(args[1], list->elements.count);
    if (index < 0) return WREN_AOT_QUICK_MISS;
    vm->aotStats.quickCalls++;
    return list->elements.data[index];
  }

  // Map lookups with a key that is certainly valid (see validateKey in
  // wren_core.c). wrenMapGet neither allocates nor fails.
  if (IS_MAP(args[0]) && (IS_NUM(args[1]) || IS_STRING(args[1])))
  {
    Value value = wrenMapGet(AS_MAP(args[0]), args[1]);
    vm->aotStats.quickCalls++;
    return IS_UNDEFINED(value) ? NULL_VAL : value;
  }

  return WREN_AOT_QUICK_MISS;
}

Value wrenAotQuickSubscriptSetter(WrenVM* vm, Value* args)
{
  if (!IS_OBJ(args[0]) || !IS_LIST(args[0])) return WREN_AOT_QUICK_MISS;
  ObjList* list = AS_LIST(args[0]);
  int64_t index = plainIndex(args[1], list->elements.count);
  if (index < 0) return WREN_AOT_QUICK_MISS;
  list->elements.data[index] = args[2];
  vm->aotStats.quickCalls++;
  return args[2];
}

Value wrenAotQuickCount(WrenVM* vm, Value* args)
{
  if (!IS_OBJ(args[0])) return WREN_AOT_QUICK_MISS;
  if (IS_LIST(args[0]))
  {
    vm->aotStats.quickCalls++;
    return NUM_VAL(AS_LIST(args[0])->elements.count);
  }
  if (IS_MAP(args[0]))
  {
    vm->aotStats.quickCalls++;
    return NUM_VAL(AS_MAP(args[0])->count);
  }
  return WREN_AOT_QUICK_MISS;
}

Value wrenAotQuickIterate(WrenVM* vm, Value* args)
{
  if (!IS_OBJ(args[0])) return WREN_AOT_QUICK_MISS;

  if (IS_LIST(args[0]))
  {
    // list_iterate.
    ObjList* list = AS_LIST(args[0]);
    if (IS_NULL(args[1]))
    {
      vm->aotStats.quickCalls++;
      return list->elements.count == 0 ? FALSE_VAL : NUM_VAL(0);
    }
    if (!IS_NUM(args[1])) return WREN_AOT_QUICK_MISS;
    double index = AS_NUM(args[1]);
    if (trunc(index) != index) return WREN_AOT_QUICK_MISS;   // An error.
    vm->aotStats.quickCalls++;
    if (index < 0 || index >= list->elements.count - 1) return FALSE_VAL;
    return NUM_VAL(index + 1);
  }

  if (IS_RANGE(args[0]))
  {
    // range_iterate.
    ObjRange* range = AS_RANGE(args[0]);
    if (range->from == range->to && !range->isInclusive)
    {
      vm->aotStats.quickCalls++;
      return FALSE_VAL;
    }
    if (IS_NULL(args[1]))
    {
      vm->aotStats.quickCalls++;
      return NUM_VAL(range->from);
    }
    if (!IS_NUM(args[1])) return WREN_AOT_QUICK_MISS;   // An error.

    double iterator = AS_NUM(args[1]);
    vm->aotStats.quickCalls++;
    if (range->from < range->to)
    {
      iterator++;
      if (iterator > range->to) return FALSE_VAL;
    }
    else
    {
      iterator--;
      if (iterator < range->to) return FALSE_VAL;
    }
    if (!range->isInclusive && iterator == range->to) return FALSE_VAL;
    return NUM_VAL(iterator);
  }

  return WREN_AOT_QUICK_MISS;
}

Value wrenAotQuickIteratorValue(WrenVM* vm, Value* args)
{
  if (!IS_OBJ(args[0])) return WREN_AOT_QUICK_MISS;

  if (IS_LIST(args[0]))
  {
    ObjList* list = AS_LIST(args[0]);
    int64_t index = plainIndex(args[1], list->elements.count);
    if (index < 0) return WREN_AOT_QUICK_MISS;
    vm->aotStats.quickCalls++;
    return list->elements.data[index];
  }

  if (IS_RANGE(args[0]))
  {
    // range_iteratorValue returns the iterator as it is.
    vm->aotStats.quickCalls++;
    return args[1];
  }

  return WREN_AOT_QUICK_MISS;
}

// Bool's `!` flips it; Null's gives true; Num has Object's, which gives false.
// None of the three can be subclassed or reopened. Anything else may define
// its own `!`.
Value wrenAotQuickNot(WrenVM* vm, Value* args)
{
  Value value = args[0];
  if (IS_BOOL(value))
  {
    vm->aotStats.quickCalls++;
    return BOOL_VAL(!AS_BOOL(value));
  }
  if (IS_NULL(value))
  {
    vm->aotStats.quickCalls++;
    return TRUE_VAL;
  }
  if (IS_NUM(value))
  {
    vm->aotStats.quickCalls++;
    return FALSE_VAL;
  }
  return WREN_AOT_QUICK_MISS;
}
