class Bool {}
class Fiber {}
class Fn {}
class Null {}
class Num {}

class Sequence {
  all(f) {
    var result = true
    for (element in this) {
      result = f.call(element)
      if (!result) return result
    }
    return result
  }

  any(f) {
    var result = false
    for (element in this) {
      result = f.call(element)
      if (result) return result
    }
    return result
  }

  contains(element) {
    for (item in this) {
      if (element == item) return true
    }
    return false
  }

  count {
    var result = 0
    for (element in this) {
      result = result + 1
    }
    return result
  }

  count(f) {
    var result = 0
    for (element in this) {
      if (f.call(element)) result = result + 1
    }
    return result
  }

  each(f) {
    for (element in this) {
      f.call(element)
    }
  }

  isEmpty { iterate(null) ? false : true }

  map(transformation) { MapSequence.new(this, transformation) }

  skip(count) {
    if (!(count is Num) || !count.isInteger || count < 0) {
      Fiber.abort("Count must be a non-negative integer.")
    }

    return SkipSequence.new(this, count)
  }

  take(count) {
    if (!(count is Num) || !count.isInteger || count < 0) {
      Fiber.abort("Count must be a non-negative integer.")
    }

    return TakeSequence.new(this, count)
  }

  where(predicate) { WhereSequence.new(this, predicate) }

  reduce(acc, f) {
    for (element in this) {
      acc = f.call(acc, element)
    }
    return acc
  }

  reduce(f) {
    var iter = iterate(null)
    if (!iter) Fiber.abort("Can't reduce an empty sequence.")

    // Seed with the first element.
    var result = iteratorValue(iter)
    while (iter = iterate(iter)) {
      result = f.call(result, iteratorValue(iter))
    }

    return result
  }

  join() { join("") }

  join(sep) {
    var first = true
    var result = ""

    for (element in this) {
      if (!first) result = result + sep
      first = false
      result = result + element.toString
    }

    return result
  }

  toList {
    var result = List.new()
    for (element in this) {
      result.add(element)
    }
    return result
  }
}

class MapSequence is Sequence {
  construct new(sequence, fn) {
    _sequence = sequence
    _fn = fn
  }

  iterate(iterator) { _sequence.iterate(iterator) }
  iteratorValue(iterator) { _fn.call(_sequence.iteratorValue(iterator)) }
}

class SkipSequence is Sequence {
  construct new(sequence, count) {
    _sequence = sequence
    _count = count
  }

  iterate(iterator) {
    if (iterator) {
      return _sequence.iterate(iterator)
    } else {
      iterator = _sequence.iterate(iterator)
      var count = _count
      while (count > 0 && iterator) {
        iterator = _sequence.iterate(iterator)
        count = count - 1
      }
      return iterator
    }
  }

  iteratorValue(iterator) { _sequence.iteratorValue(iterator) }
}

class TakeSequence is Sequence {
  construct new(sequence, count) {
    _sequence = sequence
    _count = count
  }

  iterate(iterator) {
    if (!iterator) _taken = 1 else _taken = _taken + 1
    return _taken > _count ? null : _sequence.iterate(iterator)
  }

  iteratorValue(iterator) { _sequence.iteratorValue(iterator) }
}

class WhereSequence is Sequence {
  construct new(sequence, fn) {
    _sequence = sequence
    _fn = fn
  }

  iterate(iterator) {
    while (iterator = _sequence.iterate(iterator)) {
      if (_fn.call(_sequence.iteratorValue(iterator))) break
    }
    return iterator
  }

  iteratorValue(iterator) { _sequence.iteratorValue(iterator) }
}

class String is Sequence {
  bytes { StringByteSequence.new(this) }
  codePoints { StringCodePointSequence.new(this) }

  split(delimiter) {
    if (!(delimiter is String) || delimiter.isEmpty) {
      Fiber.abort("Delimiter must be a non-empty string.")
    }

    var result = []

    var last = 0
    var index = 0

    var delimSize = delimiter.byteCount_
    var size = byteCount_

    while (last < size && (index = indexOf(delimiter, last)) != -1) {
      result.add(this[last...index])
      last = index + delimSize
    }

    if (last < size) {
      result.add(this[last..-1])
    } else {
      result.add("")
    }
    return result
  }

  replace(from, to) {
    if (!(from is String) || from.isEmpty) {
      Fiber.abort("From must be a non-empty string.")
    } else if (!(to is String)) {
      Fiber.abort("To must be a string.")
    }

    var result = ""

    var last = 0
    var index = 0

    var fromSize = from.byteCount_
    var size = byteCount_

    while (last < size && (index = indexOf(from, last)) != -1) {
      result = result + this[last...index] + to
      last = index + fromSize
    }

    if (last < size) result = result + this[last..-1]

    return result
  }

  trim() { trim_("\t\r\n ", true, true) }
  trim(chars) { trim_(chars, true, true) }
  trimEnd() { trim_("\t\r\n ", false, true) }
  trimEnd(chars) { trim_(chars, false, true) }
  trimStart() { trim_("\t\r\n ", true, false) }
  trimStart(chars) { trim_(chars, true, false) }

  trim_(chars, trimStart, trimEnd) {
    if (!(chars is String)) {
      Fiber.abort("Characters must be a string.")
    }

    var codePoints = chars.codePoints.toList

    var start
    if (trimStart) {
      while (start = iterate(start)) {
        if (!codePoints.contains(codePointAt_(start))) break
      }

      if (start == false) return ""
    } else {
      start = 0
    }

    var end
    if (trimEnd) {
      end = byteCount_ - 1
      while (end >= start) {
        var codePoint = codePointAt_(end)
        if (codePoint != -1 && !codePoints.contains(codePoint)) break
        end = end - 1
      }

      if (end < start) return ""
    } else {
      end = -1
    }

    return this[start..end]
  }

  *(count) {
    if (!(count is Num) || !count.isInteger || count < 0) {
      Fiber.abort("Count must be a non-negative integer.")
    }

    var result = ""
    for (i in 0...count) {
      result = result + this
    }
    return result
  }
}

class StringByteSequence is Sequence {
  construct new(string) {
    _string = string
  }

  [index] { _string.byteAt_(index) }
  iterate(iterator) { _string.iterateByte_(iterator) }
  iteratorValue(iterator) { _string.byteAt_(iterator) }

  count { _string.byteCount_ }
}

class StringCodePointSequence is Sequence {
  construct new(string) {
    _string = string
  }

  [index] { _string.codePointAt_(index) }
  iterate(iterator) { _string.iterate(iterator) }
  iteratorValue(iterator) { _string.codePointAt_(iterator) }

  count { _string.count }
}

class List is Sequence {
  addAll(other) {
    for (element in other) {
      add(element)
    }
    return other
  }

  sort() { sort {|low, high| low < high } }

  sort(comparer) {
    if (!(comparer is Fn)) {
      Fiber.abort("Comparer must be a function.")
    }
    quicksort_(0, count - 1, comparer)
    return this
  }

  quicksort_(low, high, comparer) {
    if (low < high) {
      var p = partition_(low, high, comparer)
      quicksort_(low, p - 1, comparer)
      quicksort_(p + 1, high, comparer)
    }
  }

  partition_(low, high, comparer) {
    var p = this[high]
    var i = low - 1
    for (j in low..(high-1)) {
      if (comparer.call(this[j], p)) {  
        i = i + 1
        var t = this[i]
        this[i] = this[j]
        this[j] = t
      }
    }
    var t = this[i+1]
    this[i+1] = this[high]
    this[high] = t
    return i+1
  }

  toString { "[%(join(", "))]" }

  +(other) {
    var result = this[0..-1]
    for (element in other) {
      result.add(element)
    }
    return result
  }

  *(count) {
    if (!(count is Num) || !count.isInteger || count < 0) {
      Fiber.abort("Count must be a non-negative integer.")
    }

    var result = []
    for (i in 0...count) {
      result.addAll(this)
    }
    return result
  }
}

class Map is Sequence {
  keys { MapKeySequence.new(this) }
  values { MapValueSequence.new(this) }

  toString {
    var first = true
    var result = "{"

    for (key in keys) {
      if (!first) result = result + ", "
      first = false
      result = result + "%(key): %(this[key])"
    }

    return result + "}"
  }

  iteratorValue(iterator) {
    return MapEntry.new(
        keyIteratorValue_(iterator),
        valueIteratorValue_(iterator))
  }
}

class MapEntry {
  construct new(key, value) {
    _key = key
    _value = value
  }

  key { _key }
  value { _value }

  toString { "%(_key):%(_value)" }
}

class MapKeySequence is Sequence {
  construct new(map) {
    _map = map
  }

  iterate(n) { _map.iterate(n) }
  iteratorValue(iterator) { _map.keyIteratorValue_(iterator) }
}

class MapValueSequence is Sequence {
  construct new(map) {
    _map = map
  }

  iterate(n) { _map.iterate(n) }
  iteratorValue(iterator) { _map.valueIteratorValue_(iterator) }
}

class Range is Sequence {}

class WeakRef {
  toString { isAlive ? "WeakRef(%(target))" : "WeakRef(dead)" }
}

// A GDScript-style signal: handlers connected to it run when it is emitted,
// and fibers can await its next emit. A `signal name(params)` declaration in a
// class body compiles to a getter that lazily creates one of these.
// A handle to one handler connected to a signal.
class SignalConnection {
  construct new_(signal, owner, fn, isOneShot, hasOwner) {
    _signal = signal
    _isOneShot = isOneShot
    _isConnected = true
    if (hasOwner) {
      // An ephemeron: the handler is kept only while the owner is alive, and
      // the handler capturing the owner doesn't keep the owner alive.
      _ref = WeakRef.new(owner, fn)
    } else {
      _fn = fn
    }
  }

  signal { _signal }
  isOneShot { _isOneShot }
  hasOwner { _ref != null }

  // The handler, or null once its owner has been collected.
  fn { _ref == null ? _fn : _ref.value }

  // The owner, or null if there is none or it has been collected.
  owner { _ref == null ? null : _ref.target }

  isConnected { _isConnected && !isOwnerDead_ }

  // Disconnects this handler. Returns false if it was already disconnected.
  disconnect() { _isConnected && _signal.disconnect(this) }

  // Internal.
  isConnected_=(value) { _isConnected = value }
  isOwnerDead_ { _ref != null && !_ref.isAlive }

  // Called by Signal right before invoking the handler. Returns the function
  // to call, or null to skip it. The caller keeps the function in a local, so
  // the owner can't be collected while the handler runs.
  //
  // One-shot handlers disconnect themselves first, as in Godot, so a handler
  // that emits the same signal again doesn't run twice.
  fire_() {
    if (!_isConnected) return null
    var fn = this.fn
    if (fn == null || _isOneShot) _signal.disconnect(this)
    return fn
  }
}

// A fiber waiting for the next emit.
class SignalWaiter_ {
  construct new_(fiber) {
    _fiber = fiber
    _isDone = false
  }

  isDone { _isDone }
  value { _value }

  resume_(value) {
    _isDone = true
    _value = value
    // Run the waiting fiber now, synchronously, until it yields again or
    // finishes. Control then comes back to the emitter.
    if (!_fiber.isDone) _fiber.call()
  }
}

class Signal {
  construct new() { init_(null, null) }
  construct new(name) { init_(name, null) }

  // [params] is a list of parameter names, like GDScript's
  // `signal hit(damage, source)`. When given, connect() rejects handlers that
  // need more arguments and emit() checks the argument count.
  construct new(name, params) {
    if (!(params is List)) Fiber.abort("Signal parameters must be a list.")
    init_(name, params)
  }

  init_(name, params) {
    _name = name
    _params = params
    _connections = []
    _waiters = []
  }

  name { _name }
  params { _params }
  arity { _params == null ? null : _params.count }
  connectionCount {
    prune_()
    return _connections.count
  }

  hasConnections { connectionCount > 0 }

  // Connects [fn]. Returns a SignalConnection that can be used to disconnect it.
  connect(fn) { connect_(null, fn, false, false) }

  // Connects [fn] on behalf of [owner]: the connection is dropped
  // automatically once [owner] is garbage collected, as Godot drops
  // connections to a freed object. [fn] may capture [owner] (or `this`)
  // without keeping it alive. Written with a block:
  //
  //     player.died.connect(this) { onPlayerDied() }
  //
  // disconnectOwner(owner) removes them all immediately.
  connect(owner, fn) { connect_(owner, fn, false, true) }

  // Like connect(), but the handler is removed after it runs once.
  once(fn) { connect_(null, fn, true, false) }
  once(owner, fn) { connect_(owner, fn, true, true) }

  connect_(owner, fn, isOneShot, hasOwner) {
    if (!(fn is Fn)) Fiber.abort("Signal handler must be a function.")
    if (hasOwner && (owner == null || owner is Num || owner is Bool)) {
      Fiber.abort("Signal owner must be an object.")
    }
    if (_params != null && fn.arity > _params.count) {
      Fiber.abort("Handler takes %(fn.arity) arguments but signal " +
                  "'%(_name)' only passes %(_params.count).")
    }
    var connection = SignalConnection.new_(this, owner, fn, isOneShot, hasOwner)
    _connections.add(connection)
    return connection
  }

  // [handler] is either a SignalConnection or the function that was connected.
  isConnected(handler) {
    prune_()
    return indexOf_(handler) != -1
  }

  // Disconnects [handler] (a SignalConnection or a connected function). Returns
  // whether anything was removed. If a function was connected more than
  // once, only the oldest connection is removed.
  disconnect(handler) {
    prune_()
    var index = indexOf_(handler)
    if (index == -1) return false
    _connections.removeAt(index).isConnected_ = false
    return true
  }

  // Disconnects every handler connected with [owner]. Returns how many.
  disconnectOwner(owner) {
    prune_()
    var removed = 0
    var i = _connections.count - 1
    while (i >= 0) {
      if (_connections[i].owner == owner) {
        _connections.removeAt(i).isConnected_ = false
        removed = removed + 1
      }
      i = i - 1
    }
    return removed
  }

  indexOf_(handler) {
    for (i in 0..._connections.count) {
      var connection = _connections[i]
      if (connection == handler || connection.fn == handler) return i
    }
    return -1
  }

  // Drops connections whose owner has been collected.
  prune_() {
    var i = _connections.count - 1
    while (i >= 0) {
      if (_connections[i].isOwnerDead_) {
        _connections.removeAt(i).isConnected_ = false
      }
      i = i - 1
    }
  }

  disconnectAll() {
    for (connection in _connections) connection.isConnected_ = false
    _connections.clear()
  }

  // Suspends the current fiber until the signal is next emitted, and returns
  // what was emitted: null for emit(), the value for emit(a), and a list for
  // two or more arguments.
  //
  // Like `await` in GDScript, this only works in a coroutine: a fiber that
  // was started with call() or try(), or is driven by a host scheduler. If
  // the fiber is resumed by something other than this signal, it yields
  // again and keeps waiting.
  await {
    var waiter = SignalWaiter_.new_(Fiber.current)
    _waiters.add(waiter)
    while (!waiter.isDone) Fiber.yield()
    return waiter.value
  }

  // Handlers connected while an emit is running are not called until the
  // next emit. Handlers disconnected while it runs are skipped. An error in a
  // handler aborts the emitting fiber, as any other Wren error would.
  emit() {
    checkArgs_(0)
    for (h in _connections.toList) {
      var fn = h.fire_()
      if (fn != null) fn.call()
    }
    wake_(null)
  }

  emit(a) {
    checkArgs_(1)
    for (h in _connections.toList) {
      var fn = h.fire_()
      if (fn != null) fn.call(a)
    }
    wake_(a)
  }

  emit(a, b) {
    checkArgs_(2)
    for (h in _connections.toList) {
      var fn = h.fire_()
      if (fn != null) fn.call(a, b)
    }
    wake_([a, b])
  }

  emit(a, b, c) {
    checkArgs_(3)
    for (h in _connections.toList) {
      var fn = h.fire_()
      if (fn != null) fn.call(a, b, c)
    }
    wake_([a, b, c])
  }

  emit(a, b, c, d) {
    checkArgs_(4)
    for (h in _connections.toList) {
      var fn = h.fire_()
      if (fn != null) fn.call(a, b, c, d)
    }
    wake_([a, b, c, d])
  }

  emit(a, b, c, d, e) {
    checkArgs_(5)
    for (h in _connections.toList) {
      var fn = h.fire_()
      if (fn != null) fn.call(a, b, c, d, e)
    }
    wake_([a, b, c, d, e])
  }

  emit(a, b, c, d, e, f) {
    checkArgs_(6)
    for (h in _connections.toList) {
      var fn = h.fire_()
      if (fn != null) fn.call(a, b, c, d, e, f)
    }
    wake_([a, b, c, d, e, f])
  }

  emit(a, b, c, d, e, f, g) {
    checkArgs_(7)
    for (h in _connections.toList) {
      var fn = h.fire_()
      if (fn != null) fn.call(a, b, c, d, e, f, g)
    }
    wake_([a, b, c, d, e, f, g])
  }

  emit(a, b, c, d, e, f, g, i) {
    checkArgs_(8)
    for (h in _connections.toList) {
      var fn = h.fire_()
      if (fn != null) fn.call(a, b, c, d, e, f, g, i)
    }
    wake_([a, b, c, d, e, f, g, i])
  }

  checkArgs_(count) {
    if (_params != null && count != _params.count) {
      Fiber.abort("Signal '%(_name)' takes %(_params.count) arguments, " +
                  "got %(count).")
    }
  }

  wake_(value) {
    if (_waiters.isEmpty) return
    var waiters = _waiters
    _waiters = []
    for (waiter in waiters) waiter.resume_(value)
  }

  toString { _name == null ? "Signal" : "Signal(%(_name))" }
}

class System {
  static print() {
    writeString_("\n")
  }

  static print(obj) {
    writeObject_(obj)
    writeString_("\n")
    return obj
  }

  static printAll(sequence) {
    for (object in sequence) writeObject_(object)
    writeString_("\n")
  }

  static write(obj) {
    writeObject_(obj)
    return obj
  }

  static writeAll(sequence) {
    for (object in sequence) writeObject_(object)
  }

  static writeObject_(obj) {
    var string = obj.toString
    if (string is String) {
      writeString_(string)
    } else {
      writeString_("[invalid toString]")
    }
  }
}

class ClassAttributes {
  self { _attributes }
  methods { _methods }
  construct new(attributes, methods) {
    _attributes = attributes
    _methods = methods
  }
  toString { "attributes:%(_attributes) methods:%(_methods)" }
}
