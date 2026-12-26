// Loop counters and values that change kind in a loop. See basics.wren.

class T {
  static rangeLoop() {
    var sum = 0
    for (i in 0...10) {
      sum = sum + i   // types: i=num sum=num $seq=range $iter=num
    }
    System.print(sum) // types: sum=num
  }

  static whileLoop() {
    var i = 0
    while (i < 5) {
      i = i + 1       // types: i=num
    }
    System.print(i)   // types: i=num
  }

  static changesKind() {
    var z = 0
    for (j in 0..3) {
      z = j < 2 ? z + 1 : "done"   // types: z=num|string j=num
    }
    System.print(z)   // types: z=num|string
  }

  static listLoop(list) {
    var total = 0
    for (x in list) {
      // total + x with total a Num is a Num (or an error), whatever x is.
      total = total + x   // types: x=any total=num
    }
    System.print(total)
  }
}

T.rangeLoop() // expect: 45
T.whileLoop() // expect: 5
T.changesKind() // expect: done
T.listLoop([1, 2, 3]) // expect: 6
