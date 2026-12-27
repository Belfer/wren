#ifndef wren_aot_h
#define wren_aot_h

// Ahead-of-time compiled code: the run-time side.
//
// The wren_aot tool translates a module's bytecode into native code (see
// doc/aot/DESIGN.md). Each translated ObjFn gets one native entry function.
// Native code works on the same state as the interpreter: the fiber's value
// stack, the CallFrame and frame->ip. It runs from the resume point named by
// frame->ip until it needs the interpreter loop, then returns a status.
//
// Generated code includes this header and is compiled against this exact VM
// version. WREN_AOT_ABI_VERSION guards against mixing versions.

#include "wren_common.h"

#if WREN_AOT

#include <math.h>

#include "wren_value.h"
#include "wren_vm.h"

// Bump whenever the generated code's expectations of the VM change.
#define WREN_AOT_ABI_VERSION 1

// What a native function asks the interpreter loop to do next.
typedef enum
{
  // Keep going in native code. Only returned by helpers, never by an entry.
  WREN_AOT_CONTINUE = 0,
  // The fiber or its frames changed. Reload and run whatever is on top.
  WREN_AOT_FRAME,
  // The current fiber has an error. Run the normal runtime error path.
  WREN_AOT_ERROR,
  // Interpret this frame from frame->ip.
  WREN_AOT_INTERPRET,
  // Reserved: suspend at frame->ip for the debugger. Native code currently
  // leaves line hooks to the interpreter (see WREN_AOT_DEBUG_CHECK).
  WREN_AOT_SUSPEND,
  // The fiber finished with no caller. Its result is in fiber->stack[0].
  WREN_AOT_DONE,
  // The frame returned to its caller in the same fiber: the result is in the
  // caller's slot and the caller's frame is on top. A native caller that made
  // the call directly just carries on; the interpreter loop treats it as
  // WREN_AOT_FRAME.
  WREN_AOT_RETURN
} WrenAotStatus;

// How deep native code may call native code directly (on the C stack) before
// wrenAotCall hands calls to the interpreter loop again. Deep Wren recursion
// then costs C stack only in bounded steps.
#ifndef WREN_AOT_MAX_DIRECT_DEPTH
  #define WREN_AOT_MAX_DIRECT_DEPTH 128
#endif

typedef int (*WrenAotEntryFn)(WrenVM* vm, ObjFiber* fiber, CallFrame* frame);

typedef struct sWrenAotFunction
{
  WrenAotEntryFn entry;
  // Hash of the function's bytecode with VM-specific operands masked out, from
  // wrenAotHashFn(). Attach refuses on a mismatch.
  unsigned long long shapeHash;
} WrenAotFunction;

struct WrenAotModule
{
  int abiVersion;
  const char* name;            // For diagnostics only.
  unsigned long long sourceHash;
  int sourceLength;
  int numFunctions;
  // In wrenAotCollectFunctions() order.
  const WrenAotFunction* functions;
};

// Shared by the tool and the run-time attach --------------------------------

// Returns the size in bytes of the instruction at [ip] in [fn], operands
// included.
int wrenAotInstructionSize(ObjFn* fn, int ip);

unsigned long long wrenAotHashSource(const char* source, int length);
unsigned long long wrenAotHashFn(ObjFn* fn);

// Writes [fn] and every function nested in its constants, pre-order, into
// [out] (up to [capacity]) and returns how many there are in total.
int wrenAotCollectFunctions(ObjFn* fn, ObjFn** out, int capacity);

// Called by the VM after it compiles [source] into [fn].
void wrenAotAttach(WrenVM* vm, ObjFn* fn, const char* source);

// Helpers called from native code (defined in wren_vm.c) ---------------------

// Calls the method [symbol] on the receiver in args[0], looking it up in
// [classObj] or, when that is NULL, in the receiver's class. fiber->stackTop
// must be just past the arguments and frame->ip must already be saved.
// Returns WREN_AOT_CONTINUE with the result in args[0], or the status to
// return from native code.
int wrenAotCall(WrenVM* vm, ObjFiber* fiber, Value* args, int numArgs,
                int symbol, ObjClass* classObj);

// wrenAotCall for a call site whose cache missed: makes the call, and first
// records the receiver's class and method in [cache] when the method is one
// a cache hit can run (a block method with native code, a plain accessor, or
// a primitive).
int wrenAotCallFill(WrenVM* vm, ObjFiber* fiber, Value* args, int numArgs,
                    int symbol, WrenAotCallCache* cache);

// The number of call sites in [fn]: CODE_CALL_* instructions before
// CODE_END, reachable or not. Site numbers count them in bytecode order.
int wrenAotCountCallSites(ObjFn* fn);

// Returns [result] from the top frame of [fiber].
int wrenAotReturn(WrenVM* vm, ObjFiber* fiber, Value result);

// ObjFn.aotAccessor: a method whose whole body reads or writes one field of
// `this`. wrenAotCall does those without pushing a frame. The field index is
// read from the bytecode at the call, because binding the method into a
// subclass adjusts it after the module attached.
typedef enum
{
  WREN_AOT_ACCESSOR_NONE,
  WREN_AOT_ACCESSOR_GETTER,   // CODE_LOAD_FIELD_THIS f, CODE_RETURN
  WREN_AOT_ACCESSOR_SETTER    // CODE_LOAD_LOCAL_1, CODE_STORE_FIELD_THIS f, CODE_RETURN
} WrenAotAccessor;

// Quick helpers: core primitives native code can run without the call
// protocol, because in the cases they take they never allocate, report an
// error or change frames. Each looks at the receiver and arguments in
// args[0..] and returns the method's result, or WREN_AOT_QUICK_MISS when the
// case isn't one it takes (another class, an index it would have to
// validate). Native code then makes the normal call, which handles it.
#define WREN_AOT_QUICK_MISS UNDEFINED_VAL

Value wrenAotQuickSubscript(WrenVM* vm, Value* args);       // [_]: List, Map
Value wrenAotQuickSubscriptSetter(WrenVM* vm, Value* args); // [_]=(_): List
Value wrenAotQuickCount(WrenVM* vm, Value* args);           // count: List, Map
Value wrenAotQuickIterate(WrenVM* vm, Value* args);         // iterate(_): List, Range
Value wrenAotQuickIteratorValue(WrenVM* vm, Value* args);   // iteratorValue(_): List, Range
Value wrenAotQuickNot(WrenVM* vm, Value* args);             // !: Bool, Null, Num
Value wrenAotQuickEqual(WrenVM* vm, Value* args);           // ==(_): Bool, Null, String, Range
Value wrenAotQuickNotEqual(WrenVM* vm, Value* args);        // !=(_): Bool, Null, String, Range

// The bodies of the List and Range helpers, inline so that C-backend code,
// which calls these, gets them inlined into its loops.
// The index [value] means in a sequence of [count] elements, when it is a
// whole number in [0, count). Otherwise -1.
static inline int64_t wrenAotPlainIndex(Value value, uint32_t count)
{
  if (!IS_NUM(value)) return -1;
  double index = AS_NUM(value);
  if (!(index >= 0 && index < (double)count)) return -1;
  uint32_t i = (uint32_t)index;
  return (double)i == index ? (int64_t)i : -1;
}

static inline Value wrenAotQuickSubscriptInline(WrenVM* vm, Value* args)
{
  if (!IS_OBJ(args[0])) return WREN_AOT_QUICK_MISS;

  if (IS_LIST(args[0]))
  {
    ObjList* list = AS_LIST(args[0]);
    int64_t index = wrenAotPlainIndex(args[1], list->elements.count);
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

static inline Value wrenAotQuickSubscriptSetterInline(WrenVM* vm, Value* args)
{
  if (!IS_OBJ(args[0]) || !IS_LIST(args[0])) return WREN_AOT_QUICK_MISS;
  ObjList* list = AS_LIST(args[0]);
  int64_t index = wrenAotPlainIndex(args[1], list->elements.count);
  if (index < 0) return WREN_AOT_QUICK_MISS;
  list->elements.data[index] = args[2];
  vm->aotStats.quickCalls++;
  return args[2];
}

static inline Value wrenAotQuickCountInline(WrenVM* vm, Value* args)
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

static inline Value wrenAotQuickIterateInline(WrenVM* vm, Value* args)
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

static inline Value wrenAotQuickIteratorValueInline(WrenVM* vm, Value* args)
{
  if (!IS_OBJ(args[0])) return WREN_AOT_QUICK_MISS;

  if (IS_LIST(args[0]))
  {
    ObjList* list = AS_LIST(args[0]);
    int64_t index = wrenAotPlainIndex(args[1], list->elements.count);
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

// Makes a closure for [function] in [*slot], capturing upvalues as described
// by the CODE_CLOSURE operands at [upvalueOperands].
void wrenAotMakeClosure(WrenVM* vm, ObjFiber* fiber, CallFrame* frame,
                        Value* slot, ObjFn* function,
                        const uint8_t* upvalueOperands);

void wrenAotCloseUpvalues(ObjFiber* fiber, Value* last);
void wrenAotForeignConstruct(WrenVM* vm, ObjFiber* fiber, Value* stackStart);
void wrenAotCreateClass(WrenVM* vm, int numFields, ObjModule* module);
void wrenAotEndClass(WrenVM* vm);
void wrenAotBindMethod(WrenVM* vm, bool isStatic, int symbol,
                       ObjModule* module, ObjClass* classObj, Value method);
Value wrenAotImportModule(WrenVM* vm, Value name);

// After wrenAotImportModule put its result in [*slot]: runs the module body if
// it is a closure (returns WREN_AOT_FRAME), or records the already loaded
// module as the last one (returns WREN_AOT_CONTINUE).
int wrenAotFinishImport(WrenVM* vm, ObjFiber* fiber, Value* slot);
Value wrenAotGetModuleVariable(WrenVM* vm, ObjModule* module, Value name);

// Building blocks for generated C --------------------------------------------
//
// Inside an entry function: [vm], [fiber] and [frame] are the parameters, [S]
// is the frame's first stack slot, [K] the constants and [code] the bytecode.
// Offsets are bytecode offsets; depths count stack slots from [S].

#define WREN_AOT_BEGIN()                                                       \
    ObjFn* fn = frame->closure->fn;                                            \
    const uint8_t* code = fn->code.data;                                       \
    Value* K = fn->constants.data;                                             \
    Value* S = frame->stackStart;                                              \
    ObjUpvalue** UV = frame->closure->upvalues;                                \
    (void)K; (void)S; (void)UV

#define WREN_AOT_IP()        ((int)(frame->ip - code))
#define WREN_AOT_SAVE(off)   (frame->ip = (uint8_t*)code + (off))
#define WREN_AOT_SYNC(depth) (fiber->stackTop = S + (depth))

// After anything that may have grown the fiber's stack.
#define WREN_AOT_RELOAD()                                                      \
    (frame = &fiber->frames[fiber->numFrames - 1], S = frame->stackStart)

// Operands that differ between VMs (method symbols, module variable indices)
// or that the VM patches at run time (field indices) are read from the
// function's own bytecode, never baked into native code.
#define WREN_AOT_U8(off)  ((int)code[off])
#define WREN_AOT_U16(off) ((int)((code[off] << 8) | code[(off) + 1]))

#define WREN_AOT_FIELDS(value) (AS_INSTANCE(value)->fields)
#define WREN_AOT_NUM(slot)     AS_NUM(S[slot])
#define WREN_AOT_MODVARS()     (fn->module->variables.data)

#define WREN_AOT_CALL(next, depth, base, argc, symbolOff, classObj)            \
    do                                                                         \
    {                                                                          \
      int aotStatus_;                                                          \
      WREN_AOT_SAVE(next);                                                     \
      WREN_AOT_SYNC(depth);                                                    \
      aotStatus_ = wrenAotCall(vm, fiber, S + (base), (argc),                  \
                               WREN_AOT_U16(symbolOff), (classObj));           \
      if (aotStatus_ != WREN_AOT_CONTINUE) return aotStatus_;                  \
      WREN_AOT_RELOAD();                                                       \
      WREN_AOT_DEBUG_CHECK();                                                  \
    } while (false)

// The common case of a return inline: a frame that is not the fiber's last,
// with no open upvalue at or above S. Anything else goes to wrenAotReturn.
#define WREN_AOT_RETURN_VALUE(result)                                          \
    do                                                                         \
    {                                                                          \
      Value aotResult_ = (result);                                             \
      if ((fiber->openUpvalues == NULL || fiber->openUpvalues->value < S) &&   \
          fiber->numFrames > 1)                                                \
      {                                                                        \
        fiber->numFrames--;                                                    \
        S[0] = aotResult_;                                                     \
        fiber->stackTop = S + 1;                                               \
        return WREN_AOT_RETURN;                                                \
      }                                                                        \
      return wrenAotReturn(vm, fiber, aotResult_);                             \
    } while (false)

// A call through the site's cache. On a hit (the receiver is an object of the
// cached class), a primitive is called directly, an accessor is done in place,
// and a block method's frame is pushed and its native code called here, all
// with no lookup. A foreign method, cached apart, is called as callForeign in
// wren_vm.c does. Anything else, and any case that needs more room, goes to
// wrenAotCallFill.
static inline int wrenAotCallCached(WrenVM* vm, ObjFiber* fiber, Value* args,
                                    int numArgs, int symbol,
                                    WrenAotCallCache* cache)
{
  if (IS_OBJ(args[0]) && AS_OBJ(args[0])->classObj == cache->foreignClass &&
      cache->foreignClass != NULL)
  {
    ASSERT(vm->apiStack == NULL, "Cannot already be in foreign call.");
    vm->aotStats.cachedCalls++;
    vm->apiStack = fiber->stackTop - numArgs;
    cache->foreign(vm);
    fiber->stackTop = vm->apiStack + 1;
    vm->apiStack = NULL;
    return wrenHasError(fiber) ? WREN_AOT_ERROR : WREN_AOT_CONTINUE;
  }
  if (IS_OBJ(args[0]) && AS_OBJ(args[0])->classObj == cache->classObj &&
      !vm->debugLineHook)
  {
    ObjClosure* closure = cache->closure;
    if (closure == NULL)
    {
      vm->aotStats.cachedCalls++;
      if (!cache->primitive(vm, args)) return WREN_AOT_FRAME;
      fiber->stackTop -= numArgs - 1;
      return WREN_AOT_CONTINUE;
    }
    ObjFn* callee = closure->fn;
    if (callee->aotAccessor == WREN_AOT_ACCESSOR_GETTER)
    {
      args[0] = AS_INSTANCE(args[0])->fields[callee->code.data[1]];
      fiber->stackTop -= numArgs - 1;
      vm->aotStats.cachedCalls++;
      return WREN_AOT_CONTINUE;
    }
    if (callee->aotAccessor == WREN_AOT_ACCESSOR_SETTER)
    {
      AS_INSTANCE(args[0])->fields[callee->code.data[2]] = args[1];
      args[0] = args[1];
      fiber->stackTop -= numArgs - 1;
      vm->aotStats.cachedCalls++;
      return WREN_AOT_CONTINUE;
    }
    if (fiber->numFrames < fiber->frameCapacity &&
        fiber->stackCapacity >=
            (int)(fiber->stackTop - fiber->stack) + callee->maxSlots &&
        vm->aotDirectDepth < WREN_AOT_MAX_DIRECT_DEPTH)
    {
      CallFrame* frame = &fiber->frames[fiber->numFrames++];
      frame->stackStart = fiber->stackTop - numArgs;
      frame->closure = closure;
      frame->ip = callee->code.data;
      vm->aotStats.cachedCalls++;
      vm->aotDirectDepth++;
      int status = callee->aot->entry(vm, fiber, frame);
      vm->aotDirectDepth--;
      return status == WREN_AOT_RETURN ? WREN_AOT_CONTINUE : status;
    }
  }
  return wrenAotCallFill(vm, fiber, args, numArgs, symbol, cache);
}

// wrenAotCallCached as a function, for the machine code backends.
int wrenAotCallSite(WrenVM* vm, ObjFiber* fiber, Value* args, int numArgs,
                    int symbol, WrenAotCallCache* cache);

#define WREN_AOT_CALL_CACHED(next, depth, base, argc, symbolOff, site)        \
    do                                                                         \
    {                                                                          \
      int aotStatus_;                                                          \
      WREN_AOT_SAVE(next);                                                     \
      WREN_AOT_SYNC(depth);                                                    \
      aotStatus_ = wrenAotCallCached(vm, fiber, S + (base), (argc),            \
                                     WREN_AOT_U16(symbolOff),                  \
                                     &fn->aotCache[site]);                     \
      if (aotStatus_ != WREN_AOT_CONTINUE) return aotStatus_;                  \
      WREN_AOT_RELOAD();                                                       \
      WREN_AOT_DEBUG_CHECK();                                                  \
    } while (false)

// Unboxed variants (milestone 9d): a function made only of arithmetic and
// calls to itself also gets a C function on doubles. The generic entry calls
// it when the guard holds: the arguments are Nums, and each method the body
// calls on `this` is, in the receiver's class, this very function.
//
// The variant gives up past this recursion depth (the C stack is smaller than
// a fiber's), and the generic code runs the call instead. The body has no side
// effects, so running it again is safe.
#ifndef WREN_AOT_VARIANT_MAX_DEPTH
  #define WREN_AOT_VARIANT_MAX_DEPTH 500
#endif

static inline bool wrenAotIsSelfMethod(WrenVM* vm, Value receiver, int symbol,
                                       ObjFn* fn)
{
  ObjClass* classObj = wrenGetClassInline(vm, receiver);
  if (symbol >= classObj->methods.count) return false;
  Method* method = &classObj->methods.data[symbol];
  return method->type == METHOD_BLOCK && method->as.closure->fn == fn;
}

// For the machine-code backends' variants, which take integer arguments only
// (so one calling convention fits every target): wrenAotIsSelfMethod, and the
// Num operators they don't do inline, on the bits of the doubles, with the
// same C conversions as the core primitives.
bool wrenAotIsSelfMethodCall(WrenVM* vm, Value receiver, int symbol, ObjFn* fn);

typedef enum
{
  WREN_AOT_NUM_MOD,
  WREN_AOT_NUM_AND,
  WREN_AOT_NUM_OR,
  WREN_AOT_NUM_XOR,
  WREN_AOT_NUM_SHL,
  WREN_AOT_NUM_SHR,
  WREN_AOT_NUM_NOT
} WrenAotNumOp;

uint64_t wrenAotVariantNumOp(int op, uint64_t x, uint64_t y);

// Guarded inlining (milestone 9e): an inline call that reached something the
// inline code doesn't do pushes the callee's frame as it is at that point
// (bytecode offset [ipOffset], [depth] slots in use from [stackStart]) and
// runs it from there. The caller has already saved its own ip and boxed its
// slots, as for any call. Returns WREN_AOT_CONTINUE if the callee returned to
// the caller (the result is in stackStart[0]), or the status to return.
static inline int wrenAotInlineBail(WrenVM* vm, ObjFiber* fiber,
                                    ObjClosure* closure, Value* stackStart,
                                    int ipOffset, int depth)
{
  CallFrame* frame = &fiber->frames[fiber->numFrames++];
  frame->stackStart = stackStart;
  frame->closure = closure;
  frame->ip = closure->fn->code.data + ipOffset;
  fiber->stackTop = stackStart + depth;
  vm->aotStats.inlineBails++;
  if (vm->aotDirectDepth >= WREN_AOT_MAX_DIRECT_DEPTH) return WREN_AOT_FRAME;
  vm->aotDirectDepth++;
  int status = closure->fn->aot->entry(vm, fiber, frame);
  vm->aotDirectDepth--;
  return status == WREN_AOT_RETURN ? WREN_AOT_CONTINUE : status;
}

// The same, for the machine-code backends.
int wrenAotInlineBailCall(WrenVM* vm, ObjFiber* fiber, ObjClosure* closure,
                          Value* stackStart, int ipOffset, int depth);

#define WREN_AOT_CHECK_ERROR()                                                 \
    do { if (wrenHasError(fiber)) return WREN_AOT_ERROR; } while (false)

// While the debugger's line hook is on, native code hands its frame to the
// interpreter, which owns the hook, so line stops, stepping and suspend/resume
// behave exactly as they do for interpreted code. The hook can only change
// while the VM is outside native code (in the host, a foreign method or a
// callee), so native code checks on entry and after each call.
// For wren_aot --check-types (testing the type analysis): the kind bits of
// [value], matching WirKind in src/aot/wren_aot_types.h, and a check that a
// slot holds one of the kinds in [mask]. A failure prints and aborts.
static inline int wrenAotKindOf(Value value)
{
  if (IS_NUM(value)) return 0x01;
  if (IS_BOOL(value)) return AS_BOOL(value) ? 0x02 : 0x04;
  if (IS_NULL(value)) return 0x08;
  if (IS_STRING(value)) return 0x10;
  if (IS_RANGE(value)) return 0x20;
  return 0x40;
}

void wrenAotKindFail(ObjFn* fn, int offset, int slot, int mask, int kind);

#define WREN_AOT_CHECK_KIND(slot, mask, offset)                                \
    do                                                                         \
    {                                                                          \
      int kind_ = wrenAotKindOf(S[slot]);                                      \
      if (!(kind_ & (mask))) wrenAotKindFail(fn, (offset), (slot), (mask), kind_); \
    } while (false)

#define WREN_AOT_DEBUG_CHECK()                                                 \
    do                                                                         \
    {                                                                          \
      if (vm->debugLineHook) return WREN_AOT_INTERPRET;                        \
    } while (false)

#endif // WREN_AOT
#endif
