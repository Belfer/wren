class Door {
  signal opened(who)
  construct new() {}
}

var door = Door.new()
Fiber.new {
  System.print("waiting")
  System.print("opened by %(door.opened.await)")
}.call() // expect: waiting
door.opened.emit("player") // expect: opened by player
