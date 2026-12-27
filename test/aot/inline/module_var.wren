// Inline methods that read and write module variables and use `!`.
var Total = 0
class T {
  construct new(on) { _on = on }
  flip {
    _on = !_on
    if (_on) Total = Total + 1
    return this
  }
  on { _on }
}
var t = T.new(false)
var i = 0
while (i < 5) {
  t.flip
  i = i + 1
}
System.print(Total) // expect: 3
System.print(t.on) // expect: true
