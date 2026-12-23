#!/bin/sh
# Host test of source/lazymesh.c (one pread per mesh, far LOD keep, prefetch worker, hot list; second run:
# with skin weights, morph keys and vertex groups).
# Builds with c48_host/ (Linux stand-ins for the Vita SDK) and runs in a new empty temporary folder
# (mktemp -d; nothing is deleted, the folder stays under $TMPDIR). vitaGL headers: lib/vitagl or $VITAGL_DIR.
set -e
d=$(dirname "$0")
for mode in base ext; do
    # ext: the test drops engine-side arrays on purpose; its block counter covers lazymesh.c
    [ $mode = ext ] && export ASAN_OPTIONS=detect_leaks=0
    dir=$(mktemp -d "${TMPDIR:-/tmp}/c48_test_data.XXXXXX")
    out="$dir/c48_test.bin"
    gcc -O1 -g -Wall -Wextra -Wno-unused-function -Wno-unused-parameter -Wno-missing-field-initializers \
        -fsanitize=address,undefined -DDATA_PATH="\"$dir/\"" -I"$d/c48_host" -I"$d/../../source" -I"$d/../../lib" \
        -I"${VITAGL_DIR:-$d/../../lib/vitagl}/source" \
        "$d/c48_test.c" -lpthread -o "$out"
    "$out" $mode
done
