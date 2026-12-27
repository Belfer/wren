// Calls where the variant's guesses don't hold run the generic code.
class Math {
  static twice(n) { n + n }
  static sum(a, b, c) { a + b * c }
}
System.print(Math.twice(21)) // expect: 42
System.print(Math.twice("ab")) // expect: abab
System.print(Math.twice(1.5)) // expect: 3
System.print(Math.sum(1, 2, 3)) // expect: 7
System.print(Math.sum("a", "b", 2)) // expect: abb
