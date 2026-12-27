// Recursion deeper than the variant's limit: the variant gives up and the
// generic code runs the call, on the fiber's stack.
class Count {
  static down(n) {
    if (n < 1) return 0
    return 1 + down(n - 1)
  }
}
System.print(Count.down(10)) // expect: 10
System.print(Count.down(50000)) // expect: 50000
System.print(Count.down(20)) // expect: 20
