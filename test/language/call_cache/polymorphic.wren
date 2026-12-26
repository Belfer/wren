// One call site that meets many receivers in turn. AOT code caches one class
// per call site, so this keeps replacing the cached class and method.
class Base {
  construct new(x) { _x = x }
  x { _x }
  describe { "base " + x.toString }
  static kind { "Base class" }
}

class Derived is Base {
  construct new(x, y) {
    super(x)
    _y = y
  }
  // Overrides a plain getter with a method.
  x { super.x * 100 }
  describe { "derived " + x.toString + " " + _y.toString }
  static kind { "Derived class" }
}

// Inherits the getter and the method unchanged.
class Inherits is Base {
  construct new(x) { super(x) }
}

class Unrelated {
  construct new() { _a = "a" }
  x { "unrelated" }
  describe { "unrelated " + x }
}

var receivers = [
  Base.new(1), Derived.new(2, 3), Inherits.new(4), Unrelated.new(),
  Base.new(5), Base.new(6), Derived.new(7, 8), Inherits.new(9)
]

for (round in 1..2) {
  for (r in receivers) System.print(r.x)
}
// expect: 1
// expect: 200
// expect: 4
// expect: unrelated
// expect: 5
// expect: 6
// expect: 700
// expect: 9
// expect: 1
// expect: 200
// expect: 4
// expect: unrelated
// expect: 5
// expect: 6
// expect: 700
// expect: 9

for (r in receivers) System.print(r.describe)
// expect: base 1
// expect: derived 200 3
// expect: base 4
// expect: unrelated unrelated
// expect: base 5
// expect: base 6
// expect: derived 700 8
// expect: base 9

// Classes as receivers: static methods, through the metaclass.
for (c in [Base, Derived, Base, Derived]) System.print(c.kind)
// expect: Base class
// expect: Derived class
// expect: Base class
// expect: Derived class

// Receivers that are not objects, and core objects, at a site that also
// sees user objects.
var things = [1, "two", Base.new(3), [4], null, true, 1..2, Base.new(5)]
for (thing in things) System.print(thing.toString)
// expect: 1
// expect: two
// expect: instance of Base
// expect: [4]
// expect: null
// expect: true
// expect: 1..2
// expect: instance of Base

// A method missing on one of the classes a site sees.
var fiber = Fiber.new {
  for (r in [Base.new(1), Unrelated.new(), 3]) System.print(r.describe)
}
// expect: base 1
// expect: unrelated unrelated
fiber.try()
System.print(fiber.error) // expect: Num does not implement 'describe'.
