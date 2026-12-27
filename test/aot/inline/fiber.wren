// A method that yields from its fiber runs inline up to the call, then as a
// normal frame.
class Gen {
  construct new() { _i = 0 }
  next {
    _i = _i + 1
    if (_i > 0) Fiber.yield(_i) // Conditional, so the method can be inlined.
    return _i * 10
  }
}
var g = Gen.new()
var fiber = Fiber.new {
  var total = 0
  for (k in 1..3) total = total + g.next
  return total
}
System.print(fiber.call()) // expect: 1
System.print(fiber.call()) // expect: 2
System.print(fiber.call()) // expect: 3
System.print(fiber.call()) // expect: 60
