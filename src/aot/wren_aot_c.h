#ifndef wren_aot_c_h
#define wren_aot_c_h

// The C backend: turns WIR into C source that uses the building blocks in
// wren_aot.h. The host compiles the result with its own C compiler.

#include "wren_aot_buffer.h"
#include "wren_aot_ir.h"
#include "wren_aot_types.h"
#include "wren_aot_variant.h"

// The whole module, for guarded inlining (milestone 9e): a call site can run
// the body of another of the module's functions inline.
typedef struct
{
  // For method names.
  WrenVM* vm;
  // Every function of the module, lowered, in wrenAotCollectFunctions order.
  const WirFunction* functions;
  // The C name of each one's native entry, or NULL where there is none.
  const char* const* names;
  // Whether each one can be inlined (wirInlinable).
  const bool* inlinable;
  int count;
} AotCModule;

// The module's inlinable methods a call site's cache may hold: those whose
// name is the one [call] calls (at most AOT_MAX_INLINE_CANDIDATES, never
// function [self] itself). Writes their indexes to [candidates] and returns
// how many; 0 for calls that aren't candidates for inlining at all.
#define AOT_MAX_INLINE_CANDIDATES 2
int aotInlineCandidates(const AotCModule* module, int self,
                        const WirFunction* function, const WirInst* call,
                        int* candidates);

// What the machine-code backends (x64, a64) specialize with (milestone 9f).
// Any field may be NULL, and so may the whole struct: then they emit the
// plain milestone 8 code.
typedef struct
{
  // The type analysis of the function.
  const WirTypes* types;
  // Its unboxed variant, if it has one (variant->ok).
  const WirVariant* variant;
  // The module and this function's index in it, for inlining.
  const AotCModule* module;
  int self;
} AotMachineOptions;

typedef struct
{
  // Check before each instruction that every slot holds what the type
  // analysis said (wren_aot --check-types, for testing the analysis).
  bool checkTypes;
  // Keep slots proven to be Nums in C doubles between handover points
  // (milestone 9b). On unless wren_aot --no-unbox.
  bool unbox;
  // The module and this function's index in it, for inlining; NULL for none.
  const AotCModule* module;
  int self;
} AotCOptions;

// Writes the native entry function [name] for [function] to [out]. [types] is
// the type analysis of [function]; without it (NULL) the code neither unboxes
// nor checks. With a [variant] (milestone 9d), also writes the unboxed variant
// and the guard at the entry that calls it.
void aotEmitC(AotBuffer* out, const char* name, const WirFunction* function,
              const WirTypes* types, const WirVariant* variant,
              const AotCOptions* options);

#endif
