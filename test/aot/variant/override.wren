// A recursive method on `this` that a subclass overrides: for a subclass
// receiver the self call goes to the override, so the variant must not run.
class Base {
  construct new() {}
  steps(n) {
    if (n < 1) return 0
    return 1 + steps(n - 1)
  }
}
class Double is Base {
  construct new() {}
  steps(n) {
    if (n < 1) return 0
    return 2 + super.steps(n - 1)
  }
}
System.print(Base.new().steps(5)) // expect: 5
// Double.steps(3) = 2 + Base.steps(2) on a Double, whose self call goes back
// to Double.steps(1) = 2 + Base.steps(0): 2 + (1 + 2) = 5. A variant run for
// Base.steps would give 2 + 2 = 4.
System.print(Double.new().steps(3)) // expect: 5
