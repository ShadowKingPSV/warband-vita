#!/bin/sh
# Host test of source/nativescr.c: nativescr_test.sh <Modules/X> [rounds]   (CDEF: more compiler options)
set -e
d=$(dirname "$0")
out=${TMPDIR:-/tmp}/nativescr_test
gcc -O1 -g -Wall -Wextra -fno-fast-math -ffp-contract=off -DNSCR_HOST -DUNDO_MAX=65536 $CDEF -include string.h -I"$d" \
    "$d/nativescr_test.c" "$d/../../source/nativescr.c" -lm -o "$out"
"$out" "$@"
