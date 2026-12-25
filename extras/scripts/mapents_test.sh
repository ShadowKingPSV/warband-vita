#!/bin/sh
# Host test of source/mapents.c against the engine's rglScene::tick: mapents_test.sh <libMBExpMobile.so> [ticks] [seed] [entities]
set -e
d=$(cd "$(dirname "$0")" && pwd)
out=${TMPDIR:-/tmp}/mapents_test
gcc -O2 -g -Wall -Wextra -fno-fast-math -ffp-contract=off -fno-tree-vectorize -no-pie -DMAPENTS_HOST $CDEF -I"$d" -I"$d/fastscr_host" \
    -I"$d/../../source" "$d/mapents_test.c" "${SRC:-$d/../../source/mapents.c}" "$d/fastscr_host/armemu.c" -lm -o "$out"
"$out" "$@"
