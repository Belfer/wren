// Comparisons used directly as conditions, including NaN, which compares
// unordered: false for every operator except !=.
var nan = 0 / 0
var one = 1
var two = 2

var check = Fn.new {|a, b|
  var r = ""
  if (a < b) r = r + "<" else r = r + "."
  if (a > b) r = r + ">" else r = r + "."
  if (a <= b) r = r + "l" else r = r + "."
  if (a >= b) r = r + "g" else r = r + "."
  if (a == b) r = r + "=" else r = r + "."
  if (a != b) r = r + "!" else r = r + "."
  return r
}

System.print(check.call(one, two)) // expect: <.l..!
System.print(check.call(two, one)) // expect: .>.g.!
System.print(check.call(one, one)) // expect: ..lg=.
System.print(check.call(nan, one)) // expect: .....!
System.print(check.call(one, nan)) // expect: .....!
System.print(check.call(nan, nan)) // expect: .....!

// Negated conditions jump the other way.
var neg = Fn.new {|a, b|
  var r = ""
  if (!(a < b)) r = r + "<" else r = r + "."
  if (!(a == b)) r = r + "=" else r = r + "."
  if (!(a != b)) r = r + "!" else r = r + "."
  return r
}
System.print(neg.call(one, two)) // expect: .=.
System.print(neg.call(nan, nan)) // expect: <=.

// A constant on either side.
var n = 0
while (n < 3) n = n + 1
System.print(n) // expect: 3
if (nan < 1) System.print("bad") else System.print("ok") // expect: ok
if (1 != nan) System.print("ok") // expect: ok
if (nan == 1) System.print("bad") else System.print("ok") // expect: ok

// Not a Num: the call path still applies.
if ("a" == "a") System.print("strings") // expect: strings
if (null != false) System.print("mixed") // expect: mixed
