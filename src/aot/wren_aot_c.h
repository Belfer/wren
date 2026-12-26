#ifndef wren_aot_c_h
#define wren_aot_c_h

// The C backend: turns WIR into C source that uses the building blocks in
// wren_aot.h. The host compiles the result with its own C compiler.

#include "wren_aot_buffer.h"
#include "wren_aot_ir.h"
#include "wren_aot_types.h"

// Writes the native entry function [name] for [function] to [out]. With
// [checkTypes], the code also checks before each instruction that every slot
// holds what the type analysis said (wren_aot --check-types, for testing).
void aotEmitC(AotBuffer* out, const char* name, const WirFunction* function,
              const WirTypes* checkTypes);

#endif
