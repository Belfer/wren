#ifndef wren_aot_types_h
#define wren_aot_types_h

// Type analysis over WIR (milestone 9a, see doc/aot/DESIGN.md section 20).
//
// A forward dataflow pass that works out, for every instruction, what kinds of
// value each live stack slot can hold when the instruction runs. Every fact is
// a proof, never a guess: it comes from constants, from core methods whose
// results are fixed (Num, Bool, Null, String and Range can't be subclassed or
// reopened, so `a + b` on a Num receiver is always Num addition), and from the
// branches that test a value. Parameters, fields, module variables, upvalues
// and the results of other calls are unknown.
//
// The facts hold whichever way the code runs, natively or in the interpreter,
// because both run the same bytecode with the same meaning. So they still hold
// when native code is entered at a resume point after the interpreter ran part
// of the frame. Slots that a closure in the function captures can be written
// through the upvalue by any call, so a call makes them unknown.

#include <stdint.h>

#include "wren_aot_ir.h"

// A set of the kinds a value can be. 0 means the slot is dead (or the code
// unreachable); WIR_KIND_ANY means nothing is known.
typedef uint8_t WirKind;

#define WIR_KIND_NUM    ((WirKind)0x01)
#define WIR_KIND_TRUE   ((WirKind)0x02)
#define WIR_KIND_FALSE  ((WirKind)0x04)
#define WIR_KIND_NULL   ((WirKind)0x08)
#define WIR_KIND_STRING ((WirKind)0x10)
#define WIR_KIND_RANGE  ((WirKind)0x20)
#define WIR_KIND_OTHER  ((WirKind)0x40) // Any other object (instances, lists...).
#define WIR_KIND_BOOL   ((WirKind)(WIR_KIND_TRUE | WIR_KIND_FALSE))
#define WIR_KIND_ANY    ((WirKind)0x7f)

// Kinds whose class takes == and != from Object, which compares with
// wrenValuesEqual. Core classes can't be subclassed or reopened, so these never
// change.
#define WIR_KIND_EQUALITY ((WirKind)(WIR_KIND_BOOL | WIR_KIND_NULL | \
                                     WIR_KIND_STRING | WIR_KIND_RANGE))

typedef struct
{
  // Slots per instruction in [kinds].
  int slots;
  // kinds[i * slots + s]: what slot s can hold just before WIR instruction i
  // runs. All 0 for unreachable instructions; 0 for slots at or above the
  // instruction's depth.
  WirKind* kinds;
  // Whether a closure created in the function captures the slot.
  bool* captured;
} WirTypes;

// Analyses [function], which must have lowered without an error. [options]
// gives the VM whose method names the calls use; without one, every call
// result is unknown.
void wirInferTypes(const WirFunction* function, const WirOptions* options,
                   WirTypes* result);
void wirFreeTypes(WirTypes* types);

// Guesses to analyse under (milestone 9d): the result is only valid where a
// guard makes them true. Unlike everything wirInferTypes proves, these are
// assumptions.
typedef struct
{
  // Kinds of slots [0, entrySlots) on entry (receiver and parameters), or
  // NULL for unknown.
  const WirKind* entry;
  int entrySlots;
  // Per instruction: for a WIR_CALL, the kind of its result if nonzero.
  const WirKind* callResults;
} WirAssumptions;

void wirInferTypesAssuming(const WirFunction* function, const WirOptions* options,
                           const WirAssumptions* assume, WirTypes* result);

// What slot [slot] can hold before instruction [index].
static inline WirKind wirKindOf(const WirTypes* types, int index, int slot)
{
  return types->kinds[index * types->slots + slot];
}

// Writes a readable name for [kind] ("num", "bool", "num|null", "any") to
// [out], which should hold at least 64 characters.
void wirKindName(WirKind kind, char* out, int size);

#endif
