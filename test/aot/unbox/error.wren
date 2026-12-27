// A runtime error inside a loop on Nums, after values have been unboxed.
var f = Fn.new {
  var total = 0
  var i = 0
  while (i < 3) {
    total = total + i
    i = i + 1
  }
  System.print(total) // expect: 3
  total.foo // expect runtime error: Num does not implement 'foo'.
}
f.call()
