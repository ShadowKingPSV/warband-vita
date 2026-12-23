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

/* Sends the engine's `bl target` at site to fn, through a veneer in the patch arena. */
static int patch_call(uint32_t site, uint32_t target, void *fn) {
    uint32_t *p = (uint32_t *)(so_mod.text_base + site);
    if (*p != (0xEB000000u | (((target - site - 8) >> 2) & 0xFFFFFFu)))
        return 0;
    uint32_t *vn = (uint32_t *)so_mod.patch_head; /* ldr pc, [pc, #-4]; address */
    int32_t off = (int32_t)((uintptr_t)vn - (uintptr_t)p - 8);
    if (so_mod.patch_head + 8 > so_mod.patch_base + so_mod.patch_size || off >= 0x2000000 || off < -0x2000000)
        return 0;
    so_mod.patch_head += 8;
    vn[0] = 0xE51FF004;
    vn[1] = (uint32_t)(uintptr_t)fn;
    kuKernelFlushCaches(vn, 8);
    uint32_t w = 0xEB000000u | (((uint32_t)off >> 2) & 0xFFFFFFu);
    kuKernelCpuUnrestrictedMemcpy(p, &w, 4);
    kuKernelFlushCaches(p, 4);
    return 1;
}

/* Textures with fewer levels than the engine drops.
 *
 * rglTexture::init_Imp (0x2122e0) drops the top 0..2 levels of a texture whose BRF flags have
 * neither bit 0 nor 1 (0x21247c), and the upload loop of d3dx_create_texture_from_file (0x1dc32c)
 * does not look at how many levels the file has. With one level nothing is uploaded and the texture
 * is black: Floris's sky, horses and weapons of Nordlar. Native's one-level files have the bit.
 * At the get_mipmap_levels call after the file is read, the drop count (the caller's stack
 * argument, [sp, #676]) is limited to the file's levels - 1. With mipcut on (texpack.c, the normal
 * case) the levels are dropped before that; lff_hook there has the same limit. */
extern int last_dds_levels;             /* warband.c: of the file just read, 0 = not a DDS */
static int (*mip_levels)(void *ldr);
static unsigned mip_fixed;

__attribute__((used)) int mip_clamp(void *ldr, unsigned *skip) {
    if (last_dds_levels > 0 && *skip < 16 && *skip >= (unsigned)last_dds_levels) {
        *skip = (unsigned)last_dds_levels - 1;
        mip_fixed++;
    }
    return mip_levels(ldr);
}

__attribute__((naked, target("arm"))) static void mip_stub(void) {
    __asm__ volatile(
        "add r1, sp, #676\n\t"
        "ldr ip, 1f\n\t"
        "bx ip\n\t"
        "1: .word mip_clamp\n\t");
}

/* The scene grid keeps every body part twice: rglGrid_node +0 is a vector sorted by address, which all
 * collision queries read, and +12 a std::list whose nodes took 2.4 MB in a village (150000 of them).
 * Readers of the list (whole engine searched): relocate_body_part and clear_all, which stop at once when
 * it is empty, and rglScene::get_first_quad_part_for_ground 0x6ef8c, the ground of an agent that has none
 * under it. That one is rewritten here on the vector; add_body_part 0x106d3c skips the list. */
static uint8_t *ground_part(uint8_t *part, uint8_t **best) { /* a level enough quad, or NULL */
    int t = (*(int (***)(void *))part)[2](part);
    int n = t == 3 ? *(int *)(part + 72) : t == 2;
    for (int i = 0; i < n; i++) {
        uint8_t *q = t == 3 ? (*(uint8_t ***)(part + 68))[i] : part;
        if (t == 3 && (*(int (***)(void *))q)[2](q) != 2)
            continue;
        float z = *(float *)(q + 204); /* normal */
        if (z >= 0.35f)
            return q;
        if (!*best || *(float *)(*best + 204) < z)
            *best = q;
    }
    return NULL;
}
static void *first_ground_quad(uint8_t *map) {
    int w = *(int *)(map + 8), h = *(int *)(map + 12);
    uint8_t **col = *(uint8_t ***)(map + 40), *best = NULL;
    for (int x = 0; x < w; x++)
        for (int y = 0; y < h; y++) {
            uint8_t **p = *(uint8_t ***)(col[x] + 36 * y), **e = *(uint8_t ***)(col[x] + 36 * y + 4);
            for (; p < e; p++) {
                uint8_t *q = ground_part(*p, &best);
                if (q)
                    return q;
            }
        }
    return best;
}

unsigned modtex_fixed(void) { return mip_fixed; }
void modtex_note(void) { __sync_fetch_and_add(&mip_fixed, 1); } /* texpack.c lff_hook */

void modflora_patch(void) {
    if (port_module_is_native())
        return;
    if (!port_flag("nomodmip")) {
        mip_levels = (void *)(so_mod.text_base + 0x1d70d0);
        sceClibPrintf("[modtex] textures with few levels: %s\n",
                      patch_call(0x1dc1d4, 0x1d70d0, (void *)&mip_stub) ? "kept" : "site mismatch, as in the engine");
    }
    uint32_t *add = (uint32_t *)(so_mod.text_base + 0x106ecc), *first = (uint32_t *)(so_mod.text_base + 0x6ef8c);
    if (!port_flag("nomodgrid") && add[0] == 0xE3A0000C && add[1] == 0xEB092F2E && add[8] == 0xE28DD004 &&
        *first == 0xE92D4FF0) {
        uint32_t skip = 0xEA000006; /* b 0x106eec */
        hook_addr((uintptr_t)first, (uintptr_t)&first_ground_quad);
        kuKernelCpuUnrestrictedMemcpy(add, &skip, 4);
        kuKernelFlushCaches(add, 4);
        sceClibPrintf("[modflora] scene grid: one list per cell\n");
    }
    /* build_manifold 0x11ce40: a terrain square stays one face while the normals of its two halves differ by
     * less than acos(0.99900) = 2.6 degrees (literal at 0x11d7c8, compared at 0x11d4a0); 6 degrees here. In
     * the hills of a village a third of the squares were split, about 450 bytes a face. */
    uint32_t *lim = (uint32_t *)(so_mod.text_base + 0x11d7c8), six = 0x3F7E98FD; /* 0.99452 */
    if (!port_flag("nomodquads") && *lim == 0x3F7FBE77) {
        kuKernelCpuUnrestrictedMemcpy(lim, &six, 4);
        kuKernelFlushCaches(lim, 4);
        sceClibPrintf("[modflora] terrain squares: one face up to 6 degrees\n");
    }
    if (port_flag("nomodflora"))
        return;
    str_eq = (void *)(so_mod.text_base + 0x20e270);
    sceClibPrintf("[modflora] distant plants: %s\n", patch_call(0x113bc4, 0x20e270, (void *)&flora_shader_eq)
                  ? "flora_shader_nobias batched like flora_shader" : "site mismatch, as in the engine");
}
