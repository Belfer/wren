// --- connect and emit -------------------------------------------------------
var s = Signal.new("hit")
s.connect {|damage, source| System.print("hit %(damage) by %(source)") }
s.connect {|damage| System.print("only damage %(damage)") } // fewer params is fine
s.connect { System.print("no params") }
s.emit(5, "orc")
// expect: hit 5 by orc
// expect: only damage 5
// expect: no params
System.print(s.connectionCount) // expect: 3

// --- disconnect by function and by connection -------------------------------
var s2 = Signal.new("tick")
var fnA = Fn.new { System.print("A") }
var connB = s2.connect { System.print("B") }
s2.connect(fnA)
System.print(s2.isConnected(fnA)) // expect: true
System.print(s2.disconnect(fnA)) // expect: true
System.print(s2.disconnect(fnA)) // expect: false
System.print(connB.disconnect()) // expect: true
System.print(connB.isConnected) // expect: false
s2.emit()
System.print(s2.hasConnections) // expect: false

// --- one-shot --------------------------------------------------------------
var s3 = Signal.new("ready")
s3.once { System.print("once") }
s3.connect { System.print("always") }
s3.emit()
// expect: once
// expect: always
s3.emit()
// expect: always

// A one-shot handler that re-emits the same signal does not run twice.
var s4 = Signal.new()
s4.once {
  System.print("first")
  s4.emit()
}
s4.emit() // expect: first

// --- owner-scoped connections ------------------------------------------------
class Enemy {
  construct new(name) { _name = name }
  onHit(damage) { System.print("%(_name) saw %(damage)") }
}
var bus = Signal.new("explosion")
var goblin = Enemy.new("goblin")
var troll = Enemy.new("troll")
bus.connect(goblin) {|d| goblin.onHit(d) }
bus.connect(troll) {|d| troll.onHit(d) }
bus.once(goblin) {|d| goblin.onHit(d * 10) }
bus.emit(3)
// expect: goblin saw 3
// expect: troll saw 3
// expect: goblin saw 30
bus.once(goblin) {|d| goblin.onHit(d) }
System.print(bus.disconnectOwner(goblin)) // expect: 2
bus.emit(4) // expect: troll saw 4

// --- automatic disconnect when the owner is collected ------------------------
// Handlers live inside functions here so they capture real upvalues, the way
// they would inside methods.
class Listener {
  construct new(name, signal) {
    _name = name
    // The block captures `this`; that must not keep the listener alive.
    signal.connect(this) {|v| System.print("%(_name) got %(v)") }
  }
}
var news = Signal.new("news")
var keep = Listener.new("kept", news)
Listener.new("temp", news) // no other reference
System.gc()
System.print(news.connectionCount) // expect: 1
news.emit(1) // expect: kept got 1

var spawn = Fn.new {|name|
  var e = Enemy.new(name)
  news.connect(e) {|v| e.onHit(v) }   // captures its owner
  news.once(e) {|v| e.onHit(v * 100) }
  return e
}
var bat = spawn.call("bat")
spawn.call("rat") // dropped immediately
System.gc()
news.emit(2)
// expect: kept got 2
// expect: bat saw 2
// expect: bat saw 200
System.print(news.connectionCount) // expect: 2
var batConn = news.connect(bat) {|v| bat.onHit(v) }
System.print(batConn.owner == bat) // expect: true
bat = null
System.gc()
System.print(batConn.isConnected) // expect: false
System.print(batConn.owner) // expect: null
System.print(news.connectionCount) // expect: 1
news.emit(3) // expect: kept got 3

// An owner that dies between emits is skipped and pruned by emit itself.
var news2 = Signal.new()
var holder = [Enemy.new("ghost")]
news2.connect(holder[0]) {|v| System.print("should not run") }
news2.connect { System.print("plain handler") }
holder.clear()
System.gc()
news2.emit(4) // expect: plain handler
System.print(news2.connectionCount) // expect: 1

var ownerErr = Fiber.new { news2.connect(5) {|v| } }.try()
System.print(ownerErr) // expect: Signal owner must be an object.

// --- changing connections during an emit -----------------------------------
var s5 = Signal.new()
var late = Fn.new { System.print("late") }
var victim = Fn.new { System.print("victim") }
s5.connect {
  System.print("first")
  s5.connect(late)       // not called until the next emit
  s5.disconnect(victim)  // skipped in this emit
}
s5.connect(victim)
s5.emit() // expect: first
s5.emit()
// expect: first
// expect: late

// --- declared parameters ---------------------------------------------------
var typed = Signal.new("moved", ["x", "y"])
System.print(typed.arity) // expect: 2
var err = Fiber.new { typed.connect {|x, y, z| } }.try()
System.print(err) // expect: Handler takes 3 arguments but signal 'moved' only passes 2.
err = Fiber.new { typed.emit(1) }.try()
System.print(err) // expect: Signal 'moved' takes 2 arguments, got 1.
err = Fiber.new { Signal.new().connect("nope") }.try()
System.print(err) // expect: Signal handler must be a function.

// --- await -------------------------------------------------------------------
var opened = Signal.new("opened")
var moved = Signal.new("moved")
var task = Fiber.new {
  System.print("waiting for door")
  var who = opened.await
  System.print("door opened by %(who)")
  var pos = moved.await
  System.print("moved to %(pos[0]),%(pos[1])")
  opened.await
  System.print("opened again")
}
task.call() // expect: waiting for door
System.print("main continues") // expect: main continues
opened.emit("player")
// expect: door opened by player
moved.emit(3, 4)
// expect: moved to 3,4
System.print(task.isDone) // expect: false
opened.emit("npc")
// expect: opened again
System.print(task.isDone) // expect: true

// A host or script scheduler that resumes the fiber every frame doesn't
// wake an await early: the fiber yields again until the signal fires.
var frameDone = Signal.new("frameDone")
var co = Fiber.new {
  frameDone.await
  System.print("resumed by signal")
}
co.call()
co.call() // spurious resume from a scheduler: keeps waiting
co.call()
System.print(co.isDone) // expect: false
frameDone.emit() // expect: resumed by signal
System.print(co.isDone) // expect: true

// Several fibers can await the same signal.
var go = Signal.new("go")
for (i in 1..3) Fiber.new { System.print("runner %(i) got %(go.await)") }.call()
go.emit("bang")
// expect: runner 1 got bang
// expect: runner 2 got bang
// expect: runner 3 got bang

System.print(go) // expect: Signal(go)
