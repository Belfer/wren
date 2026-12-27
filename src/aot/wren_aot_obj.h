#ifndef wren_aot_obj_h
#define wren_aot_obj_h

// A small, format-neutral model of an object file: sections of bytes, symbols
// and relocations. Machine-code backends fill it in; a writer turns it into a
// real format (COFF or ELF).

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct
{
  uint8_t* data;
  size_t length;
  size_t capacity;
} AotBytes;

void aotBytesPut(AotBytes* bytes, const void* data, size_t length);
void aotBytesByte(AotBytes* bytes, uint8_t value);
void aotBytesU16(AotBytes* bytes, uint16_t value);
void aotBytesU32(AotBytes* bytes, uint32_t value);
void aotBytesU64(AotBytes* bytes, uint64_t value);
void aotBytesPatchU32(AotBytes* bytes, size_t offset, uint32_t value);
void aotBytesAlign(AotBytes* bytes, size_t alignment, uint8_t fill);
void aotBytesFree(AotBytes* bytes);

typedef enum
{
  // 32-bit offset from the end of the field to the symbol (x64 call/jmp).
  AOT_RELOC_REL32,
  // 32-bit address of the symbol relative to the image base (Windows unwind
  // tables).
  AOT_RELOC_ADDR32NB,
  // 32-bit offset from the field itself to the symbol (ELF .eh_frame).
  AOT_RELOC_PC32,
  // An AArch64 BL: the instruction's 26-bit word offset to the symbol. The
  // instruction's offset field is left 0, and the addend is 0.
  AOT_RELOC_CALL26
} AotRelocKind;

// A relocation's addend is whatever the field holds when the object is
// written (0 for calls, a function's offset for section-relative ones). Each
// writer turns that into its format's convention.

typedef struct
{
  uint32_t offset;   // Where in the section.
  int symbol;        // Index into AotObject.symbols.
  AotRelocKind kind;
} AotReloc;

typedef enum
{
  AOT_SECTION_TEXT,
  AOT_SECTION_XDATA,   // Windows x64 unwind info.
  AOT_SECTION_PDATA,   // Windows x64 function table.
  AOT_SECTION_EH_FRAME,// DWARF call frame information (ELF).
  AOT_SECTION_COUNT
} AotSectionKind;

typedef struct
{
  AotBytes bytes;
  AotReloc* relocs;
  int relocCount;
  int relocCapacity;
  int symbol;   // The section's own symbol, for section-relative relocations.
} AotSection;

typedef struct
{
  char* name;
  int section;   // AotSectionKind, or -1 for an undefined (external) symbol.
  uint32_t value;
  uint32_t size;   // Of a function, or 0.
  bool global;
  bool isFunction;
  bool isSection;
} AotSymbol;

typedef struct
{
  AotSection sections[AOT_SECTION_COUNT];
  AotSymbol* symbols;
  int symbolCount;
  int symbolCapacity;
} AotObject;

void aotObjectInit(AotObject* object);
void aotObjectFree(AotObject* object);

// Adds a symbol defined in [section] at [value].
int aotObjectDefine(AotObject* object, const char* name, AotSectionKind section,
                    uint32_t value, bool global, bool isFunction);

void aotObjectSetSize(AotObject* object, int symbol, uint32_t size);

// Returns the undefined symbol [name], adding it the first time.
int aotObjectExternal(AotObject* object, const char* name);

void aotObjectReloc(AotObject* object, AotSectionKind section, uint32_t offset,
                    int symbol, AotRelocKind kind);

// Writes [object] as an AMD64 COFF object file. Returns false on I/O errors.
// The .eh_frame section is left out.
bool aotWriteCoff(const AotObject* object, const char* path);

typedef enum
{
  AOT_ELF_X86_64,
  AOT_ELF_AARCH64
} AotElfMachine;

// Writes [object] as an ELF64 relocatable object for [machine]. The .xdata
// and .pdata sections are left out.
bool aotWriteElf(const AotObject* object, AotElfMachine machine,
                 const char* path);

#endif
