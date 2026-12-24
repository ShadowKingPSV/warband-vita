"""Texture sizes as the Vita port uploads them, and the module's texture plan.

The engine creates every texture named in the texture section of a loaded BRF file
at boot (Native: ~700, measured ~28 MB of vitaGL memory on the main menu). What a
texture costs on the GPU follows from the port's rules (source/warband.c tex_upload,
extras/scripts/make_vtex.py):
  - engine skip: rgl_config texture_detail 0 makes the engine drop the first p = 2
    mip levels of a mipmapped texture, unless all its BRF flags have bit 0 or 1 set;
  - UI names (is_ui_texture) then go up as they are;
  - mipless files are downscaled to 256 px (main_menu* / loadscreen*: 512), if the
    port's dxt_downscale can (at most 3 halvings, result <= 256 KB);
  - mipmapped files lose their levels above 256 px.
hiresgear.c raises a few Native names (gear, trees, sky); that is not modelled here.

Plan per module texture (files the module ships in Textures/):
  1. backdrops (main menu and loading screen backgrounds, found through meshes.txt,
     plus main_menu* / loadscreen*): written as one mipless level of at most
     FULLRES_MAX px and listed in vita_fullres.txt, so the port uploads them at that
     size (source/modsel.c); without that list they still get the 512 px backdrop
     rule when their name starts with main_menu / loadscreen. The skies too, at SKY_MAX px.
  2. the make_vtex.py rules: drop what the port would drop anyway (smaller files,
     same upload); mipless files the port cannot downscale (4096 px and up) are
     downscaled here.
  3. budget: while the estimated total is above the budget, the textures with the
     biggest saving go from 256 to 128 px on the GPU (file levels dropped, or a
     smaller mipless copy). UI, backdrops, fonts, menu pictures, banners, flags and
     heraldry are never lowered. A Native texture the module uses can be lowered
     too: a smaller copy goes into the module's Textures folder (the engine looks
     there before main/Textures).
"""
import os
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, '..', '..', 'extras', 'scripts'))
import make_vtex as mv  # noqa: E402  (repo copy of the port's rules)
sys.path.insert(0, HERE)
import dxtfine          # noqa: E402

TEX_MAX = mv.TEX_MAX
FULLRES_MAX = 1024
SKY_MAX = 512               # as Native's skies (hiresgear.c): at the port's 256 a sky is made of large squares
PICS_LISTED = 48            # other pictures in vita_fullres.txt; the ones after them get the port's size
PIC_MAX = 512
BUDGET_CAP = 128
KEEP_SKY = set()            # sky textures (materials.sky): the budget leaves them at the port's size
DDSD_MIPMAPCOUNT = 0x20000
KEEP_PREFIXES = mv.UI_PREFIXES + ('pic_', 'main_menu', 'loadscreen', 'load_screen', 'banner', 'flag', 'heraldr',
                                  'tableau', 'mp_ui', 'arms_', 'order_')
KEEP_WORDS = ('banner', 'flag', 'heraldic', 'font', 'menu', 'load_screen', 'loadscreen')


class Tex:
    __slots__ = ('name', 'path', 'w', 'h', 'levels', 'mc', 'cc', 'size', 'ok', 'flags', 'native', 'fullres',
                 'gpu', 'new_gpu', 'new_bytes', 'why', 'blob', 'plain', 'exact')


def read_header(path):
    with open(path, 'rb') as f:
        h = f.read(128)
    t = Tex()
    t.path, t.name, t.blob = path, os.path.basename(path), None
    t.size = os.path.getsize(path)
    t.ok = t.plain = False
    t.exact = 0
    t.w = t.h = t.levels = t.mc = 0
    t.cc = b''
    if len(h) < 128 or h[:4] != b'DDS ':
        return t
    hsize, fl, H, W = struct.unpack_from('<4I', h, 4)
    mc, = struct.unpack_from('<I', h, 28)
    pff, = struct.unpack_from('<I', h, 80)
    caps2, = struct.unpack_from('<I', h, 112)
    t.w, t.h, t.mc, t.cc = W, H, mc, h[84:88]
    t.levels = mc if (fl & DDSD_MIPMAPCOUNT) and mc > 1 else 1
    # Accepted: DXT1/3/5 2D files whose levels are all there. Trailing bytes after the last level
    # are allowed (Nordlar's 2048 px pictures carry 8; the loader never reads them) and dropped
    # when a file is rewritten. Anything else (caps2 set, e.g. 27 Gekokujo face textures with the
    # volume bit and depth 1; short files; other formats) is counted at its full file size, an
    # upper bound, and never rewritten (make_vtex.py skips them too).
    t.exact = 128 + sum(mv.chain(W, H, max(mc, 1), mv.BPB[t.cc])) if t.cc in mv.BPB and mc <= 16 else 0
    t.ok = hsize == 124 and bool(pff & mv.DDPF_FOURCC) and t.cc in mv.BPB and not caps2 and \
        1 <= W <= 16384 and 1 <= H <= 16384 and mc <= 16 and t.size >= t.exact
    t.plain = t.ok
    return t


def is_backdrop_name(n):
    return mv.is_backdrop(n)


def odd_size(path):
    """(w, h) of a DXT file whose upload level (2 mips down) has a side that is not a multiple of 4."""
    with open(path, 'rb') as f:
        b = f.read(128)
    if len(b) < 128 or b[84:87] != b'DXT':
        return 0, 0
    h, w = struct.unpack_from('<II', b, 12)
    if any(x > 16 and x & (x - 1) and (x >> 2) % 4 for x in (w, h)):
        return w, h
    return 0, 0


def engine_skip(t):
    if t.levels == 1:
        return 0
    return 0 if t.flags and all(f & 3 for f in t.flags) else mv.ENGINE_SKIP_MAX


def runtime_levels(t, ui):
    """[(w, h)] of the levels the port uploads for this file."""
    if not t.ok:
        return None
    if t.levels == 1:
        if ui:
            return [(t.w, t.h)]
        s = mv.shrink_steps(t.w, t.h, mv.BACKDROP_MAX if mv.is_backdrop(t.name) else TEX_MAX)
        nw, nh = t.w >> s, t.h >> s
        if s and (s > 3 or (t.w & 3) or (t.h & 3) or (nw & 3) or (nh & 3) or nw < 4 or nh < 4 or
                  mv.level_size(nw, nh, mv.BPB[t.cc]) > mv.DXT_BUF):
            return [(t.w, t.h)]                     # dxt_downscale refuses: full size goes up
        return [(nw, nh)]
    p = min(engine_skip(t), t.levels - 1)
    w, h = max(1, t.w >> p), max(1, t.h >> p)
    s = 0 if ui else mv.shrink_steps(w, h, TEX_MAX)
    out = []
    for i in range(p + s, t.levels):
        out.append((max(1, t.w >> i), max(1, t.h >> i)))
    return out


def gpu_bytes(t, ui=None):
    if ui is None:
        ui = mv.is_ui_texture(t.name) or t.fullres
    lv = runtime_levels(t, ui)
    if lv is None:
        return max(0, t.size - 128)                 # not DXT: whatever the file holds
    return sum(mv.level_size(w, h, mv.BPB[t.cc]) for w, h in lv)


def protected(name):
    n = name.lower()
    return n in KEEP_SKY or mv.is_ui_texture(name) or (n.startswith(KEEP_PREFIXES) or '_pic_' in n) or any(w in n for w in KEEP_WORDS)


# ------------------------------------------------------------------ file writers

def header(t, w, h, mc, l0_old, l0_new, mipless=False):
    hd = bytearray(file_levels(t)[0][:128])
    struct.pack_into('<II', hd, 12, h, w)
    struct.pack_into('<I', hd, 28, mc)
    if mipless:
        fl, = struct.unpack_from('<I', hd, 8)
        struct.pack_into('<I', hd, 8, fl & ~DDSD_MIPMAPCOUNT)
        caps, = struct.unpack_from('<I', hd, 108)
        struct.pack_into('<I', hd, 108, caps & ~0x400008)          # DDSCAPS_MIPMAP | COMPLEX
        struct.pack_into('<I', hd, 28, 0)
    if struct.unpack_from('<I', hd, 20)[0] == l0_old:
        struct.pack_into('<I', hd, 20, l0_new)
    return bytes(hd)


def file_levels(t):
    """(file bytes, level sizes); bytes planned but not written yet (as_tex) come from t.blob."""
    b = t.blob
    if b is None:
        with open(t.path, 'rb') as f:
            b = f.read()
    sizes = mv.chain(t.w, t.h, max(t.mc, 1), mv.BPB[t.cc])
    return b, sizes


def downscale(t, data, w, h, steps):
    """Box-filter downscale of a DXT level by 2**steps: dxtfine.py, or the port's code (cut-outs; passes of at most 3)."""
    fmt = mv.GL_FMT[t.cc]
    r = dxtfine.downscale(fmt, data, w, h, steps)
    if r:
        return r
    old = mv.DXT_BUF
    mv.DXT_BUF = 1 << 30
    try:
        while steps:
            s = min(3, steps)
            r = mv.dxt_downscale(fmt, data, w, h, s)
            if r is None:
                return None, w, h
            data, w, h, steps = r, w >> s, h >> s, steps - s
    finally:
        mv.DXT_BUF = old
    return data, w, h


def make_mipless(t, cap):
    """Bytes of a mipless file whose side is at most cap, or None."""
    if not t.plain:
        return None
    b, sizes = file_levels(t)
    bpb = mv.BPB[t.cc]
    d = mv.shrink_steps(t.w, t.h, cap)
    if t.levels > 1 and d < t.levels:
        off = 128 + sum(sizes[:d])
        w, h = max(1, t.w >> d), max(1, t.h >> d)
        data = b[off:off + mv.level_size(w, h, bpb)]
    else:
        data, w, h = downscale(t, b[128:128 + sizes[0]], t.w, t.h, d)
        if data is None:
            return None
    return header(t, w, h, 0, sizes[0], len(data), mipless=True) + data


def make_capped(t, cap):
    """Bytes of a file that the port uploads at most cap px wide/high, or None."""
    if not t.plain:
        return None
    b, sizes = file_levels(t)
    if t.levels == 1:
        return make_mipless(t, cap)
    p = engine_skip(t)
    d = mv.shrink_steps(t.w, t.h, cap << p)
    if not d:
        return None
    if t.levels - d < p + 2:
        return None
    w, h = max(1, t.w >> d), max(1, t.h >> d)
    return header(t, w, h, t.mc - d, sizes[0], sizes[d]) + b[128 + sum(sizes[:d]):128 + sum(sizes)]


def as_tex(path, data, base):
    """Tex for bytes about to be written (for the size estimate)."""
    hs, fl, H, W = struct.unpack_from('<4I', data, 4)
    t = Tex()
    t.name, t.path, t.size, t.ok, t.blob, t.plain = base.name, path, len(data), True, data, base.plain
    t.exact = len(data)
    t.w, t.h, t.cc, t.mc = W, H, base.cc, struct.unpack_from('<I', data, 28)[0]
    t.levels = t.mc if (fl & DDSD_MIPMAPCOUNT) and t.mc > 1 else 1
    t.flags, t.native, t.fullres = base.flags, base.native, base.fullres
    return t


# ------------------------------------------------------------------ inventory

def referenced(brfs):
    """texture name (lower, with .dds) -> [brf flags] over the loaded BRF files."""
    out = {}
    for b in brfs:
        for name, fl in b.textures:
            n = name.lower()
            if not n.endswith('.dds'):
                n += '.dds'
            out.setdefault(n, []).append(fl)
    return out


def listing(folder):
    try:
        return {f.lower(): os.path.join(folder, f) for f in os.listdir(folder) if f.lower().endswith('.dds')}
    except OSError:
        return {}


def inventory(refs, module_tex, main_tex):
    """[Tex] for every referenced texture, from the module folder first, then main/Textures."""
    mod, main = listing(module_tex) if module_tex else {}, listing(main_tex)
    out, missing = [], []
    for n, fl in sorted(refs.items()):
        p = mod.get(n) or main.get(n)
        if not p:
            missing.append(n)
            continue
        t = read_header(p)
        t.flags, t.native, t.fullres = fl, n not in mod, False
        t.new_bytes, t.why = None, ''
        out.append(t)
    return out, missing


def total(texs, attr='gpu'):
    return sum(getattr(t, attr) for t in texs)
