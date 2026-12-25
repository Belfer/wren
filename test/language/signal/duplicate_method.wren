class Foo {
  signal died
  died { "getter" } // expect error
}
