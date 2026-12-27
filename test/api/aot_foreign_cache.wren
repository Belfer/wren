// Foreign methods through native code's call site cache: one site seeing a
// foreign class, then a Wren class with the same methods, then the foreign
// class again; static foreign methods; and a foreign method that aborts its
// fiber from a warm site.

foreign class Counter {
  construct new() {}
  foreign increment(amount)
  foreign value
}

class WrenCounter {
  construct new() { _value = 0 }
  increment(amount) { _value = _value + amount }
  value { _value }
}

class Error {
  foreign static runtimeError
}

var bump = Fn.new {|counter, times|
  for (i in 1..times) counter.increment(i)
  return counter.value
}

var a = Counter.new()
var b = WrenCounter.new()
System.print(bump.call(a, 100)) // expect: 5050
System.print(bump.call(b, 100)) // expect: 5050
System.print(bump.call(a, 10))  // expect: 5105
System.print(bump.call(Counter.new(), 3)) // expect: 6

var raise = Fn.new { Error.runtimeError }
var errors = []
for (i in 1..3) {
  var fiber = Fiber.new { raise.call() }
  errors.add(fiber.try())
}
System.print(errors) // expect: [Error!, Error!, Error!]
// The site still works after the errors.
System.print(bump.call(a, 1)) // expect: 5106
