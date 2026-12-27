// A fiber that yields from inside a loop on Nums. Every local must be back in
// its slot when it yields, and come back when it resumes.
var fiber = Fiber.new {
  var total = 0
  var i = 0
  while (i < 4) {
    var square = i * i
    Fiber.yield(total)
    total = total + square
    i = i + 1
  }
  return total
}
System.print(fiber.call()) // expect: 0
System.print(fiber.call()) // expect: 0
System.print(fiber.call()) // expect: 1
System.print(fiber.call()) // expect: 5
System.print(fiber.call()) // expect: 14
