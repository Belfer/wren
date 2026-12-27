// Plain getters and setters, which AOT-compiled code runs without a frame.
// The field index comes from the bytecode, which the VM shifts for
// subclasses, so inherited fields must still land in the right slot.
class Base {
  construct new(a, b) {
    _a = a
    _b = b
  }
  a { _a }
  b { _b }
  a=(value) { _a = value }
  b=(value) { _b = value }
}

class Derived is Base {
  construct new(a, b, c) {
    super(a, b)
    _c = c
  }
  c { _c }
  c=(value) { _c = value }
  // Overrides a getter with one that is not plain.
  b { "derived " + super.b.toString }
}

var base = Base.new(1, 2)
System.print(base.a) // expect: 1
System.print(base.b) // expect: 2

var derived = Derived.new(3, 4, 5)
System.print(derived.a) // expect: 3
System.print(derived.b) // expect: derived 4
System.print(derived.c) // expect: 5

// A setter returns the value it was given.
System.print(derived.c = 6) // expect: 6
System.print(derived.a = derived.c = 7) // expect: 7
System.print(derived.a) // expect: 7
System.print(derived.c) // expect: 7
derived.b = "x"
System.print(derived.b) // expect: derived x
System.print(base.a) // expect: 1

// Getters and setters called from inside methods and loops.
class Counter {
  construct new() { _n = 0 }
  n { _n }
  n=(value) { _n = value }
  bump() {
    n = n + 1
    return this
  }
}

var counter = Counter.new()
for (i in 1..1000) counter.n = counter.n + 1
System.print(counter.n) // expect: 1000
System.print(counter.bump().bump().n) // expect: 1002

// The same names on an unrelated class with a different field layout.
class Other {
  construct new() {
    _x = "x"
    _y = "y"
    _a = "other a"
  }
  a { _a }
}
var things = [Base.new(8, 9), Other.new(), derived]
for (thing in things) System.print(thing.a)
// expect: 8
// expect: other a
// expect: 7
