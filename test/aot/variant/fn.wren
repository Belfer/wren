// Block functions with numeric bodies.
var square = Fn.new {|x| x * x }
var poly = Fn.new {|x, y|
  var t = x * 2
  if (t > y) return t - y // expect runtime error: Right operand must be a number.
  return y % 7
}
System.print(square.call(9)) // expect: 81
System.print(square.call(-0.5)) // expect: 0.25
System.print(poly.call(10, 3)) // expect: 17
System.print(poly.call(1, 30)) // expect: 2
poly.call(1, "x")
