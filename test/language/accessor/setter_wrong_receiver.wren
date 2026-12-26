class Foo {
  construct new() { _x = 1 }
  x { _x }
}

// A getter's name on a class that does not define it is still an error.
Foo.new().y // expect runtime error: Foo does not implement 'y'.
