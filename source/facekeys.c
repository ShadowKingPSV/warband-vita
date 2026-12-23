/* facekeys.c: face meshes without the morph keys they were copied with.
 * Face_instance::build_meta_mesh (0x102f90) gives every head, hair and beard mesh its own data
 * (copy on write: corners, weights, vertices, groups, keys) and then moves the vertices with the
 * tables of the face kind (apply_deform reads this+0x140, not the mesh keys). The head's keys, one per
 * slider of the face editor with positions and normals of the whole head, stay in the copy unused: about
 * 350 KB per face, 10 MB with the 28 people of a 1257 AD town square. Nothing sets the time of these
 * meshes afterwards (the one caller of set_base_to_morph, 0xe7778, works on body armour), and going to
 * another key would undo the face. So the copy's keys are emptied with the engine's own assignment
 * from an empty rglIpo; a mesh with no keys is the plain case for every reader (count at +0x1b8).
 * Off: ux0:data/warband/nofacekeys.
 */
#include <stdint.h>
#include <psp2/kernel/clib.h>
#include <so_util/so_util.h>
#include "bootcuts.h"
extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);

#define META_LISTS 0x34           /* per LOD: vector<rglMesh *> (12 bytes) */
#define META_LODS  0x70
#define MESH_BASE  0xA0
#define MESH_IPO   0x1B0          /* rglIpo<rglVertex_key>: keys, times, count */
#define MESH_IPON  0x1B8
#define MESH_OWN_C 0x191          /* corners, vertices and keys are its own */

static void (*build_orig)(void *self, uint8_t **a, uint8_t **b, uint8_t **c, uint32_t, uint32_t, uint32_t, uint32_t,
                          uint32_t, uint32_t, uint32_t);
static void *(*ipo_assign)(void *dst, const void *src);
static unsigned faces_n, mesh_n;

static void drop_keys(uint8_t *meta) {
    static const uint32_t empty[3];
    if (!meta)
        return;
    int lods = *(int *)(meta + META_LODS);
    for (int l = 0; l < lods && l < 5; l++) {
        uint8_t **m = *(uint8_t ***)(meta + META_LISTS + l * 12), **e = *(uint8_t ***)(meta + META_LISTS + l * 12 + 4);
        for (; m && m < e; m++) {
            uint8_t *me = *m;
            if (!me || !me[MESH_OWN_C] || !*(uint8_t **)(me + MESH_BASE) || *(uint8_t **)(me + MESH_BASE) == me ||
                *(int *)(me + MESH_IPON) <= 0)
                continue;
            ipo_assign(me + MESH_IPO, empty);
            mesh_n++;
        }
    }
}

static void build_hook(void *self, uint8_t **a, uint8_t **b, uint8_t **c, uint32_t p, uint32_t i, uint32_t j, uint32_t k,
                       uint32_t l, uint32_t f, uint32_t g) {
    build_orig(self, a, b, c, p, i, j, k, l, f, g);
    drop_keys(*a);
    drop_keys(*b);
    drop_keys(*c);
    if (++faces_n == 1 || faces_n % 100 == 0)
        sceClibPrintf("[facekeys] %u faces built, keys of %u meshes dropped\n", faces_n, mesh_n);
}

void facekeys_patch(void) {
    if (port_flag("nofacekeys")) {
        sceClibPrintf("[facekeys] off (nofacekeys)\n");
        return;
    }
    uintptr_t f = so_symbol(&so_mod, "_ZN13Face_instance15build_meta_meshERP12rglMeta_meshS2_S2_Pfiiiiff");
    ipo_assign = (void *)so_symbol(&so_mod, "_ZN6rglIpoI13rglVertex_keyEaSERKS1_");
    static const uint32_t ex[2] = { 0xE92D4FF0, 0xED2D8B02 }; /* push {r4-r11,lr}; vpush {d8} */
    if (ipo_assign && f == so_mod.text_base + 0x102f90)
        build_orig = (void *)make_trampoline(f, (uintptr_t)&build_hook, ex);
    sceClibPrintf("[facekeys] face mesh keys %s\n", build_orig ? "dropped after the build" : "NOT hooked");
}
