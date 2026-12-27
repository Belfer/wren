// A method that changes fields and then reaches a call: the inline code
// pushes the frame at the call, so the changes made before it stay made, once.
class Box {
  construct new() {
    _a = 0
    _log = []
  }
  step {
    _a = _a + 1
    if (_a > 0) _log.add(_a) // Conditional, so the method can be inlined.
    return _a
  }
  log { _log }
}
var box = Box.new()
var step = Fn.new { box.step }
System.print(step.call()) // expect: 1
System.print(step.call()) // expect: 2
System.print(step.call()) // expect: 3
System.print(box.log) // expect: [1, 2, 3]
