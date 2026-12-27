// An inlined method of a subclass reads and writes its own fields, which come
// after its superclass's: binding the method moves their indexes, so the
// inline code must use the bound bytecode.
class Base {
  construct new() {
    _a = "base a"
    _b = "base b"
  }
  a { _a }
}
class Derived is Base {
  construct new(limit) {
    super()
    _count = 0
    _limit = limit
  }
  step {
    _count = _count + 1
    if (_count >= _limit) _count = 0
    return _count
  }
  count { _count }
}

var d = Derived.new(3)
var steps = []
for (i in 1..7) steps.add(d.step)
System.print(steps) // expect: [1, 2, 0, 1, 2, 0, 1]
System.print(d.count) // expect: 1
System.print(d.a) // expect: base a
