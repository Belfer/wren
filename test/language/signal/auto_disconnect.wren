class Door {
  signal opened(who)
  construct new() {}
}

class Guard {
  construct new(name, door) {
    _name = name
    // The block captures `this`, which must not keep the guard alive.
    door.opened.connect(this) {|who| System.print("%(_name) sees %(who)") }
  }
}

var door = Door.new()
var kept = Guard.new("kept", door)
Guard.new("temp", door)
System.gc()
door.opened.emit("thief") // expect: kept sees thief
System.print(door.opened.connectionCount) // expect: 1
