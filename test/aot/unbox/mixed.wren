// Num operators where one operand is proven a Num and the other isn't.
class Vec {
  construct new(x) { _x = x }
  +(other) { Vec.new(_x + other) }
  x { _x }
}

var f = Fn.new {|v|
  var one = 1
  var r = v + one // expect runtime error: Right operand must be a string.
  return r
}
System.print(f.call(2)) // expect: 3
System.print(f.call(Vec.new(5)).x) // expect: 6
f.call("a")
