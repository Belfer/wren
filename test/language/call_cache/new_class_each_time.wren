// Each call to Maker.make defines a new class, so one call site keeps meeting
// classes it has never seen, while the collector frees the old ones. AOT code
// caches the last class per call site; it must never call the method of a
// class that is gone.
class Maker {
  static make(kind) {
    if (kind == 0) {
      class A {
        construct new(n) { _n = n }
        name { "a" }
        n { _n }
        apply(x) { x + _n }
      }
      return A
    }
    class B {
      construct new(n) { _n = n }
      name { "b" }
      n { _n }
      apply(x) { x * _n }
    }
    return B
  }
}

// One call site per method, shared by every class.
var describe = Fn.new {|obj| obj.name + obj.apply(3).toString + obj.n.toString }

var seen = {}
for (i in 0...300) {
  var cls = Maker.make(i % 3 == 0 ? 0 : 1)
  var text = describe.call(cls.new(i % 7))
  seen[text] = (seen[text] == null ? 0 : seen[text]) + 1
  if (i % 25 == 0) System.gc()
}

var total = 0
for (key in seen.keys) total = total + seen[key]
System.print(total) // expect: 300
System.print(seen["a30"]) // expect: 15
System.print(seen["b00"]) // expect: 28
System.print(seen["a96"]) // expect: 14
System.print(seen["b186"]) // expect: 28
