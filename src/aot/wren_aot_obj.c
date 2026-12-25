#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "wren_aot_obj.h"

// Bytes -------------------------------------------------------------------------

void aotBytesPut(AotBytes* bytes, const void* data, size_t length)
{
  if (bytes->length + length > bytes->capacity)
  {
    size_t capacity = bytes->capacity == 0 ? 4096 : bytes->capacity * 2;
    while (capacity < bytes->length + length) capacity *= 2;
    bytes->data = (uint8_t*)realloc(bytes->data, capacity);
    bytes->capacity = capacity;
  }
  memcpy(bytes->data + bytes->length, data, length);
  bytes->length += length;
}

void aotBytesByte(AotBytes* bytes, uint8_t value)
{
  aotBytesPut(bytes, &value, 1);
}

// Little-endian, whatever the host.
void aotBytesU16(AotBytes* bytes, uint16_t value)
{
  uint8_t b[2] = { (uint8_t)value, (uint8_t)(value >> 8) };
  aotBytesPut(bytes, b, 2);
}

void aotBytesU32(AotBytes* bytes, uint32_t value)
{
  uint8_t b[4] = { (uint8_t)value, (uint8_t)(value >> 8),
                   (uint8_t)(value >> 16), (uint8_t)(value >> 24) };
  aotBytesPut(bytes, b, 4);
}

void aotBytesU64(AotBytes* bytes, uint64_t value)
{
  aotBytesU32(bytes, (uint32_t)value);
  aotBytesU32(bytes, (uint32_t)(value >> 32));
}

void aotBytesPatchU32(AotBytes* bytes, size_t offset, uint32_t value)
{
  bytes->data[offset] = (uint8_t)value;
  bytes->data[offset + 1] = (uint8_t)(value >> 8);
  bytes->data[offset + 2] = (uint8_t)(value >> 16);
  bytes->data[offset + 3] = (uint8_t)(value >> 24);
}

void aotBytesAlign(AotBytes* bytes, size_t alignment, uint8_t fill)
{
  while (bytes->length % alignment != 0) aotBytesByte(bytes, fill);
}

void aotBytesFree(AotBytes* bytes)
{
  free(bytes->data);
  memset(bytes, 0, sizeof(*bytes));
}

// Object model -------------------------------------------------------------------

static const char* const sectionNames[AOT_SECTION_COUNT] = {
  ".text", ".xdata", ".pdata", ".eh_frame"
};

static int addSymbol(AotObject* object, const char* name, int section,
                     uint32_t value, bool global, bool isFunction,
                     bool isSection)
{
  if (object->symbolCount == object->symbolCapacity)
  {
    object->symbolCapacity = object->symbolCapacity == 0
                           ? 256 : object->symbolCapacity * 2;
    object->symbols = (AotSymbol*)realloc(object->symbols,
        sizeof(AotSymbol) * object->symbolCapacity);
  }

  AotSymbol* symbol = &object->symbols[object->symbolCount];
  size_t length = strlen(name);
  symbol->name = (char*)malloc(length + 1);
  memcpy(symbol->name, name, length + 1);
  symbol->section = section;
  symbol->value = value;
  symbol->size = 0;
  symbol->global = global;
  symbol->isFunction = isFunction;
  symbol->isSection = isSection;
  return object->symbolCount++;
}

void aotObjectInit(AotObject* object)
{
  memset(object, 0, sizeof(*object));
  for (int i = 0; i < AOT_SECTION_COUNT; i++)
  {
    object->sections[i].symbol =
        addSymbol(object, sectionNames[i], i, 0, false, false, true);
  }
}

void aotObjectFree(AotObject* object)
{
  for (int i = 0; i < AOT_SECTION_COUNT; i++)
  {
    aotBytesFree(&object->sections[i].bytes);
    free(object->sections[i].relocs);
  }
  for (int i = 0; i < object->symbolCount; i++) free(object->symbols[i].name);
  free(object->symbols);
  memset(object, 0, sizeof(*object));
}

int aotObjectDefine(AotObject* object, const char* name, AotSectionKind section,
                    uint32_t value, bool global, bool isFunction)
{
  return addSymbol(object, name, section, value, global, isFunction, false);
}

void aotObjectSetSize(AotObject* object, int symbol, uint32_t size)
{
  object->symbols[symbol].size = size;
}

int aotObjectExternal(AotObject* object, const char* name)
{
  for (int i = 0; i < object->symbolCount; i++)
  {
    if (object->symbols[i].section == -1 &&
        strcmp(object->symbols[i].name, name) == 0)
    {
      return i;
    }
  }
  return addSymbol(object, name, -1, 0, true, true, false);
}

void aotObjectReloc(AotObject* object, AotSectionKind section, uint32_t offset,
                    int symbol, AotRelocKind kind)
{
  AotSection* s = &object->sections[section];
  if (s->relocCount == s->relocCapacity)
  {
    s->relocCapacity = s->relocCapacity == 0 ? 256 : s->relocCapacity * 2;
    s->relocs = (AotReloc*)realloc(s->relocs,
                                   sizeof(AotReloc) * s->relocCapacity);
  }
  s->relocs[s->relocCount].offset = offset;
  s->relocs[s->relocCount].symbol = symbol;
  s->relocs[s->relocCount].kind = kind;
  s->relocCount++;
}

// COFF ------------------------------------------------------------------------------
//
// See the Microsoft PE/COFF specification. All fields are little-endian.

#define COFF_MACHINE_AMD64 0x8664

#define COFF_SCN_CNT_CODE              0x00000020
#define COFF_SCN_CNT_INITIALIZED_DATA  0x00000040
#define COFF_SCN_ALIGN_4BYTES          0x00300000
#define COFF_SCN_ALIGN_16BYTES         0x00500000
#define COFF_SCN_LNK_NRELOC_OVFL       0x01000000
#define COFF_SCN_MEM_EXECUTE           0x20000000
#define COFF_SCN_MEM_READ              0x40000000

#define COFF_REL_AMD64_ADDR32NB 0x0003
#define COFF_REL_AMD64_REL32    0x0004

#define COFF_SYM_CLASS_EXTERNAL 2
#define COFF_SYM_CLASS_STATIC   3
#define COFF_SYM_TYPE_FUNCTION  0x20

// COFF files hold the first three sections.
#define COFF_SECTIONS 3

static const uint32_t sectionFlags[COFF_SECTIONS] = {
  COFF_SCN_CNT_CODE | COFF_SCN_ALIGN_16BYTES | COFF_SCN_MEM_EXECUTE |
      COFF_SCN_MEM_READ,
  COFF_SCN_CNT_INITIALIZED_DATA | COFF_SCN_ALIGN_4BYTES | COFF_SCN_MEM_READ,
  COFF_SCN_CNT_INITIALIZED_DATA | COFF_SCN_ALIGN_4BYTES | COFF_SCN_MEM_READ,
};

static bool coffSkips(const AotSymbol* symbol)
{
  return symbol->section >= COFF_SECTIONS;
}

// Symbol records, counting the auxiliary record each section symbol has.
static int symbolRecords(const AotSymbol* symbol)
{
  if (coffSkips(symbol)) return 0;
  return symbol->isSection ? 2 : 1;
}

bool aotWriteCoff(const AotObject* object, const char* path)
{
  AotBytes out;
  memset(&out, 0, sizeof(out));

  // COFF symbol table indices, which count auxiliary records.
  int* coffIndex = (int*)malloc(sizeof(int) * (object->symbolCount + 1));
  int records = 0;
  for (int i = 0; i < object->symbolCount; i++)
  {
    coffIndex[i] = records;
    records += symbolRecords(&object->symbols[i]);
  }

  // Lay out the file: header, section headers, then each section's data and
  // relocations, then the symbol and string tables.
  uint32_t offset = 20 + 40 * COFF_SECTIONS;
  uint32_t dataOffset[COFF_SECTIONS];
  uint32_t relocOffset[COFF_SECTIONS];
  for (int i = 0; i < COFF_SECTIONS; i++)
  {
    const AotSection* section = &object->sections[i];
    dataOffset[i] = offset;
    offset += (uint32_t)section->bytes.length;
    relocOffset[i] = offset;
    // An overflowed count takes one extra record holding the real count.
    int relocRecords = section->relocCount + (section->relocCount > 0xFFFE);
    offset += 10 * (uint32_t)relocRecords;
  }
  uint32_t symbolTableOffset = offset;

  // File header.
  aotBytesU16(&out, COFF_MACHINE_AMD64);
  aotBytesU16(&out, COFF_SECTIONS);
  aotBytesU32(&out, 0);                     // Time stamp.
  aotBytesU32(&out, symbolTableOffset);
  aotBytesU32(&out, (uint32_t)records);
  aotBytesU16(&out, 0);                     // Optional header size.
  aotBytesU16(&out, 0);                     // Characteristics.

  // Section headers.
  for (int i = 0; i < COFF_SECTIONS; i++)
  {
    const AotSection* section = &object->sections[i];
    char name[8] = { 0 };
    memcpy(name, sectionNames[i], strlen(sectionNames[i]));
    aotBytesPut(&out, name, 8);
    aotBytesU32(&out, 0);                   // Virtual size.
    aotBytesU32(&out, 0);                   // Virtual address.
    aotBytesU32(&out, (uint32_t)section->bytes.length);
    aotBytesU32(&out, section->bytes.length > 0 ? dataOffset[i] : 0);
    aotBytesU32(&out, section->relocCount > 0 ? relocOffset[i] : 0);
    aotBytesU32(&out, 0);                   // Line numbers.

    bool overflow = section->relocCount > 0xFFFE;
    aotBytesU16(&out, overflow ? 0xFFFF : (uint16_t)section->relocCount);
    aotBytesU16(&out, 0);                   // Line number count.
    aotBytesU32(&out, sectionFlags[i] | (overflow ? COFF_SCN_LNK_NRELOC_OVFL : 0));
  }

  // Section data and relocations.
  for (int i = 0; i < COFF_SECTIONS; i++)
  {
    const AotSection* section = &object->sections[i];
    if (section->bytes.length > 0)
    {
      aotBytesPut(&out, section->bytes.data, section->bytes.length);
    }

    if (section->relocCount > 0xFFFE)
    {
      // The first record's address holds the count, itself included.
      aotBytesU32(&out, (uint32_t)section->relocCount + 1);
      aotBytesU32(&out, 0);
      aotBytesU16(&out, 0);
    }
    for (int r = 0; r < section->relocCount; r++)
    {
      const AotReloc* reloc = &section->relocs[r];
      aotBytesU32(&out, reloc->offset);
      aotBytesU32(&out, (uint32_t)coffIndex[reloc->symbol]);
      // PC32 has no COFF form; the x64 backend only uses it in .eh_frame.
      aotBytesU16(&out, reloc->kind == AOT_RELOC_REL32
                        ? COFF_REL_AMD64_REL32 : COFF_REL_AMD64_ADDR32NB);
    }
  }

  // Symbols. Names longer than 8 bytes go in the string table, which starts
  // with its own 4-byte size.
  AotBytes strings;
  memset(&strings, 0, sizeof(strings));
  aotBytesU32(&strings, 0);

  for (int i = 0; i < object->symbolCount; i++)
  {
    const AotSymbol* symbol = &object->symbols[i];
    if (coffSkips(symbol)) continue;
    size_t length = strlen(symbol->name);
    if (length <= 8)
    {
      char name[8] = { 0 };
      memcpy(name, symbol->name, length);
      aotBytesPut(&out, name, 8);
    }
    else
    {
      aotBytesU32(&out, 0);
      aotBytesU32(&out, (uint32_t)strings.length);
      aotBytesPut(&strings, symbol->name, length + 1);
    }

    aotBytesU32(&out, symbol->value);
    aotBytesU16(&out, (uint16_t)(symbol->section + 1)); // 0 = undefined.
    aotBytesU16(&out, symbol->isFunction ? COFF_SYM_TYPE_FUNCTION : 0);
    aotBytesByte(&out, symbol->global ? COFF_SYM_CLASS_EXTERNAL
                                      : COFF_SYM_CLASS_STATIC);
    aotBytesByte(&out, symbol->isSection ? 1 : 0);

    if (symbol->isSection)
    {
      // Section definition auxiliary record.
      const AotSection* section = &object->sections[symbol->section];
      aotBytesU32(&out, (uint32_t)section->bytes.length);
      aotBytesU16(&out, section->relocCount > 0xFFFF
                        ? 0xFFFF : (uint16_t)section->relocCount);
      aotBytesU16(&out, 0);                 // Line numbers.
      aotBytesU32(&out, 0);                 // Checksum.
      aotBytesU16(&out, 0);                 // Number (COMDAT only).
      aotBytesByte(&out, 0);                // Selection.
      aotBytesByte(&out, 0);
      aotBytesU16(&out, 0);
    }
  }

  aotBytesPatchU32(&strings, 0, (uint32_t)strings.length);
  aotBytesPut(&out, strings.data, strings.length);

  bool ok = false;
  FILE* file = fopen(path, "wb");
  if (file != NULL)
  {
    ok = fwrite(out.data, 1, out.length, file) == out.length;
    ok = fclose(file) == 0 && ok;
  }

  aotBytesFree(&strings);
  aotBytesFree(&out);
  free(coffIndex);
  return ok;
}

// ELF ---------------------------------------------------------------------------------
//
// See the System V gABI, the x86-64 psABI and the AArch64 ELF ABI. An ELF64
// little-endian relocatable object with RELA relocations.

#define ELF_ET_REL        1
#define ELF_EM_X86_64     62
#define ELF_EM_AARCH64    183

#define ELF_SHT_PROGBITS  1
#define ELF_SHT_SYMTAB    2
#define ELF_SHT_STRTAB    3
#define ELF_SHT_RELA      4
#define ELF_SHT_X86_64_UNWIND 0x70000001

#define ELF_SHF_ALLOC     0x2
#define ELF_SHF_EXECINSTR 0x4
#define ELF_SHF_INFO_LINK 0x40

#define ELF_STB_LOCAL     0
#define ELF_STB_GLOBAL    1
#define ELF_STT_NOTYPE    0
#define ELF_STT_FUNC      2
#define ELF_STT_SECTION   3

#define ELF_R_X86_64_PC32  2
#define ELF_R_X86_64_PLT32 4
#define ELF_R_AARCH64_PREL32 261
#define ELF_R_AARCH64_CALL26 283

// The file's sections, in order.
enum
{
  ELF_NULL,
  ELF_TEXT,
  ELF_EH_FRAME,
  ELF_RELA_TEXT,
  ELF_RELA_EH_FRAME,
  ELF_SYMTAB,
  ELF_STRTAB,
  ELF_SHSTRTAB,
  ELF_NOTE_GNU_STACK,
  ELF_SECTION_COUNT
};

static int elfSectionOf(int section)
{
  if (section == AOT_SECTION_TEXT) return ELF_TEXT;
  if (section == AOT_SECTION_EH_FRAME) return ELF_EH_FRAME;
  return -1;
}

static uint32_t readU32(const AotBytes* bytes, uint32_t offset)
{
  const uint8_t* b = bytes->data + offset;
  return (uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) |
         ((uint32_t)b[3] << 24);
}

static void writeRelas(AotBytes* out, const AotSection* section,
                       AotElfMachine machine, const int* elfIndex)
{
  for (int r = 0; r < section->relocCount; r++)
  {
    const AotReloc* reloc = &section->relocs[r];
    int64_t addend = (int32_t)readU32(&section->bytes, reloc->offset);
    uint32_t type;
    if (reloc->kind == AOT_RELOC_CALL26)
    {
      type = ELF_R_AARCH64_CALL26;
      addend = 0;
    }
    else if (machine == AOT_ELF_AARCH64)
    {
      type = ELF_R_AARCH64_PREL32;
    }
    else if (reloc->kind == AOT_RELOC_REL32)
    {
      // Relative to the end of the field: S + A - P with A = -4.
      type = ELF_R_X86_64_PLT32;
      addend -= 4;
    }
    else
    {
      type = ELF_R_X86_64_PC32;
    }
    aotBytesU64(out, reloc->offset);
    aotBytesU64(out, ((uint64_t)elfIndex[reloc->symbol] << 32) | type);
    aotBytesU64(out, (uint64_t)addend);
  }
}

static void elfSectionHeader(AotBytes* out, uint32_t name, uint32_t type,
                             uint64_t flags, uint64_t offset, uint64_t size,
                             uint32_t link, uint32_t info, uint64_t align,
                             uint64_t entsize)
{
  aotBytesU32(out, name);
  aotBytesU32(out, type);
  aotBytesU64(out, flags);
  aotBytesU64(out, 0);          // Address.
  aotBytesU64(out, offset);
  aotBytesU64(out, size);
  aotBytesU32(out, link);
  aotBytesU32(out, info);
  aotBytesU64(out, align);
  aotBytesU64(out, entsize);
}

static void elfSymbol(AotBytes* out, uint32_t name, uint8_t info,
                      uint16_t section, uint64_t value, uint64_t size)
{
  aotBytesU32(out, name);
  aotBytesByte(out, info);
  aotBytesByte(out, 0);         // Default visibility.
  aotBytesU16(out, section);
  aotBytesU64(out, value);
  aotBytesU64(out, size);
}

bool aotWriteElf(const AotObject* object, AotElfMachine machine,
                 const char* path)
{
  bool x86 = machine == AOT_ELF_X86_64;
  const AotSection* text = &object->sections[AOT_SECTION_TEXT];
  const AotSection* ehFrame = &object->sections[AOT_SECTION_EH_FRAME];

  // Symbol table: the null symbol and the locals first, then the globals.
  // Symbols of sections ELF leaves out are dropped.
  int* elfIndex = (int*)malloc(sizeof(int) * (object->symbolCount + 1));
  AotBytes symtab, strtab;
  memset(&symtab, 0, sizeof(symtab));
  memset(&strtab, 0, sizeof(strtab));
  aotBytesByte(&strtab, 0);
  elfSymbol(&symtab, 0, 0, 0, 0, 0);
  int count = 1;

  for (int pass = 0; pass < 2; pass++)
  {
    bool wantGlobal = pass == 1;
    for (int i = 0; i < object->symbolCount; i++)
    {
      const AotSymbol* symbol = &object->symbols[i];
      if (symbol->global != wantGlobal) continue;

      int section = symbol->section < 0 ? 0 : elfSectionOf(symbol->section);
      if (section < 0)
      {
        elfIndex[i] = 0;
        continue;
      }

      if (symbol->isSection)
      {
        elfSymbol(&symtab, 0, (ELF_STB_LOCAL << 4) | ELF_STT_SECTION,
                  (uint16_t)section, 0, 0);
      }
      else
      {
        uint32_t name = (uint32_t)strtab.length;
        aotBytesPut(&strtab, symbol->name, strlen(symbol->name) + 1);
        uint8_t type = symbol->section < 0 ? ELF_STT_NOTYPE
                     : symbol->isFunction ? ELF_STT_FUNC : ELF_STT_NOTYPE;
        elfSymbol(&symtab, name,
                  (uint8_t)(((symbol->global ? ELF_STB_GLOBAL : ELF_STB_LOCAL) << 4) | type),
                  (uint16_t)section, symbol->value, symbol->size);
      }
      elfIndex[i] = count++;
    }
    if (pass == 0) elfIndex[object->symbolCount] = count;  // First global.
  }
  int firstGlobal = elfIndex[object->symbolCount];

  AotBytes relaText, relaEhFrame;
  memset(&relaText, 0, sizeof(relaText));
  memset(&relaEhFrame, 0, sizeof(relaEhFrame));
  writeRelas(&relaText, text, machine, elfIndex);
  writeRelas(&relaEhFrame, ehFrame, machine, elfIndex);

  // Section names.
  static const char* const names[ELF_SECTION_COUNT] = {
    "", ".text", ".eh_frame", ".rela.text", ".rela.eh_frame", ".symtab",
    ".strtab", ".shstrtab", ".note.GNU-stack"
  };
  AotBytes shstrtab;
  memset(&shstrtab, 0, sizeof(shstrtab));
  uint32_t nameOffset[ELF_SECTION_COUNT];
  for (int i = 0; i < ELF_SECTION_COUNT; i++)
  {
    nameOffset[i] = (uint32_t)shstrtab.length;
    aotBytesPut(&shstrtab, names[i], strlen(names[i]) + 1);
  }

  // Lay out: header, then each section's contents (16-byte aligned), then the
  // section headers.
  const AotBytes* contents[ELF_SECTION_COUNT] = {
    NULL, &text->bytes, &ehFrame->bytes, &relaText, &relaEhFrame, &symtab,
    &strtab, &shstrtab, NULL
  };
  uint64_t offsets[ELF_SECTION_COUNT];
  uint64_t offset = 64;
  for (int i = 0; i < ELF_SECTION_COUNT; i++)
  {
    offset = (offset + 15) & ~(uint64_t)15;
    offsets[i] = offset;
    if (contents[i] != NULL) offset += contents[i]->length;
  }
  uint64_t headersOffset = (offset + 7) & ~(uint64_t)7;

  AotBytes out;
  memset(&out, 0, sizeof(out));

  static const uint8_t ident[16] = {
    0x7F, 'E', 'L', 'F', 2 /* 64-bit */, 1 /* little-endian */,
    1 /* version */, 0 /* System V ABI */
  };
  aotBytesPut(&out, ident, 16);
  aotBytesU16(&out, ELF_ET_REL);
  aotBytesU16(&out, x86 ? ELF_EM_X86_64 : ELF_EM_AARCH64);
  aotBytesU32(&out, 1);                 // Version.
  aotBytesU64(&out, 0);                 // Entry.
  aotBytesU64(&out, 0);                 // Program headers.
  aotBytesU64(&out, headersOffset);
  aotBytesU32(&out, 0);                 // Flags.
  aotBytesU16(&out, 64);                // Header size.
  aotBytesU16(&out, 0);                 // Program header entry size.
  aotBytesU16(&out, 0);                 // Program header count.
  aotBytesU16(&out, 64);                // Section header entry size.
  aotBytesU16(&out, ELF_SECTION_COUNT);
  aotBytesU16(&out, ELF_SHSTRTAB);

  for (int i = 0; i < ELF_SECTION_COUNT; i++)
  {
    while (out.length < offsets[i]) aotBytesByte(&out, 0);
    if (contents[i] != NULL && contents[i]->length > 0)
    {
      aotBytesPut(&out, contents[i]->data, contents[i]->length);
    }
  }
  while (out.length < headersOffset) aotBytesByte(&out, 0);

#define SIZE_OF(i) (contents[i] != NULL ? (uint64_t)contents[i]->length : 0)
  elfSectionHeader(&out, 0, 0, 0, 0, 0, 0, 0, 0, 0);
  elfSectionHeader(&out, nameOffset[ELF_TEXT], ELF_SHT_PROGBITS,
                   ELF_SHF_ALLOC | ELF_SHF_EXECINSTR, offsets[ELF_TEXT],
                   SIZE_OF(ELF_TEXT), 0, 0, 16, 0);
  elfSectionHeader(&out, nameOffset[ELF_EH_FRAME],
                   x86 ? ELF_SHT_X86_64_UNWIND : ELF_SHT_PROGBITS,
                   ELF_SHF_ALLOC, offsets[ELF_EH_FRAME], SIZE_OF(ELF_EH_FRAME),
                   0, 0, 8, 0);
  elfSectionHeader(&out, nameOffset[ELF_RELA_TEXT], ELF_SHT_RELA,
                   ELF_SHF_INFO_LINK, offsets[ELF_RELA_TEXT],
                   SIZE_OF(ELF_RELA_TEXT), ELF_SYMTAB, ELF_TEXT, 8, 24);
  elfSectionHeader(&out, nameOffset[ELF_RELA_EH_FRAME], ELF_SHT_RELA,
                   ELF_SHF_INFO_LINK, offsets[ELF_RELA_EH_FRAME],
                   SIZE_OF(ELF_RELA_EH_FRAME), ELF_SYMTAB, ELF_EH_FRAME, 8, 24);
  elfSectionHeader(&out, nameOffset[ELF_SYMTAB], ELF_SHT_SYMTAB, 0,
                   offsets[ELF_SYMTAB], SIZE_OF(ELF_SYMTAB), ELF_STRTAB,
                   (uint32_t)firstGlobal, 8, 24);
  elfSectionHeader(&out, nameOffset[ELF_STRTAB], ELF_SHT_STRTAB, 0,
                   offsets[ELF_STRTAB], SIZE_OF(ELF_STRTAB), 0, 0, 1, 0);
  elfSectionHeader(&out, nameOffset[ELF_SHSTRTAB], ELF_SHT_STRTAB, 0,
                   offsets[ELF_SHSTRTAB], SIZE_OF(ELF_SHSTRTAB), 0, 0, 1, 0);
  // Marks the stack as not executable.
  elfSectionHeader(&out, nameOffset[ELF_NOTE_GNU_STACK], ELF_SHT_PROGBITS, 0,
                   offsets[ELF_NOTE_GNU_STACK], 0, 0, 0, 1, 0);
#undef SIZE_OF

  bool ok = false;
  FILE* file = fopen(path, "wb");
  if (file != NULL)
  {
    ok = fwrite(out.data, 1, out.length, file) == out.length;
    ok = fclose(file) == 0 && ok;
  }

  aotBytesFree(&out);
  aotBytesFree(&symtab);
  aotBytesFree(&strtab);
  aotBytesFree(&shstrtab);
  aotBytesFree(&relaText);
  aotBytesFree(&relaEhFrame);
  free(elfIndex);
  return ok;
}
