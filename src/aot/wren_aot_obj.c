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
  ".text", ".xdata", ".pdata"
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

static const uint32_t sectionFlags[AOT_SECTION_COUNT] = {
  COFF_SCN_CNT_CODE | COFF_SCN_ALIGN_16BYTES | COFF_SCN_MEM_EXECUTE |
      COFF_SCN_MEM_READ,
  COFF_SCN_CNT_INITIALIZED_DATA | COFF_SCN_ALIGN_4BYTES | COFF_SCN_MEM_READ,
  COFF_SCN_CNT_INITIALIZED_DATA | COFF_SCN_ALIGN_4BYTES | COFF_SCN_MEM_READ,
};

// Symbol records, counting the auxiliary record each section symbol has.
static int symbolRecords(const AotSymbol* symbol)
{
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
  uint32_t offset = 20 + 40 * AOT_SECTION_COUNT;
  uint32_t dataOffset[AOT_SECTION_COUNT];
  uint32_t relocOffset[AOT_SECTION_COUNT];
  for (int i = 0; i < AOT_SECTION_COUNT; i++)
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
  aotBytesU16(&out, AOT_SECTION_COUNT);
  aotBytesU32(&out, 0);                     // Time stamp.
  aotBytesU32(&out, symbolTableOffset);
  aotBytesU32(&out, (uint32_t)records);
  aotBytesU16(&out, 0);                     // Optional header size.
  aotBytesU16(&out, 0);                     // Characteristics.

  // Section headers.
  for (int i = 0; i < AOT_SECTION_COUNT; i++)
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
  for (int i = 0; i < AOT_SECTION_COUNT; i++)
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
