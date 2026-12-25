class Player {
  signal healthChanged(old, new)
  signal died
  signal spaced(
    first,
    second
  )
  static signal spawned(player)

  construct new(name) {
    _name = name
    _health = 10
    _died = "user field" // not the signal's storage
    Player.spawned.emit(this)
  }

  name { _name }
  userField { _died }

  damage(n) {
    var old = _health
    _health = (_health - n).max(0)
    healthChanged.emit(old, _health)
    if (_health == 0) died.emit()
  }
}

Player.spawned.connect {|p| System.print("spawned %(p.name)") }
var a = Player.new("a") // expect: spawned a
var b = Player.new("b") // expect: spawned b

a.healthChanged.connect {|old, new| System.print("a: %(old) -> %(new)") }
a.died.connect { System.print("a died") }
a.damage(4) // expect: a: 10 -> 6
a.damage(10)
// expect: a: 6 -> 0
// expect: a died
b.damage(1) // nothing connected to b

System.print(a.healthChanged) // expect: Signal(healthChanged)
System.print(a.healthChanged.params) // expect: [old, new]
System.print(a.died.params) // expect: []
System.print(a.spaced.params) // expect: [first, second]
System.print(Player.spawned.params) // expect: [player]

// Created once per instance, and each instance has its own.
System.print(a.died == a.died) // expect: true
System.print(a.died == b.died) // expect: false
System.print(Player.spawned == Player.spawned) // expect: true
System.print(a.userField) // expect: user field

// Signals are inherited like any other getter, and subclasses can add more.
class Boss is Player {
  signal enraged
  construct new(name) { super(name) }
}
var boss = Boss.new("boss") // expect: spawned boss
boss.died.connect { System.print("boss died") }
boss.enraged.connect { System.print("boss enraged") }
boss.enraged.emit() // expect: boss enraged
boss.damage(20) // expect: boss died
System.print(boss.died == a.died) // expect: false

// Declared parameters are enforced.
var error = Fiber.new { a.healthChanged.emit(1) }.try()
System.print(error) // expect: Signal 'healthChanged' takes 2 arguments, got 1.
error = Fiber.new { a.died.connect {|x| } }.try()
System.print(error) // expect: Handler takes 1 arguments but signal 'died' only passes 0.
