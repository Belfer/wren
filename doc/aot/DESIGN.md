# Wren AOT compiler: design

Status: design agreed; milestones 1 and 2 done (sections 11 and 12). Branch
`aot`, based on `debugger-hooks` (f2e6a12f).

## 1. Summary

The AOT compiler turns the bytecode of Wren functions into native code ahead of
time. The host links that code in next to the normal VM. At run time the VM
still compiles each module from source as it does now. When a function it has
just compiled matches one the AOT compiler saw at build time, the VM attaches
the native body to that `ObjFn`. From then on the interpreter loop runs the
native body instead of decoding bytecode for that function.

Native code works on exactly the same state as the interpreter: the fiber's
value stack, `CallFrame`s, `frame->ip`, closures, upvalues and module
variables. Because of that, native and interpreted code can hand control to
each other at any *resume point*, and everything that reads interpreter state
(GC, fibers, stack traces, the debugger hooks) keeps working without changes.

```
 build time                                      run time
 ----------                                      --------
 foo.wren ──► wren compiler ──► ObjFn bytecode   foo.wren ──► wren compiler ──► ObjFn
                                    │                                            │
                          decode + analyse (front)          match by module + source hash
                                    │                                            │
                                  WIR                          attach fn->aot ◄──┘
                                    │                                │
                 ┌──────────────────┼────────────────┐        runInterpreter: frame whose
                 ▼                  ▼                ▼        fn has native code → call it
            C backend          x64 backend     aarch64 backend
          (milestone 1)       (milestone 3)        (later)
                 │                  │
           foo.aot.c ──► host C compiler / object file ──► linked into host
```

## 2. What gets compiled: bytecode, not source

The input is the `ObjFn` bytecode that `src/vm/wren_compiler.c` produces.

Reasons:

- **One front end.** The bytecode compiler already resolves scopes, locals,
  upvalues, fields, implicit `this`, method signatures and symbols, and records
  line numbers and (on `debugger-hooks`) local names and live ranges. A second
  parser would have to match all of that exactly, and drift between the two is
  a lasting source of bugs.
- **Exact semantics.** Native code is a translation of the same instruction
  stream the interpreter runs. Each instruction can be checked against the
  matching `CASE_CODE` in `runInterpreter`.
- **Shared state layout.** Bytecode positions double as resume points. Native
  code stores `frame->ip` as a real bytecode address, so the interpreter can
  continue from any of them, and stack traces and the line hook (which read
  `fn->debug->sourceLines[ip - code]`) stay correct.
- **Statically known stack depth.** Every opcode has a fixed stack effect
  (`wren_opcodes.h`), and jumps agree on depth. So the operand stack at each
  bytecode offset maps to fixed slots `stackStart[d]`. That is enough to turn
  the stack machine into register-style IR.

What we give up: some high-level information (for example, that a loop is a
`for` over a range) has to be recovered by pattern-matching the bytecode, which
only matters for later optimisations.

## 3. Output form: emit C first, then x64 object code

Recommendation: **the first backend emits C**, which the host compiles with its
own toolchain (MSVC here). **The second backend emits x64 directly.** Both are
driven from the same IR (section 6).

Why C first:

- It runs end to end soon, on any platform, and is easy to read and step
  through in the Visual Studio debugger.
- It is the reference for the native backends: the same WIR through both
  backends must give the same test results.
- It shows which runtime helpers native code needs and how they should be
  called, before that interface is fixed in assembly.

The x64 backend then emits machine code for the same WIR. The plan is an
in-tree encoder that writes a COFF object (Windows x64 ABI) and, later, ELF
(System V), plus a text listing for debugging. That avoids depending on an
external assembler (MASM, NASM or GAS). Only a small part of the backend
depends on the ABI: argument registers, callee-saved registers, shadow space
and unwind data. That part is a separate table, so System V is a second table
and not a second backend.

Generated C is compiled against the VM's internal headers (`src/vm`), so a
generated file only works with the same Wren version that produced it. The
module record stores a VM ABI version and attach refuses on a mismatch.

## 4. How compiled code works with the runtime

### 4.1 Native function shape

Each compiled `ObjFn` gets one native function:

```c
typedef int (*WrenAotFn)(WrenVM* vm, ObjFiber* fiber, CallFrame* frame);
```

It starts at the resume point named by `frame->ip` (the function start, or the
point after a call, or a line start), runs until it needs the interpreter loop,
saves `frame->ip`, and returns a status:

| status            | meaning                                                          |
|-------------------|------------------------------------------------------------------|
| `AOT_FRAME`       | Frames or fibers changed (Wren call, `Fiber.call`, return). Reload and continue. |
| `AOT_ERROR`       | `fiber->error` is set. The loop runs its normal `RUNTIME_ERROR` path. |
| `AOT_INTERPRET`   | Interpret from `frame->ip` (an instruction this backend leaves to the interpreter, or an unknown resume point). |
| `AOT_SUSPEND`     | The line hook asked to stop; return `WREN_RESULT_SUSPENDED`.     |

The only change to `runInterpreter` is at `LOAD_FRAME`: if the frame's `fn`
has native code, call it and act on the status. Interpreted functions pay one
predictable branch per frame change and nothing per instruction.

### 4.2 Calls and method dispatch

Wren calls do **not** recurse on the C stack. A `CALL_n` in native code:

1. Sets `fiber->stackTop` to the static depth.
2. Looks up the method on the receiver's class by symbol, exactly as
   `completeCall` does.
3. Primitive or foreign method: calls it inline. If a primitive returns
   `true`, execution continues in the same native function. If it returns
   `false` (error, fiber switch, `Fn.call` frame push), native code saves the
   resume point and returns `AOT_FRAME`/`AOT_ERROR`.
4. Block method (a Wren-defined method): pushes the frame with
   `wrenCallFunction`, saves the resume point, returns `AOT_FRAME`. The loop
   enters the callee (native or interpreted). When that returns, the caller is
   re-entered at its resume point.

So fibers, `Fiber.yield`, `Fiber.try`, re-entrant `wrenCall` and deep
recursion behave exactly as in the interpreter, and the C stack does not grow
with Wren call depth.

Method symbols are VM-specific: their numbers depend on what was loaded first.
Native code never bakes them in. It reads the symbol operand from the
function's own bytecode at run time (`code[off+1..2]`). Later, this can be
cached in a per-function link table filled at attach time. Constants are read
from `fn->constants` (indices are stable for a given function), and module
variables from `fn->module->variables` through the bytecode operand. Field
indices are read from the bytecode too: when a method is bound to a subclass,
`wrenBindMethodCode` patches them in place to skip the inherited fields, after
native code has already been attached.

Later milestones add inline fast paths, for example `Num + Num` without a
method lookup. That is safe because built-in classes cannot be reopened, so
`Num.+(_)` is always the primitive.

### 4.3 GC

Wren's GC is a non-moving mark-and-sweep that scans each fiber's stack up to
`stackTop`. Native code keeps every live `Value` in the frame's stack slots and
sets `stackTop` correctly before any call that can allocate. Raw `Obj*`
pointers kept in machine registers stay valid, because objects do not move.
After any call, native code reloads `frame` and `stackStart`, because the
fiber's stack and frame arrays may have been reallocated.

### 4.4 Fibers

No special handling is needed beyond 4.2. A fiber switch is just a primitive
returning `false`; native code returns to the loop, and when the fiber is
resumed later its frame is re-entered at the saved resume point.

### 4.5 Foreign methods and classes

Foreign methods are called through the same `callForeign` path as the
interpreter. Foreign classes, `FOREIGN_CONSTRUCT` and finalizers are
unchanged. Binding happens when the class body runs, whether that is native or
interpreted.

### 4.6 Modules and imports

The host still supplies source through `loadModuleFn` as today, and the VM
still compiles it. AOT modules are registered with the VM
(`wrenAotRegister(vm, &module)`). Each record holds the module name, a hash of
its source and the native functions in a fixed order (pre-order walk of the
module function and its nested `ObjFn` constants). After `compileInModule`, if
the name and hash match, the VM walks the new functions in the same order and
attaches each one. Each function also carries a hash of its bytecode with the
symbol and module-variable operands masked out, plus its size and slot counts,
and attach checks those too. Anything that does not match just stays
interpreted. A mismatch can never run the wrong native code.

`IMPORT_MODULE` and `IMPORT_VARIABLE` go through the existing runtime
functions. Later, a bytecode image format could remove the need to ship and
parse source; that is out of scope here.

### 4.7 Closures and upvalues

`CLOSURE`, `LOAD_UPVALUE`, `STORE_UPVALUE`, `CLOSE_UPVALUE` and the close on
return use the same `ObjUpvalue` machinery (`captureUpvalue`,
`closeUpvalues`). Because native locals are the same stack slots, open
upvalues point at them just as they do for interpreted code.

### 4.8 Runtime errors

Native code sets `frame->ip` to the bytecode address after the failing
instruction, as the interpreter does, and returns `AOT_ERROR`. The loop then
runs the normal `RUNTIME_ERROR` path: the debugger's error hook, `Fiber.try`,
stack trace. Stack traces show the same lines as interpreted code.

### 4.9 Partial compilation

Any opcode a backend does not handle yet becomes "save ip, return
`AOT_INTERPRET`". The interpreter runs from there until the frame changes,
then native code resumes at the next resume point it knows. Coverage can grow
one opcode at a time while the whole test suite keeps passing, and a function
the analyser cannot handle (for example, inconsistent stack depth) is not
compiled at all.

## 5. The tool

`wren_aot` is a new command-line program that links the VM:

```
wren_aot [--backend=c|x64] -o out module.wren [more.wren ...]
```

It compiles each module with `wrenCompileSource` (no code runs), walks the
`ObjFn` tree, lowers each function and writes one output file with a module
table. The host adds the output to its build and calls `wrenAotRegister`.

New code lives under `src/aot/`:

- `wren_aot.h`, `wren_aot_rt.c`: run-time side (registration, attach, helpers
  for native code). Compiled into the VM library behind `WREN_AOT`.
- `wren_aot_ir.c`, `wren_aot_ir.h`: decoder, analysis, WIR (front half).
- `wren_aot_c.c`: C backend. Later `wren_aot_x64.c` and `wren_aot_a64.c`.
- `wren_aot_main.c`: the tool.

VM changes are small: an `aot` pointer on `ObjFn`, the `LOAD_FRAME` check in
`runInterpreter`, the attach call in `compileInModule`, and a few static
helpers (`captureUpvalue`, `closeUpvalues`, `methodNotFound`, `debugLineHook`
and similar) given internal non-static wrappers. With `WREN_AOT` off, the VM
builds and behaves exactly as it does on `debugger-hooks`.

## 6. Target-independent IR (WIR)

The front half is shared by every backend:

1. **Decode** the bytecode into instructions (offset, opcode, operands, line).
2. **Analyse.** Build basic blocks from the jump targets, compute the static
   stack depth at each instruction, check that merges agree, and mark
   *resume points* (start, and after every instruction that can change
   frames).
3. **Lower** to WIR: a short, typed op list per function in terms of abstract
   *slots* (`stackStart[i]`) and temporaries, not the stack machine:

   - data: `MOVE slot←slot`, `CONST slot←k`, `LOADMOD/STOREMOD`,
     `LOADUP/STOREUP`, `LOADFIELD/STOREFIELD`
   - control: `LABEL`, `JUMP`, `BRANCH_FALSY slot`, `RESUME off` (re-entry label)
   - runtime: `CALL sym, base, argc, resume`, `SUPERCALL`, `CLOSURE`,
     `RUNTIME helper(args)` for class, method and import ops
   - exits: `EXIT status, ip` (error, interpret)

   Each backend decides how to emit a WIR op: C text, x64 bytes, or aarch64
   bytes. It also decides how to keep slots in registers between resume points
   later, once register allocation is added. Calls into the runtime go through
   a small fixed set of helper functions with plain C signatures, so a machine
   backend only needs the platform's C calling convention to use them.

The aarch64 backend later implements the same WIR ops plus the AAPCS64 ABI
table. Nothing in the front half changes.

## 7. Debugger hooks under AOT

They keep working with every AOT build, with no special flag. (Milestone 2
replaced the original plan of per-line checks in native code; see section 12.)

- **Line hook.** While `vm->debugLineHook` is on, native code hands its frame
  to the interpreter (`WREN_AOT_DEBUG_CHECK`), which owns the hook. The hook
  can only change while the VM is outside native code (in the host, a foreign
  method or a callee), so native code checks on entry and after each call. At
  both points native state equals interpreter state, so the interpreter
  continues from the same `frame->ip` and reports the same lines in the same
  order. When the hook is off this costs one predictable branch per entry and
  per call.
- **Suspend/resume.** Stops happen in the interpreter, so `wrenDebugResume`
  works as before. Frames further up still run native code until the next
  time they are entered.
- **Error hook.** Unchanged, because errors go through the loop's
  `RUNTIME_ERROR` path. A native frame that hits an uncaught error suspends
  there and finishes the error on resume.
- **Locals and upvalues.** Locals are the same stack slots and upvalues the
  same objects, so the `FnDebug` names and live ranges still describe them.
  Once register allocation exists, slots must be written back at every point
  where native code can hand over, which the resume points already mark.

The cost: code runs interpreted while the line hook is on. That is the usual
trade for stepping a debug build, and the hook is normally on only while a
debugger is attached.

## 8. Testing

- The existing interpreter run stays the baseline (`util/test.py`).
- **AOT test build.** `wren_aot` compiles every `.wren` file under `test/`
  into generated C. A second test binary, `wren_test_aot`, links that output
  and registers all of it. Its modules match by name and source hash, so
  `util/test.py --suffix=_aot` runs the whole suite through native code
  wherever native code exists.
- **Coverage check.** With `WREN_AOT_STATS=1`, the AOT binary reports how many
  functions were attached and how many bytecode instructions ran natively
  versus in the interpreter. A milestone counts as done only when its opcodes
  run natively, not just when tests pass through the fallback.

## 9. Milestones

1. **End to end, C backend.** Front half (decode, analysis, WIR), C backend,
   run-time attach, `wren_aot` tool, `wren_test_aot` build and runner.
   Native opcodes: constants, `null/true/false`, locals, module variables,
   `POP`, `CALL_n` (primitive, foreign, block, `Fn.call`), `JUMP`, `LOOP`,
   `JUMP_IF`, `AND`, `OR`. Everything else falls back to the interpreter.
   Done when the full suite passes in AOT mode, and scripts using arithmetic,
   locals, calls and `System.print` (for example `test/language/variable`,
   `test/language/assignment`, `test/core/number`, `test/language/while`)
   run with no interpreter fallback in their compiled functions.
2. **C backend, full opcode set.** Fields, upvalues and closures, `SUPER_n`,
   `RETURN`, constructors, classes and methods, imports (all done in milestone
   1), debugger hooks with suspend/resume verified against a test host, and
   `Num` fast paths for arithmetic and comparison.
3. **x64 backend (Windows x64).** In-tree encoder and COFF writer for the WIR
   subset of milestone 1, then of milestone 2. The C backend's output is the
   reference.
4. **x64 System V.** ABI table and ELF writer. CI on Linux.
5. **Optimisation.** Keep slots in registers between resume points, inline
   caches for method lookup, and type guards from the `Num` fast paths.
6. **aarch64.** AAPCS64 ABI table and encoder on the same WIR.

## 10. Open questions for review

1. C backend first, then x64 (recommended), or go straight to x64 for
   milestone 1?
2. Is it acceptable that the host still ships module source and the VM still
   compiles it at run time, with native code attached by source hash? The
   alternative is a serialized bytecode image, which is a separate, larger
   feature.
3. Are the small VM changes in section 5 acceptable on the `aot` branch? They
   are behind `WREN_AOT`, and `debugger-hooks` stays as it is.

## 11. Milestone 1: status and how to use it

### What is in the branch

- `src/vm/wren_aot.h`, `src/vm/wren_aot.c`: registration, attach, hashing and
  the `WREN_AOT_*` building blocks for generated C. `WREN_AOT` (default 1 in
  `wren_common.h`) turns all of it off; with it off the VM builds and passes
  the suite as before.
- `src/vm/wren_vm.c`: the `LOAD_FRAME` check and the `aotEnter` block in
  `runInterpreter`, the attach call in `compileInModule`, and the `wrenAot*`
  helpers that native code calls (wrappers around the interpreter's own static
  functions).
- `src/aot/`: the front half (`wren_aot_ir.c`: decode, stack-depth analysis,
  WIR), the C backend (`wren_aot_c.c`) and the tool (`wren_aot_main.c`).
- Build: `wren_aot` and `wren_test_aot` projects in `premake5.lua` and the
  regenerated `projects/vs2019` files. `wren_test_aot` runs `wren_aot` over
  `test/` as a pre-build step, into `build/aot_test/` (ignored by git).
- `util/aot_coverage.py`: runs every test through `wren_test_aot` with
  `WREN_AOT_STATS=1` and checks that native code ran, with no fallbacks or
  rejected modules.

The C backend already handles every opcode natively, more than the plan above
asked of milestone 1: in C each one is a few lines over an existing runtime
function, so it was cheaper to do them all now than to test the fallback paths
one by one. The `AOT_INTERPRET` fallback stays for functions the analyser
refuses and for unknown resume points.

### Results (Windows 10, VS 2022, x64 Release)

- `python util/test.py`: 866 of 866 pass (interpreter, as before).
- `python util/test.py --suffix=_aot`: 866 of 866 pass, Release and Debug
  (asserts on).
- `python util/aot_coverage.py`: 2601 functions in 738 modules compiled, none
  refused. Every test that compiles ran native code: 770,259 native entries,
  0 interpreter fallbacks, 0 rejected modules. The 160 tests that never
  entered native code are the compile-error tests, which `wren_aot` skips.
- GC stress (`WREN_DEBUG_GC_STRESS 1`): the AOT build fails the same tests as
  an untouched `debugger-hooks` build. Both crash in class attributes during
  compile and in `test/api/call_calls_foreign.wren` (about 1 run in 10). These
  are existing VM issues, not AOT ones.
- Speed is roughly the interpreter's (for example `for` 143 ms vs 172 ms,
  `fib` 310 vs 310, `method_call` 230 vs 200). Milestone 1 routes every call
  through the generic helper and every Wren-to-Wren call through the loop.
  Speed is milestone 2 and 5 work.

### Things the bytecode taught us

- `maxSlots` does not count a function's parameters (`wrenCallFunction` adds
  room beyond the arguments already pushed), so the analyser's depth limit is
  `maxSlots` plus the entry depth.
- Methods don't store their arity. The entry depth comes from the debug locals
  that start at offset 0 (the parameters), from `fn->arity` for `Fn` bodies,
  and from the `CALL_n` in the compiler's constructor stubs
  (`CONSTRUCT; CALL_n; RETURN`), which have no locals.
- Stack depth has to come from control flow, not a linear walk: the compiler's
  own count is a linear over-estimate (for example across `?:`).

### Not done yet

- Debugger hooks under AOT had not been tested against a host (done in
  milestone 2).
- No `Num` fast paths (done in milestone 2), inline caches or direct
  native-to-native calls.
- Only the C backend exists. x64 is milestone 3.

### Using it in a host

```
wren_aot -o build/my_scripts --table myScripts scripts/main.wren scripts/util.wren
```

Add `build/my_scripts.c` to the host build, with `src/vm` and `src/include` on
the include path, and register the modules before running any code:

```c
extern const WrenAotModule* const myScripts[];
extern const int myScriptsCount;
for (int i = 0; i < myScriptsCount; i++) wrenAotRegister(vm, myScripts[i]);
```

Modules still load through `loadModuleFn` as usual. A module whose source
differs from what `wren_aot` compiled just runs interpreted.

To run the test suite through native code:

```
python util/test.py --suffix=_aot
python util/aot_coverage.py
```

## 12. Milestone 2: status

### Debugger hooks

- New API test `test/api/debugger.wren` (`debugger.c`). It drives the line
  hook through a method call, a loop, a `Fn` and a second fiber. It suspends
  twice and prints the locals a debugger sees, the way ImWren reads them from
  `vm->debugFiber` and `FnDebug`. It also turns the hook on from a foreign
  method in the middle of a running call, and suspends at an uncaught error.
  Its expected output is the interpreter's, and `wren_test_aot` prints exactly
  the same.
- The first attempt put a line check, and a resume point, before every new
  line in native code. MSVC ran out of heap compiling the 65,000-line
  functions in `test/limit/`, and the checks only approximated the
  interpreter's rule for when the hook fires. Handing the frame to the
  interpreter while the hook is on is simpler, exact, and needs no build
  flag, so `--debug-hooks` is gone.

### Num fast paths

The front half marks calls to the `Num` operators (`+ - * / % < > <= >= ==
!= & | ^ << >>`, unary `-` and `~`) on `WIR_CALL` as `numOp`. The C backend
emits a guarded inline computation, using the same C expression as the core
primitive, ahead of the normal call. Only both-operands-`Num` takes the fast
path. Anything else, including `Num == String`, makes the normal call.

### Results (Windows 10, VS 2022, x64 Release)

- `util/test.py` and `util/test.py --suffix=_aot`: 867 of 867 each (the new
  debugger test included), and Debug `--suffix=_aot_d` too.
- `util/aot_coverage.py`: 0 rejected modules. The only fallbacks are the 18
  intended hand-overs in the debugger test while the line hook is on.
- GC stress: the same failures as untouched `debugger-hooks` (class
  attributes, `deeply_nested_gc`, `many_reallocations`,
  `sample_count_multiple`). The debugger test passes.
- Speed, ms (interpreter vs AOT, best of 3): `fib` 324 vs 217, `string_equals`
  252 vs 175, `delta_blue` 246 vs 216, `for` 171 vs 139, `binary_trees` 368
  vs 341, `map_numeric` 1124 vs 1067, `method_call` 188 vs 200, `fibers` 136
  vs 136. Calls between Wren methods still go through the interpreter loop
  and a generic lookup, which is why `method_call` doesn't move.

### Next

- Milestone 3: the x64 backend for WIR (Windows x64 first, COFF output), with
  the C backend's results as the reference.
- Before or alongside it, as optimisation work: direct native-to-native calls
  for block methods, and an inline cache for method lookup.

## 13. Milestone 3: status

`wren_aot --backend x64` writes machine code for Windows x64 straight to a
COFF object file, `<out>.obj`, with no C compiler involved. Next to it goes
a small glue file, `<out>.c`, that the host compiles: it declares the native
functions and holds the module records and the table, exactly as the C
backend does. The host links both. `--split` is ignored with this backend.

### Layout

- `src/aot/wren_aot_obj.c/.h`: a format-neutral object model (sections,
  symbols, REL32 and ADDR32NB relocations) and the AMD64 COFF writer. The
  writer handles more than 65,535 relocations in a section
  (`IMAGE_SCN_LNK_NRELOC_OVFL`). An ELF writer for milestone 4 goes beside
  it.
- `src/aot/wren_aot_x64.c/.h`: the encoder and the backend. What differs
  between calling conventions is in one `Abi` table (argument registers,
  shadow space, callee-saved registers, pinned registers); `win64` is the
  only entry for now.

### Code shape

- Pinned in callee-saved registers for the whole function: `vm` (RBX),
  `fiber` (RSI), `frame` (RDI), the frame's stack start (R12), the
  bytecode (R13), the constants (R14), the closure's upvalues (R15) and the
  `ObjFn` (RBP). RAX, RCX, RDX, R10 and R11 are scratch. Wren values stay in
  their stack slots, as in the C backend; keeping them in registers is
  milestone 5 work.
- The prologue pushes the eight registers and reserves 56 bytes (shadow
  space and two stack arguments, 16-byte aligned). Every function gets
  `.xdata` unwind codes and a `.pdata` entry, so debuggers, profilers and
  SEH can walk through native frames. `dumpbin /unwindinfo` on the test
  runner lists all 2,608 functions with the expected codes. Nothing in the
  test suite walks the stack at run time, so the tables are checked
  statically only.
- The entry point reads `frame->ip` and dispatches to the resume point
  through a binary compare tree. It returns `WREN_AOT_INTERPRET` while the
  line hook is on, as the C backend does.
- Helpers are reached by `call rel32` with a REL32 relocation. They are the
  same run-time helpers the C output calls, so the two backends share every
  rule about GC (sync `stackTop` before allocating, reload `frame` and the
  stack after any call), fibers, imports and errors.
  `wrenAotFinishImport` was added so the import sequence needs no inline
  type check of the module value.
- Inline in machine code: slot moves, constants, `null/true/false`, module
  variables, upvalues, fields, jumps and the falsy test, and the `Num` fast
  paths for `+ - * /`, comparisons, `==`, `!=` and unary `-` (SSE2, with
  NaN handled as in C). The bitwise operators and `%` call the generic path.
- The machine code reads VM structures at offsets taken when `wren_aot` was
  built. The glue file repeats them, with the value constants and
  `WREN_NAN_TAGGING`, as a compile-time check against the host's headers. A
  host built with a different layout fails to compile rather than crashing.

### Build

premake gains `wren_test_aot_x64` (Windows, `64bit` platform only). Its
pre-build step runs `wren_aot --backend x64 --table wrenAotTestModules -o
build/aot_x64/aot_tests --dir test`, and it links `aot_tests.obj` next to
the test runner. Compiling the whole suite with the tool takes about a
second, against minutes of MSVC time for the C backend's 11 MB of C.

### Results (Windows 10, VS 2022, x64)

- `util/test.py --suffix=_aot_x64`: 867 of 867, Release and Debug
  (`_aot_x64_d`). It passed on the first build.
- `util/aot_coverage.py --suffix=_x64`: identical to the C backend. 2,525
  functions attached, 0 rejected, 18 intended fallbacks (the debugger test),
  770,279 native entries.
- GC stress: the same 8 failures as untouched `debugger-hooks` (class
  attributes, `deeply_nested_gc`, `many_reallocations`,
  `sample_count_multiple`), and nothing else.
- Speed, ms, best of 3 (interpreter / C backend / x64): `fib` 233 / 149 /
  144, `string_equals` 187 / 112 / 120, `delta_blue` 168 / 137 / 156, `for`
  95 / 66 / 69, `binary_trees` 241 / 208 / 204, `map_numeric` 1074 / 981 /
  982, `method_call` 125 / 130 / 128, `fibers` 55 / 63 / 53, `api_call` 59 /
  59 / 60. The x64 code matches what MSVC makes of the C output, within
  noise, except `delta_blue`, where MSVC keeps more values in registers.
  These timings are from a different run than milestone 2's, on a less
  loaded machine.
- The test runner is 5.2 MB with x64 code, against 11.3 MB for the C
  backend.

### Next

- Milestone 4: the System V ABI entry and an ELF writer, then CI on Linux.
- Milestone 5: slots in registers between resume points, direct native
  calls, inline caches.

## 14. Milestone 4: status

The x64 backend now targets System V (Linux) as well as Windows:

    wren_aot --backend x64        # the host's convention
    wren_aot --backend x64-win64  # COFF <out>.obj
    wren_aot --backend x64-sysv   # ELF <out>.o

### What changed

- **ABI table.** System V has six callee-saved registers where Win64 has
  eight, and RSI/RDI carry arguments. The `Abi` table can now keep a pinned
  value in a spill slot of the native frame (`SPILL(n)`), and every use of
  such a value goes through `pinned()`. On System V, `vm`, `fiber`, `frame`,
  the stack, the bytecode and the constants stay in RBX, R12, R13, R14, R15
  and RBP. The `ObjFn` (used only to reach the module: module variables,
  classes, methods) and the upvalue array live in spill slots. Helpers take at most six
  arguments, so System V needs no stack arguments.
- **ELF writer** (`aotWriteElf` in `wren_aot_obj.c`): an ELF64 relocatable
  object with `.text`, `.eh_frame`, RELA relocations (`R_X86_64_PLT32` for
  helper calls, `R_X86_64_PC32` in `.eh_frame`), a symbol table with
  function sizes, and `.note.GNU-stack`. The object model's relocations
  carry their addend in the field, and each writer converts it.
- **Unwind info.** Every System V function gets a DWARF FDE in `.eh_frame`
  (one CIE per object). The shared epilogue sits in the middle of the
  function, so its CFI is bracketed by `DW_CFA_remember_state` /
  `DW_CFA_restore_state`. Win64 keeps `.xdata`/`.pdata`.
- **Glue check.** The glue file now also checks the compiler's target (Win64
  or x86-64 System V), the size of `numFrames` and `debugLineHook`, as well
  as the offsets.
- **Builds.** `wren_test_aot_x64` builds on Linux too, linking
  `build/aot_x64/aot_tests.o`. `projects/make` (Linux) is regenerated, which
  also adds `wren_aot.c` and the debugger API test. They had been missing
  from the Linux build since milestones 1 and 2. `.travis.sh`, which the
  GitHub workflow runs, now runs the AOT suites and coverage for both
  backends on Linux, in Debug and Release.

### How it was tested

The development machine has no Linux toolchain, so testing was in three
parts. The first two ran on Windows:

1. **System V code on Windows.** The hidden target `--backend
   x64-sysv-test` emits exactly the System V function bodies, plus thunks
   at the two ABI edges: a Win64 entry thunk per function that moves the
   arguments into RDI/RSI/RDX and saves RSI/RDI, and one thunk per helper
   that moves System V arguments into Win64 registers and stack slots. The
   result links into `wren_test_aot_x64` on Windows (run the tool by hand
   into `build/aot_x64`, then build the project with
   `PreBuildEventUseInBuild=false`). It passes all 867 tests, and coverage
   matches the other backends, so the register assignment, spill slots,
   argument passing and stack alignment of the System V code are exercised
   by the whole suite.
2. **The ELF file.** A structural check, written for this, of the object
   for the whole test suite: headers and section layout, symbol order and
   binding, function sizes, that every text relocation is a PLT32 on the
   rel32 of a `call` to a helper, and a full decode of `.eh_frame`. It
   checks that each of the 2,608 FDEs covers its function and that the CFA
   at each prologue step matches the instruction bytes. It finds no errors.
3. **Linux itself** (Ubuntu 24.04, gcc 13.3, GNU ld, on a machine on the
   local network; see the results below).

The first Linux build found one problem, in the build rather than the code.
gmake checks that a source file exists before any pre-build step runs, so
the generated `build/aot_*/aot_tests*.c` failed with "No rule to make
target". premake's `makesettings` now adds rules that make those files (and
the x64 object, which is also a link dependency) depend on `prebuild`.

### Results (Windows 10, VS 2022)

- Win64 backend, after the refactor: 867/867, coverage unchanged.
- System V code via `x64-sysv-test`: 867/867, 2,525 functions attached, 0
  rejected, 18 intended fallbacks.
- C backend on the `64bit-no-nan-tagging` platform (which CI also builds):
  867/867, coverage unchanged.
- Linux, Release and Debug: 867/867 on the interpreter, the C backend
  (`_aot`, compiled by gcc) and the System V x64 backend (`_aot_x64`).
  Coverage for both backends is identical to Windows: 2,525 functions
  attached, 0 rejected, 18 intended fallbacks.
- Unwinding: a gdb backtrace from inside `wrenAotCall` passes through the
  native frame into `runInterpreter` and `main`, with the right arguments.
  Native code has no frame pointer, so gdb can only do this with the
  `.eh_frame` FDEs.
- GC stress on Linux: the plain interpreter fails 15 tests (Windows: 8).
  The x64 runner fails 141, but none of them because of native code: most
  are compile-error tests that never run any. The cause is an existing
  use-after-free in the VM under `WREN_DEBUG_GC_STRESS`, which shows or not
  depending on heap layout. The x64 runner's only difference before those
  crashes is growing one pointer array at registration. Adding that same
  `realloc` sequence to the plain interpreter's `main` makes it fail the
  same 141 tests, by name. A gdb watchpoint shows the GC blackening a
  "class" whose memory malloc has already reused for a string, during
  core-module bootstrap and module compilation. That bug belongs in the VM,
  not here.
- Speed on Linux, ms, best of 3 (interpreter / C via gcc / x64), on a
  noisy i7-6700HQ: `fib` 290 / 172 / 205, `string_equals` 290 / 175 / 172,
  `delta_blue` 186 / 148 / 175, `for` 111 / 69 / 72, `binary_trees` 303 /
  243 / 236, `map_numeric` 1381 / 1286 / 1281, `method_call` 148 / 161 /
  161. gcc's code beats the x64 backend on `fib` and `delta_blue` by more
  than MSVC's does. Keeping values in registers (milestone 5) is the
  obvious next step.
- The workflow runs `.travis.sh` on pushes and pull requests to `main`, or
  by hand (`workflow_dispatch`) on any branch. It has not run on GitHub yet.

## 15. Milestone 5: status

Milestone 5 is about speed. A profile came first. It was taken with a small
sampling profiler (it suspends the process and reads the instruction pointer
about 1000 times a second) on the x64 runner. On `fib`, the native function
itself took 44% of the time. The rest was call machinery: `wrenAotCall` 21%,
the interpreter loop picking up the new frame 12%, `wrenCallFunction` 11%
and `wrenAotReturn` 7.5%. `delta_blue` was much the same, at about 46% call
machinery. So the work went into calls first, then branches.

### What changed

- **Direct native-to-native calls.** When `wrenAotCall` pushes a frame for a
  block method or `Fn.call` whose function has native code, it now runs
  that code straight away on the C stack, instead of returning
  `WREN_AOT_FRAME` so the interpreter loop can enter it. A new status,
  `WREN_AOT_RETURN`, is what `wrenAotReturn` reports when a function returns
  into a caller on the same fiber. A direct caller treats it as "carry on":
  the callee has already put its result in the caller's slot. Every other
  status (`FRAME` after a fiber switch or the end of a fiber, `ERROR`,
  `SUSPEND`, `INTERPRET`) is passed down unchanged. Each native frame on the
  C stack returns it in turn until it reaches the interpreter loop, which
  reloads the fiber's top frame as before. Nothing about the frame or fiber
  state changes: native code still keeps everything in the fiber's frames,
  so the loop can take over at any point.
- **Depth limit.** Direct calls nest on the C stack, so they stop at
  `WREN_AOT_MAX_DIRECT_DEPTH` (128, `vm->aotDirectDepth`). Past that depth a
  call returns `WREN_AOT_FRAME` as before, and the loop enters the callee,
  which starts a fresh run of direct calls. The C stack therefore stays
  bounded however deep the Wren recursion goes.
  `test/language/method/deep_recursion.wren` recurses 50,000 deep through
  methods, `Fn.call` and constructors, then aborts a fiber from the bottom
  and catches it with `try`.
- **The block call path inline.** The common case of a block method call
  (frame and stack capacity already enough) is written out in
  `wrenAotCall`: no call to `wrenCallFunction`, and no second look at the
  frame. `wrenCallFunction` itself now checks the stack capacity before it
  calls `wrenEnsureStack`.
- **Comparison and branch fusion.** WIR marks a `Num` comparison
  (`<`, `<=`, `>`, `>=`, `==`, `!=`) whose result goes straight into a
  `JUMP_IF` (`fusedBranch`). When both operands are numbers, the backends
  branch on the comparison and never make the `Bool` value. Otherwise the
  slow path makes the call as before and then tests the result. `AND` and
  `OR` keep their operand as the expression's value, so they don't fuse.
  NaN is handled: the x64 code uses the unsigned condition codes from
  `ucomisd` and checks the parity flag for `==` and `!=`.
  `test/core/number/compare_in_branch.wren` covers every operator, both
  branch directions, NaN, constants and non-number operands.
- **Known numbers.** An operand that WIR knows is a `Num` constant
  (`knownNum`) skips its tag check, so `i < 10` checks one tag, not two.
- **Fresh calls first.** A native function's entry decides where to start
  from the frame's bytecode offset. It now tests offset 0 (a fresh call,
  by far the most common case) before the search over its resume points.
- **Stats.** `WrenAotStats` has a new counter, `directCalls`, printed by the
  test runner as `direct=`.

### Not done, and why

- **Slots in registers between resume points.** The design (section 9)
  planned this. The profile argues against doing it now. Slot loads and
  stores hit L1, and the hot functions in the benchmarks make a call every
  few instructions. A call is a resume point, and at a resume point every
  live value must be in the fiber's stack: the GC scans it, and the
  interpreter may take the frame over. So most register windows would be a
  handful of instructions long, and the time is in the calls, not the slot
  traffic. Where gcc beats the x64 backend (`delta_blue`, `method_call`),
  it does so by keeping loaded fields and receiver classes in registers
  across the fast paths. A register allocator would need a liveness pass in
  WIR and spill code at every resume point. It is still worth doing once
  calls are cheaper, but it is a milestone of its own.
- **Inline caches.** Wren finds a method by indexing the class's method
  table with the call's symbol, with no hashing or search. A cache would
  save one bounds check and one load per call, so it is not worth the code.
  The cost is in setting up the frame, which the direct-call path now cuts.

### Results

- Windows (VS 2022) and Linux (gcc 13.3): 869/869 in Release and Debug on
  the interpreter, the C backend and the x64 backend.
- `util/aot_coverage.py`, both backends, on both systems: 2,536 functions
  attached, 0 rejected, 18 intended fallbacks (the debugger test), 928,595
  native entries.
- `deep_recursion.wren` on the x64 runner: 161,465 native entries, 208,391
  direct calls, no fallbacks.
- GC stress (Windows): the interpreter and both AOT runners fail the same
  eight tests as before (class attributes, `deeply_nested_gc`,
  `many_reallocations`, `sample_count_multiple`). A few `test/api` tests
  fail on some runs and not others, in the plain interpreter too. That is
  the VM use-after-free from section 14, which branch `gc-stress-fix`
  fixes. Under stress the `wren_aot` tool itself hits that bug, so the AOT
  runners were linked against the output of a normal build.
- Speed on Linux, ms, best of 7 (interpreter / C via gcc / x64), on the
  same i7-6700HQ as section 14, with the machine idle:

  | benchmark       | interpreter | C (gcc) | x64  | x64 in M4 |
  |-----------------|------------:|--------:|-----:|----------:|
  | `fib`           |         235 |     105 |  115 |       205 |
  | `string_equals` |         208 |     139 |  149 |       172 |
  | `delta_blue`    |         145 |     106 |  119 |       175 |
  | `for`           |          99 |      67 |   69 |        72 |
  | `binary_trees`  |         261 |     195 |  198 |       236 |
  | `map_numeric`   |        1212 |    1115 | 1122 |      1281 |
  | `method_call`   |         116 |      84 |   99 |       161 |

  The section 14 figures came from a noisier run, so compare the x64
  column with the interpreter in the same row rather than with the old
  column. Measured that way, `fib` went from 1.4× to 2.0× the
  interpreter's speed, `delta_blue` from 1.1× to 1.2×, and `method_call`
  from slower than the interpreter (0.9×) to 1.2×.
- Speed on Windows, best of 7, during one run on a busy machine, so read
  these as ratios: interpreter / C / x64 `fib` 287 / 139 / 138, `delta_blue`
  231 / 166 / 167, `method_call` 186 / 111 / 134, `binary_trees` 348 / 273 /
  275, `string_equals` 264 / 191 / 167. In milestone 3, x64 was 1.6× the
  interpreter on `fib` and slightly slower than it on `method_call`. Now it
  is 2.1× on `fib` and 1.4× on `method_call`.
- On an idle Windows machine earlier in the milestone, steps toward these
  numbers were measured on `fib` (x64, ms): 144 before, 124 with direct
  calls, 109 with fusion and known numbers, and 86 with the block path
  inline. The interpreter took 245.

### Next

- Registers between resume points (see above), now that calls cost less.
- Primitive calls are still made through `wrenAotCall`. Calling the most
  common `Num`, `List` and `Map` primitives directly, with a check on the
  receiver's class, would cut that cost the same way.
- Milestone 6: aarch64.

## 16. Milestone 6: status

The AArch64 backend is in: `wren_aot --backend a64` writes A64 machine code
for Linux (AAPCS64) as an ELF object, from the same WIR as the other
backends, with nothing changed in the front half.

    wren_aot --backend a64 -o out --dir scripts   # out.o (code) + out.c (glue)

### What changed

- **`src/aot/wren_aot_a64.c`.** An encoder for the A64 instructions the code
  needs, and the lowering of every WIR op, following the x64 backend op for
  op. AArch64 has ten callee-saved registers to spare, so all eight pinned
  values stay in registers (X19-X26: vm, fiber, frame, stack, bytecode,
  constants, upvalues, fn) and nothing is spilled. The frame is 80 bytes:
  X29/X30 and the four pairs, saved with `STP` and restored with `LDP`.
  Helpers take at most six arguments, all in X0-X5. Notes on the encoding:
  - Constants that don't fit an instruction take one to four
    `MOVZ`/`MOVN`/`MOVK`. The object mask, QNAN and the sign bit are runs of
    ones, so `AND`/`EOR` take them as logical immediates.
  - Loads and stores use the scaled 12-bit form, the unscaled 9-bit form,
    or a register offset in X17, whichever fits. Slot, constant and field
    indexes of any size work.
  - `FCMP` sets the flags so that one condition per operator gives the C
    result, NaN included (`MI` for `<`, `LS` for `<=`, `GT`, `GE`, `EQ`,
    `NE`). Inverting the condition gives exactly the negation. So a fused
    compare-and-branch is one `FCMP` and one `B.cond`, where x64 needs
    parity checks for `==` and `!=`.
  - Falsy is one `EOR` with QNAN, then an unsigned compare: null and false
    are the only values that become 1 or 2.
  - Branches to bytecode labels are `B` (±128 MB), `B.cond` or `CBZ` (±1
    MB). A function too big for a conditional branch is refused and left
    to the interpreter. No function in the test suite comes close: the
    largest is 46 KB.
- **Unwind info.** One CIE per object (code alignment 4, return address in
  X30), and an FDE per function. As on x64, the shared epilogue in the
  middle of the function is bracketed by `DW_CFA_remember_state` /
  `DW_CFA_restore_state`, and each `LDP` in it restores its pair's rule.
- **ELF writer.** `aotWriteElf` takes the machine: `EM_AARCH64`, with
  `R_AARCH64_CALL26` for `BL` to helpers and `R_AARCH64_PREL32` in
  `.eh_frame`, which is `SHT_PROGBITS` here (`SHT_X86_64_UNWIND` is
  x86-64 only).
- **Shared layout.** The VM offsets and value encodings both machine
  backends rely on moved from `wren_aot_x64.c` to `wren_aot_layout.h`, and
  the glue's compile-time layout check to `wren_aot_layout.c`. Each backend
  now only supplies its platform test. The x64 object is byte for byte the
  same as milestone 5's; only the glue's platform `#if` changed.
- **Builds.** premake has a new option, `--aot-arch=x64|a64` (default x64).
  With `a64` it generates `wren_test_aot_a64` (Linux), whose pre-build step
  runs `wren_aot --backend a64` into `build/aot_a64`, and builds the `64bit`
  platform for ARM64 (no `-m64`). premake can't tell the host's
  architecture, so the checked-in projects stay x64, which is what CI runs.
- **Testing without AArch64 hardware.** `util/aot_cross_a64.sh` builds, on
  an x86-64 Linux machine with an AArch64 cross compiler and qemu-user, three
  static AArch64 runners: the interpreter (`_a64`), the C backend's output
  (`_aot_a64c`) and the a64 backend's code (`_aot_a64`). It also writes a
  wrapper in `bin/` for each, so `util/test.py` and `util/aot_coverage.py`
  run them under qemu unchanged.

### How it was tested

No AArch64 machine was available, so the AArch64 code ran under qemu-user
on the x86-64 Linux machine from section 14. The cross toolchain (clang 18
targeting aarch64-linux-gnu, GNU ld and glibc for AArch64) and
qemu-aarch64-static were unpacked from Ubuntu's packages into a user
directory. The tool itself runs on the host (Windows or Linux) and writes
the same object either way: the a64 object for the test suite is identical,
byte for byte, whether `wren_aot` runs on Windows or on Linux.

1. **Encoding.** The cross `objdump` disassembles all 4.5 MB of the test
   suite's code with no undefined or unallocated instructions.
2. **Unwind info.** `readelf -wF` decodes every FDE, and the rules match
   the prologue and epilogue instruction by instruction. A runner linked
   with `-Wl,--wrap=wrenAotReturn` calls `_Unwind_Backtrace` from inside a
   native call. The DWARF unwinder walks 27 nested native `fib` frames and
   `wrenAotCall` frames, the module's main function, `runInterpreter`,
   `main` and libc, down to `_start`, and ends with `_URC_END_OF_STACK`.
3. **The suites** under qemu, through `util/aot_cross_a64.sh`.

### Results

- a64 backend (`_aot_a64`), Release and Debug: 869/869.
- C backend compiled for AArch64 (`_aot_a64c`), Release and Debug: 869/869.
- Interpreter only (`_a64`), Release and Debug: 869/869. Under qemu,
  `many_reallocations` and `sample_count_multiple` take longer than the
  test runner's 5 seconds. They were run again with a 120-second limit and
  pass. The AOT runners are fast enough not to hit the limit.
- `util/aot_coverage.py` for both AArch64 runners: 2,536 functions
  attached, 0 rejected, 18 intended fallbacks, 928,595 native entries. This
  is exactly the x64 figure.
- Windows and Linux x64, after the refactor: 869/869 on all six suites. The
  AOT sources also compile with `WREN_NAN_TAGGING=0`, where both machine
  backends refuse every function.
- Speed under qemu, ms, best of 3 (interpreter / C via clang / a64), on an
  idle machine:

  | benchmark       | interpreter | C (clang) |  a64 |
  |-----------------|------------:|----------:|-----:|
  | `fib`           |        2422 |      1160 | 1182 |
  | `delta_blue`    |        1407 |      1330 | 1425 |
  | `method_call`   |        1175 |       997 | 1111 |
  | `binary_trees`  |        2186 |      1881 | 1740 |
  | `string_equals` |        2559 |      1751 | 1946 |
  | `for`           |        1217 |       781 |  854 |

  qemu translates each A64 instruction to x86-64 code, so these figures
  say little about real hardware. They do show the a64 code tracking
  clang's output from the C backend, as the x64 backend tracks MSVC and
  gcc. `delta_blue` gains nothing under emulation, where memory operations
  and calls cost more than they would on a real core. Real AArch64
  numbers wait for a machine to run them on.

### Not done

- GC stress on AArch64. The VM bug that GC stress hits (section 14) would
  make the comparison noisy, and nothing about how native code meets the GC
  differs from x64.
- A real AArch64 machine, and the `--aot-arch=a64` projects built natively
  on one. The generated makefile was read, not built.
- Other AArch64 platforms. macOS needs Mach-O output, and keeps X18 reserved,
  which the code never touches anyway. Windows on Arm needs ARM64 COFF and
  its own unwind format.
- CI. A GitHub runner could install `qemu-user` and an AArch64 cross
  compiler and run `util/aot_cross_a64.sh`. The workflow has not been run on
  GitHub at all yet, so this waits until it has.

## 17. Milestone 7: status

Milestone 7 is about speed again, this time in the calls that milestone 5
left alone. The profile (x64 runner, the same sampling profiler) showed
`wrenAotCall` at 38–42% of the samples on `delta_blue` and `method_call`,
`wrenAotReturn` at 6–7%, and on `delta_blue` about 10% in validating list
subscripts (`validateIndex`, `trunc` and friends). Many of those calls were
to methods that do almost nothing: plain getters and setters, `list[i]`,
`list.count` and the `iterate` / `iteratorValue` pair behind every `for`
loop.

### What changed

- **Getters and setters without a frame.** When the VM attaches a module,
  it classifies each function. A method whose whole body is
  `LOAD_FIELD_THIS f; RETURN` is a getter. One whose body is
  `LOAD_LOCAL_1; STORE_FIELD_THIS f; RETURN` is a setter. The kind is kept
  in `ObjFn.aotAccessor`. `wrenAotCall` does the field access for these
  in place, with no frame pushed. The field index is read from the
  method's bytecode at call time, not at attach time, because the VM
  shifts field indexes when a subclass inherits the method. While the
  debugger's line hook is on, accessors take the normal path, so the
  debugger still sees the method's line. This works the same whether the
  caller is native code or the interpreter handing off through
  `wrenAotCall`, so it helps every backend.
- **Quick paths for common primitives.** WIR marks calls to `[_]`,
  `[_]=(_)`, `count`, `iterate(_)` and `iteratorValue(_)` (`quickOp`).
  For these, native code first calls a small helper (`wrenAotQuick...`)
  that handles the common receivers directly:
  - Lists, for in-range whole-number indexes, negative ones included.
  - Maps, for subscripts with `Num` and `String` keys, and for `count`.
  - Ranges, for `iterate` and `iteratorValue`.

  A helper returns `UNDEFINED_VAL` when the case is not one it handles: a
  fraction, an index out of range, another key type, or another class
  (including a user class with its own `[_]`). Native code then makes the
  ordinary call, which also produces every error message. The helpers
  never push frames, allocate, or run Wren code, so the fast path needs no
  saved instruction pointer, stack sync or frame reload. The C backend
  emits the same check in C.
- **Return inline.** The backends now do the common case of `RETURN`
  themselves. If the frame is not the fiber's last and no open upvalue
  sits at or above the frame's first slot, they pop the frame, store the
  result and return `WREN_AOT_RETURN`. Anything else still goes through
  `wrenAotReturn`. The layout check in the generated glue now also covers
  `ObjFiber.openUpvalues` and the value of `WREN_AOT_RETURN`.
- **Stats.** `WrenAotStats` gains `accessorCalls` and `quickCalls`, printed
  by the test runner as `accessors=` and `quick=`. On `delta_blue`:
  2,307,400 accessor calls and 1,334,001 quick calls.

### How it was tested

New tests, run on every runner:

- `test/language/accessor/`: getters and setters on a base class and a
  subclass with inherited fields, an overriding getter that is not plain,
  chained setters, accessors in loops, and the same name on classes with
  different field layouts.
- `test/core/quick/`:
  - List subscripts: negative, out of range and fractional indexes, and
    the setter.
  - Map subscripts: keys of every value type, missing keys, and a key that
    is not a value type.
  - Range iteration: up, down, empty, inclusive and exclusive, and from a
    fraction.
  - The iterator protocol called by hand.
  - Other receivers that must take the normal path: strings, maps in a
    `for` loop, a user `Sequence`, and a user class with `[_]` and
    `count`.
- `test/api/debugger.wren`: a getter and a setter called with the line
  hook on show up as lines at the callee's depth, the same on all
  runners.

### Not done, and why

- **Slots in registers.** With accessors, primitives and returns cheaper,
  the profile is still dominated by calls. On `fib`, the native function
  takes 55% of the samples and `wrenAotCall` 40%. On `method_call`,
  `wrenAotCall` takes 51%. Register allocation would only speed up the
  native part, and only between calls, which in these functions are a few
  instructions apart (section 15). It stays deferred.
- **What is left in `wrenAotCall`.** Its samples spread over the whole
  function, with no hot spot: the class lookup, the method table check, the
  frame push, the depth counter and the indirect call. Making this cheaper
  means a different call sequence: native code that checks the receiver's
  class against the one it last saw and pushes the frame and calls the
  target itself. That needs writable per-call-site data in all three
  backends and both object formats, so it is a milestone of its own.

### Results

- Windows (VS 2022) and Linux (gcc 13.3), Release and Debug: 879/879 on
  the interpreter, the C backend and the x64 backend. AArch64 under qemu
  (Release): 879/879 on the interpreter, the C backend via clang and the
  a64 backend.
- `util/aot_coverage.py`, the same on every backend and system: 2,582
  functions attached, 0 rejected, 928,689 native entries, 27 intended
  fallbacks. That is the 18 from before plus 9 from the new debugger test,
  where the line hook is on.
- GC stress (Windows): the interpreter and both AOT runners fail the same
  eight tests as in section 15. The plain interpreter also failed one
  `test/api` test on one run. That is the VM bug that branch
  `gc-stress-fix` fixes.
- Speed on Windows, against the milestone 6 build. Each figure is the
  benchmark's own `elapsed` time in ms, best of 7, with old and new runs
  alternating. The machine was busy, so the interpreter row (code
  unchanged) shows the noise: it moved from 0.94× to 1.47×.

  | benchmark       | interpreter | C, M6 → M7 | x64, M6 → M7 | x64 gain |
  |-----------------|------------:|-----------:|-------------:|---------:|
  | `fib`           |         238 |    87 → 82 |      94 → 89 |    1.06× |
  | `delta_blue`    |         177 |   105 → 77 |     114 → 82 |    1.39× |
  | `method_call`   |         128 |    86 → 68 |      92 → 70 |    1.31× |
  | `binary_trees`  |         265 |  230 → 200 |    199 → 189 |    1.05× |
  | `for`           |         119 |    89 → 57 |      91 → 62 |    1.47× |
  | `map_numeric`   |        1151 |  1032 → 947 |   1025 → 947 |   1.08× |
  | `string_equals` |         215 |  125 → 157 |    127 → 117 |    1.09× |

  An earlier run on a quieter machine gave much the same: `delta_blue`
  1.36×, `method_call` 1.28× and `for` 1.76× on x64. `fib` and
  `binary_trees` gain little: `fib` makes no accessor or primitive calls,
  and `binary_trees` spends its time allocating and collecting. The C
  backend's `string_equals` result is noise. It makes no calls that this
  milestone changed.
- Linux timings were not taken. The shared Linux machine was running a
  kernel build at the time, at a load of about 10.

## 18. Milestone 8: status

Milestone 8 takes on what section 17 left: the generic dispatch in
`wrenAotCall`, still 40–50% of the samples on call-heavy benchmarks. Each
call site now remembers the receiver class it last saw, and native code
calls straight into the method when the class matches.

### What changed

- **Call site caches.** Every function with native code gets an array of
  `WrenAotCallCache` entries, one per `CODE_CALL_*` instruction, in
  `ObjFn.aotCache`. The array is allocated when the module attaches. An
  entry holds a class and the method closure it resolved to. Site numbers
  count call instructions in bytecode order, up to `CODE_END`, reachable or
  not. Both the tool (`WirInst.site`) and the VM
  (`wrenAotCountCallSites`) count that way, and the shape hash already
  guarantees they see the same bytecode. The cache lives with the VM's
  objects, not in the native code, so no backend needs writable data in its
  object file, and two VMs never share an entry.
- **What a hit does.** A hit needs three things: the line hook is off, the
  receiver is an object, and its class is the cached class.
  - A getter or setter reads or writes the field in place, as in
    milestone 7.
  - A block method with native code gets its frame pushed and its entry
    called directly, if the fiber has room for the frame and the stack and
    the direct call depth is under the limit.

  - A primitive is called directly.

  Everything else is a miss. A miss calls `wrenAotCallFill`, which looks
  the method up once, records it if it is one a hit can run, and calls it. A cache holds one class: a
  site that sees several classes in turn just refills on each change.
  Receivers that are not objects (`Num`, `Bool`, `null`) always miss.
  Their common operators have fast paths of their own.
- **Per backend.**
  - The C backend's `WREN_AOT_CALL_CACHED` uses `wrenAotCallCached`, a
    static inline function in `wren_aot.h`, so the C compiler inlines the
    whole hit path.
  - The x64 and a64 backends emit the hit path as machine code, ahead of a
    call to `wrenAotCallSite`, the out-of-line version used on a miss: the
    class check, the accessors, the frame push, and an indirect call to the
    callee's entry.
  - Under the System V test target on Windows, entries are Win64 thunks,
    so that target always calls the helper.
  - `super` calls still go through `wrenAotCall`, since their class is
    fixed.
  - Calls to `Num` operators (`==`, `+`, `<` and the rest) don't use the
    cache. Their receivers are nearly always numbers, which have a fast
    path of their own, or core objects such as strings. There the check
    only cost time: `string_equals` ran at 0.7× milestone 7 until these
    sites went back to calling `wrenAotCall`.
- **The GC.** `blackenFn` marks the classes and closures in a function's
  caches. A cached class therefore stays alive as long as the function
  does, and its address can never be reused for a new class that would
  match a stale entry. The arrays come straight from the host's allocator,
  so attaching can't start a collection while the new functions are not
  yet rooted. The GC still counts them as the function's memory, and they
  are freed with it.
- **Layout check.** The generated glue now also checks the offsets the hit
  path reads (`ObjFn.aotCache`, `aot`, `aotAccessor`, `maxSlots`,
  `Obj.classObj`, the fiber's stack and frame capacities,
  `WrenVM.aotDirectDepth` and the stats counter) and
  `WREN_AOT_MAX_DIRECT_DEPTH`.
- **Stats.** `WrenAotStats.cachedCalls` counts hits, printed by the test
  runner as `cached=`. On `delta_blue`, 4,250,615 of its calls hit.

### How the design was chosen

Measured on the C backend first, on Windows, against milestone 7:
- The cache with the hit path inline: 6–14% faster on `fib`,
  `delta_blue`, `method_call` and `binary_trees`.
- The same hit path as one out-of-line function, which is what calling it
  from machine code would cost: about half the gain (4–7%).
- So the machine backends emit the hit path inline. On x64, adding the
  accessors to the inline path took `delta_blue` from 1.06× to 1.19× over
  milestone 7, since most of its calls are getters.

Benchmarks that call primitives showed what a miss costs. At first, a miss
checked the cache twice and looked the method up twice. That made
`string_equals` 0.7× and `for` 0.9× milestone 7. Three changes fixed it:
- one lookup per miss, with the dispatch forced inline;
- primitives in the cache, so `list.add` hits too;
- no cache at `Num` operator sites.

After those, no benchmark is slower than milestone 7.

**Large functions on AArch64.** The inline hit path makes code bigger. The
top-level function of `test/language/method/many_methods.wren` grew past
the 1 MB reach of A64 conditional branches, and the a64 backend refused
it. Two kinds of branch can be that far away: those to the shared exits at
the start of the function, and the entry dispatch's branches to resume
points. When the target is out of range, they now branch over an
unconditional `B`, which reaches 128 MB. Only re-entries and far functions
pay for the extra branch.

### How it was tested

- `test/language/call_cache/new_class_each_time.wren`: one set of call
  sites meets a newly defined class on every iteration (classes defined
  inside a method), with `System.gc()` between.
- `test/language/call_cache/primitives.wren`: a cached primitive that
  switches fibers (`fiber.call()`, 100 times at one site), one that fails
  after succeeding at the same site, and sites that alternate between a
  primitive and a method with native code.
- `test/language/call_cache/polymorphic.wren`:
  - one site sees eight receivers in turn: a base class, a subclass that
    overrides a plain getter with a method, a subclass that inherits it,
    and an unrelated class with the same names
  - static methods through metaclasses
  - non-object and core receivers
  - a site that ends with a receiver lacking the method
- The existing tests already cover the rest: the debugger test (calls with
  the line hook on), `deep_recursion.wren` (stack and frame growth, and the
  depth limit, on cached calls), and the accessor tests from section 17.

### Results

- Windows (VS 2022): 882/882 in Release and Debug on the interpreter, the
  C backend and the x64 backend. Linux (gcc 13.3), Release: the same three,
  882/882. AArch64 under qemu, Release: the C backend via clang and the a64
  backend, 882/882.
- `util/aot_coverage.py`, the same on every backend and system: 2,624
  functions attached, 0 rejected, 928,988 native entries, 27 intended
  fallbacks.
- GC stress (Windows): the same 8 known failures on every runner, plus
  crashes in a few `test/api` tests on some runs. The plain interpreter
  crashes in them too. 30 runs each of `call_wren_call_root`, `new_vm` and
  `reset_stack_after_call_abort`:

  | runner      | `call_wren_call_root` | `new_vm` | `reset_stack_after_call_abort` |
  |-------------|----------------------:|---------:|-------------------------------:|
  | interpreter |                    11 |        1 |                              1 |
  | C backend   |                    17 |        2 |                              2 |
  | x64         |                    27 |        1 |                              1 |

  On a throwaway copy with branch `gc-stress-fix` applied, every one of
  those runs passed on every runner (0/30 each). Only the four known
  stress timeouts were left. The crashes are the VM bug that branch fixes,
  not the caches. The call cache tests passed every one of 30 stress runs
  on each runner.
- Speed against milestone 7. Each figure is the benchmark's own `elapsed`
  time, best of 7, with old and new runs alternating. The interpreter
  column shows the noise, because its code did not change.

  | benchmark       | Linux x64 | Linux C (gcc) | Windows x64 | Windows C (MSVC) | interpreter |
  |-----------------|----------:|--------------:|------------:|-----------------:|------------:|
  | `fib`           |     1.31× |         1.20× |       1.21× |            1.07× |  0.99–1.00× |
  | `delta_blue`    |     1.30× |         1.23× |       1.29× |            1.11× |  0.99–1.03× |
  | `method_call`   |     1.18× |         1.11× |       1.23× |            1.08× |  1.01×      |
  | `binary_trees`  |     1.01× |         1.08× |       1.09× |            1.04× |  1.00×      |
  | `for`           |     1.07× |         1.07× |       1.06× |            1.03× |  1.02–1.18× |
  | `map_numeric`   |     1.02× |         1.01× |       1.01× |            0.99× |  0.99–1.01× |
  | `string_equals` |     1.01× |         0.97× |       0.99× |            1.01× |  0.99–1.16× |

  Against the C backend in absolute time: on Windows, the x64 backend is
  now faster than MSVC's output on every benchmark here except
  `string_equals`, where they are level. For example,
  `fib` 60 against 68 ms and `delta_blue` 59 against 63 ms. On Linux it
  beats gcc on `delta_blue` (66 against 68 ms), is level on `fib` (81
  against 80 ms), and trails slightly on `method_call` (64 against
  62 ms). `binary_trees` moves a lot from run to run, because the
  collector dominates it. The x64 backend took 152–177 ms across runs,
  against 155 ms for gcc. Section 19 has an idle-machine run of every
  benchmark.

## 19. Speed so far

One run on the Linux machine (i7-6700HQ, gcc 13.3), idle. It covers every
benchmark in `test/benchmark` and every milestone with an x64 backend on
Linux. Old and new runners alternated, and each figure is the best of 5
runs of the benchmark's own `elapsed` time. The figures are speed-ups over
the interpreter (the M8 tree's `wren_test`, unchanged by the AOT work).

| benchmark            | interpreter | C (gcc), M8 | x64 M4 | x64 M5 | x64 M6 | x64 M7 | x64 M8 |
|----------------------|------------:|------------:|-------:|-------:|-------:|-------:|-------:|
| `fib`                |      253 ms |       3.14× |  1.42× |  2.19× |  2.22× |  2.44× |  3.29× |
| `delta_blue`         |      160 ms |       2.36× |  1.00× |  1.39× |  1.25× |  1.89× |  2.24× |
| `method_call`        |      122 ms |       1.95× |  0.82× |  1.25× |  1.21× |  1.61× |  1.94× |
| `binary_trees`       |      252 ms |       1.62× |  1.10× |  1.35× |  1.45× |  1.43× |  1.65× |
| `for`                |       92 ms |       2.36× |  1.29× |  1.34× |  1.39× |  2.18× |  2.43× |
| `string_equals`      |      227 ms |       1.60× |  1.52× |  1.50× |  1.51× |  1.56× |  1.63× |
| `api_foreign_method` |      363 ms |       1.84× |  1.87× |  1.81× |  1.80× |  1.99× |  1.80× |
| `map_numeric`        |     1211 ms |       1.17× |  1.09× |  1.08× |  1.08× |  1.16× |  1.19× |
| `map_string`         |      110 ms |       1.17× |  1.06× |  1.08× |  1.08× |  1.10× |  1.17× |
| `fibers`             |       51 ms |       1.13× |  1.05× |  1.06× |  1.07× |  1.08× |  1.13× |
| `binary_trees_gc`    |     1098 ms |       1.06× |  1.00× |  1.06× |  0.99× |  1.01× |  1.07× |
| `api_call`           |       60 ms |       0.99× |  0.98× |  0.97× |  0.98× |  0.93× |  1.02× |
| geometric mean, all 12 |           |       1.59× |  1.16× |  1.30× |  1.29× |  1.46× |  1.60× |
| geometric mean, first 6 |          |       2.11× |  1.17× |  1.48× |  1.47× |  1.82× |  2.13× |

What it shows:

- Code that spends its time in Wren runs 2–3.3× as fast: method calls,
  field access, arithmetic and loops. Each speed milestone added to that:
  - milestone 5: direct calls and fused branches;
  - milestone 7: accessors, quick primitive paths and inline return;
  - milestone 8: call site caches.

  Milestone 6 (AArch64) was not about speed and changed nothing here.
- Code that spends its time in the C runtime gains little or nothing:
  - the collector (`binary_trees_gc`);
  - hashing (`map_numeric`, `map_string`);
  - fiber switches (`fibers`);
  - the embedding API (`api_call`).

  Native code removes the cost of interpreting bytecode, and those
  benchmarks barely pay it.
- The x64 backend now matches gcc's -O2 output from the C backend
  (geometric mean 1.60× against 1.59×), and it compiles the test suite in
  about a second rather than minutes. In milestone 4 it was at 1.16×.
- Further gains on numeric code would need values the compiler knows to
  be numbers kept unboxed in registers across calls. That is a large
  change to WIR and to every backend, and the rest of these benchmarks
  would not benefit.

## 20. Milestone 9 plan: type specialization

### Why

Milestones 1 to 8 built a baseline compiler: each bytecode becomes the machine
code that does the same work, minus decoding and dispatch. Every value is
still a tagged `Value` in a fiber stack slot, every operator checks its
operands, and every call looks up and pushes a frame. That caps the gain at
about 2 to 3× (section 19), and sections 15 and 17 explain why registers
alone don't help: calls are a few instructions apart, and at each call every
value must be back in its slot.

A ceiling test on 26 December 2026 measured what knowing types would give.
The C backend's output for four benchmarks was specialized by hand into the
code a type-aware compiler would emit, behind the same kind of guards
(receiver class, method identity, value types). Same VM and runner; best of
5 on the idle Linux machine; speed-up over the interpreter:

| benchmark      | x64 M8 | specialized, gcc -O1 -fno-inline | specialized, gcc -O2 |
|----------------|-------:|---------------------------------:|---------------------:|
| `fib`          |  3.2×  |  20×  |  49×  |
| `for`          |  2.4×  |  6.8× |  9.5× |
| `method_call`  |  1.9×  |  8.9× |  37×  |
| `binary_trees` |  1.7×  |  2.8× |  3.0× |
| geometric mean |  2.2×  |  7.7× |  ~15× |

The -O1/no-inline column stands for "types, no optimizer", the -O2 one for an
optimizing backend. These are ceilings: written with full knowledge, on
benchmarks that suit specialization, with only the happy path exercised.
`binary_trees` shows the limit: allocation and collection don't get faster.
The point is that types, not registers on their own, break the call-bound
pattern: once a call is gone (inlined, or a direct call to a variant that
takes unboxed arguments), the values around it can stay in registers.

### Goal

- The compute-heavy six of section 19 (`fib`, `delta_blue`, `method_call`,
  `binary_trees`, `for`, `string_equals`) at a geometric mean of **4× or
  better** on the C backend, against 2.1× now, and x64 within 25% of C.
- No benchmark slower than M8 by more than noise.
- Everything that holds today still holds: the full suite on the
  interpreter, C, x64 and a64 runners, GC stress, debugger hooks, coverage
  with no fallbacks, and the fallback to bytecode on unsupported platforms.

### Ground rules

1. **Slots stay the truth at every handover point.** A resume point, a call
   that can't be proved not to switch fibers or frames, an allocation (the
   GC scans the stack), and anything that returns `INTERPRET` write every
   live value back to its slot, boxed. Unboxed values and registers are a
   cache between those points. This is what keeps the GC, the debugger
   (section 7) and the interpreter handover correct with no new runtime
   machinery.
2. **Entering at a resume point re-checks guesses, not proofs.** When native
   code is entered through the IP switch, the interpreter may have run the
   frame. Proven facts still hold, because the interpreter runs the same
   bytecode with the same meaning (corrected in 9a; the first version of this
   plan re-checked everything). Guessed facts (rule 3) are re-checked on
   entry, with a jump to the generic path if one fails. A callee can only
   write slots at or above its base, and the debugger only reads (checked:
   neither the API nor ImWren writes frames).
3. **Every speculation has a guard and a generic path.** Facts that come from
   code (a constant, the result of a Num operator, a passed guard) are
   proofs. Facts about parameters, fields, module variables and call targets
   are guesses and need a guard. When a guard fails, the code continues in
   the existing generic code at the same point, with slots written back.
   It never fails, it just gets slower. Wren can't change a class after it
   is defined, so a guard on "method `m` of class `C` is compiled function
   `f`" stays true once true.
4. **Captured locals are memory.** A local that a closure in the function
   captures can be written through its upvalue by any call, so it is never
   cached, and it gets no facts across a call. The `CLOSURE` upvalue
   descriptors say which slots those are.
5. **Operands still come from the bytecode at run time** (symbols, module
   variable and field indices), as now, so attach and the shape hash don't
   change.

### Work, in order

Each stage lands as its own commit with tests and numbers, C backend first
(gcc's optimizer comes free and the output is easy to read), then x64 and
a64.

**9a. Type analysis in WIR.** A new pass (`wren_aot_types.c`): a forward
dataflow over the WIR control flow, one lattice value per slot: unknown,
Num, Bool, Null, or object of a known class (guessed). Sources: constants,
Num operator results, comparisons (Bool), `null/true/false`, passed guards,
and loop counters. Joins at labels; facts are killed at handover points per
rule 2 and on stores into captured slots per rule 4. Output: a fact table per
instruction, and per slot whether it can live unboxed between handover
points. Test: a `--dump-types` flag, checked against hand-written
expectations for a set of small functions. No code changes yet.

**9b. Unboxed Num values in the C backend.** Slots proved Num between
handover points become `double` locals. The existing Num fast paths drop
their operand checks where the facts prove them, results stay unboxed, and
boxing happens only at handover points. Fused compare-and-branch works on
doubles. Expected gain: modest on its own (mainly `for` and numeric loops),
but it is the base for the rest.

**9c. Counted loops.** Recognise the `for (x in seq)` shape (`iterate`,
`JUMP_IF`, `iteratorValue`) when `seq` is a `Range` (guarded at loop entry)
and turn it into a counted loop on a double, writing the iterator slot back
at handover points. Lists too: an index loop with a bounds check per
iteration, since the body may change the list. Target: `for` from 2.4× to
6× or better.

**9d. Function variants with unboxed arguments, and direct calls.** For a
function whose parameters are used as Nums, emit a second entry that takes
and returns unboxed doubles where the analysis allows. A call site whose
target is guarded (call cache class plus method identity, as in milestone 8)
and has such a variant calls it directly: no frame push, no boxing, no
lookup. Return types are inferred over the module's call graph, to a fixed
point. Recursion depth is checked against a limit; past it, the generic
call path takes over, which grows the fiber stack as the interpreter does.
This variant runs with no Wren frame of its own, so it is only used for
functions that can't reach a handover point: no allocation, no calls except
to other such variants and to pure primitives. Target: `fib` 15× or better
on C.

**9e. Guarded inlining.** At a call site where the module defines the method
in one class (or two, with two guards), and its body is small, has no loops
and doesn't recurse, inline the body behind the class and method guard,
with field access on the known receiver. Super calls inline the same way.
Getters and setters already skip the frame (milestone 7); this extends that
to small methods like `activate` in `method_call`. Targets: `method_call`
and `delta_blue`.

**9f. x64 and a64.** Port 9b to 9e to the machine backends: doubles in XMM
and D registers, with a small allocator (linear scan over the live ranges
between handover points; spill slots in the native frame), boxing at handover
points, the variant calling convention, and inlined bodies. The C output
stays the reference for every test.

**Later, not in this milestone.** Profile-guided guesses (record classes per
call site and argument types per function at run time, feed them back to
`wren_aot`), escape analysis to avoid allocations, and an LLVM IR backend to
get an optimizer once the IR is typed (the -O1 vs -O2 gap in the ceiling
test is that optimizer).

### Testing

- Everything from milestones 1 to 8, on every backend, at every stage.
- New tests aimed at the guards, each checked against the interpreter:
  a value changing type mid-loop; a subclass receiver at an inlined site; a
  second class appearing at a monomorphic site; a captured local written by
  a closure inside a specialized loop; `Fiber.yield` and fiber switches
  inside specialized loops; an error thrown from inside an inlined body (the
  stack trace must show the same lines); the debugger line hook turned on
  inside a specialized loop; deep recursion through a variant past the
  depth limit; GC stress during a counted loop that allocates.
- `--dump-types` expectations for the analysis.
- Coverage counts gain specialized entries, guard failures and variant
  calls, so a test can check that the fast path actually ran.
- Speed: the section 19 table, plus the ceiling-test variants as targets,
  on the idle Linux machine.

### Risks

- **Size.** This is the largest change since milestone 1: a new analysis,
  typed WIR, and changes to all three backends. Stages 9a to 9c are useful on
  their own; if 9d or 9e turn out not to pay, they can stop there.
- **Code size.** Variants and inlining add code. Gauntlet's 45 modules
  already double the binary (13.5 to 29.8 MB). Inlining needs a size budget.
- **Correctness of the handover rules.** Rules 1 and 2 are what keep the
  debugger, GC and interpreter correct, and their failures are silent. The
  guard tests above and GC stress runs at every stage are the defence.
- **Gains on real code.** The ceiling test used ideal benchmarks. Glue code
  that mostly calls the host (Gauntlet) won't move. The gains are for code
  that computes in Wren.


## 21. Milestone 9a: status

The type analysis is in, with a way to see its results and two ways to test
them. Generated code doesn't use it yet; that is 9b.

### What changed

- `src/aot/wren_aot_types.c` (new, ~450 lines): `wirInferTypes()`, a forward
  dataflow over WIR. Each live slot gets a set of kinds: Num, true, false,
  null, String, Range, other object. All facts are proofs:
  - constants (Nums and Strings, and the null and Bool constants that class
    attributes store);
  - `null`, `true`, `false`;
  - results of core methods, from a table by receiver kind and method name.
    Num, Bool, Null, String and Range can't be subclassed or reopened, so
    the method is always the core one. A Num receiver alone fixes the result
    of an operator: with a wrong argument it raises an error instead of
    returning. `Range.iteratorValue(_)` returns its argument unchanged;
  - branches: the falsy side of a jump knows the value is false or null, the
    other side knows it isn't.

  A slot's facts follow copies: the analysis records which slot a temporary
  was copied from, so a branch on the temporary also narrows the local
  (this is what proves the loop variable of `for (i in a..b)` is a Num).
  Everything else is unknown: parameters, fields, module variables,
  upvalues, the results of calls the table doesn't cover, and `super` calls.
  A slot that a closure created in the function captures becomes unknown at
  every call, since the closure may write it.
- `wren_aot --dump-types`: one line per instruction with the kinds of its
  live slots, by local name where the debug info has one (hidden locals as
  `$seq`, `$iter`).
- `wren_aot --check-types` (C backend, for testing): before each
  instruction where a fact can first differ from the one checked before (a
  label or resume point, a slot just written, a changed kind), the
  generated code checks the slot's kind with `WREN_AOT_CHECK_KIND` and
  aborts with the function, offset and kinds if the analysis was wrong.
  Functions over 4,000 instructions (only in `test/limit`) are left
  unchecked: the checks make them too big for MSVC.
- `test/aot/types/` (new): three tests with `// types:` comments stating
  what must be proven before a line runs, and `util/aot_types.py`, which
  checks them against `--dump-types`. They also run as normal tests on
  every runner.

### What the analysis proves

On the benchmarks, the facts 9b and 9c need are there: inside
`for (i in 0...n)` the loop variable and the hidden iterator are Nums and
the sequence is a Range on every iteration; `sum = sum + i` with `sum`
starting at 0 keeps `sum` a Num around the loop; comparisons are Bools.
What it can't prove, by design: parameters (`n` in `fib`), fields (`_count`
in `method_call`) and list elements. Those need the guards of 9b to 9e.

### How it was tested

- `util/aot_types.py`: 49 checks, all pass (Windows and Linux).
- `--check-types` over the whole suite on the C backend: 17,743 checks in
  the generated code; all 885 tests pass on Windows (MSVC) and Linux (gcc),
  and every benchmark runs clean. The first run found a real bug: class
  attributes put `null` and Bools in the constant table, which the analysis
  had classed as "other object". Five attribute tests aborted; fixed.
- The same run also found that functions with 256 locals overflowed the
  analysis's fixed-size buffers; they are now sized per function.
- Normal builds, unchanged behaviour: 885 of 885 on the interpreter, C and
  x64 runners, Windows Release and Debug and Linux Release. Coverage is as
  before plus the new tests: 2,641 functions attached, none rejected, 27
  interpreter fallbacks.
- AArch64 (cross-built, run under qemu): 885 of 885 on the C and a64
  runners.

### Next

9b: slots proven Num between handover points become unboxed doubles in the
C backend, the Num fast paths drop the checks the facts prove, and values
are boxed only where native code can hand over.


## 22. Milestone 9b: status

The C backend keeps proven Nums in C doubles. Unboxing is on by default;
`wren_aot --no-unbox` gives the 9a code, for comparing.

### What changed

- `wren_aot_c.c` now runs the type analysis on every function it compiles
  (up to 4,000 instructions, as for the checks) and tracks, while it writes
  the code, which copy of each slot is current: the boxed value in `S[n]`,
  the double `Nn`, or both.
- A slot is unboxed before an instruction when the analysis proves it a Num
  there and no closure captures it. Before each instruction, an unboxed slot
  has its double current and every other live slot has `S` current. The
  conversions go on the edges: before a `goto`, or between two
  instructions. At labels and resume points nothing more than that is
  assumed, so every edge into one agrees.
- Entering at a resume point through the IP switch loads the doubles from
  `S`. The facts are proofs, so the slots hold Nums whoever ran the frame
  (ground rule 2).
- Before anything that can hand over (a call that isn't done inline, an
  allocation, `INTERPRET`, class and import helpers) every live slot is
  boxed (ground rule 1). A call only changes slots from its base up, so the
  doubles below it stay current after the call.
- Num operators: operands the analysis proves are Nums aren't tested, and
  when all are, the call and its slow path are gone: `a + b` is one line of
  C on doubles. Results go to the double when the next instruction wants
  one. Fused compare-and-branch works on doubles too. Num constants become
  C literals, so the C compiler can fold them.
- Jumps on a value the analysis proves is never falsy (a Num, a non-null
  object) or always falsy lose their test.
- `--check-types` still works with unboxing: it checks slots whose boxed
  copy is current, and checks every slot as it is unboxed.

For a loop on locals the result is the C a person would write:

```c
L6:;
  N3 = N2;
  N4 = 1000.0;
  {
  double x = N3, y = N4;
  if (!(x < y)) goto L43;
  goto L16;
  }
  ...
L16:;
  N3 = N1; N4 = N2; N5 = 2.0;
  { double x = N4, y = N5; N4 = x * y; }
  { double x = N3, y = N4; N3 = x + y; }
  N1 = N3;
  ...
  goto L6;
```

### How it was tested

- New tests in `test/aot/unbox/`: a local that changes from Num to String
  mid-loop, a counter a closure writes while the loop runs, a fiber that
  yields from inside a loop on Nums (it re-enters through the IP switch and
  reloads its doubles), a runtime error after values were unboxed, and Num
  operators with one proven operand and one unknown.
- The whole suite, 890 tests with the new ones, passes on the interpreter,
  C and x64 runners: Windows Release and Debug, Linux Release.
- AArch64 (cross-built, run under qemu): 890 of 890 on the C and a64
  runners.
- `--check-types` with unboxing: 12,833 checks; 890 of 890 pass and every
  benchmark runs clean.
- GC stress (Windows): all three runners fail the same nine tests, the
  eight known ones plus `call_wren_call_root`, which is the VM bug that
  branch `gc-stress-fix` fixes. Every unboxing test passes under stress.
- `util/aot_types.py`: 49 of 49; coverage unchanged (2,641 functions
  attached, none rejected, 27 fallbacks). 1,146 functions in the test build
  use doubles.

### Speed

Idle Linux machine, best of 5, each benchmark's own `elapsed` in ms:

| benchmark       | interpreter | C, 9a | C, 9b | x64 |
|-----------------|------------:|------:|------:|----:|
| `fib`           |         243 |    73 |    68 |  74 |
| `delta_blue`    |         143 |    64 |    66 |  64 |
| `method_call`   |         122 |    63 |    63 |  64 |
| `binary_trees`  |         248 |   155 |   157 | 153 |
| `for`           |          99 |    39 |    41 |  36 |
| `string_equals` |         241 |   142 |   140 | 138 |
| `map_numeric`   |        1192 |  1011 |  1018 |1023 |
| `map_string`    |         109 |    93 |    93 |  92 |

No change beyond noise, as the plan expected. The benchmarks keep their hot
values in places the analysis can't prove: parameters (`n` in `fib`),
fields (`method_call`, `delta_blue`), module variables (`sum` in `for`) and
list elements. Where values are proven, the gain is there: a 20-million
iteration `while` loop on locals (`total = total + (i % 7) * 3 - 1`) takes
1,820 ms interpreted, 311 ms in the 9a code and 195 ms with unboxing, 1.6×
over 9a and 9.3× over the interpreter.

### Next

9c, counted loops: the `for (x in range)` shape becomes a loop on a double,
which also gives the loop variable to 9b. Then 9d (unboxed-argument variants
with direct calls), which is what `fib` needs, since its hot value is a
parameter.


## 23. Milestone 9d, first step: unboxed variants of self-recursive functions

This is the go/no-go test for milestone 9: 9a and 9b moved no benchmark, so
9d went next (ahead of 9c) with a bar of `fib` at 10× the interpreter or
better on the C backend. It reached 20×.

### What it does

`wren_aot_variant.c` looks for functions whose whole body is arithmetic on
their parameters and calls to themselves:

- Only constants that are Nums, moves, jumps, Num operators (a comparison
  only when it feeds a branch directly), calls on `this` with the
  function's own arity, and returns.
- Analysed under guesses: the parameters are Nums, and every self call
  returns a Num. `wirInferTypesAssuming` runs the 9a analysis with those
  guesses. If every value the body uses is then a Num and every return is a
  Num, the guesses are consistent (the return guess holds by induction on the
  recursion depth).
- Which slots hold `this` comes from a small dataflow of its own, so a call
  is a self call only if its receiver is `this` on every path, and only if
  it calls the function's own name (signature). The first version took any
  call on `this` with the right arity; a real game showed that matches
  forwarding methods like `toast_(text) { toast(text) }`, whose guard could
  only fail.

Such a function gets a second C function, `<name>_v(double, ..., int depth,
bool* bail)`, in which every slot is a double, `this` has no representation,
and a self call is a C call. `fib` comes out as the function written by hand
for the ceiling test.

The generic entry, at offset 0, guards it:

```c
case 0:
  if (!f_off && IS_NUM(S[1]) &&
      wrenAotIsSelfMethod(vm, S[0], WREN_AOT_U16(21), fn))
  {
    bool bail_ = false;
    double result_ = f_v(AS_NUM(S[1]), 0, &bail_);
    if (!bail_) { vm->aotStats.variantCalls++; WREN_AOT_RETURN_VALUE(NUM_VAL(result_)); }
    f_off = true;
  }
  goto L0;
```

- `wrenAotIsSelfMethod` checks that the method the body calls on `this` is,
  in the receiver's class, this very function. One check per method name,
  read from the bytecode as always. A subclass that overrides the method
  fails it, so its calls take the generic path. Classes can't change once
  defined and `this` is the same all the way down the recursion, so one
  check at the top covers every call inside.
- The body has no side effects, no allocation and no other calls, so it
  can't reach a handover point: no GC, no fiber switch, no debugger stop
  (the line hook check at the entry still sends the frame to the
  interpreter), no error (Num operators on Nums don't fail).
- Past `WREN_AOT_VARIANT_MAX_DEPTH` (500) nested calls the variant gives up,
  and the generic code runs the call from the start. That is safe because
  the body has no side effects. The function's variant is then switched off
  for good (a static flag in the generated code), so deep recursion doesn't
  try the variant again at every level. 2,000 overflowed the 1 MB Windows
  stack in Debug builds, where frames are much larger.
- `WrenAotStats.variantCalls` counts calls a variant did (at the top level),
  and `WREN_AOT_STATS=1` prints it.
- `wren_aot --no-variants` turns it off; `--verbose` says for each function
  why it has no variant.

C backend only for now; x64 and a64 come with 9f.

### How it was tested

- New tests in `test/aot/variant/`: recursion past the depth limit (50,000
  deep), arguments that aren't Nums (Strings, which then take the generic
  path), a recursive method that a subclass overrides (the variant must not
  run for the subclass receiver; the expected value tells the two apart),
  and block functions with numeric bodies. `WREN_AOT_STATS` shows the
  variant ran exactly where it should: once in `deep` (then the deep call
  switched it off), for the base receiver only in `override`, and for the
  Num calls only in `guard` and `fn`.
- 894 of 894 on the interpreter, C and x64 runners: Windows Release and
  Debug, Linux Release. 51 functions in the test build get a variant.
- GC stress (Windows): the same nine known failures on all three runners.
- AArch64 (cross-built, run under qemu): 894 of 894 on the C and a64
  runners.
- `util/aot_types.py`: 49 of 49; coverage unchanged (0 rejected, 27
  fallbacks).

### Speed

Idle Linux machine, best of 5, ms:

| benchmark       | interpreter | C, 9b | C, 9d | x64 |
|-----------------|------------:|------:|------:|----:|
| `fib`           |         266 |    73 |    13 |  83 |
| `delta_blue`    |         168 |    76 |    67 |  71 |
| `method_call`   |         120 |    65 |    65 |  65 |
| `binary_trees`  |         284 |   172 |   175 | 152 |
| `for`           |          97 |    41 |    38 |  41 |
| `string_equals` |         241 |   147 |   153 | 143 |

`fib` is 20× the interpreter, against 3.7× in 9b, and close to the ceiling
test's 20× for "types, no optimizer". The compute-six geometric mean on C
goes from about 2.1× to 2.9×; the goal is 4×. The others don't change: none
of their hot functions is pure arithmetic. What they need:

- `method_call` and `delta_blue`: small methods on fields, called through
  `this` or another object. That is 9e, guarded inlining, plus field reads
  under a class guard.
- `binary_trees`: allocation; the ceiling test only reached 3×.
- `for` and `string_equals`: the loop shape (9c) and core primitives.

A real game workload (a 3D game on the Gauntlet engine) as the check:
its 45 modules through the C backend (2,497 functions, all attached), 8 of
them with a variant (`lerp`, `min`, `max`, `radians`, `degrees`, `mod` in its math
module, and two small helpers). The game's own `--bench 10` flythrough,
best of 3 alternating runs, "Scripts" ms per frame, interpreter vs C:
scene 1: 0.74 vs 0.79, scene 2: 0.89 vs 0.92, scene 3: 0.84 vs 1.08,
scene 4: 0.95 vs 0.88. Run-to-run spread is 0.1 to 0.6 ms, so there is no
measurable change, as on 26 December with the x64 backend: Wren's own work
is about 0.14 ms of a frame, and the rest is calls into the engine.


## 24. Milestone 9e, first step: guarded inlining with frames made on demand

### What it does

At a call site that goes through the call cache, when the module defines a
small method with the called name, the C backend writes that method's body
inline, behind a guard on what the cache holds:

```c
WrenAotCallCache* ic_ = &fn->aotCache[site];
if (IS_OBJ(S[b]) && AS_OBJ(S[b])->classObj == ic_->classObj &&
    ic_->closure != NULL && ic_->closure->fn->aot != NULL &&
    !vm->debugLineHook && <room for one more frame and its slots>)
{
  ObjClosure* icl_ = ic_->closure;
  WrenAotEntryFn ie_ = icl_->fn->aot->entry;
  const uint8_t* IC = icl_->fn->code.data;   // the callee's bytecode
  Value* IK = icl_->fn->constants.data;      // and constants
  Value* IV = S + b;                         // its slots: where its frame would be
  if (ie_ == Toggle_activate) { ...body of Toggle.activate... }
  else if (ie_ == NthToggle_activate) { ...body of NthToggle.activate... }
}
WREN_AOT_CALL_CACHED(...);                   // the generic call
IA150:;                                      // where an inline return goes
```

- The cache fills on the first call, as in milestone 8, so the guard is
  "this receiver's class is the one the site saw, and that class's method is
  this compiled function". Identity of the native entry pointer is the
  check: it names exactly one function body.
- Inlinable (`wirInlinable`): methods of up to 32 WIR instructions with no
  backward jumps, using only their own slots, fields of `this`, module
  variables, Num operators, quick helpers, and calls. Up to two candidates
  per call site (a base class and a subclass, as in `method_call`).
- And only methods with at least one path to a `return` that reaches no
  call: on a path with a call the frame gets made anyway, at a slightly
  higher cost than a plain call. The first version inlined those too;
  in the real game half of all inline calls then bailed, many of them methods
  that call into the engine straight away. With the rule, a third bail, and
  `delta_blue`'s bails went from 201,462 to 318 with no loss of speed.
- The body runs on the callee's slots (`IV`, at the call's base), reads
  field indices and constants from the callee's own bytecode, as the generic
  code does, and its `return` writes the caller's result slot.
- **Bail points.** Anything the inline code doesn't do itself (a call that
  isn't a Num operator or a quick helper that hits, `super`, an operand of
  the wrong type) pushes the callee's frame there, at that instruction, with
  the stack as it is, and runs the callee's native entry from that offset
  (`wrenAotInlineBail`). Inlinable functions get an IP-switch entry at each
  of their calls for this. The callee then carries on exactly as if it had
  been called normally. Nothing is undone and nothing runs twice: field
  stores made before the bail stay made, an error raised at the bail point
  comes from the callee's own frame and line, a fiber can yield from it,
  and the debugger sees a normal frame. The caller boxes its slots before
  the inline code, as for any call.
- No new state is visible outside: no allocation or GC can happen in inline
  code (anything that allocates is a call, so a bail point), and the line
  hook can't turn on in it (no host code runs).
- `!` on Bool, Null and Num is now a quick helper (`wrenAotQuickNot`), on
  every backend, and inline in C for Bools: `activate` flips a Bool field
  with it.
- `WrenAotStats` counts `inlineCalls` and `inlineBails`.
  `wren_aot --no-inline` turns inlining off.

### How it was tested

- New tests in `test/aot/inline/`, each run through one call site often
  enough for the cache to be warm, with `WREN_AOT_STATS` checked to show the
  inline code and its bail points actually ran: an error raised by an
  operator inside an inlined method (the trace must show the method's line
  and frame), field changes followed by a call (made once, kept), a method
  that yields its fiber partway, one call site seeing a class, a subclass
  that overrides, an unrelated class with the same method name and a Num,
  and inline module variable stores with `!`.
- 899 of 899 on the interpreter, C and x64 runners: Windows Release and
  Debug, Linux Release. The `--check-types` build: 899 of 899, every
  benchmark clean.
- GC stress (Windows): the eight known failures plus `deep_recursion`
  timing out (about 4 seconds under stress on every runner, the interpreter
  included; it passes on its own).
- AArch64 (cross-built, run under qemu): 899 of 899 on the C and a64
  runners.

### Speed

Idle Linux machine, best of 5, ms. "9d" is the same build with
`--no-inline`.

| benchmark       | interpreter | C, 9d | C, 9e | x64 |
|-----------------|------------:|------:|------:|----:|
| `fib`           |         245 |    10 |    11 |  75 |
| `delta_blue`    |         145 |    64 |    53 |  67 |
| `method_call`   |         120 |    53 |    35 |  55 |
| `binary_trees`  |         242 |   153 |   151 | 153 |
| `for`           |          94 |    40 |    41 |  38 |
| `string_equals` |         234 |   143 |   141 | 139 |

`method_call` is 3.4× the interpreter (1.9× in milestone 8) and
`delta_blue` 2.7× (2.2×). Part of the 9d column's `method_call` gain over
section 23 is the quick `!`, which both builds have. The compute-six
geometric mean on C is now about 3.2× (goal 4×).

The real game (C backend; 1,424 inlined call sites in its 45 modules; binary
22.5 to 22.9 MB, the generated C 10.6 to 12.0 MB): about 177,000 inline
calls per `--bench 10` run, a third of them bailing. Best of 3 alternating
runs, "Scripts" ms per frame, interpreter vs C: scene 1: 0.70 vs 0.75,
scene 2: 0.94 vs 0.96, scene 3: 0.95 vs 0.97, scene 4: 0.91 vs 0.94.
Each difference is inside the noise, but the AOT build has come out a
little behind in nearly every area of every run since 26 December (x64,
9d, 9e), so it may really be about 3% slower on this game's script time.
The likely cost is the ~1,200 calls per frame into engine (foreign)
methods, which miss the call cache and pay for an attempted fill each
time. That is worth measuring and fixing on its own: a site that keeps
missing could stop trying.

## 25. Milestone 9, next step: equality and loops in C

Two small changes to the C backend, aimed at the two compute benchmarks the
earlier steps left alone.

### What it does

- `==` and `!=` on Strings, Bools, Null and Ranges run inline. Only Object
  and Num define these operators in the core, and none of those four classes
  can be subclassed or reopened, so for them the answer is always
  `wrenValuesEqual`. When the analysis knows the receiver is one of the four
  (a string constant, say), there is no test and no call at all. When it
  doesn't know, a runtime test for the four comes after the Num path and
  before the call. A fused branch (`if (a == b)`) jumps on the result
  directly.
- The List and Range quick helpers (`[_]`, `[_]=(_)`, `count`, `iterate(_)`,
  `iteratorValue(_)`) now have their bodies in `wren_aot.h` as inline
  functions. C code calls those, so the compiler folds them into the loop
  around them. The machine-code backends still call the out-of-line versions,
  which forward to the same bodies.
- `iteratorValue(_)` on a receiver the analysis knows is a Range is a move:
  Range's method returns the iterator unchanged. With the iterator already a
  double, a `for (i in a..b)` loop variable stays unboxed.

No new runtime state, statistics or flags.

### How it was tested

- New test `test/aot/equality/kinds.wren`: every pair from a list of
  Strings, Bools, Null, Ranges, Nums and instances with their own `==` and
  `!=`, through `==`, `!=` and both fused-branch forms, checked against each
  other, plus comparisons on known kinds.
- 900 of 900 on the interpreter, C and x64 runners: Windows Release and
  Debug, Linux Release. The `--check-types` build: 900 of 900, every
  benchmark clean.
- AArch64 (cross-built, run under qemu): 900 of 900 on the C and a64
  runners.

### Speed

Idle Linux machine, best of 5, ms.

| benchmark       | interpreter | C, 9e | C, now | x64 |
|-----------------|------------:|------:|-------:|----:|
| `fib`           |         246 |    11 |     12 |  77 |
| `delta_blue`    |         149 |    54 |     54 |  66 |
| `method_call`   |         122 |    36 |     35 |  52 |
| `binary_trees`  |         259 |   156 |    155 | 161 |
| `for`           |          95 |    41 |     33 |  39 |
| `string_equals` |         238 |   145 |     40 | 141 |
| `map_numeric`   |        1219 |  1037 |    938 |1033 |
| `map_string`    |         117 |    93 |     94 |  97 |

`string_equals` is now 5.9× the interpreter (1.6×) and `for` 2.9× (2.3×).
In `for`, the list-building half is bound by the `add` call. A plain
counted loop (`for (i in 0...10000000) s = s + i` in a function) takes
64 ms against the interpreter's 336 (Windows). The compute-six geometric
mean on C is about 4.2×, past the milestone's 4× goal. x64 is still at the
milestone 8 level (about 2.2×) until these steps are ported (9f).

The real game (C backend, regenerated; still 8 variants): best of 3 alternating
runs, "Scripts" ms per frame, interpreter vs C: scene 1: 0.75 vs 0.78,
scene 2: 0.93 vs 1.02, scene 3: 0.95 vs 0.95, scene 4: 0.89 vs 0.90.
No gain, as with 9d and 9e. The game's script time (under 1 ms of each
frame) most likely goes to engine calls, allocation and dynamic dispatch on
objects. The
benchmark-shaped wins (arithmetic, recursion, string compares, counted
loops) barely show up there.

### Where a real game's script time goes

A profile on the Linux machine (main-thread CPU sampled every 0.25 ms, with
Gauntlet's built-in sampler; one `--bench 20` run each, about 830 frames
including the level loads) shows why the game doesn't move:

| main-thread CPU inside Wren calls, whole run | interpreter | C |
|----------------------------------------------|------------:|--:|
| render-pipeline draw bindings (software GL)  |     3981 ms | 4170 ms |
| other engine bindings                        |      315 ms |  313 ms |
| Wren's own code                              |      175 ms |  195 ms |

- Wren's own code is about 0.2 ms a frame. Everything else under "Scripts"
  is engine work the scripts call. Even with Wren's own time at zero the
  game would save about 0.2 ms a frame.
- The profile is flat. The hottest Wren function takes 3 ms of the whole
  run, spread over about 2,500 functions. No single thing to optimize.
- In C, Wren's own time splits into 85 ms of native code plus about 27 ms
  of call machinery. The biggest piece is `wrenAotCallFill`: all 1.1 million
  calls into engine (foreign) methods miss the call cache, which only holds
  closures and primitives. The interpreter's `runInterpreter` alone was
  105 ms, so the native code wins a little and the misses give it back.
- About 20 ms goes to `wrenSymbolTableFind`/`Ensure` in both builds.
  Gauntlet's `Script::SetClass` calls `wrenGetVariable` (a string allocation
  plus a linear search of the module's variables) each time a binding
  returns a foreign object, though the class handle is already cached. That
  is a Gauntlet-side fix, for both builds.

## 26. Milestone 9: foreign methods in the call cache

The profile in section 25 showed every call from native code into an engine
(foreign) method missing the call site cache: 1.1 million per run
of the real game, each paying for `wrenAotCallFill`'s lookup. The cache now holds them.

### What it does

- `WrenAotCallCache` gains `foreignClass` and `foreign`. A site whose method
  is foreign stores the receiver's class there and leaves `classObj` NULL;
  any other fill clears `foreignClass`. At most one of the two is set.
- `wrenAotCallCached` checks `foreignClass` first and, on a hit, calls the
  foreign function as `callForeign` does (API stack, result slot, error
  check), with no lookup. Foreign methods have no line of their own, so the
  debugger's line hook doesn't matter here, as in the interpreter.
- The machine-code backends compare only `classObj` inline, so a foreign
  site misses there and reaches `wrenAotCallSite`, the out-of-line
  `wrenAotCallCached`, which takes the foreign case. Their code is
  unchanged. The layout check covers the larger struct.
- The GC marks `foreignClass` with the cache's other objects.

### How it was tested

- New test `test/api/aot_foreign_cache.wren`: one site seeing a foreign
  class, then a Wren class with the same methods, then the foreign class
  again; a static foreign method; a foreign method aborting its fiber from
  a warm site three times, then the site used again.
- 901 of 901 on the interpreter, C and x64 runners: Windows Release and
  Debug, Linux Release. GC stress (Windows): the same nine failures on all
  three runners, the interpreter included (the eight known ones and the
  flaky `call_wren_call_root`).
- AArch64 (cross-built, run under qemu): 901 of 901 on the C and a64
  runners.

### Speed

The real game: cache fills for foreign methods fall from 1.1 million to 710 per
`--bench 20` run, and cached calls rise from 1.4 to 2.5 million. Profiled,
Wren's own time over the run is now 177.7 ms in C against the interpreter's
177.5 (it was 195 against 175). C's native code takes 76 ms where
`runInterpreter` takes 103, and the rest is shared VM and engine glue
(symbol table lookups, libc, string formatting). "Scripts" per frame, best of 3
alternating runs, interpreter vs C: scene 1: 0.74 vs 0.75, scene 2: 0.88 vs
1.01, scene 3: 0.96 vs 0.95, scene 4: 0.94 vs 0.88. Level, within the
noise. This removes the AOT's small deficit on the game. It doesn't make
the game faster, because Wren's own code is about 0.2 ms of a frame.


## 27. Milestone 9f: the speed-ups in the x64 and AArch64 backends

Milestone 9 built its speed-ups in the C backend first. 9f brings them to the
two machine-code backends, so a host without a C compiler at build time
(or one that wants the AOT output to hide its scripts' source) gets the
same kind of speed. Three steps, each tested on every runner:

### What it does

- **Type facts** (`d64c21cc`). The backends get the type analysis through
  a new `AotMachineOptions` (types, variant, module). Operands proven to be
  Nums aren't tested, and a Num operator whose operands all are has no call
  path at all. `==` and `!=` on a receiver proven to be a Bool, Null, String
  or Range call the new `wrenAotQuickEqual` or `wrenAotQuickNotEqual`; on a
  receiver that may be one, those run first as quick helpers. Jumps on
  values proven truthy or falsy need no test, and a Range's
  `iteratorValue(_)` is a move. NaN tagging makes a Num's boxed form its
  double, so "unboxed" here means only that the checks are gone; values
  still live in the frame's slots, not in registers.
- **Unboxed variants.** The variant (section 23) becomes a local function
  ahead of the generic entry, with its slots as doubles in its own native
  frame and a calling convention of its own, the same under every ABI:
  the address of the caller's argument slots and the depth in scratch
  registers (R8 and R9 on x64, X1 and X2 on AArch64), the result in XMM0 or
  D0 and a "gave up" flag in EAX or W0. A self call is a direct call. `%` and
  the bitwise operators go through one integer-only helper,
  `wrenAotVariantNumOp`, so the System V test thunks and AArch64 need
  nothing special. The guard at a fresh call checks a new `ObjFn` byte,
  `aotVariantOff`, which is set the first time the variant gives up
  (the C backend keeps its static flag), then the arguments, then
  `wrenAotIsSelfMethodCall` once per method name. Each variant has its own
  unwind info (Win64 `.pdata`/`.xdata`, DWARF `.eh_frame`).
- **Guarded inlining.** As in C (section 24): at a call site whose cache
  holds one of the module's small methods, the method's body runs on the
  caller's stack. The guard knows the method by its record in the module's
  table: the cached closure's `fn->aot` must be this function's own record
  plus (j - self), so no function addresses are needed (the AArch64 object
  writer has no relocation for them). Field and module variable indexes are
  read from the callee's bytecode at run time, because binding a subclass's
  method moves its field indexes past the superclass's fields. A bail calls
  `wrenAotInlineBailCall`, and inlinable functions get dispatch entries at
  their calls. `aotInlineCandidates` (shared with the C backend) picks the
  candidates. Until the body's first call, the callee's `fn` stays in a
  scratch register (R9, X10), so a field access is one load for the
  bytecode rather than four.
- `!` on a Bool is done inline (TRUE_VAL and FALSE_VAL are consecutive, so
  the other is their sum minus the value), in plain code and inline bodies;
  anything else still goes to `wrenAotQuickNot`.
- `--no-unbox`, `--no-variants` and `--no-inline` now apply to every backend.

### How it was tested

- New test `test/aot/inline/subclass_fields.wren`: an inlined subclass
  method reading and writing its own fields. The first x64 version read the
  compile-time field indexes and failed `method_call`; the test suite had
  no case for it.
- Windows: 902 of 902 on the interpreter, C and x64 runners, Release and
  Debug. GC stress: the eight known failures and the flaky
  `call_wren_call_root` on every runner, plus intermittent crashes in a few
  API tests (`call`, `call_calls_foreign`,
  `reset_stack_after_foreign_construct`) that the interpreter runner shows
  too, so they come from the VM's known GC-stress problems, not from 9f.
- Linux (System V): 902 of 902 on the C and x64 runners.
- AArch64 (cross-built, run under qemu): 902 of 902 on the C and a64
  runners.

### Speed

Idle Linux machine, best of 5, ms. "x64 M8" is the x64 backend before 9f,
"x64 step 1" after the type facts only.

| benchmark     | interpreter | C   | x64 M8 | x64 step 1 | x64 now |
|---------------|------------:|----:|-------:|-----------:|--------:|
| fib           | 244         | 12  | 77     | 73         | 24      |
| delta_blue    | 152         | 54  | 66     | 66         | 67      |
| method_call   | 122         | 35  | 52     | 51         | 45      |
| binary_trees  | 240         | 153 | 161    | 150        | 153     |
| for           | 94          | 33  | 39     | 33         | 33      |
| string_equals | 240         | 38  | 141    | 73         | 72      |
| map_numeric   | 1201        | 934 | 1033   | 992        | 996     |
| map_string    | 110         | 91  | 97     | 93         | 92      |

The compute-six geometric mean on x64 rises from about 2.2x to about 3.1x
the interpreter (C: 4.2x). The variants give the biggest step (`fib` 3x
faster). Inlining saves little in machine code: a cached direct call there
is already cheap (no C compiler to optimize across it, but no C call
overhead either), and the inline body still works on boxed slots; it pays
on `method_call` once `!` is inline and the callee's `fn` stays in a
register, and not on `delta_blue`. The rest of the gap to C is the
optimizer: gcc keeps values in registers across a whole loop body and
folds the helpers, where these backends load and store a slot per
instruction. Closing it would take a register allocator over the WIR
between handover points, a larger job than 9f.

AArch64 timings under qemu don't mean anything, so the a64 backend is
checked for correctness here (the same code paths, the same tests), and its
speed is left for real hardware.

