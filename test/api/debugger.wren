// Tests the debugger hooks: the line hook, suspending and resuming, the locals
// a debugger sees while suspended, and suspending at an uncaught error. The
// output must be the same whether the code runs interpreted or as AOT-compiled
// native code (wren_test_aot), since a debugger relies on it.
class Debugger {
  static add(a, b) {
    var sum = a + b
    return sum
  }

  static run(n) {
    var total = 0
    for (i in 1..n) {
      total = total + add(i, 1)
    }
    var double = Fn.new {|x|
      return x * 2
    }
    var fiber = Fiber.new {
      Fiber.yield(total)
      return double.call(total)
    }
    var first = fiber.call()
    var second = fiber.call()
    System.print("total %(total) first %(first) second %(second)")
    return second
  }

  static fail() {
    var message = "boom"
    Fiber.abort(message) // expect runtime error: boom
  }

  // Turns the line hook on from inside a running call, like a script calling
  // a host's "break here" function.
  foreign static startStepping()

  static step() {
    var a = 1
    startStepping()
    var b = a + 1
    for (i in 1..2) {
      b = b * 2
    }
    return b
  }

  static accessors() {
    var p = Point.new(1)
    p.x = 5
    return p.x
  }
}

// AOT does plain getters and setters without a frame, except while the line
// hook is on, when they must show up like any other method.
class Point {
  construct new(x) { _x = x }
  x { _x }
  x=(value) { _x = value }
}

// What the host prints, in order. The line numbers above are part of the test.
// expect: line 12 depth 2
// expect: line 13 depth 2
// expect: line 14 depth 2
// expect: line 7 depth 3
// expect: line 8 depth 3
// expect: line 14 depth 2
// expect: suspended in run(_) at offset 35: n=3 total=0 seq =<object> iter =1 i=1
// expect: line 15 depth 2
// expect: line 13 depth 2
// expect: line 14 depth 2
// expect: line 7 depth 3
// expect: line 8 depth 3
// expect: line 14 depth 2
// expect: line 15 depth 2
// expect: line 13 depth 2
// expect: line 14 depth 2
// expect: line 7 depth 3
// expect: line 8 depth 3
// expect: line 14 depth 2
// expect: line 15 depth 2
// expect: line 13 depth 2
// expect: line 15 depth 2
// expect: line 16 depth 2
// expect: line 18 depth 2
// expect: line 19 depth 2
// expect: line 22 depth 2
// expect: line 23 depth 2
// expect: line 20 depth 1
// expect: line 24 depth 2
// expect: line 20 depth 1
// expect: line 21 depth 1
// expect: line 17 depth 2
// expect: suspended in new(_) block argument at offset 0: x=9
// expect: line 21 depth 1
// expect: line 25 depth 2
// expect: total 9 first 9 second 18
// expect: line 26 depth 2
// expect: result success
// expect: returned 18
// expect: line 40 depth 2
// expect: line 41 depth 2
// expect: line 42 depth 2
// expect: line 43 depth 2
// expect: line 44 depth 2
// expect: line 42 depth 2
// expect: line 43 depth 2
// expect: line 44 depth 2
// expect: line 42 depth 2
// expect: line 44 depth 2
// expect: line 45 depth 2
// expect: result success
// expect: returned 8
// expect: line 49 depth 2
// expect: line 58 depth 3
// expect: line 58 depth 4
// expect: line 58 depth 3
// expect: line 50 depth 2
// expect: line 60 depth 3
// expect: line 50 depth 2
// expect: line 51 depth 2
// expect: line 59 depth 3
// expect: line 51 depth 2
// expect: result success
// expect: returned 5
// expect: error hook: boom
// expect: suspended in fail() at offset 10: message=boom
// expect: result runtime error
