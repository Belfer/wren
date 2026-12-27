// An error inside a method that runs inline: the inline code pushes the
// method's frame where it can't go on, so the error comes from the method's
// own line, with the method in the stack trace.
class Counter {
  construct new(n) { _n = n }
  bump { _n = _n + 1 } // expect runtime error: Right operand must be a string.
  n { _n }
}
var bump = Fn.new {|c| c.bump }
var c = Counter.new(1)
bump.call(c)
bump.call(c)
bump.call(c)
System.print(c.n) // expect: 4
bump.call(Counter.new("x"))
