// A local that holds a Num for a while and then something else. The double
// copy must not outlive the Num.
var f = Fn.new {
  var x = 0
  var i = 0
  while (i < 5) {
    x = x + i
    if (i == 4) x = "s%(x)"
    i = i + 1
  }
  return x
}
System.print(f.call()) // expect: s10

var g = Fn.new {|n|
  var a = 1
  var b = 2.5
  var c = a * b
  if (n) c = null
  return c
}
System.print(g.call(false)) // expect: 2.5
System.print(g.call(true)) // expect: null
