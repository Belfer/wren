#ifndef wren_aot_layout_h
#define wren_aot_layout_h

// The VM layout the machine-code backends depend on: field offsets and value
// encodings, as wren_aot sees them. The glue C file the tool writes next to
// an object re-checks them against the host's headers at compile time
// (aotWriteLayoutCheck), so a mismatch fails the build instead of the run.
//
// Include after wren_vm.h.

#include "wren_aot_buffer.h"

#define OFF_FRAME_IP          offsetof(CallFrame, ip)
#define OFF_FRAME_CLOSURE     offsetof(CallFrame, closure)
#define OFF_FRAME_STACKSTART  offsetof(CallFrame, stackStart)
#define SIZE_FRAME            sizeof(CallFrame)
#define SIZE_CALL_CACHE       sizeof(WrenAotCallCache)
#define OFF_CACHE_CLOSURE     offsetof(WrenAotCallCache, closure)
#define OFF_CACHE_PRIMITIVE   offsetof(WrenAotCallCache, primitive)
#define OFF_FIBER_STACKTOP    offsetof(ObjFiber, stackTop)
#define OFF_FIBER_FRAMES      offsetof(ObjFiber, frames)
#define OFF_FIBER_NUMFRAMES   offsetof(ObjFiber, numFrames)
#define OFF_FIBER_ERROR       offsetof(ObjFiber, error)
#define OFF_FIBER_OPENUPVALUES offsetof(ObjFiber, openUpvalues)
#define OFF_CLOSURE_FN        offsetof(ObjClosure, fn)
#define OFF_CLOSURE_UPVALUES  offsetof(ObjClosure, upvalues)
#define OFF_FN_CODE           (offsetof(ObjFn, code) + offsetof(ByteBuffer, data))
#define OFF_FN_CONSTANTS      (offsetof(ObjFn, constants) + offsetof(ValueBuffer, data))
#define OFF_FN_MODULE         offsetof(ObjFn, module)
#define OFF_FN_AOTCACHE       offsetof(ObjFn, aotCache)
#define OFF_FN_AOT            offsetof(ObjFn, aot)
#define OFF_FN_AOTACCESSOR    offsetof(ObjFn, aotAccessor)
#define OFF_FN_AOTVARIANTOFF  offsetof(ObjFn, aotVariantOff)
#define OFF_FN_MAXSLOTS       offsetof(ObjFn, maxSlots)
#define OFF_AOTFN_ENTRY       offsetof(WrenAotFunction, entry)
#define SIZE_AOTFN            sizeof(WrenAotFunction)
#define OFF_OBJ_CLASS         offsetof(Obj, classObj)
#define OFF_FIBER_STACK       offsetof(ObjFiber, stack)
#define OFF_FIBER_STACKCAPACITY offsetof(ObjFiber, stackCapacity)
#define OFF_FIBER_FRAMECAPACITY offsetof(ObjFiber, frameCapacity)
#define OFF_VM_AOTDIRECTDEPTH offsetof(WrenVM, aotDirectDepth)
#define OFF_VM_CACHEDCALLS    (offsetof(WrenVM, aotStats) + offsetof(WrenAotStats, cachedCalls))
#define OFF_VM_VARIANTCALLS   (offsetof(WrenVM, aotStats) + offsetof(WrenAotStats, variantCalls))
#define OFF_VM_INLINECALLS    (offsetof(WrenVM, aotStats) + offsetof(WrenAotStats, inlineCalls))
#define OFF_MODULE_VARIABLES  (offsetof(ObjModule, variables) + offsetof(ValueBuffer, data))
#define OFF_UPVALUE_VALUE     offsetof(ObjUpvalue, value)
#define OFF_INSTANCE_FIELDS   offsetof(ObjInstance, fields)
#define OFF_VM_DEBUGLINEHOOK  offsetof(WrenVM, debugLineHook)
#define OFF_VM_LASTMODULE     offsetof(WrenVM, lastModule)

#if WREN_NAN_TAGGING
  #define VAL_NULL   ((uint64_t)NULL_VAL)
  #define VAL_FALSE  ((uint64_t)FALSE_VAL)
  #define VAL_TRUE   ((uint64_t)TRUE_VAL)
  #define VAL_QNAN   ((uint64_t)QNAN)
  #define VAL_SIGN   ((uint64_t)SIGN_BIT)
  #define VAL_UNDEFINED ((uint64_t)UNDEFINED_VAL)
  #define OBJ_MASK   (~(uint64_t)(SIGN_BIT | QNAN))
#endif

// Writes C declarations that fail to compile unless the compiler targets
// [platform] (an #if expression that is true for the right target, with
// [name] for the message) and the VM's layout matches the constants above.
void aotWriteLayoutCheck(AotBuffer* out, const char* platform,
                         const char* name, const char* table);

#endif
