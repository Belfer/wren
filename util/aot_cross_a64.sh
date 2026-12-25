#!/bin/sh
# Builds the AArch64 test runners on an x86-64 Linux machine and runs them
# under qemu-user, for testing the a64 AOT backend without AArch64 hardware.
#
#   util/aot_cross_a64.sh [Release|Debug]
#
# Needs a native build of wren_aot (projects/make: make wren_aot), and in the
# environment:
#
#   XCC   A C compiler for aarch64-linux-gnu that can link static binaries,
#         e.g. "aarch64-linux-gnu-gcc" or
#         "clang --target=aarch64-linux-gnu --sysroot=<root> --ld-path=<ld>".
#   QEMU  qemu-aarch64 (or qemu-aarch64-static).
#
# Writes three runners, each a small script in bin/ that runs the real binary
# (bin/a64/) under $QEMU, so util/test.py and util/aot_coverage.py work
# unchanged:
#
#   bin/wren_test_a64        the interpreter only
#   bin/wren_test_aot_a64c   the C backend's output, compiled for AArch64
#   bin/wren_test_aot_a64    the a64 backend's machine code
#
# Then run, for example:  python3 util/test.py --suffix=_aot_a64

set -e

config=${1:-Release}
cd "$(dirname "$0")/.."

: "${XCC:?set XCC to an aarch64-linux-gnu C compiler}"
: "${QEMU:?set QEMU to qemu-aarch64}"

if [ "$config" = Debug ]; then
  flags="-g -O0 -DDEBUG"
  tool=bin/wren_aot_d
  suffix=_d
else
  flags="-O2 -DNDEBUG"
  tool=bin/wren_aot
  suffix=
fi

[ -x "$tool" ] || { echo "build $tool first (projects/make: make wren_aot)"; exit 1; }

mkdir -p build/aot_a64 build/aot_a64c bin/a64
"$tool" --backend a64 --table wrenAotTestModules -o build/aot_a64/aot_tests --dir test
"$tool" --split 8 --table wrenAotTestModules -o build/aot_a64c/aot_tests --dir test

vm="src/vm/*.c src/optional/*.c"
runner="test/main.c test/test.c test/api/*.c"
inc="-Isrc/include -Isrc/vm -Isrc/optional -Itest"
cc="$XCC -std=c99 $flags $inc"

# One object for the VM, built once and shared by the three runners.
obj=build/aot_a64/obj$suffix
mkdir -p "$obj"
for f in $vm $runner; do
  $cc -c "$f" -o "$obj/$(basename "$f" .c).o" &
done
wait
for f in $runner; do
  $cc -DWREN_AOT_TEST -c "$f" -o "$obj/aot_$(basename "$f" .c).o" &
done
wait

vmobjs=""
for f in $vm; do vmobjs="$vmobjs $obj/$(basename "$f" .c).o"; done
plain=""
aot=""
for f in $runner; do
  plain="$plain $obj/$(basename "$f" .c).o"
  aot="$aot $obj/aot_$(basename "$f" .c).o"
done

$cc -static -o bin/a64/wren_test_a64$suffix $vmobjs $plain -lm
$cc -static -o bin/a64/wren_test_aot_a64$suffix $vmobjs $aot \
  build/aot_a64/aot_tests.c build/aot_a64/aot_tests.o -lm

# The C backend's output is large: compile its pieces in parallel.
cobjs=""
for f in build/aot_a64c/aot_tests.c build/aot_a64c/aot_tests_[0-7].c; do
  o="$obj/c_$(basename "$f" .c).o"
  $cc -c "$f" -o "$o" &
  cobjs="$cobjs $o"
done
wait
$cc -static -o bin/a64/wren_test_aot_a64c$suffix $vmobjs $aot $cobjs -lm

for name in wren_test_a64 wren_test_aot_a64c wren_test_aot_a64; do
  wrapper=bin/$name$suffix
  printf '#!/bin/sh\nexec "%s" "%s" "$@"\n' "$QEMU" "$(pwd)/bin/a64/$name$suffix" > "$wrapper"
  chmod +x "$wrapper"
done

echo "built bin/wren_test_a64$suffix, bin/wren_test_aot_a64c$suffix, bin/wren_test_aot_a64$suffix"
