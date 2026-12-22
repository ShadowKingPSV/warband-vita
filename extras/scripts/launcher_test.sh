#!/bin/sh
# Host test of the settings screen's picture: launcher_test.sh [main/Textures dir] [out dir]
# Args or env: WARBAND_TEXTURES (main/Textures of your extracted main OBB; game data, never in the repo).
set -e
d=$(dirname "$0")
out=${TMPDIR:-/tmp}/launcher_test.bin
gcc -O2 -g -Wall -Wextra -Wno-unused-function -I"$d/../../source" "$d/launcher_test.c" -lm -o "$out"
"$out" "${1:-${WARBAND_TEXTURES:?main/Textures folder}}" "${2:-${TMPDIR:-/tmp}}"
