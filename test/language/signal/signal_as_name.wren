// "signal" is only a keyword when a name follows it.
class Radio {
  construct new() { _signal = 0 }
  signal { _signal }
  signal=(value) { _signal = value }
  signal(boost) { _signal + boost }
  static signal { "static getter" }
  check() {
    var signal = "local"
    return signal
  }
}

var radio = Radio.new()
radio.signal = 5
System.print(radio.signal) // expect: 5
System.print(radio.signal(2)) // expect: 7
System.print(Radio.signal) // expect: static getter
System.print(radio.check()) // expect: local

var signal = "module variable"
System.print(signal) // expect: module variable
