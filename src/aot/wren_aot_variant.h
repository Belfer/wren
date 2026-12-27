#ifndef wren_aot_variant_h
#define wren_aot_variant_h

// Unboxed variants (milestone 9d, doc/aot/DESIGN.md section 23).
//
// A function whose whole body is arithmetic on its parameters and calls to
// itself gets a second entry that takes its parameters as doubles and returns
// a double, with no frame, no boxing and no method lookup: `fib` becomes a
// plain recursive C function.
//
// The variant is only correct under guesses, so the generic entry checks them
// before it calls the variant: every parameter is a Num, and every method the
// body calls on `this` resolves, in the receiver's class, to this very
// function. Classes can't change once defined and `this` is the same all the
// way down the recursion, so checking once at the top covers every call
// inside.
//
// The body has no side effects (no stores outside its own slots, no other
// calls, no allocation), so the variant can give up at any point, for example
// when the recursion gets too deep for the C stack, and the generic code can
// simply run the call again from the start.

#include "wren_aot_ir.h"
#include "wren_aot_types.h"

typedef struct
{
  // Whether the function has a variant. Everything else is only set if so.
  bool ok;
  int arity;
  // The types under the guesses (parameters are Nums, self calls return Nums).
  WirTypes types;
  // Per instruction: a call on `this` that the guard makes a self call.
  bool* selfCall;
  // Per instruction and slot (types.slots per instruction): the slot holds
  // `this` before the instruction.
  bool* isSelf;
  // Why there is no variant, for --verbose.
  const char* reason;
} WirVariant;

void wirFindVariant(const WirFunction* function, const WirOptions* options,
                    WirVariant* result);
void wirFreeVariant(WirVariant* variant);

#endif
