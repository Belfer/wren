// A closure that writes a captured counter. Captured slots stay in memory, so
// the loop sees every write.
var f = Fn.new {
  var i = 0
  var bump = Fn.new { i = i + 10 }
  var steps = 0
  while (i < 35) {
    i = i + 1
    bump.call()
    steps = steps + 1
  }
  return "%(i) %(steps)"
}
System.print(f.call()) // expect: 44 4
