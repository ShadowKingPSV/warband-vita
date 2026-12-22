/*
 * propbody.c - free the boot copy of each scene prop's collision body.
 *
 * Mission_object_kind::read (0x24ca68, called from restore_module_data while scene_props.txt is
 * parsed) keeps two body pointers per prop kind: +0xc8 the shared BRF rglBody (get_body) and +0xcc
 * a copy made with create_entity_body_instance. For a manifold body the copy is a composite with
 * one 284 B rglQuad per face, about 290 B of heap per collision face, held for the whole session
 * (Native 103k faces, ~30 MB; bigger mods more). Missions build their own copies from +0xc8
 * (Mission::add_mob_entity_to_scene, rglBody::copy); no reader of +0xcc was found besides the
 * kind's destructor (0x2676a8, deletes it if set). So after each read the copy is deleted through
 * its virtual deleting destructor (vtable slot 1, the path the kind destructor uses) and +0xcc is
 * cleared. Centre and radius (+0xd0..+0xe0) were computed from it inside read and stay.
 * Off: ux0:data/warband/nopropbody.
 */
#include <stdint.h>
#include <psp2/kernel/clib.h>
#include <so_util/so_util.h>
#include "bootcuts.h"
extern so_module so_mod;
uintptr_t make_trampoline(uintptr_t fn, uintptr_t hook, const uint32_t expect[2]);

#define KIND_BODY_COPY 0xcc

static void (*read_orig)(void *kind, void *stream);
static unsigned freed_n;

static void read_hook(void *kind, void *stream) {
    read_orig(kind, stream);
    void **slot = (void **)((char *)kind + KIND_BODY_COPY);
    void *p = *slot;
    if (p) {
        void (*deleting_dtor)(void *) = (void (*)(void *))(*(uintptr_t **)p)[1];
        deleting_dtor(p);
        *slot = NULL;
        freed_n++;
    }
}

unsigned propbody_freed(void) { return freed_n; }

void propbody_patch(void) {
    if (port_flag("nopropbody")) {
        sceClibPrintf("[propbody] off (nopropbody)\n");
        return;
    }
    uintptr_t f = so_symbol(&so_mod, "_ZN19Mission_object_kind4readER12rglIO_Stream");
    static const uint32_t ex[2] = { 0xE92D48F0, 0xED2D8B10 }; /* push {r4-r7,fp,lr}; vpush {d8-d15} */
    if (f == so_mod.text_base + 0x24ca68)
        read_orig = (void *)make_trampoline(f, (uintptr_t)&read_hook, ex);
    sceClibPrintf("[propbody] prop body boot copies %s\n", read_orig ? "freed after read" : "NOT hooked");
}
