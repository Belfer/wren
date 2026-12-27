#ifndef wren_aot_a64_h
#define wren_aot_a64_h

// The AArch64 backend: turns WIR into A64 machine code in an AotObject, for
// the AAPCS64 calling convention on ELF platforms (Linux), with DWARF
// .eh_frame unwind information.
//
// Like the x64 backend, native code calls the same run-time helpers as the C
// backend's output and reads VM structures at the offsets in
// wren_aot_layout.h, which the glue C file re-checks at compile time.

#include "wren_aot_buffer.h"
#include "wren_aot_ir.h"
#include "wren_aot_obj.h"
#include "wren_aot_c.h"

// Emits [function] as the global function [name] into [object]. Returns false,
// with [*error] set, if the backend can't compile it.
bool aotEmitA64(AotObject* object, const char* name,
                const WirFunction* function, const AotMachineOptions* options,
                const char** error);

// Writes C declarations that fail to compile unless the compiler targets
// AArch64 Linux and the host's VM layout matches the generated code.
void aotA64WriteLayoutCheck(AotBuffer* out, const char* table);

#endif
