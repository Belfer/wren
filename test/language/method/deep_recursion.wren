// Recursion much deeper than ahead-of-time compiled code calls itself
// directly on the C stack, through methods, functions and constructors.
class Count {
  static down(n) {
    if (n == 0) return 0
    return down(n - 1) + 1
  }

  construct new(n) {
    _child = n == 0 ? null : Count.new(n - 1)
    _depth = n
  }

  depth { _child == null ? 1 : _child.depth + 1 }

  static fail(n) {
    if (n == 0) Fiber.abort("deep error")
    return fail(n - 1) + 1
  }
}

System.print(Count.down(50000)) // expect: 50000

var fn = null
fn = Fn.new {|n| n == 0 ? 0 : fn.call(n - 1) + 1 }
System.print(fn.call(50000)) // expect: 50000

System.print(Count.new(20000).depth) // expect: 20001

// An error deep down unwinds every native frame.
var fiber = Fiber.new { Count.fail(50000) }
System.print(fiber.try()) // expect: deep error
System.print(Count.down(10)) // expect: 10
