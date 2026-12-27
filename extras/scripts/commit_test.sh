#!/bin/sh
# Host test of source/commitfast.h against the engine's CommitChanges: commit_test.sh <libMBExpMobile.so> [commits] [seed]
set -e
d=$(cd "$(dirname "$0")" && pwd)
out=${TMPDIR:-/tmp}/commit_test
gcc -O2 -g -Wall -Wextra -fno-strict-aliasing -no-pie $CDEF -I"$d" -I"$d/../../source" "$d/commit_test.c" "$d/fastscr_host/armemu.c" -lm -o "$out"
"$out" "$@"
