class Owner {
  construct new(name) { _name = name }
  name { _name }
}

// The value is kept alive while the target is.
var owner = Owner.new("goblin")
var ref = WeakRef.new(owner, Fn.new { "handler" })
System.gc()
System.print(ref.value.call()) // expect: handler

// A value that captures its own target doesn't keep the target alive.
var make = Fn.new {|name|
  var o = Owner.new(name)
  return [o, WeakRef.new(o, Fn.new { o.name })] // the closure captures o
}
var pair = make.call("troll")
var capturing = pair[1]
System.gc()
System.print(capturing.value.call()) // expect: troll
pair = null // now only the closure's upvalue references the owner
System.gc()
System.print(capturing.isAlive) // expect: false
System.print(capturing.value) // expect: null

// A list that holds the target, as the value, also doesn't keep it alive.
var holder = Owner.new("orc")
var listRef = WeakRef.new(holder, [holder, 1, 2])
holder = null
System.gc()
System.print(listRef.isAlive) // expect: false
System.print(listRef.value) // expect: null

// The value is still released if only the reference itself is dropped.
var survivor = Owner.new("elf")
var dropped = WeakRef.new(survivor, Owner.new("value"))
dropped = null
System.gc()
System.print(survivor.name) // expect: elf
