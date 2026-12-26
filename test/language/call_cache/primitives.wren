// Primitives through call site caches: AOT code calls a cached primitive
// directly, so a primitive that switches fibers or fails must still work when
// it comes after many successful calls at the same site.

// A primitive that switches fibers, called many times at one site.
var fiber = Fiber.new {
  var i = 0
  while (true) {
    Fiber.yield(i)
    i = i + 1
  }
}
var total = 0
for (n in 1..100) total = total + fiber.call()
System.print(total) // expect: 4950

// A primitive that fails after succeeding at the same site.
var list = [1, 2, 3]
var removeFrom = Fn.new {|l, i| l.removeAt(i) }
var attempt = Fiber.new {
  for (i in 0..3) System.print(removeFrom.call(list, 0))
}
attempt.try()
// expect: 1
// expect: 2
// expect: 3
System.print(attempt.error) // expect: Index out of bounds.

// One site alternating between a primitive and a method with native code.
class Shape {
  construct new(name) { _name = name }
  toString { "shape " + _name }
}
for (thing in [[1], Shape.new("a"), [2], Shape.new("b"), 3..4]) {
  System.print(thing.toString)
}
// expect: [1]
// expect: shape a
// expect: [2]
// expect: shape b
// expect: 3..4

// The same primitive on different classes that share it (Object.toString).
class Plain {
  construct new() {}
}
class Other {
  construct new() {}
}
for (thing in [Plain.new(), Other.new(), Plain.new()]) System.print(thing.toString)
// expect: instance of Plain
// expect: instance of Other
// expect: instance of Plain

// Many cached primitive calls building a list.
var squares = []
for (i in 1..1000) squares.add(i * i)
System.print(squares.count) // expect: 1000
System.print(squares[999]) // expect: 1000000
