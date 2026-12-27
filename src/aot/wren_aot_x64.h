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
#include "wren_aot_c.h"

typedef enum
{
  AOT_X64_WIN64,   // Windows x64 calling convention, COFF unwind tables.
  AOT_X64_SYSV,    // System V AMD64 (Linux), DWARF .eh_frame.

  // For testing the System V code on Windows: System V function bodies, with
  // Win64 thunks around them (an entry thunk per function, and one per helper
  // the code calls). Written as COFF, without unwind tables.
  AOT_X64_SYSV_TEST
} AotX64Target;

// Emits [function] as the global function [name] into [object]. Returns false,
// with [*error] set, if the backend can't compile it.
bool aotEmitX64(AotObject* object, AotX64Target target, const char* name,
                const WirFunction* function, const AotMachineOptions* options,
                const char** error);

// Adds what the object needs once every function is in it (the helper
// thunks of AOT_X64_SYSV_TEST).
void aotX64FinishObject(AotObject* object, AotX64Target target);

// Writes C declarations that fail to compile if the host's VM layout differs
// from the one the machine code was generated for.
void aotX64WriteLayoutCheck(AotBuffer* out, AotX64Target target,
                            const char* table);

#endif
