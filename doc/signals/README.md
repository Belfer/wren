# GDScript-style signals for Wren

Status: implemented, in three layers. `weakref` carries layer 1 alone;
`signals` adds layers 2 and 3 on top of it:

1. `WeakRef`, a new core class backed by a new GC object type: weak
   references and ephemerons.
2. `Signal` (with `SignalConnection`) in the core module, written in Wren,
   using `WeakRef` to disconnect handlers automatically when their owner is
   collected.
3. The `signal` keyword in class bodies, compiled to a lazily created
   `Signal` getter.

Tests: `test/core/weak_ref/`, `test/core/signal/` and `test/language/signal/`.

## Usage

```wren
class Player {
  signal healthChanged(old, new)
  signal died
  static signal spawned(player)

  construct new() {
    _health = 100
    Player.spawned.emit(this)
  }

  damage(n) {
    var old = _health
    _health = (_health - n).max(0)
    healthChanged.emit(old, _health)
    if (_health == 0) died.emit()
  }
}

class Hud {
  construct new(player) {
    // Dropped automatically once this Hud is garbage collected. The block may
    // capture `this` without keeping it alive.
    player.healthChanged.connect(this) {|old, new| show(new) }
  }
  show(value) { System.print("health: %(value)") }
}

var player = Player.new()
var conn = player.died.connect { System.print("game over") }
player.died.once { System.print("first death only") }
conn.disconnect()

Fiber.new {
  var args = player.healthChanged.await   // [old, new]
  System.print("changed from %(args[0])")
}.call()
```

How GDScript maps onto Wren:

| GDScript | Wren |
|---|---|
| `signal hit(dmg, src)` | `signal hit(dmg, src)` in a class body (also `static signal`). Without parentheses the signal takes no arguments. |
| `hit.emit(a, b)` | `hit.emit(a, b)` (0 to 8 arguments). The count must match the declaration. |
| `connect(callable)` | `connect(fn)`, which returns a `SignalConnection` |
| connection to an object's method, dropped when the object is freed | `connect(owner) {...}`, dropped when the GC collects `owner` (see below) |
| `CONNECT_ONE_SHOT` | `once(fn)` / `once(owner) {...}`. The handler is disconnected before it runs. |
| `disconnect`, `is_connected` | `disconnect(fn or connection)`, `connection.disconnect()`, `disconnectOwner(owner)`, `disconnectAll()`, `isConnected(...)` |
| `await sig` | `sig.await`. It returns null, the single value, or a list for 2+ args. |
| handler with fewer params than the signal | allowed. A handler that needs more is rejected at connect time. |

`Signal.new(name)` and `Signal.new(name, ["param", ...])` also work directly,
for signals that aren't tied to a class.

## The `signal` keyword

```wren
signal healthChanged(old, new)
```
compiles to a getter equivalent to
```wren
healthChanged { _hidden || (_hidden = Signal.new("healthChanged", ["old", "new"])) }
```

- `signal` is a contextual keyword. It starts a declaration only when a name
  follows it, so getters, methods, setters and variables called `signal`
  still work (`test/language/signal/signal_as_name.wren`).
- The hidden storage is named after the declaration's source text
  (`signal healthChanged`). That name contains whitespace, so it can't
  collide with a field or variable written in Wren. Instance signals use a
  hidden field. Static signals use a hidden class-scope variable, which the
  getter captures directly, so bare-name lookup can't reach it.
- The signal is created on first use. An object that never touches a
  signal pays one null field for it.
- Signals are ordinary getters: they are inherited, they can carry
  attributes, and declaring a method with the same name is a duplicate-method
  error.
- Errors: `foreign signal`, an instance signal in a foreign class (no
  fields), more than 8 parameters, and a malformed parameter list.
- No bytecode or VM changes. The compiler emits `LOAD_FIELD`, `OR`, the
  call to `Signal.new`, and a store, using existing instructions
  (`signalDefinition()` in `wren_compiler.c`).

## Automatic disconnect: `WeakRef`

A handler usually captures its owner (`this`, or `enemy` in
`connect(enemy) { enemy.onHit(it) }`). A plain weak reference to the owner
isn't enough, because the signal keeps the handler alive and the handler
keeps the owner alive. So the VM gets a GC primitive:

- `WeakRef.new(target)`: `target` returns the object, or null once it has
  been collected. `isAlive` tells which.
- `WeakRef.new(target, value)`: an **ephemeron**. `value` is kept alive only
  while `target` is, and references from `value` back to `target` don't
  count. When `target` is collected, `value` becomes null as well.

An owner-bound `SignalConnection` stores `WeakRef.new(owner, handler)`. Once
nothing outside the signal references the owner, the next GC frees the owner
and the handler together. The signal then skips that connection and prunes
it.

GC implementation: there is a new object type, `OBJ_WEAKREF`. Blackening a
weak reference never marks its target. If the target is already marked, the
value is grayed; otherwise the reference goes on a pending list. After the
roots are traced, `wrenProcessWeakRefs` repeatedly grays the values of
pending references whose targets were reached, re-tracing each time, until
nothing new is reached. It then clears the rest before the sweep. The pass
costs nothing without weak references. `WeakRef` can't be subclassed, like
the other built-in classes.

**Timing differs from Godot.** Godot frees objects explicitly or by
reference count, so its disconnect is immediate. Wren frees an object only
when a GC runs, so a handler can still fire between the moment the last
outside reference is dropped and the next collection. For entities with an
explicit despawn, call `signal.disconnectOwner(this)` there. If that's
forgotten, the GC still cleans up later, so nothing leaks.

## Semantics

- Handlers run in connection order.
- Connecting during an emit takes effect from the next emit. A handler
  disconnected during an emit is skipped.
- An error in a handler aborts the emitter, as any Wren error does. (Godot
  logs the error and continues instead.)
- `await` resumes the waiting fiber synchronously inside `emit`, as Godot 4
  does. It only works in a coroutine: a fiber started with `call()` or
  `try()`, or one a host scheduler resumes. A resume from anything other
  than the signal makes it yield again.
- The host side needs nothing new. To emit from C, use a handle to the
  signal plus `wrenMakeCallHandle(vm, "emit(_)")`. To connect native code,
  wrap a foreign method in a block.

## Costs and caveats

- `Signal`, `SignalConnection` and `WeakRef` become core names, reserved in
  every module, as `ClassAttributes` already is. Existing code that defines
  a class with one of these names would get "Module variable is already
  defined."
- The core module grows by about 300 lines of Wren, which every VM compiles
  at startup. In a debug build, starting a VM and printing one line went
  from about 10.1 ms to 12.6 ms per process.
- `emit` copies the handler list on every call. Copying only when the list
  changes during an emit would be cheaper.

## Not done

- Bound-method values (`obj.method` as a callable). This is a bigger
  language change, useful beyond signals.
- Deferred connections (`CONNECT_DEFERRED`). These need the host's event
  loop.
- `Signal.any([a, b]).await` and `Signal.all(...)`.
