// wren_aot: compiles Wren modules ahead of time.
//
//   wren_aot [options] module.wren... [--dir directory]...
//
// For each module it compiles the source with the normal Wren compiler (no
// code runs), lowers every function's bytecode to WIR and writes native code
// for it with the chosen backend, plus a table of module records the host
// passes to wrenAotRegister(). See doc/aot/DESIGN.md.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
  #include <windows.h>
#else
  #include <dirent.h>
  #include <sys/stat.h>
#endif

#include "wren.h"
#include "wren_aot.h"
#include "wren_aot_buffer.h"
#include "wren_aot_c.h"
#include "wren_aot_ir.h"
#include "wren_aot_types.h"
#include "wren_aot_variant.h"
#include "wren_aot_obj.h"
#include "wren_aot_x64.h"
#include "wren_aot_a64.h"
#include "wren_vm.h"

typedef struct
{
  const char* output;
  const char* table;
  int split;
  bool verbose;
  bool dumpWir;
  bool dumpTypes;
  bool checkTypes;
  bool noUnbox;
  bool noVariants;
  bool noInline;
  bool x64;   // --backend x64*: machine code in <output>.obj/.o, glue in <output>.c
  AotX64Target x64Target;
  bool a64;   // --backend a64: AArch64 machine code in <output>.o, glue in <output>.c

  char** inputs;
  int inputCount;
  int inputCapacity;
} Options;

typedef struct
{
  int modules;
  int modulesSkipped;
  int functions;
  int functionsFailed;
  int variants;
} Totals;

static void usage(void)
{
  fprintf(stderr,
    "usage: wren_aot [options] <module.wren>... [--dir <directory>]...\n"
    "\n"
    "  -o <path>         Output path without extension (default: wren_aot_out).\n"
    "                    Writes <path>.c, plus <path>_0.c... with --split.\n"
    "  --split <n>       Spread the native code over n extra files.\n"
    "  --table <name>    Name of the module table (default: wrenAotModules).\n"
    "  --dir <path>      Compile every .wren file under <path>.\n"
    "  --backend <b>     c (default), x64-win64 (COFF in <path>.obj),\n"
    "                    x64-sysv (ELF in <path>.o), x64 for the host's\n"
    "                    convention, or a64 (AArch64 Linux, ELF in <path>.o).\n"
    "  --dump-wir        Print the WIR of every function to stdout.\n"
    "  --dump-types      Print what the type analysis proves about each\n"
    "                    instruction's live slots to stdout.\n"
    "  --check-types     C backend only: check every proven type at run time\n"
    "                    (aborts on a mismatch). For testing the analysis.\n"
    "  --no-unbox        Don't use the type analysis: keep every value boxed,\n"
    "                    and test operand types as milestone 8 did. For\n"
    "                    comparing.\n"
    "  --no-variants     No unboxed variants of numeric functions. For\n"
    "                    comparing.\n"
    "  --no-inline       No guarded inlining of small methods. For comparing.\n"
    "  --verbose         Report functions that could not be compiled.\n");
}

static void addInput(Options* options, const char* path)
{
  if (options->inputCount == options->inputCapacity)
  {
    options->inputCapacity = options->inputCapacity == 0
                           ? 64 : options->inputCapacity * 2;
    options->inputs = (char**)realloc(options->inputs,
                                      sizeof(char*) * options->inputCapacity);
  }
  size_t length = strlen(path);
  char* copy = (char*)malloc(length + 1);
  memcpy(copy, path, length + 1);
  for (char* c = copy; *c; c++) if (*c == '\\') *c = '/';
  options->inputs[options->inputCount++] = copy;
}

static bool endsWith(const char* text, const char* suffix)
{
  size_t a = strlen(text), b = strlen(suffix);
  return a >= b && strcmp(text + a - b, suffix) == 0;
}

static void addDirectory(Options* options, const char* directory)
{
#ifdef _WIN32
  char pattern[MAX_PATH];
  snprintf(pattern, sizeof(pattern), "%s/*", directory);
  WIN32_FIND_DATAA data;
  HANDLE find = FindFirstFileA(pattern, &data);
  if (find == INVALID_HANDLE_VALUE) return;
  do
  {
    if (strcmp(data.cFileName, ".") == 0 || strcmp(data.cFileName, "..") == 0)
    {
      continue;
    }
    char path[MAX_PATH];
    snprintf(path, sizeof(path), "%s/%s", directory, data.cFileName);
    if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
    {
      addDirectory(options, path);
    }
    else if (endsWith(data.cFileName, ".wren"))
    {
      addInput(options, path);
    }
  } while (FindNextFileA(find, &data));
  FindClose(find);
#else
  DIR* dir = opendir(directory);
  if (dir == NULL) return;
  struct dirent* entry;
  while ((entry = readdir(dir)) != NULL)
  {
    if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0)
    {
      continue;
    }
    char path[4096];
    snprintf(path, sizeof(path), "%s/%s", directory, entry->d_name);
    struct stat info;
    if (stat(path, &info) != 0) continue;
    if (S_ISDIR(info.st_mode)) addDirectory(options, path);
    else if (endsWith(entry->d_name, ".wren")) addInput(options, path);
  }
  closedir(dir);
#endif
}

static int comparePaths(const void* a, const void* b)
{
  return strcmp(*(const char* const*)a, *(const char* const*)b);
}

static char* readFile(const char* path, int* length)
{
  FILE* file = fopen(path, "rb");
  if (file == NULL) return NULL;
  fseek(file, 0, SEEK_END);
  long size = ftell(file);
  rewind(file);
  char* buffer = (char*)malloc((size_t)size + 1);
  size_t read = fread(buffer, 1, (size_t)size, file);
  fclose(file);
  buffer[read] = '\0';
  *length = (int)read;
  return buffer;
}

// Writes [buffer] to [path] unless the file already holds exactly that, so
// unchanged output doesn't trigger a rebuild.
static bool writeIfChanged(const char* path, const AotBuffer* buffer)
{
  int existingLength = 0;
  char* existing = readFile(path, &existingLength);
  bool same = existing != NULL && (size_t)existingLength == buffer->length &&
              memcmp(existing, buffer->data, buffer->length) == 0;
  free(existing);
  if (same) return true;

  FILE* file = fopen(path, "wb");
  if (file == NULL)
  {
    fprintf(stderr, "wren_aot: cannot write '%s'\n", path);
    return false;
  }
  fwrite(buffer->data, 1, buffer->length, file);
  fclose(file);
  return true;
}

// The module name the test runner and most hosts use: the path without its
// extension.
static void moduleName(const char* path, char* out, size_t size)
{
  snprintf(out, size, "%s", path);
  size_t length = strlen(out);
  if (endsWith(out, ".wren")) out[length - 5] = '\0';
}

static void dumpWir(const char* path, int index, const WirFunction* function)
{
  printf("-- %s fn %d (%s)%s%s\n", path, index,
         function->fn->debug->name ? function->fn->debug->name : "?",
         function->error ? ": " : "", function->error ? function->error : "");
  for (int i = 0; i < function->count; i++)
  {
    const WirInst* inst = &function->insts[i];
    printf("  %c%c %4d  d=%-3d %-18s num=%d dst=%d src=%d base=%d argc=%d "
           "index=%d operand=%d target=%d\n",
           inst->isTarget ? 'T' : ' ', inst->isResume ? 'R' : ' ',
           inst->offset, inst->depth,
           wirOpcodeName(inst->op), (int)inst->numOp, inst->dst, inst->src, inst->base,
           inst->argc, inst->index, inst->operand, inst->target);
  }
}

// The name of the local in [slot] at [offset], from the debug info, or NULL.
static const char* localName(ObjFn* fn, int slot, int offset)
{
  for (int i = 0; i < fn->debug->numLocals; i++)
  {
    const struct FnDebugLocal* local = &fn->debug->locals[i];
    if (local->slot == slot && local->start <= offset && offset < local->end)
    {
      return local->name;
    }
  }
  return NULL;
}

// One line per reachable instruction: its offset, line and opcode, then every
// live slot the analysis knows something about, by local name where it has one.
static void dumpTypes(const char* path, int index, const WirFunction* function,
                      const WirOptions* wirOptions)
{
  printf("-- %s fn %d (%s)\n", path, index,
         function->fn->debug->name ? function->fn->debug->name : "?");
  if (function->error != NULL) return;

  WirTypes types;
  wirInferTypes(function, wirOptions, &types);
  for (int i = 0; i < function->count; i++)
  {
    const WirInst* inst = &function->insts[i];
    bool reached = false;
    for (int s = 0; s < inst->depth && s < types.slots; s++)
    {
      if (wirKindOf(&types, i, s) != 0) reached = true;
    }
    if (!reached && inst->depth > 0) continue;

    printf("  @%-4d line %-4d %-17s |", inst->offset, inst->line,
           wirOpcodeName(inst->op));
    for (int s = 0; s < inst->depth && s < types.slots; s++)
    {
      WirKind kind = wirKindOf(&types, i, s);
      if (kind == WIR_KIND_ANY || kind == 0) continue;
      char name[64];
      wirKindName(kind, name, sizeof(name));
      const char* local = localName(function->fn, s, inst->offset);
      // Hidden locals ("seq ", "iter ") end in a space so code can't name
      // them; print them as $seq, $iter.
      if (local != NULL && local[0] != '\0' && local[strlen(local) - 1] == ' ')
      {
        printf(" $%.*s=%s", (int)strlen(local) - 1, local, name);
      }
      else if (local != NULL) printf(" %s=%s", local, name);
      else printf(" s%d=%s", s, name);
    }
    printf("\n");
  }
  wirFreeTypes(&types);
}

// Compiles the module at [path] and writes its native code and module record
// to [out]. Returns false if the module doesn't compile.
static bool compileModule(const Options* options, const char* path,
                          int moduleIndex, AotBuffer* out, AotObject* object,
                          Totals* totals)
{
  int length = 0;
  char* source = readFile(path, &length);
  if (source == NULL)
  {
    fprintf(stderr, "wren_aot: cannot read '%s'\n", path);
    return false;
  }

  char name[1024];
  moduleName(path, name, sizeof(name));

  // A fresh VM per module keeps symbol tables from growing across modules.
  WrenConfiguration config;
  wrenInitConfiguration(&config);
  WrenVM* vm = wrenNewVM(&config);

  ObjClosure* closure = wrenCompileSource(vm, name, source, false, false);
  if (closure == NULL)
  {
    if (options->verbose) fprintf(stderr, "skipped %s: compile error\n", path);
    wrenFreeVM(vm);
    free(source);
    return false;
  }

  int count = wrenAotCollectFunctions(closure->fn, NULL, 0);
  ObjFn** fns = (ObjFn**)malloc(sizeof(ObjFn*) * count);
  wrenAotCollectFunctions(closure->fn, fns, count);

  WirOptions wirOptions;
  memset(&wirOptions, 0, sizeof(wirOptions));
  wirOptions.vm = vm;

  bool* compiled = (bool*)calloc(count, sizeof(bool));
  unsigned long long* hashes =
      (unsigned long long*)calloc(count, sizeof(unsigned long long));

  aotBufferPrintf(out, "// %s\n\n", path);

  // Every function is lowered first, so a call site can inline another
  // function of the module (C backend, milestone 9e).
  WirFunction* lowered = (WirFunction*)calloc(count, sizeof(WirFunction));
  char (*cNames)[128] = malloc(sizeof(*cNames) * (count > 0 ? count : 1));
  const char** entryNames = (const char**)calloc(count, sizeof(char*));
  bool* inlinable = (bool*)calloc(count, sizeof(bool));
  bool cBackend = !options->x64 && !options->a64;
  for (int i = 0; i < count; i++)
  {
    wirLower(fns[i], &wirOptions, &lowered[i]);
    snprintf(cNames[i], sizeof(cNames[i]), "%s_m%d_f%d", options->table,
             moduleIndex, i);
    if (lowered[i].error == NULL)
    {
      entryNames[i] = cNames[i];
      inlinable[i] = cBackend && !options->noInline &&
                     wirInlinable(&lowered[i]) == NULL;
    }
  }
  AotCModule cModule;
  cModule.vm = vm;
  cModule.functions = lowered;
  cModule.names = entryNames;
  cModule.inlinable = inlinable;
  cModule.count = count;

  // Prototypes, so any function can name any other's entry.
  if (cBackend)
  {
    for (int i = 0; i < count; i++)
    {
      if (entryNames[i] == NULL) continue;
      aotBufferPrintf(out, "static int %s(WrenVM* vm, ObjFiber* fiber, CallFrame* frame);\n",
                      entryNames[i]);
    }
    aotBufferPrintf(out, "\n");
  }

  for (int i = 0; i < count; i++)
  {
    WirFunction function = lowered[i];
    if (options->dumpWir) dumpWir(path, i, &function);
    if (options->dumpTypes) dumpTypes(path, i, &function, &wirOptions);

    totals->functions++;
    if (function.error != NULL)
    {
      totals->functionsFailed++;
      if (options->verbose)
      {
        fprintf(stderr, "interpreted %s fn %d (%s): %s\n", path, i,
                fns[i]->debug->name ? fns[i]->debug->name : "?",
                function.error);
      }
    }
    else
    {
      char fnName[128];
      snprintf(fnName, sizeof(fnName), "%s_m%d_f%d", options->table,
               moduleIndex, i);
      const char* error = NULL;

      // The type analysis drives unboxing, the checks and the machine code's
      // fast paths. The checks roughly double a function's code, which is
      // too much for C compilers on the few huge functions of test/limit, so
      // those get none of it.
      bool typed = (options->checkTypes || !options->noUnbox) &&
                   function.count <= 4000;
      WirTypes types;
      if (typed) wirInferTypes(&function, &wirOptions, &types);
      WirVariant variant;
      memset(&variant, 0, sizeof(variant));
      if (!options->noVariants) wirFindVariant(&function, &wirOptions, &variant);
      if (variant.ok) totals->variants++;
      if (options->verbose && !options->noVariants)
      {
        fprintf(stderr, "%s fn %d (%s): %s\n", path, i,
                fns[i]->debug->name ? fns[i]->debug->name : "?",
                variant.ok ? "unboxed variant" : variant.reason);
      }

      AotMachineOptions machine;
      machine.types = typed ? &types : NULL;
      machine.variant = variant.ok ? &variant : NULL;
      machine.module = options->noInline ? NULL : &cModule;
      machine.self = i;

      if (options->x64)
      {
        if (aotEmitX64(object, options->x64Target, fnName, &function, &machine, &error))
        {
          aotBufferPrintf(out, "int %s(WrenVM* vm, ObjFiber* fiber, CallFrame* frame);\n",
                          fnName);
        }
      }
      else if (options->a64)
      {
        if (aotEmitA64(object, fnName, &function, &machine, &error))
        {
          aotBufferPrintf(out, "int %s(WrenVM* vm, ObjFiber* fiber, CallFrame* frame);\n",
                          fnName);
        }
      }
      else
      {
        AotCOptions cOptions;
        cOptions.checkTypes = options->checkTypes;
        cOptions.unbox = !options->noUnbox;
        cOptions.module = options->noInline ? NULL : &cModule;
        cOptions.self = i;
        aotEmitC(out, fnName, &function, typed ? &types : NULL, &variant, &cOptions);
      }
      if (variant.ok) wirFreeVariant(&variant);
      if (typed) wirFreeTypes(&types);
      if (error != NULL)
      {
        totals->functionsFailed++;
        if (options->verbose)
        {
          fprintf(stderr, "interpreted %s fn %d (%s): %s: %s\n", path, i,
                  fns[i]->debug->name ? fns[i]->debug->name : "?",
                  options->a64 ? "a64" : "x64", error);
        }
      }
      else
      {
        compiled[i] = true;
        hashes[i] = wrenAotHashFn(fns[i]);
      }
    }
  }
  for (int i = 0; i < count; i++) wirFree(&lowered[i]);
  free(lowered);
  free(cNames);
  free(entryNames);
  free(inlinable);

  aotBufferPrintf(out, "static const WrenAotFunction %s_m%d_fns[] = {\n",
                  options->table, moduleIndex);
  for (int i = 0; i < count; i++)
  {
    if (compiled[i])
    {
      aotBufferPrintf(out, "  { %s_m%d_f%d, 0x%016llxULL },\n",
                      options->table, moduleIndex, i, hashes[i]);
    }
    else
    {
      aotBufferPrintf(out, "  { NULL, 0 },\n");
    }
  }
  aotBufferPrintf(out, "};\n\n");

  // Escape the name for a C string literal.
  aotBufferPrintf(out, "const WrenAotModule %s_m%d = {\n"
                       "  WREN_AOT_ABI_VERSION, \"", options->table, moduleIndex);
  for (const char* c = name; *c; c++)
  {
    if (*c == '"' || *c == '\\') aotBufferPrintf(out, "\\");
    aotBufferPrintf(out, "%c", *c);
  }
  aotBufferPrintf(out, "\",\n  0x%016llxULL, %d, %d, %s_m%d_fns\n};\n\n",
                  wrenAotHashSource(source, length), length, count,
                  options->table, moduleIndex);

  free(compiled);
  free(hashes);
  free(fns);
  wrenFreeVM(vm);
  free(source);
  return true;
}

static const char* fileHeader =
  "// Generated by wren_aot. Do not edit.\n"
  "// Compile against the same Wren version, with src/vm on the include path.\n"
  "\n"
  "#include \"wren_aot.h\"\n"
  "\n"
  "#if !WREN_AOT\n"
  "  #error \"Wren was built without WREN_AOT.\"\n"
  "#endif\n"
  "\n"
  "#ifdef _MSC_VER\n"
  "  #pragma warning(disable: 4102) // unreferenced label\n"
  "#endif\n"
  "\n";

int main(int argc, const char* argv[])
{
  Options options;
  memset(&options, 0, sizeof(options));
  options.output = "wren_aot_out";
  options.table = "wrenAotModules";

  for (int i = 1; i < argc; i++)
  {
    const char* arg = argv[i];
    if (strcmp(arg, "-o") == 0 && i + 1 < argc) options.output = argv[++i];
    else if (strcmp(arg, "--table") == 0 && i + 1 < argc) options.table = argv[++i];
    else if (strcmp(arg, "--split") == 0 && i + 1 < argc) options.split = atoi(argv[++i]);
    else if (strcmp(arg, "--dir") == 0 && i + 1 < argc) addDirectory(&options, argv[++i]);
    else if (strcmp(arg, "--backend") == 0 && i + 1 < argc)
    {
      const char* backend = argv[++i];
      if (strcmp(backend, "x64") == 0)
      {
        options.x64 = true;
#ifdef _WIN32
        options.x64Target = AOT_X64_WIN64;
#else
        options.x64Target = AOT_X64_SYSV;
#endif
      }
      else if (strcmp(backend, "x64-win64") == 0)
      {
        options.x64 = true;
        options.x64Target = AOT_X64_WIN64;
      }
      else if (strcmp(backend, "x64-sysv") == 0)
      {
        options.x64 = true;
        options.x64Target = AOT_X64_SYSV;
      }
      else if (strcmp(backend, "x64-sysv-test") == 0)
      {
        // Undocumented: System V code runnable on Windows, for testing.
        options.x64 = true;
        options.x64Target = AOT_X64_SYSV_TEST;
      }
      else if (strcmp(backend, "a64") == 0)
      {
        options.a64 = true;
      }
      else if (strcmp(backend, "c") != 0)
      {
        fprintf(stderr, "wren_aot: unknown backend '%s'\n", backend);
        return 64;
      }
    }
    else if (strcmp(arg, "--dump-wir") == 0) options.dumpWir = true;
    else if (strcmp(arg, "--dump-types") == 0) options.dumpTypes = true;
    else if (strcmp(arg, "--check-types") == 0) options.checkTypes = true;
    else if (strcmp(arg, "--no-unbox") == 0) options.noUnbox = true;
    else if (strcmp(arg, "--no-variants") == 0) options.noVariants = true;
    else if (strcmp(arg, "--no-inline") == 0) options.noInline = true;
    else if (strcmp(arg, "--verbose") == 0) options.verbose = true;
    else if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0)
    {
      usage();
      return 0;
    }
    else if (arg[0] == '-')
    {
      fprintf(stderr, "wren_aot: unknown option '%s'\n", arg);
      usage();
      return 64;
    }
    else addInput(&options, arg);
  }

  if (options.inputCount == 0)
  {
    usage();
    return 64;
  }

  // A stable order gives stable output.
  qsort(options.inputs, options.inputCount, sizeof(char*), comparePaths);

  // Machine code goes in one object file, so the glue needs no splitting.
  if (options.x64 || options.a64) options.split = 0;

  AotObject object;
  aotObjectInit(&object);

  int chunkCount = options.split > 0 ? options.split : 1;
  AotBuffer* chunks = (AotBuffer*)calloc(chunkCount, sizeof(AotBuffer));
  for (int c = 0; c < chunkCount; c++) aotBufferPrintf(&chunks[c], "%s", fileHeader);
  if (options.x64) aotX64WriteLayoutCheck(&chunks[0], options.x64Target, options.table);
  if (options.a64) aotA64WriteLayoutCheck(&chunks[0], options.table);

  AotBuffer table;
  memset(&table, 0, sizeof(table));

  Totals totals;
  memset(&totals, 0, sizeof(totals));
  int* moduleIndices = (int*)malloc(sizeof(int) * options.inputCount);

  for (int i = 0; i < options.inputCount; i++)
  {
    AotBuffer module;
    memset(&module, 0, sizeof(module));
    if (compileModule(&options, options.inputs[i], totals.modules, &module,
                      &object, &totals))
    {
      // Put it in the smallest chunk so far.
      int smallest = 0;
      for (int c = 1; c < chunkCount; c++)
      {
        if (chunks[c].length < chunks[smallest].length) smallest = c;
      }
      aotBufferAppend(&chunks[smallest], &module);
      moduleIndices[totals.modules++] = i;
    }
    else
    {
      totals.modulesSkipped++;
    }
    aotBufferFree(&module);
  }

  // The table goes in <output>.c, with the native code too when not split.
  AotBuffer* tableOut = options.split > 0 ? &table : &chunks[0];
  if (options.split > 0) aotBufferPrintf(tableOut, "%s", fileHeader);

  for (int m = 0; m < totals.modules; m++)
  {
    aotBufferPrintf(tableOut, "extern const WrenAotModule %s_m%d;\n",
                    options.table, m);
  }
  aotBufferPrintf(tableOut, "\nconst WrenAotModule* const %s[] = {\n", options.table);
  for (int m = 0; m < totals.modules; m++)
  {
    aotBufferPrintf(tableOut, "  &%s_m%d, // %s\n", options.table, m,
                    options.inputs[moduleIndices[m]]);
  }
  if (totals.modules == 0) aotBufferPrintf(tableOut, "  NULL\n");
  aotBufferPrintf(tableOut, "};\n\nconst int %sCount = %d;\n",
                  options.table, totals.modules);

  bool ok = true;
  char path[1024];
  snprintf(path, sizeof(path), "%s.c", options.output);
  ok = writeIfChanged(path, tableOut) && ok;
  if (options.split > 0)
  {
    for (int c = 0; c < chunkCount; c++)
    {
      snprintf(path, sizeof(path), "%s_%d.c", options.output, c);
      ok = writeIfChanged(path, &chunks[c]) && ok;
    }
  }

  if (options.x64)
  {
    aotX64FinishObject(&object, options.x64Target);
    bool coff = options.x64Target != AOT_X64_SYSV;
    snprintf(path, sizeof(path), "%s.%s", options.output, coff ? "obj" : "o");
    if (!(coff ? aotWriteCoff(&object, path) : aotWriteElf(&object, AOT_ELF_X86_64, path)))
    {
      fprintf(stderr, "wren_aot: cannot write '%s'\n", path);
      ok = false;
    }
  }
  else if (options.a64)
  {
    snprintf(path, sizeof(path), "%s.o", options.output);
    if (!aotWriteElf(&object, AOT_ELF_AARCH64, path))
    {
      fprintf(stderr, "wren_aot: cannot write '%s'\n", path);
      ok = false;
    }
  }
  aotObjectFree(&object);

  printf("wren_aot: %d modules (%d skipped: compile errors), %d functions "
         "(%d left to the interpreter)\n",
         totals.modules, totals.modulesSkipped, totals.functions,
         totals.functionsFailed);
  if (totals.variants > 0)
  {
    printf("wren_aot: %d functions with an unboxed variant\n", totals.variants);
  }

  for (int c = 0; c < chunkCount; c++) aotBufferFree(&chunks[c]);
  aotBufferFree(&table);
  free(chunks);
  free(moduleIndices);
  for (int i = 0; i < options.inputCount; i++) free(options.inputs[i]);
  free(options.inputs);

  return ok ? 0 : 1;
}
