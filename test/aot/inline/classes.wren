// The same call site sees one class for a while, then a subclass that
// overrides the method, another class, and a String.
class A {
  construct new() { _v = 1 }
  twice { _v * 2 }
}
class B is A {
  construct new() { super() }
  twice { 100 }
}
class C {
  construct new() {}
  twice { "c" }
}
class S {
  construct new() {}
  twice { "s" }
}
var twice = Fn.new {|o| o.twice } // expect runtime error: Num does not implement 'twice'.
var a = A.new()
System.print(twice.call(a)) // expect: 2
System.print(twice.call(a)) // expect: 2
System.print(twice.call(a)) // expect: 2
System.print(twice.call(B.new())) // expect: 100
System.print(twice.call(B.new())) // expect: 100
System.print(twice.call(C.new())) // expect: c
System.print(twice.call(a)) // expect: 2
System.print(twice.call(a)) // expect: 2
System.print(twice.call(S.new())) // expect: s
twice.call(5)
