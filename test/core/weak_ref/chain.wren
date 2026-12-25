class Node {
  construct new(name) { _name = name }
  name { _name }
}

// b is reachable only through the value of the first ephemeron. Once that
// is marked, the second ephemeron's value must be kept too.
var a = Node.new("a")
var b = Node.new("b")
var second = WeakRef.new(b, Node.new("c"))
var first = WeakRef.new(a, [b, second])
b = null
second = null

System.gc()
var kept = first.value[1]
System.print(kept.isAlive) // expect: true
System.print(kept.value.name) // expect: c

// Dropping the root of the chain releases everything behind it.
var tail = WeakRef.new(first.value[0])
kept = null
a = null
System.gc()
System.print(first.isAlive) // expect: false
System.print(tail.isAlive) // expect: false

// Many references to the same target.
var target = Node.new("t")
var refs = (1..50).map {|i| WeakRef.new(target, i) }.toList
System.gc()
System.print(refs.all {|r| r.isAlive }) // expect: true
target = null
System.gc()
System.print(refs.any {|r| r.isAlive }) // expect: false
