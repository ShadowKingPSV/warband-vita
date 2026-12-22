/* Far plants of PC mods.
 *
 * Terrain_generator::build_flora_meshes_for_set (0x113568) batches the last LOD of distant plants.
 * It gives a batch the alpha tested billboard shader only when the mesh's shader is exactly
 * "flora_shader" (rglString == const char * at 0x113bc4); every other shader gets the bark one.
 * The Android materials.brf has the pines' foliage (`bushes`) on "flora_shader_nobias", which the PC
 * mods' trees use with LODs: distant pines were solid dark cones. Native has no such plant LODs.
 * Only with a mod. Off: ux0:data/warband/nomodflora (with patch.c's part). */
#include <stdint.h>
#include <psp2/kernel/clib.h>
#include <kubridge.h>
#include <so_util/so_util.h>

extern so_module so_mod;
int port_flag(const char *name);        /* bootcuts.c */
int port_module_is_native(void);        /* modsel.c */

static int (*str_eq)(const void *s, const char *lit); /* rglString::operator==(const char *) const */

static int flora_shader_eq(const void *s, const char *lit) {
    return str_eq(s, lit) || str_eq(s, "flora_shader_nobias");
}

void modflora_patch(void) {
    if (port_module_is_native() || port_flag("nomodflora"))
        return;
    const uint32_t site = 0x113bc4, target = 0x20e270;
    uint32_t *p = (uint32_t *)(so_mod.text_base + site);
    uint32_t want = 0xEB000000u | (((target - site - 8) >> 2) & 0xFFFFFFu);
    if (*p != want) {
        sceClibPrintf("[modflora] site mismatch (%08X), distant plants as in the engine\n", (unsigned)*p);
        return;
    }
    str_eq = (void *)(so_mod.text_base + target);
    /* veneer in the patch arena (ldr pc, [pc, #-4]; address), then the call goes there */
    uint32_t *vn = (uint32_t *)so_mod.patch_head;
    int32_t off = (int32_t)((uintptr_t)vn - (uintptr_t)p - 8);
    if (so_mod.patch_head + 8 > so_mod.patch_base + so_mod.patch_size || off >= 0x2000000 || off < -0x2000000) {
        sceClibPrintf("[modflora] no room for the call patch\n");
        return;
    }
    so_mod.patch_head += 8;
    vn[0] = 0xE51FF004;
    vn[1] = (uint32_t)(uintptr_t)&flora_shader_eq;
    kuKernelFlushCaches(vn, 8);
    uint32_t w = 0xEB000000u | (((uint32_t)off >> 2) & 0xFFFFFFu);
    kuKernelCpuUnrestrictedMemcpy(p, &w, 4);
    kuKernelFlushCaches(p, 4);
    sceClibPrintf("[modflora] distant plants: flora_shader_nobias batched like flora_shader\n");
}
