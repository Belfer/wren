#ifndef wren_aot_c_h
#define wren_aot_c_h

// The C backend: turns WIR into C source that uses the building blocks in
// wren_aot.h. The host compiles the result with its own C compiler.

#include "wren_aot_buffer.h"
#include "wren_aot_ir.h"
#include "wren_aot_types.h"
#include "wren_aot_variant.h"

typedef struct
{
  // Check before each instruction that every slot holds what the type
  // analysis said (wren_aot --check-types, for testing the analysis).
  bool checkTypes;
  // Keep slots proven to be Nums in C doubles between handover points
  // (milestone 9b). On unless wren_aot --no-unbox.
  bool unbox;
} AotCOptions;

// Writes the native entry function [name] for [function] to [out]. [types] is
// the type analysis of [function]; without it (NULL) the code neither unboxes
// nor checks. With a [variant] (milestone 9d), also writes the unboxed variant
// and the guard at the entry that calls it.
void aotEmitC(AotBuffer* out, const char* name, const WirFunction* function,
              const WirTypes* types, const WirVariant* variant,
              const AotCOptions* options);

#endif
