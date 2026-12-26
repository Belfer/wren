// List and Map subscripts and counts, which AOT-compiled code does directly
// for the common cases and otherwise through the normal call.
var list = [10, 20, 30]
System.print(list[0]) // expect: 10
System.print(list[2]) // expect: 30
System.print(list[-1]) // expect: 30
System.print(list[-3]) // expect: 10
System.print(list[1..2]) // expect: [20, 30]
System.print(list.count) // expect: 3

list[0] = 11
list[-1] = 33
System.print(list) // expect: [11, 20, 33]
System.print(list[1] = "x") // expect: x
System.print(list) // expect: [11, x, 33]

var empty = []
System.print(empty.count) // expect: 0

var map = {1: "one", "two": 2, true: "yes", null: "nothing", 1.5: "half"}
System.print(map[1]) // expect: one
System.print(map["two"]) // expect: 2
System.print(map[true]) // expect: yes
System.print(map[null]) // expect: nothing
System.print(map[1.5]) // expect: half
System.print(map[2]) // expect: null
System.print(map["missing"]) // expect: null
System.print(map.count) // expect: 5
map[2] = "two"
System.print(map[2]) // expect: two
System.print(map.count) // expect: 6

var range = 1..3
System.print(map[range]) // expect: null
map[range] = "range"
System.print(map[1..3]) // expect: range
map[Num] = "class"
System.print(map[Num]) // expect: class

// Other receivers take the normal path.
System.print("abc"[1]) // expect: b
System.print("abc".count) // expect: 3
System.print((1..4).count) // expect: 4

class Grid {
  construct new() { _cells = {} }
  [i] { _cells[i] }
  [i]=(value) { _cells[i] = value }
  count { 42 }
}
var grid = Grid.new()
grid[3] = "three"
System.print(grid[3]) // expect: three
System.print(grid.count) // expect: 42

// A loop over a list by index, the shape the direct path is for.
var total = 0
var nums = [1, 2, 3, 4, 5]
for (i in 0...nums.count) total = total + nums[i]
System.print(total) // expect: 15
