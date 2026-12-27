// == and != on Strings, Bools, Null and Ranges, both where the analysis knows
// the receiver's kind and where it doesn't.

class Point {
  construct new(x) { _x = x }
  x { _x }
  ==(other) { other is Point && other.x == _x }
  !=(other) { !(this == other) }
}

var same = Fn.new {|a, b| a == b }
var different = Fn.new {|a, b| a != b }
var branch = Fn.new {|a, b|
  if (a == b) return "same"
  return "different"
}
var notBranch = Fn.new {|a, b|
  if (a != b) return "different"
  return "same"
}

var values = ["abc", "ab" + "c", "abd", "", true, false, null, 1..3, 1..3,
              1...3, 1, 1.0, Point.new(1), Point.new(1), Point.new(2)]
var count = 0
for (a in values) {
  for (b in values) {
    var s = same.call(a, b)
    if (s == different.call(a, b)) System.print("mismatch %(a) %(b)")
    if ((s ? "same" : "different") != branch.call(a, b)) System.print("branch %(a) %(b)")
    if (branch.call(a, b) != notBranch.call(a, b)) System.print("not %(a) %(b)")
    if (s) count = count + 1
  }
}
System.print(count) // expect: 23

// Known kinds.
var n = 0
for (i in 1..3) {
  if ("abc" == "abc") n = n + 1
  if ("abc" != "abd") n = n + 1
  if (null == null) n = n + 1
  if (true != false) n = n + 1
  if ("abc" == 3) n = n + 100
  if (null == false) n = n + 100
}
System.print(n) // expect: 12
System.print("x" == "x") // expect: true
System.print(null != null) // expect: false
System.print((1..2) == (1..2)) // expect: true
System.print((1..2) == (1...2)) // expect: false
