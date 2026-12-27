#include <stddef.h>
#include <stdint.h>

#include "wren_aot.h"
#include "wren_vm.h"
#include "wren_aot_layout.h"

#if WREN_NAN_TAGGING

void aotWriteLayoutCheck(AotBuffer* out, const char* platform,
                         const char* name, const char* table)
{
  aotBufferPrintf(out,
    "#if !(%s)\n"
    "  #error \"This machine code is for %s.\"\n"
    "#endif\n\n",
    platform, name);

  aotBufferPrintf(out,
    "#include <stddef.h>\n"
    "\n"
    "#if !WREN_NAN_TAGGING\n"
    "  #error \"The AOT machine code needs WREN_NAN_TAGGING.\"\n"
    "#endif\n"
    "\n"
    "// Fails to compile if the VM's layout differs from the one wren_aot\n"
    "// generated the machine code for.\n"
    "typedef char %s_layoutCheck[(\n"
    "    offsetof(CallFrame, ip) == %u && offsetof(CallFrame, closure) == %u &&\n"
    "    offsetof(CallFrame, stackStart) == %u && sizeof(CallFrame) == %u &&\n"
    "    offsetof(ObjFiber, stackTop) == %u && offsetof(ObjFiber, frames) == %u &&\n"
    "    offsetof(ObjFiber, numFrames) == %u && offsetof(ObjFiber, error) == %u &&\n"
    "    offsetof(ObjFiber, openUpvalues) == %u &&\n"
    "    sizeof(((ObjFiber*)0)->numFrames) == 4 && sizeof(((WrenVM*)0)->debugLineHook) == 1 &&\n"
    "    offsetof(ObjClosure, fn) == %u && offsetof(ObjClosure, upvalues) == %u &&\n"
    "    offsetof(ObjFn, code) + offsetof(ByteBuffer, data) == %u &&\n"
    "    offsetof(ObjFn, constants) + offsetof(ValueBuffer, data) == %u &&\n"
    "    offsetof(ObjFn, module) == %u && offsetof(ObjFn, aotCache) == %u &&\n"
    "    sizeof(WrenAotCallCache) == %u &&\n"
    "    offsetof(WrenAotCallCache, closure) == %u &&\n"
    "    offsetof(WrenAotCallCache, primitive) == %u &&\n"
    "    offsetof(ObjFn, aot) == %u && offsetof(ObjFn, aotAccessor) == %u &&\n"
    "    offsetof(ObjFn, maxSlots) == %u && offsetof(WrenAotFunction, entry) == %u &&\n"
    "    offsetof(Obj, classObj) == %u && offsetof(ObjFiber, stack) == %u &&\n"
    "    offsetof(ObjFiber, stackCapacity) == %u &&\n"
    "    offsetof(ObjFiber, frameCapacity) == %u &&\n"
    "    offsetof(WrenVM, aotDirectDepth) == %u &&\n"
    "    offsetof(WrenVM, aotStats) + offsetof(WrenAotStats, cachedCalls) == %u &&\n"
    "    offsetof(WrenVM, aotStats) + offsetof(WrenAotStats, variantCalls) == %u &&\n"
    "    offsetof(ObjFn, aotVariantOff) == %u && sizeof(((ObjFn*)0)->aotVariantOff) == 1 &&\n"
    "    WREN_AOT_VARIANT_MAX_DEPTH == %d &&\n"
    "    offsetof(WrenVM, aotStats) + offsetof(WrenAotStats, inlineCalls) == %u &&\n"
    "    sizeof(WrenAotFunction) == %u &&\n"
    "    sizeof(((ObjFn*)0)->aotAccessor) == 1 && sizeof(((ObjFn*)0)->maxSlots) == 4 &&\n"
    "    sizeof(((ObjFiber*)0)->stackCapacity) == 4 &&\n"
    "    sizeof(((ObjFiber*)0)->frameCapacity) == 4 &&\n"
    "    sizeof(((WrenVM*)0)->aotDirectDepth) == 4 &&\n"
    "    WREN_AOT_MAX_DIRECT_DEPTH == %d &&\n"
    "    offsetof(ObjModule, variables) + offsetof(ValueBuffer, data) == %u &&\n"
    "    offsetof(ObjUpvalue, value) == %u && offsetof(ObjInstance, fields) == %u &&\n"
    "    offsetof(WrenVM, debugLineHook) == %u && offsetof(WrenVM, lastModule) == %u &&\n"
    "    (uint64_t)NULL_VAL == 0x%016llxULL && (uint64_t)FALSE_VAL == 0x%016llxULL &&\n"
    "    (uint64_t)TRUE_VAL == 0x%016llxULL && (uint64_t)QNAN == 0x%016llxULL &&\n"
    "    (uint64_t)SIGN_BIT == 0x%016llxULL && (uint64_t)UNDEFINED_VAL == 0x%016llxULL &&\n"
    "    WREN_AOT_CONTINUE == %d && WREN_AOT_ERROR == %d && WREN_AOT_INTERPRET == %d &&\n"
    "    WREN_AOT_RETURN == %d\n"
    "  ) ? 1 : -1];\n\n",
    table,
    (unsigned)OFF_FRAME_IP, (unsigned)OFF_FRAME_CLOSURE,
    (unsigned)OFF_FRAME_STACKSTART, (unsigned)SIZE_FRAME,
    (unsigned)OFF_FIBER_STACKTOP, (unsigned)OFF_FIBER_FRAMES,
    (unsigned)OFF_FIBER_NUMFRAMES, (unsigned)OFF_FIBER_ERROR,
    (unsigned)OFF_FIBER_OPENUPVALUES,
    (unsigned)OFF_CLOSURE_FN, (unsigned)OFF_CLOSURE_UPVALUES,
    (unsigned)OFF_FN_CODE, (unsigned)OFF_FN_CONSTANTS, (unsigned)OFF_FN_MODULE,
    (unsigned)OFF_FN_AOTCACHE, (unsigned)SIZE_CALL_CACHE,
    (unsigned)OFF_CACHE_CLOSURE, (unsigned)OFF_CACHE_PRIMITIVE,
    (unsigned)OFF_FN_AOT, (unsigned)OFF_FN_AOTACCESSOR,
    (unsigned)OFF_FN_MAXSLOTS, (unsigned)OFF_AOTFN_ENTRY,
    (unsigned)OFF_OBJ_CLASS, (unsigned)OFF_FIBER_STACK,
    (unsigned)OFF_FIBER_STACKCAPACITY, (unsigned)OFF_FIBER_FRAMECAPACITY,
    (unsigned)OFF_VM_AOTDIRECTDEPTH, (unsigned)OFF_VM_CACHEDCALLS,
    (unsigned)OFF_VM_VARIANTCALLS, (unsigned)OFF_FN_AOTVARIANTOFF,
    WREN_AOT_VARIANT_MAX_DEPTH,
    (unsigned)OFF_VM_INLINECALLS, (unsigned)SIZE_AOTFN,
    WREN_AOT_MAX_DIRECT_DEPTH,
    (unsigned)OFF_MODULE_VARIABLES, (unsigned)OFF_UPVALUE_VALUE,
    (unsigned)OFF_INSTANCE_FIELDS, (unsigned)OFF_VM_DEBUGLINEHOOK,
    (unsigned)OFF_VM_LASTMODULE,
    (unsigned long long)VAL_NULL, (unsigned long long)VAL_FALSE,
    (unsigned long long)VAL_TRUE, (unsigned long long)VAL_QNAN,
    (unsigned long long)VAL_SIGN, (unsigned long long)VAL_UNDEFINED,
    WREN_AOT_CONTINUE, WREN_AOT_ERROR, WREN_AOT_INTERPRET, WREN_AOT_RETURN);
}

#else // !WREN_NAN_TAGGING

void aotWriteLayoutCheck(AotBuffer* out, const char* platform,
                         const char* name, const char* table)
{
  (void)platform; (void)name; (void)table;
  aotBufferPrintf(out, "#error \"wren_aot was built without WREN_NAN_TAGGING.\"\n");
}

#endif
