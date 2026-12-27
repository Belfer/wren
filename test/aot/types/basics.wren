// What the AOT type analysis (wren_aot --dump-types) proves. Each
// "types:" comment lists the kinds of named locals before that line runs;
// util/aot_types.py checks them. "any" means nothing is known.

class T {
  static constants() {
    var a = 1
    var s = "text"
    var n = null
    var t = true
    var b = a + 2   // types: a=num s=string n=null t=true
    var c = b * a   // types: b=num
    var d = c < 10  // types: c=num
    var e = !d      // types: d=bool
    var f = -c      // types: e=bool
    System.print(f) // types: f=num
  }

  static parameters(x, y) {
    var z = x + 1   // types: x=any y=any
    var w = 1 + x   // types: z=any
    System.print(w) // types: w=num
  }

  static strings() {
    var s = "a" + "b"
    var n = s.count  // types: s=string
    var u = s == "x" // types: n=num
    var v = s[0]     // types: u=bool
    System.print(v)  // types: v=string
  }

  static ranges() {
    var r = 1..3
    var from = r.from  // types: r=range
    var to = r.to      // types: from=num
    var k = 1.type     // types: to=num
    System.print(k)    // types: k=any
  }

  static joins(flag) {
    var v = 1
    if (flag) v = "s"
    var w = v           // types: v=num|string
    var x = null
    if (flag) x = 3
    if (x) {
      System.print(x)   // types: x=num
    } else {
      System.print(x)   // types: x=null
    }
    System.print(w)
  }

  static unknowns() {
    var list = [1, 2]
    var m = list[0]     // types: list=any
    var q = __field     // types: m=any
    System.print(q)     // types: q=any
  }
}

T.constants() // expect: -3
T.parameters(1, 2) // expect: 2
T.strings() // expect: a
T.ranges() // expect: Num
T.joins(true) // expect: 3
// expect: s
T.joins(false) // expect: null
// expect: 1
T.unknowns() // expect: null
