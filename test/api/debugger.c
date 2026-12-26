#include <stdio.h>
#include <string.h>

#include "debugger.h"

// A debugger inspects the VM's internals while a call is suspended, as ImWren
// does, so this test does too.
#include "wren_vm.h"

// Where the line hook suspends: the line, and which time it reaches it.
typedef struct
{
  int line;
  int hit;
  int seen;
} Breakpoint;

static Breakpoint breakpoints[] = {
  { 14, 2, 0 }, // total = total + add(i, 1), the second time round
  { 17, 1, 0 }, // return x * 2, in a Fn called from another fiber
};

static bool lineHook(WrenVM* vm, const char* module, int line, int depth)
{
  printf("line %d depth %d\n", line, depth);
  for (size_t i = 0; i < sizeof(breakpoints) / sizeof(breakpoints[0]); i++)
  {
    Breakpoint* breakpoint = &breakpoints[i];
    if (breakpoint->line == line && ++breakpoint->seen == breakpoint->hit)
    {
      return true;
    }
  }
  return false;
}

static bool errorHook(WrenVM* vm, const char* message)
{
  printf("error hook: %s\n", message);
  return true;
}

// Prints the locals that are in scope at the suspended frame, with their
// values, the way a debugger's locals view would.
static void printLocals(WrenVM* vm)
{
  ObjFiber* fiber = vm->debugFiber;
  CallFrame* frame = &fiber->frames[fiber->numFrames - 1];
  ObjFn* fn = frame->closure->fn;
  int offset = (int)(frame->ip - fn->code.data);

  printf("suspended in %s at offset %d:", fn->debug->name, offset);
  for (int i = 0; i < fn->debug->numLocals; i++)
  {
    struct FnDebugLocal* local = &fn->debug->locals[i];
    if (offset < local->start) continue;
    if (local->end >= 0 && offset >= local->end) continue;

    Value value = frame->stackStart[local->slot];
    if (IS_NUM(value)) printf(" %s=%g", local->name, AS_NUM(value));
    else if (IS_STRING(value)) printf(" %s=%s", local->name, AS_CSTRING(value));
    else if (IS_NULL(value)) printf(" %s=null", local->name);
    else printf(" %s=<object>", local->name);
  }
  printf("\n");
}

static void startStepping(WrenVM* vm)
{
  wrenDebugSetLineHook(vm, true);
}

WrenForeignMethodFn debuggerBindMethod(const char* signature)
{
  if (strcmp(signature, "static Debugger.startStepping()") == 0)
  {
    return startStepping;
  }
  return NULL;
}

static const char* resultName(WrenInterpretResult result)
{
  switch (result)
  {
    case WREN_RESULT_SUCCESS: return "success";
    case WREN_RESULT_COMPILE_ERROR: return "compile error";
    case WREN_RESULT_RUNTIME_ERROR: return "runtime error";
    case WREN_RESULT_SUSPENDED: return "suspended";
  }
  return "?";
}

// Runs the call [method] on [receiver], resuming each time it suspends.
static WrenInterpretResult callAndResume(WrenVM* vm, WrenHandle* receiver,
                                         WrenHandle* method, double arg)
{
  wrenEnsureSlots(vm, 2);
  wrenSetSlotHandle(vm, 0, receiver);
  wrenSetSlotDouble(vm, 1, arg);

  WrenInterpretResult result = wrenCall(vm, method);
  while (result == WREN_RESULT_SUSPENDED)
  {
    printLocals(vm);
    result = wrenDebugResume(vm);
  }

  printf("result %s\n", resultName(result));
  return result;
}

int debuggerRunTests(WrenVM* vm)
{
  vm->config.debugLineFn = lineHook;
  vm->config.debugErrorFn = errorHook;

  wrenEnsureSlots(vm, 1);
  wrenGetVariable(vm, "./test/api/debugger", "Debugger", 0);
  WrenHandle* debuggerClass = wrenGetSlotHandle(vm, 0);
  WrenHandle* run = wrenMakeCallHandle(vm, "run(_)");
  WrenHandle* fail = wrenMakeCallHandle(vm, "fail()");
  WrenHandle* step = wrenMakeCallHandle(vm, "step()");

  wrenDebugSetLineHook(vm, true);
  callAndResume(vm, debuggerClass, run, 3);
  if (wrenGetSlotCount(vm) > 0) printf("returned %g\n", wrenGetSlotDouble(vm, 0));
  wrenDebugSetLineHook(vm, false);

  callAndResume(vm, debuggerClass, step, 0);
  if (wrenGetSlotCount(vm) > 0) printf("returned %g\n", wrenGetSlotDouble(vm, 0));
  wrenDebugSetLineHook(vm, false);

  WrenHandle* accessors = wrenMakeCallHandle(vm, "accessors()");
  wrenDebugSetLineHook(vm, true);
  callAndResume(vm, debuggerClass, accessors, 0);
  if (wrenGetSlotCount(vm) > 0) printf("returned %g\n", wrenGetSlotDouble(vm, 0));
  wrenDebugSetLineHook(vm, false);
  wrenReleaseHandle(vm, accessors);

  wrenDebugSetErrorHook(vm, true);
  WrenInterpretResult result = callAndResume(vm, debuggerClass, fail, 0);

  wrenReleaseHandle(vm, run);
  wrenReleaseHandle(vm, fail);
  wrenReleaseHandle(vm, step);
  wrenReleaseHandle(vm, debuggerClass);

  // The uncaught error makes the test exit like any runtime error.
  return result == WREN_RESULT_RUNTIME_ERROR ? 70 : 0;
}
