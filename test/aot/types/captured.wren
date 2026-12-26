// A local that a closure captures can be changed through the closure by any
// call, so after a call nothing is known about it. See basics.wren.

class T {
  static captured() {
    var c = 1
    var other = 2
    var g = c + 1       // types: c=num other=num
    // Fn.new(_) is a call too, so c is unknown from here on.
    var f = Fn.new { c = "changed" }
    f.call()            // types: c=any other=num g=num
    System.print(c)     // types: c=any other=num
  }

  static capturedInLoop() {
    var n = 0
    var bump = Fn.new { n = n + 1 }
    for (i in 1..3) {
      bump.call()       // types: i=num n=any
    }
    System.print(n)     // types: n=any
  }
}

T.captured() // expect: changed
T.capturedInLoop() // expect: 3
