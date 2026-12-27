#!/bin/bash
set -e

# This build script only builds mac or linux right now, for CI. On Linux it
# also runs the test suite compiled ahead of time (see doc/aot/DESIGN.md).
WREN_WD="projects/make"
if [ -n "$WREN_TARGET_MAC" ]; then
  WREN_WD="projects/make.mac"
fi

WREN_PY=${WREN_PY_BINARY:-python3}

echo "using working directory '$WREN_WD' ..."
echo "using python binary '$WREN_PY' ..."

make -C $WREN_WD config=debug_64bit-no-nan-tagging
$WREN_PY ./util/test.py --suffix=_d

make -C $WREN_WD config=debug_64bit
$WREN_PY ./util/test.py --suffix=_d
if [ -z "$WREN_TARGET_MAC" ]; then
  # Ahead-of-time compiled test suite: C backend and x64 backend.
  $WREN_PY ./util/test.py --suffix=_aot_d
  $WREN_PY ./util/test.py --suffix=_aot_x64_d
fi

make -C $WREN_WD config=release_64bit-no-nan-tagging
$WREN_PY ./util/test.py

make -C $WREN_WD config=release_64bit
$WREN_PY ./util/test.py
if [ -z "$WREN_TARGET_MAC" ]; then
  $WREN_PY ./util/test.py --suffix=_aot
  $WREN_PY ./util/test.py --suffix=_aot_x64
  $WREN_PY ./util/aot_coverage.py
  $WREN_PY ./util/aot_coverage.py --suffix=_x64
fi
