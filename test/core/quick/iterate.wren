// Iterating lists and ranges, which AOT-compiled code does directly for the
// common cases and otherwise through the normal call.
var out = []
for (i in 1..3) out.add(i)
System.print(out) // expect: [1, 2, 3]

out = []
for (i in 1...3) out.add(i)
System.print(out) // expect: [1, 2]

out = []
for (i in 3..1) out.add(i)
System.print(out) // expect: [3, 2, 1]

out = []
for (i in 3...1) out.add(i)
System.print(out) // expect: [3, 2]

out = []
for (i in 1...1) out.add(i)
System.print(out) // expect: []

out = []
for (i in 1..1) out.add(i)
System.print(out) // expect: [1]

out = []
for (i in 0.5..3) out.add(i)
System.print(out) // expect: [0.5, 1.5, 2.5]

out = []
for (i in -2..-4) out.add(i)
System.print(out) // expect: [-2, -3, -4]

out = []
for (x in ["a", "b", "c"]) out.add(x)
System.print(out) // expect: [a, b, c]

out = []
for (x in []) out.add(x)
System.print(out) // expect: []

// The protocol called by hand.
var list = [7, 8]
System.print(list.iterate(null)) // expect: 0
System.print(list.iterate(0)) // expect: 1
System.print(list.iterate(1)) // expect: false
System.print(list.iterate(-1)) // expect: false
System.print(list.iterate(5)) // expect: false
System.print(list.iteratorValue(1)) // expect: 8
System.print([].iterate(null)) // expect: false
System.print((1..2).iterate(null)) // expect: 1
System.print((1..2).iterate(1)) // expect: 2
System.print((1..2).iterate(2)) // expect: false
System.print((1..2).iteratorValue(2)) // expect: 2

// Other sequences take the normal path.
out = []
for (c in "hi") out.add(c)
System.print(out) // expect: [h, i]

out = []
for (entry in {1: 2}) out.add(entry.key + entry.value)
System.print(out) // expect: [3]

class Countdown is Sequence {
  construct new(n) { _n = n }
  iterate(i) {
    if (i == null) return _n
    if (i <= 1) return false
    return i - 1
  }
  iteratorValue(i) { i }
}
out = []
for (i in Countdown.new(3)) out.add(i)
System.print(out) // expect: [3, 2, 1]

// Changing the list while iterating ends the loop when the index runs out.
list = [1, 2, 3]
out = []
for (x in list) {
  out.add(x)
  if (list.count > 1) list.removeAt(-1)
}
System.print(out) // expect: [1, 2]
