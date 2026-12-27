#ifndef wren_aot_ir_h
#define wren_aot_ir_h

// The front half of the AOT compiler: decodes a function's bytecode, works out
// its control flow and stack depths, and lowers it to WIR, a target-independent
// list of operations on numbered stack slots. Every backend (C now, x64 and
// aarch64 later) works from WIR only.
//
// Slots are the frame's stack slots, counted from frame->stackStart, exactly as
// the interpreter lays them out. Offsets are bytecode offsets into the ObjFn;
// they name resume points and the operands that native code reads from the
// bytecode at run time (see wren_aot.h).

#include <stdbool.h>

#include "wren_value.h"

typedef enum
{
  // dst <- constant [index]
  WIR_CONSTANT,
  // dst <- null / false / true
  WIR_NULL,
  WIR_FALSE,
  WIR_TRUE,
  // dst <- src
  WIR_MOVE,
  // dst <- upvalue [index] ; upvalue [index] <- src
  WIR_LOAD_UPVALUE,
  WIR_STORE_UPVALUE,
  // dst <- module variable whose index is the u16 at [operand] ; and store.
  WIR_LOAD_MODULE_VAR,
  WIR_STORE_MODULE_VAR,
  // dst <- field (u8 at [operand]) of the instance in src ; and store.
  WIR_LOAD_FIELD,
  WIR_STORE_FIELD,
  // goto [target]
  WIR_JUMP,
  // if src is falsy / truthy, goto [target]
  WIR_JUMP_IF_FALSY,
  WIR_JUMP_IF_TRUTHY,
  // Calls the method whose symbol is the u16 at [operand]. Receiver and
  // arguments are slots [base, base + argc). The result goes in [base].
  WIR_CALL,
  // Same, looked up in the class held in constant [index].
  WIR_SUPER,
  // Closes upvalues for slots [src] and above.
  WIR_CLOSE_UPVALUE,
  // Returns src.
  WIR_RETURN,
  // Slot 0 <- new instance of the class in slot 0.
  WIR_CONSTRUCT,
  WIR_FOREIGN_CONSTRUCT,
  // dst <- closure over the function in constant [index]; the upvalue
  // descriptors follow the bytecode at [operand].
  WIR_CLOSURE,
  // Class definition helpers. They work on the top of the stack, which the
  // backend syncs to [depth] first.
  WIR_CLASS,          // [index] = number of fields
  WIR_FOREIGN_CLASS,
  WIR_END_CLASS,
  WIR_METHOD,         // [index] = 1 for static; symbol is the u16 at [operand]
  // dst <- null, and records the module as the last one finished.
  WIR_END_MODULE,
  // dst <- the module named by constant [index]; runs its body if needed.
  WIR_IMPORT_MODULE,
  // dst <- variable named by constant [index] from the last imported module.
  WIR_IMPORT_VARIABLE,
  // Hands the frame to the interpreter at this instruction.
  WIR_INTERPRET,
  // Only changes the stack depth (POP), or is never reached (END).
  WIR_NOP
} WirOpcode;

// Calls to Num operators get an inline fast path when the operands are Nums.
// Num can't be subclassed or reopened, so these methods are always the core
// primitives, and the fast path computes exactly what they would.
typedef enum
{
  WIR_NUM_NONE,
  WIR_NUM_ADD, WIR_NUM_SUB, WIR_NUM_MUL, WIR_NUM_DIV, WIR_NUM_MOD,
  WIR_NUM_LT, WIR_NUM_GT, WIR_NUM_LE, WIR_NUM_GE, WIR_NUM_EQ, WIR_NUM_NE,
  WIR_NUM_AND, WIR_NUM_OR, WIR_NUM_XOR, WIR_NUM_SHL, WIR_NUM_SHR,
  WIR_NUM_NEG, WIR_NUM_NOT
} WirNumOp;

// Calls with a quick helper (see WREN_AOT_QUICK_MISS in wren_aot.h): native
// code calls the helper first, and makes the normal call only if it misses.
// The helper checks the receiver's class, so any receiver is safe.
typedef enum
{
  WIR_QUICK_NONE,
  WIR_QUICK_SUBSCRIPT,          // [_]
  WIR_QUICK_SUBSCRIPT_SETTER,   // [_]=(_)
  WIR_QUICK_COUNT,              // count
  WIR_QUICK_ITERATE,            // iterate(_)
  WIR_QUICK_ITERATOR_VALUE,     // iteratorValue(_)
  WIR_QUICK_NOT                 // !
} WirQuickOp;

typedef struct
{
  WirOpcode op;

  // For WIR_CALL: the Num operator it calls, if any.
  WirNumOp numOp;
  // For WIR_CALL: the quick helper to try first, if any.
  WirQuickOp quickOp;
  // For WIR_CALL: the call site's index into ObjFn.aotCache, counting every
  // CODE_CALL_* in bytecode order, as wrenAotCountCallSites() does.
  int site;
  // For WIR_CALL: whether to go through the site's cache. Not for calls to
  // Num operators: their receivers are nearly always Nums or core objects,
  // which a cache can't help, so the check would only cost.
  bool useCache;

  // The bytecode instruction this came from, and the one after it.
  int offset;
  int next;
  int line;

  // Stack depth before the instruction. Helpers that look at the stack, and
  // anything that can allocate, sync fiber->stackTop to this first.
  int depth;

  int dst;
  int src;
  int base;
  int argc;
  int index;
  int operand;
  int target;

  // Something jumps here, so the backend needs a label.
  bool isTarget;
  // Native code can be entered here (start, after a call that can change
  // frames). The backend needs a label and an entry.
  bool isResume;

  // For a WIR_CALL with a Num comparison: the next instruction is a
  // WIR_JUMP_IF_* from CODE_JUMP_IF that tests and pops this result, so the
  // fast path may branch on the comparison directly and skip that jump. The
  // instruction after the jump is then a target.
  bool fusedBranch;
  // For a WIR_CALL with a Num operator: bit 0 if the receiver, bit 1 if the
  // argument, is certainly a Num (a Num constant stored just before).
  uint8_t knownNum;
} WirInst;

typedef struct
{
  ObjFn* fn;
  WirInst* insts;
  int count;
  int capacity;

  // NULL when lowering worked. Otherwise why the function can't be compiled;
  // it then runs interpreted.
  const char* error;
} WirFunction;

typedef struct
{
  // The VM the function was compiled in, to look up method names. Without
  // it, calls get no Num fast paths.
  WrenVM* vm;
} WirOptions;

// Lowers [fn]. Check [result->error] before using it.
void wirLower(ObjFn* fn, const WirOptions* options, WirFunction* result);
void wirFree(WirFunction* function);

const char* wirOpcodeName(WirOpcode op);

// The run-time function for a quick helper, or NULL for WIR_QUICK_NONE.
const char* wirQuickHelper(WirQuickOp op);

#endif
