# Wren AOT compiler: design

Status: draft for review. Branch `aot`, based on `debugger-hooks` (f2e6a12f).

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
variables from `fn->module->variables` through the bytecode operand.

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
wren_aot [--backend=c|x64] [--debug-hooks] -o out.aot.c module.wren [more.wren ...]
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
   *resume points* (start, after every instruction that can change frames,
   line starts when debug hooks are on).
3. **Lower** to WIR: a short, typed op list per function in terms of abstract
   *slots* (`stackStart[i]`) and temporaries, not the stack machine:

   - data: `MOVE slot←slot`, `CONST slot←k`, `LOADMOD/STOREMOD`,
     `LOADUP/STOREUP`, `LOADFIELD/STOREFIELD`
   - control: `LABEL`, `JUMP`, `BRANCH_FALSY slot`, `RESUME off` (re-entry label)
   - runtime: `CALL sym, base, argc, resume`, `SUPERCALL`, `CLOSURE`,
     `RUNTIME helper(args)` for class, method and import ops
   - exits: `EXIT status, ip` (error, interpret, suspend), `LINE line, ip`

   Each backend decides how to emit a WIR op: C text, x64 bytes, or aarch64
   bytes. It also decides how to keep slots in registers between resume points
   later, once register allocation is added. Calls into the runtime go through
   a small fixed set of helper functions with plain C signatures, so a machine
   backend only needs the platform's C calling convention to use them.

The aarch64 backend later implements the same WIR ops plus the AAPCS64 ABI
table. Nothing in the front half changes.

## 7. Debugger hooks under AOT

They keep working, as long as the output was built with `--debug-hooks` (the
default for debug builds of the host):

- **Line hook.** At each resume point that starts a new line, native code
  checks `vm->debugLineHook`. If it is on, native code saves `frame->ip` and
  calls the same `debugLineHook` function the interpreter uses. If the host
  asks to stop, it returns `AOT_SUSPEND`. The check is one load and branch per
  line when the hook is off.
- **Suspend/resume.** `wrenDebugResume` re-enters `runInterpreter`, which
  calls the native function. The saved `frame->ip` is a resume point, so
  execution continues on the right line.
- **Error hook.** Unchanged, because errors go through the loop's
  `RUNTIME_ERROR` path.
- **Locals and upvalues.** Locals are the same stack slots and upvalues the
  same objects, so the `FnDebug` names and live ranges still describe them.
  Once register allocation exists, every slot will be written back to the
  stack at each resume point, so a stopped frame still shows correct values.

Limitation: without `--debug-hooks` there are no line checks in native code,
so line breakpoints and stepping skip AOT-compiled functions (they still stop
in interpreted ones). Errors, stack traces and locals at an error still work.
A debugger host can also just not register AOT modules while debugging, so
everything runs interpreted.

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
   `RETURN`, constructors, classes and methods, imports, debug-hook line checks
   with suspend/resume verified against a test host. No fallback left except
   for unknown resume points. `Num` fast paths for arithmetic and comparison.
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
