#!/bin/sh
# Host test of source/fastscr.c against the engine's own code (see fastscr_host/fastscr_test.c):
#   fastscr_test.sh <libMBExpMobile.so> <rounds> <seed> <mode 0-2> <Modules/X>...
set -e
d=$(cd "$(dirname "$0")" && pwd)
s=$d/../../source
out=${TMPDIR:-/tmp}
{
    echo 'static inline int port_op_size_t(const uint8_t *b) { extern int opwidth_on; return opwidth_on ? b[9] : 152; }'
    echo 'static const struct { uint32_t off, was, now; } owp[] = {'
    sed -n 's/^ *\({ 0x1a[0-9a-f]*, 0x[0-9A-F]*, 0x[0-9A-F]* }\),.*/\1,/p' "$s/opwidth.c"
    echo '};'
    echo '#define JUMP 12'
    echo '#define sceClibPrintf printf'
    sed -n '/^void opwidth_parse(uint8_t \*blk) {/,/^}/p' "$s/opwidth.c" |
        sed 's/\*(uint8_t \*\*)blk;/(uint8_t *)(uintptr_t)*(uint32_t *)blk;/' # 32-bit pointers
} > "$out/opwidth_gen.h"
# the same file with the Vita compiler, linked at 0x70000000 for the emulator
imports="malloc memcpy memset sqrtf fh_log fh_trace opwidth_parse fh_at run_aux_orig floorf __aeabi_ldivmod __aeabi_uidiv"
CC=${VITASDK:?}/bin/arm-vita-eabi
{
    printf '#define ARM_IMPORTS '
    for i in $imports; do printf '"%s", ' $i; done
    printf '\n#define ARM_IMP_AT 7\n'
} > "$out/fastscr_arm.h"
for m in 3 4; do
    def=; n=500
    for i in $imports; do def="$def -Wl,--defsym=$i=$((0xffff1000 + 4 * n))"; n=$((n + 1)); done
    [ $m = 4 ] && t="-DFS_NOTRACE -DWARBAND_RELEASE" || t=
    $CC-gcc -O2 -marm -mfloat-abi=softfp -std=gnu11 -fno-strict-aliasing -fno-fast-math -ffp-contract=off -fno-tree-vectorize -fno-gcse -fno-crossjumping -mfpu=vfpv3-d16 -w -DFS_HOST \
        -DFS_ARM $t -I"$d/fastscr_host" -I"$s" "$d/fastscr_host/fastscr_arm.c" -nostdlib -static -Wl,-Ttext=0x70000000,-e,fs_hook $def \
        -o "$out/fastscr_arm$m.elf"
    $CC-objcopy -O binary "$out/fastscr_arm$m.elf" "$out/fastscr_arm$m.bin"
    a() { $CC-nm "$out/fastscr_arm$m.elf" | sed -n "s/^\([0-9a-f]*\) . $1\$/0x\1u/p"; }
    {
        echo "#define ARM_FILE_$m \"$out/fastscr_arm$m.bin\""
        echo "#define ARM_HOOK_$m $(a fs_hook)"
        echo "#define ARM_SETUP_$m $(a fastscr_host_setup)"
        echo "#define ARM_RESET_$m $(a fastscr_host_reset)"
    } >> "$out/fastscr_arm.h"
done
gcc -O2 -g -Wall -Wextra -fno-strict-aliasing -fno-fast-math -ffp-contract=off -DFS_HOST -I"$out" -I"$d/fastscr_host" -I"$s" \
    "$d/fastscr_host/fastscr_test.c" "$d/fastscr_host/armemu.c" "$s/fastscr.c" -lm -o "$out/fastscr_test"
[ $# -eq 0 ] || "$out/fastscr_test" "$@"
