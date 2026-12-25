class Foo {
  construct new(name) { _name = name }
  toString { "Foo(%(_name))" }
}

var foo = Foo.new("a")
var ref = WeakRef.new(foo)
System.print(ref is WeakRef) // expect: true
System.print(ref.isAlive) // expect: true
System.print(ref.target) // expect: Foo(a)
System.print(ref.value) // expect: null
System.print(ref) // expect: WeakRef(Foo(a))

// Still referenced, so a collection keeps it.
System.gc()
System.print(ref.isAlive) // expect: true

// The weak reference alone doesn't keep it alive.
foo = null
System.gc()
System.print(ref.isAlive) // expect: false
System.print(ref.target) // expect: null
System.print(ref) // expect: WeakRef(dead)

// Objects that are always reachable stay alive.
var classRef = WeakRef.new(Foo)
System.gc()
System.print(classRef.target) // expect: Foo
