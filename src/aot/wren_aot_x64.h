#ifndef wren_aot_x64_h
#define wren_aot_x64_h

// The x64 backend: turns WIR into machine code in an AotObject.
//
// Native code calls the same run-time helpers as the C backend's output and
// reads VM structures at offsets fixed when wren_aot was built. The glue C
// file the tool writes next to the object re-checks those offsets against the
// host's headers at compile time (aotX64WriteLayoutCheck).

#include "wren_aot_buffer.h"
#include "wren_aot_ir.h"
#include "wren_aot_obj.h"

typedef enum
{
  AOT_X64_WIN64,
  // AOT_X64_SYSV: milestone 4.
} AotX64Target;

// Emits [function] as the global function [name] into [object]. Returns false,
// with [*error] set, if the backend can't compile it.
bool aotEmitX64(AotObject* object, AotX64Target target, const char* name,
                const WirFunction* function, const char** error);

// Writes C declarations that fail to compile if the host's VM layout differs
// from the one the machine code was generated for.
void aotX64WriteLayoutCheck(AotBuffer* out, const char* table);

#endif
