#!/usr/bin/env python3
"""Turn a PC Warband module (mod) into a folder for the Vita port.

Usage:
  python3 tools/mods/prepare_mod.py <pc module dir> <out dir> --game <game dir> [options]

<pc module dir>  the mod's folder (the one with module.ini), as extracted on a PC
<out dir>        new or empty folder; its name is the module name on the Vita
--game DIR       the folder with your two OBB files (main.40... and patch.60...); the first run extracts them
                 there into main/ and patch/ (gamefiles.py)
Options:
  --native DIR         the Android Native module (default <game dir>/patch/Modules/Native)
  --tex-budget MB      texture memory target (default: Native's estimate x 1.10)
  --trees auto|mod|native   world map trees (default auto, see trees.py)
  --tree-ratio X       auto: switch to Native trees above X times Native's vertices (1.3)
  --no-trim            keep every mesh (no BRF trimming)
  --scene A=B,C        scenes B and C use scene A's layout (for a layout that does not fit the
                       memory of a campaign; repeat for more)
  --lang LANG=DIR      add a translation of the mod: DIR holds .csv files with id|text lines, LANG is a
                       folder name in languages (tr, de, fr...)
  --slim-props         clear collision bodies of unreferenced scene props (props.py)
  --slots KIND:A-B=C   move slot numbers down, see slots.py (memory: 8 bytes per number and item/party/troop)
  --keep-items         item and plant meshes as the mod has them (default: decimate.py and plants.py make
                       missing distance models)
  --no-audio           leave Music/Sounds as they are
  --no-tex             leave textures as they are (no budget either)
  --keep-all-tex       keep texture files no loaded BRF names (default: left out)
  -j N                 parallel ffmpeg jobs (default 2)

Steps (each one listed in <out dir>/REPORT.md):
 1. Copy the Android Native module, then the mod over it. Only module content is
    taken: top-level files and the folders Textures, Resource, SceneObj, Sounds,
    Music, Data, languages. Programs, DLLs, module source code and installer
    leftovers stay out; music files music.txt does not name stay out.
 2. module.ini: the load_resource lines of the Android gamepad art.
 3. Operations the Android engine lacks (opscan.py).
 4. World map trees (trees.py).
 5. Mesh trim (meshtrim.py), optional prop collision trim (props.py), simpler collision
    bodies for rocks and trees above 100 faces (bodies.py).
 6. Textures (textures.py): backdrops at full size, the port's shrink rules, budget.
    Texture files no loaded BRF names are left out (the engine never reads them).
 7. Audio: Music -> 22050 Hz IMA ADPCM WAV, stereo up to 3 MB, longer tracks mono and at
    most 4 MB (~6 minutes, faded out), Sounds .ogg/.mp3 -> 22050 Hz mono
    IMA ADPCM WAV, same file names (FMOD on the Vita decodes an Ogg track whole to
    PCM; that ran the memory out). Needs ffmpeg.
Copy <out dir> to ux0:data/warband/patch/Modules/<name>/ and write <name> into
ux0:data/warband/module.txt.
"""
import math
import os
import re
import shutil
import struct
import subprocess
import sys
import time
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import bodies       # noqa: E402
import brf          # noqa: E402
import decimate     # noqa: E402
import filelist     # noqa: E402
import gamefiles    # noqa: E402
import plants       # noqa: E402
import materials
import meshtrim     # noqa: E402
import opscan       # noqa: E402
import known        # noqa: E402
import languages    # noqa: E402
import props        # noqa: E402
import slots        # noqa: E402
import texpack      # noqa: E402
import textures as tx   # noqa: E402
import trees        # noqa: E402

DIRS = {d.lower(): d for d in ('Textures', 'Resource', 'SceneObj', 'Sounds', 'Music', 'Data', 'languages')}
SKIP_EXT = {'.exe', '.dll', '.bat', '.cmd', '.lnk', '.url', '.py', '.pyc', '.log', '.pdb', '.bak'}
CORE_BRF = ('core_textures', 'core_materials', 'core_ui_meshes', 'core_pictures')
# source/menutex.c: level 0 of these (the mod's own copy if it ships one) goes up while the
# menu is on screen, at most 1024 px; the boot upload follows the usual rules
MENUTEX = ('escape_menu.dds', 'main_menu_nord.dds')
MB = 1048576.0


def die(msg):
    print('prepare_mod: ' + msg, file=sys.stderr)
    sys.exit(2)


def parse_args(a):
    o = {'native': None, 'game': None, 'tex-budget': None, 'trees': 'auto', 'tree-ratio': '1.3', 'j': '2'}
    flags, pos, i = set(), [], 0
    while i < len(a):
        k = a[i]
        if k in ('--scene', '--slots', '--lang') and i + 1 < len(a):
            flags.add(k + ' ' + a[i + 1])
            i += 2
            continue
        if k in ('--native', '--game', '--tex-budget', '--trees', '--tree-ratio', '-j'):
            if i + 1 >= len(a):
                die('%s needs a value' % k)
            o[k.lstrip('-')] = a[i + 1]
            i += 2
        elif k in ('--no-trim', '--slim-props', '--no-audio', '--no-tex', '--keep-all-tex', '--keep-items'):
            flags.add(k)
            i += 1
        elif k.startswith('-'):
            die('unknown option %s' % k)
        else:
            pos.append(k)
            i += 1
    if len(pos) != 2 or not o['game']:
        print(__doc__)
        sys.exit(2)
    if o['trees'] not in ('auto', 'mod', 'native'):
        die('--trees auto|mod|native')
    return pos[0], pos[1], o, flags


def check_tools(flags):
    """What the later steps need, asked before minutes of work."""
    if '--no-tex' not in flags:
        try:
            import io
            from PIL import Image
            b = io.BytesIO()
            Image.new('RGBA', (8, 8)).save(b, 'DDS', pixel_format='DXT1')
            if b.getvalue()[84:88] != b'DXT1':
                raise ValueError
        except ImportError:
            die('Pillow is missing: python3 -m pip install --upgrade Pillow')
        except Exception:
            die('this Pillow cannot write DXT textures: python3 -m pip install --upgrade Pillow')
    if '--no-audio' not in flags:
        for x in ('ffmpeg', 'ffprobe'):
            if not shutil.which(x):
                die('%s is not on the PATH (both come with FFmpeg; --no-audio does without, but the music then '
                    'uses much more of the Vita\'s memory)' % x)


def du(p):
    s = n = 0
    for r, _, fs in os.walk(p):
        for f in fs:
            s += os.path.getsize(os.path.join(r, f))
            n += 1
    return s, n


# ---------------------------------------------------------------- 1. copy

def music_names(src):
    p = meshtrim.find_ci(src, 'music.txt')
    if not p:
        return None
    with open(p, encoding='utf-8', errors='replace') as f:
        rows = f.read().splitlines()[1:]
    return {r.split()[0].lower() for r in rows if r.split()}


class Folder:
    """Copies files into a folder the way the Vita's card would: upper and lower case are the same, the first spelling
    stays (Native's, which the steps below look for). Contents only: an archive's read-only files must stay writable."""
    def __init__(self, out):
        self.out, self.have = out, {}
        for d, ds, fs in os.walk(out):
            for x in ds + fs:
                p = os.path.relpath(os.path.join(d, x), out)
                self.have[p.lower()] = p

    def put(self, path, rel):
        at = ''
        for x in os.path.normpath(rel).split(os.sep):
            at = self.have.setdefault(os.path.join(at, x).lower(), os.path.join(at, x))
        dst = os.path.join(self.out, at)
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        shutil.copyfile(path, dst)


def copy_module(src, nat, out, rep):
    shutil.copytree(nat, out, dirs_exist_ok=True, copy_function=shutil.copyfile)
    to = Folder(out)
    keep_music = music_names(src)
    n = skipped = dropped_music = 0
    left_out = set()
    for f in sorted(os.listdir(src)):
        p = os.path.join(src, f)
        if os.path.isfile(p):
            if os.path.splitext(f)[1].lower() in SKIP_EXT:
                skipped += 1
                continue
            to.put(p, f)
            n += 1
        elif f.lower() in DIRS:
            canon = DIRS[f.lower()]
            for r, _, fs in os.walk(p):
                rel = os.path.relpath(r, p)
                for g in fs:
                    if os.path.splitext(g)[1].lower() in SKIP_EXT:
                        skipped += 1
                        continue
                    if canon == 'Music' and keep_music is not None and (rel != '.' or g.lower() not in keep_music):
                        dropped_music += 1
                        continue
                    to.put(os.path.join(r, g), os.path.join(canon, rel, g))
                    n += 1
        else:
            left_out.add(f)
    rep['copy'] = {'files': n, 'skipped': skipped, 'music_dropped': dropped_music, 'left_out': sorted(left_out)}


def add_gamepad_lines(out, nat, rep):
    ini = os.path.join(out, 'module.ini')
    with open(ini, 'rb') as f:
        t = f.read()
    have = {n.lower() for _, _, n in meshtrim.load_lines(t)}
    with open(os.path.join(nat, 'module.ini'), 'rb') as f:
        need = [n for _, k, n in meshtrim.load_lines(f.read())
                if n.lower().startswith(('gamepad_', 'warband_gamepad')) and n.lower() not in have]
    # loading hints: the Android game has Native's 11, PC modules ask for 12 ("STR NOT FOUND: hint_12")
    with open(os.path.join(nat, 'module.ini'), 'rb') as f:
        m = re.search(rb'(?mi)^[ \t]*num_hints[ \t]*=[ \t]*(\d+)', f.read())
    if m:
        t2 = re.sub(rb'(?mi)^([ \t]*num_hints[ \t]*=[ \t]*)(\d+)',
                    lambda k: k.group(1) + b'%d' % min(int(k.group(2)), int(m.group(1))), t)
        if t2 != t:
            t = t2
            with open(ini, 'wb') as f:
                f.write(t)
    if need:
        nl = b'\r\n' if b'\r\n' in t else b'\n'
        t = t.rstrip(b'\r\n') + nl + b'# Vita port: Android UI art' + nl + \
            b''.join(b'load_resource = ' + x.encode() + nl for x in need)
        with open(ini, 'wb') as f:
            f.write(t)
    rep['gamepad_lines'] = need


# ---------------------------------------------------------------- 6. textures

def loaded_brfs(module, common):
    with open(os.path.join(module, 'module.ini'), 'rb') as f:
        lines = meshtrim.load_lines(f.read())
    seen, out, bad = set(), [], []
    for c in CORE_BRF:                      # the engine loads these itself
        p = meshtrim.find_ci(common, c + '.brf')
        if p:
            seen.add(p)
            out.append(brf.read(p))
    for _, k, n in lines:
        p = meshtrim.resolve(k, n, module, common)
        if not p or p in seen:
            continue
        seen.add(p)
        try:
            out.append(brf.read(p))
        except brf.BRFError as e:
            # its textures still count: make_vtex's byte search finds the texture section
            with open(p, 'rb') as f:
                data = f.read()
            try:
                stub = TexturesOnly(tx.mv.parse_brf_textures(data))
            except (ValueError, IndexError, UnicodeDecodeError, struct.error):
                bad.append(str(e) + ' (texture names unknown too)')
                continue
            out.append(stub)
            bad.append(str(e) + ' (texture names read)')
    return out, bad


class TexturesOnly:
    """A BRF whose mesh records could not be read: its texture section only."""
    def __init__(self, textures):
        self.textures, self.meshes, self.materials = textures, [], []
        self.label, self.data, self.sections, self.bodies = '', b'', [], {}
        self.colour = {n.lower().removesuffix('.dds') + '.dds' for n, _ in textures}
        self.maps = set()


def word_set(paths):
    words = set()
    for p in paths:
        try:
            with open(p, 'rb') as f:
                words.update(w.decode('latin1') for w in meshtrim.TOKEN.findall(f.read().lower()))
        except OSError:
            pass
    return words


def text_files(module, data_fallback):
    out = [os.path.join(module, f) for f in os.listdir(module)
           if f.lower().endswith('.txt') and f.lower() != 'map.txt']
    for d in [os.path.join(module, 'Data')] + data_fallback:
        if os.path.isdir(d):
            out += [os.path.join(d, f) for f in os.listdir(d) if f.lower().endswith('.txt')]
    return out


def backdrop_textures(module, brfs):
    """Texture names (lower, .dds) of the main menu and loading screen backgrounds."""
    mp = meshtrim.find_ci(module, 'meshes.txt')
    meshes = set()
    if mp:
        with open(mp, encoding='latin1') as f:
            for ln in f:
                w = ln.split()
                if len(w) > 2 and w[0].lower() in ('mesh_main_menu_background', 'mesh_loading_background'):
                    meshes.add(w[2].lower())
    mats = {m.material.lower() for b in brfs for m in b.meshes if m.name.lower() in meshes}
    out = set()
    for b in brfs:
        for name, texs in b.materials:
            if name.lower() in mats:
                out.update(t.lower() + '.dds' for t in texs[:1])          # diffuse
    return out


def texture_step(out, game, data_fallback, budget_mb, keep_all, rep):
    common = os.path.join(game, 'main', 'CommonRes')
    main_tex = os.path.join(game, 'main', 'Textures')
    r = rep['tex'] = {}
    # Native, measured the same way (its module.ini, CommonRes, main/Textures)
    nb, _ = loaded_brfs(rep['native_dir'], common)
    ntex, _ = tx.inventory(tx.referenced(nb), None, main_tex)
    for t in ntex:
        t.gpu = tx.gpu_bytes(t)
    r['native'] = (len(ntex), tx.total(ntex))
    budget = budget_mb * MB if budget_mb else r['native'][1] * 1.10
    r['budget'] = budget

    brfs, bad = loaded_brfs(out, common)
    r['unreadable_brf'] = bad
    refs = tx.referenced(brfs)
    mod_tex = os.path.join(out, 'Textures')
    # DXT needs sides that are multiples of 4 (Gekokujo's terrain_desert is 2028x2028: 1014, 507 below):
    # Native's texture of that name is used instead when there is one
    for n, f in tx.listing(mod_tex).items():
        w, h = tx.odd_size(f)
        if w and not n.startswith('pic_') and not tx.mv.is_ui_texture(n) and \
                os.path.exists(os.path.join(main_tex, n)):
            os.remove(f)
            rep['warnings'].append('%s is %dx%d, mip levels not a multiple of 4: Native\'s is used' % (n, w, h))
    texs, missing = tx.inventory(refs, mod_tex, main_tex)
    r['missing'] = missing
    files = tx.listing(mod_tex)
    r['unreferenced_files'] = sorted(set(files) - set(refs))
    r['unreferenced_mb'] = sum(os.path.getsize(files[n]) for n in r['unreferenced_files']) / MB
    unknown = any(x.endswith('(texture names unknown too)') for x in bad)
    r['unreferenced_kept'] = keep_all or unknown
    if not r['unreferenced_kept']:
        # the engine creates textures only from BRF texture sections: these are never read
        for n in r['unreferenced_files']:
            os.remove(files[n])
    for t in texs:
        t.gpu = tx.gpu_bytes(t)
    r['before'] = tx.total(texs)
    r['ui'] = sum(t.gpu for t in texs if tx.mv.is_ui_texture(t.name))

    # 1. backdrops: mipless, full size up to FULLRES_MAX, listed for the port
    back = backdrop_textures(out, brfs) | {t.name.lower() for t in texs if tx.is_backdrop_name(t.name)}
    # and the menu pictures (pic_*), shown ~400 px wide: 512 px instead of the port's 256
    pics = {t.name.lower() for t in texs if t.name.lower().startswith('pic_') or '_pic_' in t.name.lower() or 'gui_' in t.name.lower()} - back
    skies = materials.sky_textures(out, data_fallback, brfs)
    r['fullres'], sky = [], []
    for t in texs:
        if t.name.lower() in skies and not t.native and t.ok and max(t.w, t.h) > tx.SKY_MAX:
            data = tx.make_mipless(t, tx.SKY_MAX)
            if data:
                t.fullres = True
                nt = tx.as_tex(t.path, data, t)
                t.new_bytes, t.why = data, 'sky'
                sky.append((t.name, t.w, t.h, t.levels, nt.w, nt.h, tx.gpu_bytes(nt, True)))
        elif t.name.lower() in back | pics and not t.native and t.ok:
            if tx.engine_skip(t):
                # BRF flags without bit 0/1: the engine drops 2 levels of a mipmapped file and
                # it is not known what it does with a mipless one (Native's mipless textures all
                # have the bits). Keep the file; listed, it goes up at a quarter size, uncapped.
                t.fullres, t.why = True, 'backdrop (engine skip)'
                lv = tx.runtime_levels(t, True)
                r['fullres'].append((t.name, t.w, t.h, t.levels, lv[0][0], lv[0][1], tx.gpu_bytes(t, True)))
                continue
            data = tx.make_mipless(t, tx.PIC_MAX if t.name.lower() in pics else tx.FULLRES_MAX)
            if data:
                t.fullres = True
                nt = tx.as_tex(t.path, data, t)
                t.new_bytes, t.why = data, 'backdrop'
                r['fullres'].append((t.name, t.w, t.h, t.levels, nt.w, nt.h, tx.gpu_bytes(nt, True)))
    r['fullres'].sort(key=lambda x: '_arms_' in x[0].lower())       # coats of arms are seen in the notes only
    late = {x[0] for x in r['fullres'][tx.PICS_LISTED:]}
    for t in texs:
        if t.name in late:
            t.fullres, t.new_bytes, t.why = False, None, ''
    r['fullres'] = sky + r['fullres'][:tx.PICS_LISTED]
    budget += sum(x[6] for x in sky) * 3 // 4           # on top of it: no armour gets coarser for a sky
    r['budget'] = budget
    # 2. the port's rules, done once here (make_vtex.plan); what it cannot downscale, here
    shrunk = {}
    for t in texs:
        if t.native or t.fullres or not t.ok:
            continue
        if t.name.lower() in MENUTEX:
            # keep level 0 for menutex.c (the port's rules would cut the file to its boot size)
            if max(t.w, t.h) > tx.FULLRES_MAX:
                data = tx.make_mipless(t, tx.FULLRES_MAX)
                if data:
                    t.new_bytes, t.why = data, 'menutex'
            shrunk['menutex'] = shrunk.get('menutex', 0) + 1
            continue
        with open(t.path, 'rb') as f:
            b = f.read()[:t.exact]          # without trailing bytes (read_header)
        data, why = tx.mv.plan(t.name, b, {t.name.lower(): t.flags})
        key = 'dropped' if why.startswith('dropped') else why
        if data is None and why == 'no downscale':
            data = tx.make_mipless(t, tx.mv.BACKDROP_MAX if tx.is_backdrop_name(t.name) else tx.TEX_MAX)
            key = 'downscaled here' if data else why
        shrunk[key] = shrunk.get(key, 0) + 1
        if data is not None:
            t.new_bytes, t.why = data, key
    r['rules'] = shrunk
    for t in texs:
        t.new_gpu = tx.gpu_bytes(tx.as_tex(t.path, t.new_bytes, t)) if t.new_bytes else tx.gpu_bytes(t)
    r['after_rules'] = tx.total(texs, 'new_gpu')

    # 3. budget: first textures no kept mesh / text file / engine name reaches (to 32 px),
    #    then the biggest savings among the used ones (to BUDGET_CAP px)
    words = word_set(text_files(out, data_fallback))
    from engine_names import ENGINE_MATERIALS
    kept_mats = {m.material.lower() for b in brfs for m in b.meshes} | ENGINE_MATERIALS
    core = {n.lower() for b in brfs[:len(CORE_BRF)] for n, _ in b.textures}
    used_tex = set()
    for b in brfs:
        for name, tl in b.materials:
            n = name.lower()
            if n in kept_mats or n in words or n.startswith(tx.KEEP_PREFIXES):
                used_tex.update(x.lower() + '.dds' for x in tl)
    used_tex |= {w if w.endswith('.dds') else w + '.dds' for w in words}
    # a BRF whose meshes could not be read: its materials are unknown, count its textures as used
    used_tex |= {n.lower() if n.lower().endswith('.dds') else n.lower() + '.dds'
                 for b in brfs if isinstance(b, TexturesOnly) for n, _ in b.textures}
    # bump and specular maps, last: at 32 px the lighting only gets softer
    maps = set().union(*(b.maps for b in brfs)) - set().union(*(b.colour for b in brfs))
    r['steps'] = {'unused': [0, 0], 'used': [0, 0], 'maps': [0, 0]}
    cur = r['after_rules']
    if cur > budget:
        cands = []
        for t in texs:
            n = t.name.lower()
            if not t.ok or t.fullres or tx.protected(t.name) or n in core:
                continue
            tier, cap = ('used', tx.BUDGET_CAP) if n in used_tex else ('unused', 32)
            data = tx.make_capped(tx.as_tex(t.path, t.new_bytes, t) if t.new_bytes else t, cap)
            if not data:
                continue
            g = tx.gpu_bytes(tx.as_tex(t.path, data, t))
            if g < t.new_gpu:
                cands.append((0 if tier == 'unused' else 1, -(t.new_gpu - g), t.name, t, data, g, tier))
        cands.sort(key=lambda c: c[:3])
        for _, _, _, t, data, g, tier in cands:
            if cur <= budget:
                break
            cur -= t.new_gpu - g
            r['steps'][tier][0] += 1
            r['steps'][tier][1] += t.new_gpu - g
            t.new_bytes, t.new_gpu, t.why = data, g, 'budget ' + tier
        cands = []
        for t in texs if cur > budget else ():
            n = t.name.lower()
            if n not in maps or not t.ok or t.fullres or tx.protected(t.name) or n in core:
                continue
            data = tx.make_capped(tx.as_tex(t.path, t.new_bytes, t) if t.new_bytes else t, 32)
            g = tx.gpu_bytes(tx.as_tex(t.path, data, t)) if data else t.new_gpu
            if g < t.new_gpu:
                cands.append((g - t.new_gpu, t.name, t, data, g))
        for _, _, t, data, g in sorted(cands, key=lambda c: c[:2]):
            if cur <= budget:
                break
            cur -= t.new_gpu - g
            r['steps']['maps'][0] += 1
            r['steps']['maps'][1] += t.new_gpu - g
            t.new_bytes, t.new_gpu, t.why = data, g, 'budget maps'
    r['after'] = tx.total(texs, 'new_gpu')
    # write
    wrote = native_copies = 0
    saved = 0
    for t in texs:
        if not t.new_bytes:
            continue
        dst = os.path.join(mod_tex, t.name) if t.native else t.path
        if t.native:
            native_copies += 1
        else:
            saved += t.size - len(t.new_bytes)
        os.makedirs(mod_tex, exist_ok=True)
        with open(dst + '.tmp', 'wb') as f:
            f.write(t.new_bytes)
        os.replace(dst + '.tmp', dst)
        wrote += 1
    r['written'], r['native_copies'], r['file_saved'] = wrote, native_copies, saved
    if r['fullres']:
        with open(os.path.join(out, 'vita_fullres.txt'), 'w', newline='\n') as f:
            f.write(''.join(n + '\n' for n, *_ in r['fullres']))
    r['top_after'] = sorted(((t.new_gpu, t.name, t.why or ('native' if t.native else '')) for t in texs),
                            reverse=True)[:12]


def remake_pictures(out, rep, items=()):
    """DDS files the port cannot upload are written again as DXT: 24/32 bit ones (Rigale's
    loadscreen2 was a black loading screen) and DXT ones with a side that is not a multiple of 4
    (1257AD's menu pictures). Mipless files keep their size, rounded and at most FULLRES_MAX; files
    with mip levels and full screen pictures get power of two sides (prepare_textures replaces
    others with Native's). Textures of item meshes (items: file names, lower case) without mip levels
    get them: they shimmer far away and cost the GPU a full read. Also: flat files marked as volume
    textures (1257AD's faces) get a plain header, so the budget can work on them; 16 bit grey ones
    (sky exposure maps, not read by the Android sky shader) get small; a font page over 2048 px (1257AD:
    4096x2048, 11 MB) loses its first level: glyph boxes are relative to the size in font_data.xml."""
    import io
    try:
        from PIL import Image
    except ImportError:
        rep['warnings'].append('Pillow is missing: odd sized and uncompressed textures stay as they are')
        return
    done, flat = [], []
    for n, p in sorted(tx.listing(os.path.join(out, 'Textures')).items()):
        with open(p, 'rb') as f:
            head = f.read(128)
        if len(head) < 128 or head[:4] != b'DDS ':
            continue
        h, w = struct.unpack_from('<II', head, 12)
        mips = struct.unpack_from('<I', head, 28)[0]
        dxt = head[84:87] == b'DXT'
        fl, depth, caps2 = (struct.unpack_from('<I', head, o)[0] for o in (8, 24, 112))
        if dxt and caps2 == 0x200000 and depth <= 1:
            with open(p, 'rb') as f:
                b = bytearray(f.read())
            struct.pack_into('<I', b, 8, fl & ~0x800000)
            struct.pack_into('<I', b, 24, 0)
            struct.pack_into('<I', b, 112, 0)
            with open(p, 'wb') as f:
                f.write(b)
            flat.append(n)
        if n.lower() == 'font.dds' and dxt and max(w, h) > 2048 and mips > 1:
            t = tx.read_header(p)
            b, sizes = tx.file_levels(t)
            hd = tx.header(t, w // 2, h // 2, mips - 1, sizes[0], sizes[1])
            with open(p, 'wb') as f:
                f.write(hd + b[128 + sizes[0]:128 + sum(sizes)])
            done.append('%s %dx%d -> %dx%d' % (n, w, h, w // 2, h // 2))
            continue
        pic = n.lower().startswith('pic_')
        grey = struct.unpack_from('<I', head, 80)[0] == 0x20000 and struct.unpack_from('<I', head, 88)[0] == 16
        chain = mips > 1 or (n.lower() in items and min(w, h) >= 16)
        odd = 8 if pic and max(w, h) > tx.PIC_MAX else 4     # halves of a picture must fit DXT too
        if dxt and chain == (mips > 1) and not (w % odd or h % odd) or min(w, h) < 4 or head[84:88] == b'DX10':
            continue
        try:
            if grey:
                with open(p, 'rb') as f:
                    im = Image.frombytes('L', (w, h), f.read()[129:128 + w * h * 2:2])
            else:
                im = Image.open(p)
                im.load()
            alpha = im.mode in ('RGBA', 'LA', 'PA') and im.convert('RGBA').getextrema()[3][0] < 255
            im = im.convert('RGBA' if alpha else 'RGB')
            if chain or n.lower().startswith(('loadscreen', 'load_screen', 'main_menu')):
                nw, nh = (min(1024, 1 << max(2, round(math.log2(x)))) for x in (w, h))
            else:
                s = min(1, (128 if grey else tx.PIC_MAX if pic else tx.FULLRES_MAX) / max(w, h))
                nw, nh = (max(4, round(x * s / 4) * 4) for x in (w, h))
            fmt, size = ('DXT5', 16) if alpha else ('DXT1', 8)
            data, lv, lw, lh = b'', 0, nw, nh
            while True:
                b = io.BytesIO()
                im.resize((lw, lh), Image.LANCZOS).resize((max(4, lw), max(4, lh))).save(b, 'DDS', pixel_format=fmt)
                d = b.getvalue()[128:]
                if len(d) != max(1, lw // 4) * max(1, lh // 4) * size:
                    raise ValueError('%d bytes for %dx%d' % (len(d), lw, lh))
                data, lv = data + d, lv + 1
                if not chain or lw == lh == 1:
                    break
                lw, lh = max(1, lw // 2), max(1, lh // 2)
            many = lv > 1
            hd = bytearray(128)
            struct.pack_into('<4s7I', hd, 0, b'DDS ', 124, 0x81007 | (0x20000 if many else 0), nh, nw,
                             nw * nh // 16 * size, 0, lv if many else 0)
            struct.pack_into('<II4s', hd, 76, 32, 4, fmt.encode())
            struct.pack_into('<I', hd, 108, 0x401008 if many else 0x1000)
            with open(p, 'wb') as f:
                f.write(bytes(hd) + data)
            done.append('%s %dx%d %s -> %dx%d %s' % (n, w, h, head[84:88].decode('latin1') if dxt else 'raw', nw, nh, fmt))
        except Exception as e:      # an unreadable file stays as it is
            rep['warnings'].append('%s (%dx%d) could not be written again: %s' % (n, w, h, e))
    if done:
        rep['warnings'].append('textures written again as DXT (%d): %s' % (len(done), '; '.join(done)))
    if flat:
        rep['warnings'].append('%d flat textures marked as volume ones given a plain header' % len(flat))


def leaf_edges(out, data_fallback, brfs, rep):
    """Plant textures whose transparent texels are light (Floris's palm: white): in the small mip levels
    the port uploads, that colour bleeds into the leaves and the plants look white. The transparent
    texels get the mean leaf colour and the levels are made again. Native's have dark ones."""
    import io
    try:
        from PIL import Image, ImageStat
    except ImportError:
        return
    p = next(filter(None, (meshtrim.find_ci(d, 'flora_kinds.txt')
                           for d in [os.path.join(out, 'Data')] + data_fallback)), None)
    if not p:
        return
    with open(p, encoding='latin1') as f:
        plants = {l.split()[0] for l in f.read().splitlines() if l.startswith(' ') and l.split()}
    mats = {m[0]: m[1] for b in brfs for m in b.materials}
    used = {m.material for b in brfs for m in b.meshes if m.name.split('.')[0] in plants}
    files = tx.listing(os.path.join(out, 'Textures'))
    names = {n.lower(): n for n in files}
    done = []
    for m in sorted(used):
        n = names.get(((mats.get(m) or [''])[0].lower().removesuffix('.dds')) + '.dds')
        if not n or n in done:
            continue
        with open(files[n], 'rb') as f:
            hd = bytearray(f.read(128))
        w, h = struct.unpack_from('<I', hd, 16)[0], struct.unpack_from('<I', hd, 12)[0]
        if hd[84:88] not in (b'DXT5', b'DXT3') or w & (w - 1) or h & (h - 1) or min(w, h) < 4:
            continue
        try:
            im = Image.open(files[n]).convert('RGBA')
            al, rgb = im.getchannel('A'), im.convert('RGB')
            clear, leaf = al.point(lambda v: 255 * (v < 32)), al.point(lambda v: 255 * (v > 200))
            if ImageStat.Stat(clear).mean[0] < 12 or not leaf.getbbox():
                continue
            c, l = ImageStat.Stat(rgb, clear).mean, ImageStat.Stat(rgb, leaf).mean
            if sum(c) - sum(l) < 120:
                continue
            keep = al.point(lambda v: 255 * (v >= 96))
            rgb = Image.composite(rgb, Image.new('RGB', im.size, tuple(round(v) for v in l)), keep)
            data, lv, lw, lh = b'', 0, w, h
            while True:
                q = rgb.resize((lw, lh), Image.BOX).resize((max(4, lw), max(4, lh)))
                q.putalpha(al.resize((lw, lh), Image.BOX).resize((max(4, lw), max(4, lh))))
                b = io.BytesIO()
                q.save(b, 'DDS', pixel_format='DXT5')
                d = b.getvalue()[128:]
                if len(d) != max(1, lw // 4) * max(1, lh // 4) * 16:
                    raise ValueError('%d bytes for %dx%d' % (len(d), lw, lh))
                data, lv = data + d, lv + 1
                if lw == lh == 1:
                    break
                lw, lh = max(1, lw // 2), max(1, lh // 2)
            fl, caps = struct.unpack_from('<I', hd, 8)[0], struct.unpack_from('<I', hd, 108)[0]
            struct.pack_into('<I', hd, 8, fl | 0x20000)
            struct.pack_into('<I', hd, 28, lv)
            struct.pack_into('<I', hd, 108, caps | 0x401008)
            hd[84:88] = b'DXT5'
            tmp = files[n] + '.tmp'
            with open(tmp, 'wb') as f:
                f.write(bytes(hd) + data)
            os.replace(tmp, files[n])
            done.append(n)
        except Exception as e:      # an unreadable file stays as it is
            rep['warnings'].append('%s: leaf edges not changed: %s' % (n, e))
    if done:
        rep['warnings'].append('plant textures with light transparent texels, recoloured (%d): %s' % (len(done), ', '.join(done)))


def reduce_items(out, rep):
    """decimate.py on the mod's own BRF files."""
    items = decimate.item_meshes(os.path.join(out, 'item_kinds1.txt'))
    log, files = [], 0
    res = os.path.join(out, 'Resource')
    for n in sorted(os.listdir(res)) if os.path.isdir(res) else ():
        if not n.lower().endswith('.brf'):
            continue
        try:
            new = decimate.new_bytes(brf.read(os.path.join(res, n)), items, log)
        except (brf.BRFError, ValueError) as e:
            rep['warnings'].append('item meshes of %s left as they are: %s' % (n, e))
            continue
        if new:
            tmp = os.path.join(res, n + '.tmp')
            with open(tmp, 'wb') as f:
                f.write(new)
            os.replace(tmp, os.path.join(res, n))
            files += 1
    cut = sorted(((o, g[0], n) for n, o, g in log if g and g[0] < o), reverse=True)
    lods = sum(1 for _, _, g in log if g and len(g) > 1)
    left = [n for n, _, g in log if not g]
    if files:
        rep['warnings'].append('item meshes: %d given distance models, %d reduced (%s)%s' % (
            lods, len(cut), ', '.join('%s %d -> %d' % (n, o, g) for o, g, n in cut[:8]),
            '; not readable, left whole: ' + ', '.join(left[:8]) if left else ''))
    print('      items: %d distance models made, %d meshes reduced, %d files' % (lods, len(cut), files))


def reduce_plants(out, game, rep):
    """plants.py on the mod's own BRF files."""
    kinds = os.path.join(out, 'Data', 'flora_kinds.txt')
    if not os.path.exists(kinds):
        kinds = os.path.join(game, 'patch', 'Data', 'flora_kinds.txt')
    if not os.path.exists(kinds):
        rep['warnings'].append('no flora_kinds.txt: plants left as they are')
        return
    gone, made, log = plants.run(out, kinds, rep['warnings'])
    print('      plants: %d given distance models, %d misnamed models taken out%s' % (
        made, gone, ', left: ' + ', '.join(n for n, _, g in log if not g)[:200] if any(not g for _, _, g in log) else ''))


def item_textures(out, brfs):
    """File names (lower case) of the textures the item meshes use."""
    items = decimate.item_meshes(os.path.join(out, 'item_kinds1.txt'))
    mats = {}
    for b in brfs:
        for m in b.materials:
            mats.setdefault(m[0], m[1])
    return {t.lower().removesuffix('.dds') + '.dds' for b in brfs for m in b.meshes
            if decimate.split_name(m.name.lower())[0] in items for t in mats.get(m.material, ())}


def lod_list(out, brfs):
    """vita_lods.txt: turns on the middle distance models in the game (source/patch.c mod_lod2) and
    names the meshes with a .lod1 and a .lod3/.lod4 but no .lod2."""
    have = {}
    for b in brfs:
        for m in b.meshes:
            n, lod, _ = decimate.split_name(m.name.lower())
            have.setdefault(n, set()).add(lod)
    names = sorted(n for n, l in have.items() if 1 in l and 2 not in l and l & {3, 4})
    with open(os.path.join(out, 'vita_lods.txt'), 'w', encoding='latin1', newline='\n') as f:
        f.write('# meshes whose .lod1 stands in for a missing .lod2\n' + ''.join(n + '\n' for n in names))
    return len(names)


def same_scene(out, spec):
    """--scene A=B,C: B and C get A's .sco and A's terrain, bounds and water level in scenes.txt. Their own
    name, passages and chests stay. Returns the names changed."""
    src, _, dst = spec.partition('=')
    path = os.path.join(out, 'scenes.txt')
    with open(path, encoding='latin1', newline='') as f:
        lines = f.read().split('\n')
    at = {l.split(' ', 1)[0]: i for i, l in enumerate(lines) if l.startswith('scn_')}
    folder = os.path.join(out, 'SceneObj')
    files = {f.lower(): f for f in os.listdir(folder)}
    a = lines[at['scn_' + src]].split(' ')
    done = []
    for n in dst.split(','):
        b = lines[at['scn_' + n]].split(' ')
        lines[at['scn_' + n]] = ' '.join(b[:3] + a[3:])
        target = os.path.join(folder, files.get('scn_%s.sco' % n, 'scn_%s.sco' % n))
        if os.path.exists(target):
            os.remove(target)            # may be a hard link
        shutil.copyfile(os.path.join(folder, files['scn_%s.sco' % src]), target)
        done.append(n)
    os.remove(path)
    with open(path, 'w', encoding='latin1', newline='') as f:
        f.write('\n'.join(lines))
    return done


def face_list(out, brfs):
    """vita_faces.txt: faces and corners the props add to the collision mesh of each heavy scene.
    The game reserves that room once (source/memgov.c mf_reserve_scene) instead of growing it."""
    size = {}
    for b in brfs:
        for n, faces in b.bodies.items():
            size.setdefault(n.lower(), (faces, b.body_corners[n]))
    order = []
    with open(os.path.join(out, 'scene_props.txt'), encoding='latin1') as f:
        for l in f:
            a = l.split()
            if a and a[0].startswith('spr_'):
                order.append((a[0].lower(), size.get(a[4].lower(), (0, 0))))
    named = dict(reversed(order))
    plants = {}                          # kind -> the most faces and corners a variation has
    kinds = os.path.join(out, 'Data', 'flora_kinds.txt')
    if os.path.exists(kinds):
        with open(kinds, encoding='latin1') as f:
            cur = None
            for l in f:
                a = l.split()
                if l[:1] not in (' ', '\t') and len(a) == 3:
                    cur = a[0].lower()
                    plants[cur] = (0, 0)
                elif cur and len(a) >= 2:
                    plants[cur] = max(plants[cur], size.get(a[1].lower(), (0, 0)))
    folder = os.path.join(out, 'SceneObj')
    rows = []
    for f in sorted(os.listdir(folder)) if os.path.isdir(folder) else ():
        if not f.lower().endswith('.sco'):
            continue
        faces = corners = 0
        try:
            for i, n in props.sco_objects(os.path.join(folder, f)):
                s = named.get(n) or (order[i][1] if not n and i < len(order) else (0, 0))
                faces += s[0]
                corners += s[1]
            for _, n in props.sco_objects(os.path.join(folder, f), 4):
                s = plants.get(n, (0, 0))
                faces += s[0]
                corners += s[1]
        except (ValueError, struct.error):
            continue
        if faces >= 8000:
            rows.append('%s %d %d\n' % (f[:-4].lower(), faces + 64, corners + 256))
    with open(os.path.join(out, 'vita_faces.txt'), 'w', encoding='latin1', newline='\n') as f:
        f.write(''.join(rows))
    return len(rows)


def menu_panel(out, rep):
    """The engine writes the main menu in black at the left (30..246 x 52..506 of 960x544). Over a
    dark picture (Nordlar) it cannot be read: a light panel is painted there."""
    p = meshtrim.find_ci(os.path.join(out, 'Textures'), 'main_menu_nord.dds')
    if not p:
        return
    try:
        import io
        from PIL import Image, ImageDraw, ImageFilter, ImageStat
        im = Image.open(p).convert('RGB')
        w, h = im.size
        box = [round(x) for x in (w * .031, h * .096, w * .256, h * .93)]
        if ImageStat.Stat(im.crop(box).convert('L')).mean[0] >= 90:
            return
        with open(p, 'rb') as f:
            head = f.read(128)
        if head[84:88] != b'DXT1' or struct.unpack_from('<I', head, 28)[0] > 1:
            return
        mask = Image.new('L', im.size)
        ImageDraw.Draw(mask).rectangle(box, fill=205)
        im.paste(Image.new('RGB', im.size, (222, 212, 190)), mask=mask.filter(ImageFilter.GaussianBlur(w / 170)))
        b = io.BytesIO()
        im.save(b, 'DDS', pixel_format='DXT1')
        data = b.getvalue()[128:]
        if len(data) != w * h // 2:
            raise ValueError('%d bytes for %dx%d' % (len(data), w, h))
        with open(p, 'wb') as f:
            f.write(head + data)
        rep['warnings'].append('main_menu_nord.dds is dark at the left: a light panel was painted under the menu text')
    except Exception as e:      # no Pillow, or one that cannot write DXT1
        rep['warnings'].append('main_menu_nord.dds may be too dark for the black menu text (%s)' % e)


# ---------------------------------------------------------------- 7. audio

def is_wav_adpcm(p):
    with open(p, 'rb') as f:
        h = f.read(22)
    return h[:4] == b'RIFF' and h[8:12] == b'WAVE' and h[20:22] == b'\x11\x00'


# The engine loads a track whole. In Gekokujo's battle with 58 men 14 MB were free and tracks of
# 7.0 and 5.2 MB did not fit: ~0.9 s of memory relief each, then no music.
STEREO_MAX, MONO_MAX, FADE = 3 * MB, 4 * MB, 6
ADPCM_MONO = 11190      # bytes per second, 22050 Hz mono


def seconds(p):
    r = subprocess.run(['ffprobe', '-v', 'error', '-show_entries', 'format=duration', '-of', 'csv=p=0', p],
                       capture_output=True, text=True)
    try:
        return float(r.stdout)
    except ValueError:
        return 0.0


def conv(p, ch):
    before = os.path.getsize(p)
    if is_wav_adpcm(p) and (ch == 1 or before <= STEREO_MAX):
        return before, before, None
    tmp, cut = p + '.tmp.wav', []
    if ch == 2:
        s = seconds(p)
        if s * ADPCM_MONO * 2 > STEREO_MAX:
            ch = 1
        if ch == 1 and s * ADPCM_MONO > MONO_MAX:
            end = MONO_MAX // ADPCM_MONO
            cut = ['-t', str(end), '-af', 'afade=t=out:st=%d:d=%d' % (end - FADE, FADE)]
    r = subprocess.run(['ffmpeg', '-nostdin', '-v', 'error', '-y', '-i', p, '-vn'] + cut +
                       ['-ac', str(ch), '-ar', '22050', '-c:a', 'adpcm_ima_wav', '-f', 'wav', tmp],
                       capture_output=True)
    if r.returncode or not os.path.exists(tmp):
        if os.path.exists(tmp):
            os.remove(tmp)
        return before, before, '%s: %s' % (os.path.basename(p), r.stderr.decode(errors='replace').strip()[-160:])
    os.replace(tmp, p)
    return before, os.path.getsize(p), None


def audio_step(out, jobs, rep):
    if not shutil.which('ffmpeg'):
        rep['audio'] = {'error': 'ffmpeg not found; audio left as is'}
        return
    work = []
    for d, ch, exts in (('Music', 2, ('.ogg', '.mp3', '.wav')), ('Sounds', 1, ('.ogg', '.mp3'))):
        for r, _, fs in os.walk(os.path.join(out, d)):
            work += [(os.path.join(r, g), ch) for g in fs if g.lower().endswith(exts)]
    with ThreadPoolExecutor(jobs) as ex:
        res = list(ex.map(lambda w: conv(*w), work))
    rep['audio'] = {'files': len(work), 'before': sum(x[0] for x in res), 'after': sum(x[1] for x in res),
                    'failed': [x[2] for x in res if x[2]]}


# ---------------------------------------------------------------- report

def mb(x):
    return '%.1f' % (x / MB)


def write_report(out, name, rep):
    L = ['# %s for the Vita port' % name, '',
         'Made by tools/mods/prepare_mod.py on %s from `%s`.' % (time.strftime('%Y-%m-%d %H:%M'), rep['src']),
         '1 MB = 1048576 bytes. GPU sizes are estimates of what the port uploads (textures.py).', '']
    w = rep['warnings']
    L += ['## Summary', '',
          '| | |', '|---|---|',
          '| Folder size | %s MB in %d files (source module %s MB) |' % (mb(rep['size'][0]), rep['size'][1],
                                                                    mb(rep['src_size'][0])),
          '| Missing operations | %s |' % (len(rep['ops'][1]) if 'ops' in rep else '-'),
          '| Map trees | %s |' % rep['trees'].get('why', '-'),
          '| Meshes trimmed | %s |' % (('%s MB (%d meshes in %d files)' % (mb(rep['trim']['bytes_saved']),
                                        rep['trim']['meshes_removed'], len(rep['trim']['files'])))
                                       if rep.get('trim') and not rep['trim']['fatal'] else
                                       rep.get('trim_why', 'not run')),
          ]
    if 'tex' in rep:
        t = rep['tex']
        L.append('| Textures (GPU) | %s MB -> %s MB, budget %s MB, Native %s MB |' % (
            mb(t['before']), mb(t['after']), mb(t['budget']), mb(t['native'][1])))
    if 'audio' in rep and 'files' in rep['audio']:
        L.append('| Audio | %d files, %s MB -> %s MB |' % (rep['audio']['files'], mb(rep['audio']['before']),
                                                         mb(rep['audio']['after'])))
    L += ['', '## Warnings', '']
    L += ['- ' + x for x in w] if w else ['None.']
    c = rep['copy']
    L += ['', '## Copy', '',
          'Android Native module first, then %d mod files over it. Left out: %d program/source files, '
          '%d music files music.txt does not name%s.' % (
              c['files'], c['skipped'], c['music_dropped'],
              (', folders ' + ', '.join('`%s`' % x for x in c['left_out'])) if c['left_out'] else ''),
          'module.ini: added %s.' % (', '.join('`load_resource = %s`' % x for x in rep['gamepad_lines'])
                                     if rep['gamepad_lines'] else 'nothing (gamepad lines already there)')]
    if 'ops' in rep:
        n, miss = rep['ops']
        L += ['', '## Operations', '', '%d operations used, %d missing on the Android engine '
              '(the engine logs "Unrecognized opcode" and skips them).' % (n, len(miss))]
        if miss:
            L += ['', '| Op | Name | Uses | Files |', '|---:|---|---:|---|']
            L += ['| %d | %s | %d | %s |' % (op, nm, k, ', '.join(fs)) for op, nm, k, fs in miss]
    tr = rep['trees']
    L += ['', '## Map trees', '', tr.get('why', '')]
    if 'mod' in tr and 'native' in tr:
        L += ['', 'Tree meshes asked for: %d. Vertices / faces: module %d / %d, Native %d / %d%s.' % (
            tr['names'], tr['mod'][0], tr['mod'][1], tr['native'][0], tr['native'][1],
            (', ratio %.2f' % tr['ratio']) if 'ratio' in tr else '')]
    if tr.get('others'):
        L.append('Tree names also defined in: %s (which copy the engine uses is not known).' % ', '.join(tr['others']))
    if rep.get('trim'):
        m = rep['trim']
        L += ['', '## Mesh trim', '',
              '%d BRF files, %s MB of mesh records; %s MB without a reference found.' % (
                  m['brf'], mb(m['mesh_bytes']), mb(m['unused_bytes']))]
        if m['fatal']:
            L.append('Not trimmed: ' + '; '.join(m['fatal']))
        else:
            L.append('Written: %d files, %s MB smaller, %d CommonRes lines became load_mod_resource.' % (
                len(m['files']), mb(m['bytes_saved']), m['lines_changed']))
        if m['collisions']:
            L.append('Left whole (name taken in Resource/): ' + ', '.join(m['collisions']))
        if m['notes']:
            L += ['- ' + x for x in m['notes']]
        L += ['', '| Source | Names reached | New |', '|---|---:|---:|']
        L += ['| %s | %d | %d |' % s for s in m['stats']]
        L += ['', 'Biggest dropped meshes:', '', '| Mesh | BRF | KB |', '|---|---|---:|']
        L += ['| %s | %s | %d |' % (n, f, s >> 10) for s, n, f in m['top']]
    if rep.get('props'):
        L += ['', '## Scene prop collision', '', rep['props']['why']]
    if 'tex' in rep:
        t = rep['tex']
        L += ['', '## Textures', '',
              'Estimate of the vitaGL memory the textures of all loaded BRF files take (the engine creates '
              'them at boot). Native, measured the same way: %d textures, %s MB (device: ~28 MB on the main '
              'menu). Budget %s MB.' % (t['native'][0], mb(t['native'][1]), mb(t['budget'])), '',
              '| Stage | GPU MB |', '|---|---:|',
              '| Before | %s |' % mb(t['before']),
              '| After the port rules and backdrops | %s |' % mb(t['after_rules']),
              '| After the budget | %s |' % mb(t['after']), '',
              'UI textures (never lowered): %s MB. Port rules: %s.' % (
                  mb(t['ui']), ', '.join('%s %d' % kv for kv in sorted(t['rules'].items()))),
              'Budget: %d unused textures to 32 px (-%s MB), %d used textures to %d px (-%s MB).' % (
                  t['steps']['unused'][0], mb(t['steps']['unused'][1]), t['steps']['used'][0], tx.BUDGET_CAP,
                  mb(t['steps']['used'][1])),
              'Files written: %d (%d of them smaller copies of Native textures). Module texture files %s MB '
              'smaller.' % (t['written'], t['native_copies'], mb(t['file_saved'])),
              'Texture files no loaded BRF names (the engine never reads them): %d, %s MB, %s.' % (
                  len(t['unreferenced_files']), mb(t['unreferenced_mb'] * MB),
                  'kept (--keep-all-tex)' if t['unreferenced_kept'] else 'left out')]
        if t['fullres']:
            L += ['', 'Backdrops (mipless, listed in vita_fullres.txt):', '',
                  '| Texture | Source | Now | GPU KB |', '|---|---|---|---:|']
            L += ['| %s | %dx%d, %d levels | %dx%d | %d |' % (n, w, h, lv, nw, nh, g >> 10)
                  for n, w, h, lv, nw, nh, g in t['fullres']]
        L += ['', 'Biggest textures after the plan:', '', '| Texture | GPU KB | Note |', '|---|---:|---|']
        L += ['| %s | %d | %s |' % (n, g >> 10, why) for g, n, why in t['top_after']]
        if t['missing']:
            L += ['', 'Named by a loaded BRF but not found (the engine logs it and goes on): %d: %s' % (
                len(t['missing']), ', '.join(t['missing'][:40]))]
    if 'audio' in rep:
        a = rep['audio']
        L += ['', '## Audio', '']
        if 'error' in a:
            L.append(a['error'])
        else:
            L.append('%d files converted to IMA ADPCM WAV: %s MB -> %s MB.' % (a['files'], mb(a['before']),
                                                                            mb(a['after'])))
            L += ['- failed, left as is: ' + x for x in a['failed']]
    with open(os.path.join(out, 'REPORT.md'), 'w', encoding='utf-8', newline='\n') as f:
        f.write('\n'.join(L) + '\n')


# ---------------------------------------------------------------- main

def main(argv):
    if sys.version_info < (3, 9):
        die('Python 3.9 or newer is needed (this is %s)' % sys.version.split()[0])
    src, out, o, flags = parse_args(argv)
    src, out, game = os.path.abspath(src), os.path.abspath(out), os.path.abspath(o['game'])
    nat = os.path.abspath(o['native'] or os.path.join(game, 'patch', 'Modules', 'Native'))
    if not meshtrim.find_ci(src, 'module.ini'):
        die('%s has no module.ini' % src)
    if os.path.exists(out) and os.listdir(out):
        die('%s is not empty' % out)
    if out.startswith(src + os.sep) or src.startswith(out + os.sep):
        die('out dir and module dir overlap')
    name = os.path.basename(out)
    if not re.fullmatch(r'[A-Za-z0-9 _.-]+', name) or name.startswith('.') or name == 'Native':
        die('out folder name %r cannot be a module name on the Vita (letters, digits, space, _ - .)' % name)
    extra = [f[7:].partition('=')[::2] for f in sorted(flags) if f.startswith('--lang ')]
    for lang, folder in extra:
        if not re.fullmatch(r'[a-z]+', lang) or not os.path.isdir(folder) or \
                not any(x.lower() in languages.FILES for x in os.listdir(folder)):
            die('--lang %s=%s: needs a language and a folder with .csv files (troops.csv, dialogs.csv...)' % (
                lang, folder))
    tried = [f for f in known.find(src)[1] if not any(g.split()[0] == f.split()[0] for g in flags)]
    flags.update(tried)
    for f in tried:
        print('      this mod needs %s: added' % f)
    check_tools(flags)
    try:
        gamefiles.ready(game)
    except ValueError as e:
        die(str(e))
    common = os.path.join(game, 'main', 'CommonRes')
    if not os.path.isfile(os.path.join(nat, 'module.ini')):
        die('%s has no module.ini (give the Android patch/Modules/Native)' % nat)
    with open(os.path.join(nat, 'module.ini'), encoding='latin1') as f:
        if not re.search(r'^\s*load_resource\s*=\s*(warband_)?gamepad', f.read(), re.M | re.I):
            die('%s is not the Android game\'s Native module (no gamepad art in module.ini)' % nat)
    data_fallback = [d for d in (os.path.join(game, 'patch', 'Data'), os.path.join(game, 'main', 'Data'))
                     if os.path.isdir(d)]
    rep = {'src': src, 'warnings': [], 'native_dir': nat, 'src_size': du(src)}
    rep['warnings'] += ['option added for this mod: ' + f for f in tried]
    t0 = time.time()

    copy_module(src, nat, out, rep)
    add_gamepad_lines(out, nat, rep)
    print('[1/7] copied %d files' % rep['copy']['files'])

    rep['ops'] = opscan.check(out, nat)
    if rep['ops'][1]:
        rep['warnings'].append('%d operations missing on Android: %s' % (
            len(rep['ops'][1]), ', '.join('%s x%d' % (nm, k) for _, nm, k, _ in rep['ops'][1][:8])))
    with open(os.path.join(out, 'module.ini'), encoding='latin1') as f:
        ini = f.read().lower()
    if re.search(r'^\s*(?!#).*\bwse\b', ini, re.M) or any(x.lower().startswith('wse') for x in os.listdir(src)):
        rep['warnings'].append('the mod mentions WSE (Warband Script Enhancer); WSE operations do not exist '
                               'on the Vita')
    if os.path.exists(os.path.join(out, 'presentations.txt')):
        rep['warnings'].append('presentations.txt comes from the PC mod: Android gamepad screens (e.g. Custom '
                               'Battle) may lose focus handling')
    print('[2/7] %d operations, %d missing' % (rep['ops'][0], len(rep['ops'][1])))

    for spec in sorted(f[8:] for f in flags if f.startswith('--slots ')):
        try:
            n = slots.move(out, spec)
        except ValueError as e:
            die(str(e))
        rep['warnings'].append('slot numbers moved (%s): %d operations; saves of the PC mod do not fit' % (spec, n))
        print('      slots %s: %d operations' % (spec, n))

    rep['trees'] = trees.decide(out, common, o['trees'], float(o['tree-ratio']))
    print('[3/7] trees: %s' % rep['trees'].get('why'))

    if '--no-trim' in flags:
        rep['trim_why'] = 'off (--no-trim)'
    else:
        rep['trim'] = meshtrim.run(out, common, data_fallback)
        if rep['trim']['fatal']:
            rep['warnings'].append('mesh trim skipped: ' + '; '.join(rep['trim']['fatal']))
        if rep['trim']['missing']:
            rep['warnings'].append('module.ini loads %d BRF files that do not exist: %s' % (
                len(rep['trim']['missing']), ', '.join(rep['trim']['missing'][:6])))
        if rep['trim']['unreadable']:
            rep['warnings'].append('BRF files not read (left whole): ' + '; '.join(rep['trim']['unreadable']))
        print('[4/7] meshes: %s MB trimmed' % mb(rep['trim']['bytes_saved']))
    if '--keep-items' not in flags:
        reduce_items(out, rep)
        reduce_plants(out, game, rep)
    if '--slim-props' in flags:
        rep['props'] = props.run(out)
        print('[4/7] props: %s' % rep['props']['why'])

    skin = trees.own_skin(out, common, os.path.join(game, 'main', 'Textures'))
    if skin:
        rep['trees']['why'] += '; ' + skin
        print('      ' + skin)
    common_brfs, _ = loaded_brfs(out, common)
    lod_list(out, common_brfs)
    for spec in sorted(f[8:] for f in flags if f.startswith('--scene ')):
        print('      scenes with the layout of %s: %s' % (spec.partition('=')[0], ', '.join(same_scene(out, spec))))
    plants = bodies.run(out, common_brfs)
    if plants:
        print('      %d plant collision bodies simplified (%d -> %d faces)' % (
            len(plants), sum(x[1] for x in plants), sum(x[2] for x in plants)))
        common_brfs, _ = loaded_brfs(out, common)
    face_list(out, common_brfs)
    rep['materials'] = materials.run(out, common, os.path.join(game, 'main', 'Textures'), data_fallback, common_brfs)
    skies = materials.sky(out, common, data_fallback)
    if skies:
        tx.KEEP_SKY.update(n.lower() + ('' if n.lower().endswith('.dds') else '.dds') for n in skies)
        rep['warnings'].append('%d sky materials given the Android sky shader (they were drawn as flat fog)' % len(skies))
    if rep['materials']['made']:
        rep['warnings'].append('materials the Android game lacks, made from a similar one (vita_materials.brf): ' +
                               ', '.join('%s (like %s, %d meshes)' % m for m in rep['materials']['made']))
    if rep['materials']['left']:
        rep['warnings'].append('materials without a definition or texture, their meshes are drawn white: ' +
                               ', '.join('%s (%d meshes)' % m for m in rep['materials']['left']))
    del common_brfs

    for x in ('main_menu_nord.dds', 'escape_menu.dds'):
        if meshtrim.find_ci(os.path.join(out, 'Textures'), x):
            rep['warnings'].append('the mod has its own %s: menutex.c shows it at full size while it is on '
                                   'screen (the port before this change showed Native\'s picture there)' % x)
    if '--no-tex' not in flags:
        remake_pictures(out, rep, item_textures(out, loaded_brfs(out, common)[0]))
        leaf_edges(out, data_fallback, loaded_brfs(out, common)[0], rep)
        texture_step(out, game, data_fallback, float(o['tex-budget']) if o['tex-budget'] else None,
                     '--keep-all-tex' in flags, rep)
        t = rep['tex']
        if t['unreadable_brf']:
            rep['warnings'].append('textures: BRF files not fully read: ' + '; '.join(t['unreadable_brf']))
        if t['after'] > t['budget']:
            rep['warnings'].append('textures still %s MB over the budget after every allowed step' %
                                   mb(t['after'] - t['budget']))
        print('[5/7] textures: GPU %s -> %s MB (budget %s MB)' % (mb(t['before']), mb(t['after']),
                                                                  mb(t['budget'])))
    if '--no-audio' not in flags:
        audio_step(out, int(o['j']), rep)
        if rep['audio'].get('failed') or rep['audio'].get('error'):
            rep['warnings'].append('audio: %s' % (rep['audio'].get('error') or
                                                  '%d files not converted' % len(rep['audio']['failed'])))
        print('[6/7] audio: %s' % ('%d files' % rep['audio']['files'] if 'files' in rep['audio']
                                   else rep['audio']['error']))
    rep['languages'] = languages.run(out, nat, game, extra)
    menu_panel(out, rep)
    rep['texpack'] = texpack.build(out)     # last: it holds the final textures
    filelist.write(out)
    rep['size'] = du(out)
    write_report(out, name, rep)
    print('      languages: %s of Native\'s lines that do not fit the mod\'s texts, %d PC input lines taken out'
          % (max(rep['languages']['foreign'].values(), default=0), len(rep['languages']['pc'])))
    for lang, k in rep['languages']['added'].items():
        print('      languages: %d lines of the %s translation added' % (k, lang))
    print('      texpack.bin: %d textures, %s MB' % (rep['texpack'][0], mb(rep['texpack'][1])))
    print('[7/7] %s: %s MB, REPORT.md written (%d s)' % (out, mb(rep['size'][0]), time.time() - t0))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
