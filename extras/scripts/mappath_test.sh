#!/bin/sh
# Host test of source/mappath.c against the engine's way search: mappath_test.sh <libMBExpMobile.so> <map.txt> [searches] [seed]
set -e
d=$(cd "$(dirname "$0")" && pwd)
out=${TMPDIR:-/tmp}/mappath_test
gcc -O2 -g -Wall -Wextra -fno-fast-math -ffp-contract=off -fno-tree-vectorize -no-pie -DMAPPATH_HOST $CDEF -I"$d" -I"$d/fastscr_host" \
    -I"$d/../../source" "$d/mappath_test.c" "${SRC:-$d/../../source/mappath.c}" "$d/fastscr_host/armemu.c" -lm -o "$out"
"$out" "$@"
