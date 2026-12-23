"""Drop meshes nothing refers to from the BRF files a module loads.

Every mesh of every BRF named by a load_resource / load_mod_resource line is loaded at
boot and stays in memory. Big mods load all of Native's CommonRes plus their own
files, and most of Native's interiors, armours and map icons are never used by them
(Gekokujo: 63.6 MB of 217 MB mesh records). This module finds the mesh names the
module can reach and writes copies of the BRF files without the others.

A name counts as used when it (or its family: name.1, name.lod2, left/right pairs)
appears in
  - the structured module files: item_kinds1 (every mesh/modifier pair), scene_props,
    map_icons, meshes, skins (body, calf, hand, head, hair, beard), flora_kinds,
    skyboxes, ground_specs, scenes (outer terrain), particle_systems;
  - SceneObj/*.sco (names, and spr_/itm_/mesh_ ids through the files above);
  - any whole word of any module .txt (except map.txt) or Data/*.txt;
  - the engine: names the engine binary holds (engine_names.py), the UI/gamepad/map
    tree/sky BRF files as a whole, and a list of prefixes.
That is a static scan: names a script builds at run time cannot be seen, so the scan
errs on the side of keeping (any word match keeps a mesh). If a structured file does
not parse, nothing is trimmed.

Output: trimmed copies replace the module's own BRF files; a trimmed CommonRes file
is written into the module's Resource folder and its line becomes load_mod_resource
(same position, so load order and duplicate-name precedence stay the same). A
CommonRes file whose name the module's Resource folder already has is left alone.
"""
import os
import re
from collections import Counter, defaultdict

import brf
from engine_names import ENGINE_MESHES, ENGINE_PREFIXES, ENGINE_BRF_FILES

LOAD = re.compile(rb'^(\xef\xbb\xbf)?([ \t]*)(load_(?:mod_|module_)?resource)([ \t]*=[ \t]*)([^#;\r\n]+?)([ \t]*)(?=[#;\r\n]|$)', re.I)
SUFFIX = re.compile(r'(?:\.(?:lod|do)?[0-9]+)+$')
TOKEN = re.compile(rb'[a-zA-Z0-9_.-]{3,}')
STRUCTURED = ('item_kinds1', 'scene_props', 'map_icons', 'meshes', 'skins', 'Data/flora_kinds',
              'Data/skyboxes', 'Data/ground_specs', 'scenes', 'particle_systems')
REQUIRED = {'item_kinds1', 'scene_props', 'meshes', 'skins'}   # needed for the id -> mesh map


def find_ci(folder, name):
    """Case-insensitive file lookup (the Vita's card is case-insensitive, Linux is not)."""
    p = os.path.join(folder, name)
    if os.path.exists(p):
        return p
    try:
        low = name.lower()
        for f in os.listdir(folder):
            if f.lower() == low:
                return os.path.join(folder, f)
    except OSError:
        pass
    return None


def load_lines(ini_bytes):
    """[(line index, key, resource name)] for every active load line, in order."""
    out = []
    for i, line in enumerate(ini_bytes.splitlines(keepends=True)):
        m = LOAD.match(line)
        if m:
            out.append((i, m.group(3).decode().lower(), m.group(5).strip().decode('latin1')))
    return out


def resolve(key, name, module, common):
    folder = common if key == 'load_resource' else os.path.join(module, 'Resource')
    return find_ci(folder, name + '.brf')


def root(name):
    return SUFFIX.sub('', name.lower())


def expand(names):
    """Roots, plus left/right pairs and explicit trailing '_' stems."""
    out = set()
    for n in names:
        b = root(n)
        out.add(b)
        if b.endswith(('handl', 'handr')) or (
                b.endswith(('_l', '_r')) and any(x in b for x in ('calf', 'tekko', 'gloves', 'gauntlet', 'mitten'))):
            out.update((b[:-1] + 'l', b[:-1] + 'r'))
    return out


def fields(path, aliases):
    """(record count, mesh name references) of one structured module file."""
    with open(path, 'rb') as f:
        rows = [ln.lower().split() for ln in f.read().decode('latin1').splitlines()
                if ln.strip() and not ln.lstrip().startswith('#')]
    kind = os.path.splitext(os.path.basename(path))[0].lower()
    if kind in ('skyboxes', 'ground_specs'):
        return len(rows), [w for r in rows for w in r if w[0].isalpha()]
    if kind in ('meshes', 'flora_kinds'):
        expected = int(rows.pop(0)[0])
    else:
        expected = int(rows[1][0])
        rows = rows[2:]
    refs = []
    if kind == 'skins':
        starts = [i for i, r in enumerate(rows) if len(r) == 2 and r[1].isdigit() and
                  len(rows[i + 1]) == 3 and len(rows[i + 2]) >= 2 and rows[i + 2][1].isdigit()]
        for i in starts:
            refs.extend(rows[i + 1] + rows[i + 2][:1])
            tok = iter(w for r in rows[i + 3:] for w in r)
            for _ in range(2):                      # hair list, beard list
                for _ in range(int(next(tok))):
                    refs.append(next(tok))
        count = len(starts)
    elif kind == 'flora_kinds':
        heads = [i for i, r in enumerate(rows) if len(r) == 3]
        for i, end in zip(heads, heads[1:] + [len(rows)]):
            var = int(rows[i][2])
            grp = rows[i + 1:end]
            if not var or len(grp) not in (var, 2 * var):
                raise ValueError('flora variant count (%s)' % rows[i][0])
            refs.extend(r[0] for r in grp[::len(grp) // var])
        count = len(heads)
    else:
        prefix, col = {'item_kinds1': ('itm_', 4), 'scene_props': ('spr_', 3), 'map_icons': ('', 2),
                       'meshes': ('mesh_', 2), 'particle_systems': ('psys_', 2), 'scenes': ('scn_', 3)}[kind]
        count = 0
        for r in rows:
            if not r[0].startswith(prefix) or (not prefix and not r[0][0].isalpha()):
                continue
            count += 1
            if kind == 'item_kinds1':
                vals = [r[4 + 2 * i] for i in range(int(r[3]))]
            else:
                vals = [r[col]]
            if kind in ('scene_props', 'item_kinds1', 'meshes'):
                aliases[r[0]].update(vals)
            refs.extend(vals)
        if kind == 'scenes':
            refs.extend(r[0] for r in rows if len(r) == 1 and r[0][0].isalpha())   # outer terrain
    if count != expected:
        raise ValueError('%d records expected, %d read' % (expected, count))
    return count, refs


def scan_words(paths, vocab, aliases=None):
    keys = {s.encode('latin1') for s in vocab}
    direct, indirect = Counter(), Counter()
    for p in paths:
        with open(p, 'rb') as f:
            data = f.read().lower()
        for t in TOKEN.findall(data):
            if t in keys:
                direct[t.decode('latin1')] += 1
            if aliases and t.startswith((b'spr_', b'itm_', b'mesh_')):
                indirect.update(aliases.get(t.decode('latin1'), ()))
    return direct, indirect


def references(module, inventory, data_fallback):
    """Set of used mesh names (lower case), per-source stats, errors (fatal ones stop the trim)."""
    names = {m.name.lower() for b in inventory.values() if b for m in b.meshes}
    fam = defaultdict(set)
    for n in names:
        fam[root(n)].add(n)
    used, stats, fatal, notes = set(), [], [], []
    aliases = defaultdict(set)

    def add(source, refs):
        c = Counter(refs)
        for e in ('0', 'none', ''):
            c.pop(e, None)
        bases = expand(c)
        for stem in list(bases):
            if stem.endswith('_'):
                bases.update(k for k in fam if k.startswith(stem))
        hits = {n for k in bases for n in fam.get(k, ())}
        stats.append((source, len(hits), len(hits - used)))
        used.update(hits)

    for src in STRUCTURED:
        p = find_ci(module, src + '.txt') if '/' not in src else \
            find_ci(os.path.join(module, 'Data'), src[5:] + '.txt')
        if not p and src.startswith('Data/'):
            for d in data_fallback:
                p = find_ci(d, src[5:] + '.txt')
                if p:
                    break
        if not p:
            (fatal if src in REQUIRED else notes).append('%s.txt not found' % src)
            continue
        try:
            _, refs = fields(p, aliases)
            add(src + '.txt', refs)
        except (OSError, ValueError, IndexError, StopIteration) as e:
            (fatal if src in REQUIRED else notes).append('%s.txt did not parse (%s); whole-word scan only' % (src, e))

    vocab = names | set(fam)
    sco = sorted(os.path.join(module, 'SceneObj', f) for f in os.listdir(os.path.join(module, 'SceneObj'))
                 if f.lower().endswith('.sco')) if os.path.isdir(os.path.join(module, 'SceneObj')) else []
    if not sco:
        fatal.append('no SceneObj/*.sco')
    d, ind = scan_words(sco, vocab, aliases)
    add('SceneObj/*.sco (names)', d)
    add('SceneObj/*.sco (spr_/itm_/mesh_ ids)', ind)
    texts = [os.path.join(module, f) for f in sorted(os.listdir(module))
             if f.lower().endswith('.txt') and f.lower() != 'map.txt']
    dd = os.path.join(module, 'Data')
    if os.path.isdir(dd):
        texts += [os.path.join(dd, f) for f in sorted(os.listdir(dd)) if f.lower().endswith('.txt')]
    d, _ = scan_words(texts, vocab)
    add('any word in module .txt files', d)
    add('engine prefixes', [n for n in names if n.startswith(ENGINE_PREFIXES)])
    add('engine BRF files (kept whole)', [m.name.lower() for p, b in inventory.items() if b and
                                         os.path.splitext(os.path.basename(p))[0].lower() in ENGINE_BRF_FILES
                                         for m in b.meshes])
    add('names in the engine binary', [n for n in names if root(n) in ENGINE_MESHES or n in ENGINE_MESHES])
    return used, stats, fatal, notes


def trimmed_bytes(b, remove):
    """New file bytes without the mesh records whose index is in remove. Empty mesh sections go."""
    out, last, k = [], 0, 0
    for sec, hs, rs, end, recs in b.sections:
        if sec != 'mesh':
            continue
        idx = range(k, k + len(recs))
        k += len(recs)
        keep = [i for i, j in enumerate(idx) if j not in remove]
        if len(keep) == len(recs):
            continue
        out.append(b.data[last:hs])
        if keep:
            out.append(b.data[hs:rs - 4])
            out.append(brf.UINT.pack(len(keep)))
            out.extend(b.data[recs[i][1]:recs[i][2]] for i in keep)
        last = end
    out.append(b.data[last:])
    return b''.join(out)


def verify(old, new_bytes, remove):
    nb = brf.BRF(new_bytes, old.label + ' (trimmed)')
    want = [m for i, m in enumerate(old.meshes) if i not in remove]
    if [(m.name, old.data[m.start:m.end]) for m in want] != [(m.name, nb.data[m.start:m.end]) for m in nb.meshes]:
        raise ValueError('%s: kept meshes differ after trim' % old.label)
    strip = lambda b: [(s, b.data[hs:end]) for s, hs, rs, end, r in b.sections if s != 'mesh']
    if strip(old) != strip(nb):
        raise ValueError('%s: non-mesh data differs after trim' % old.label)


def run(module, common, data_fallback, dry=False):
    """Trim in place inside the prepared module folder. Returns a result dict for the report."""
    ini = os.path.join(module, 'module.ini')
    with open(ini, 'rb') as f:
        ini_b = f.read()
    lines = load_lines(ini_b)
    inventory, paths, missing, unreadable = {}, [], [], []
    for i, key, name in lines:
        p = resolve(key, name, module, common)
        paths.append(p)
        if not p:
            missing.append('%s = %s' % (key, name))
            continue
        if p in inventory:
            continue
        try:
            inventory[p] = brf.read(p)
        except (OSError, brf.BRFError) as e:
            inventory[p] = None
            unreadable.append(str(e))
    used, stats, fatal, notes = references(module, inventory, data_fallback)
    total = sum(m.size for b in inventory.values() if b for m in b.meshes)
    res = {'brf': len(inventory), 'mesh_bytes': total, 'missing': missing, 'unreadable': unreadable,
           'stats': stats, 'fatal': fatal, 'notes': notes, 'files': [], 'bytes_saved': 0,
           'meshes_removed': 0, 'collisions': [], 'lines_changed': 0, 'top': []}
    unused = []
    plan = {}
    for p, b in inventory.items():
        if not b:
            continue
        rm = {i for i, m in enumerate(b.meshes) if m.name.lower() not in used}
        if rm:
            plan[p] = rm
            unused += [(b.meshes[i].size, b.meshes[i].name, os.path.basename(p)) for i in rm]
    unused.sort(reverse=True)
    res['top'] = unused[:15]
    res['unused_bytes'] = sum(u[0] for u in unused)
    if fatal or dry:
        return res
    mod_res = os.path.join(module, 'Resource')
    os.makedirs(mod_res, exist_ok=True)
    have = {f.lower() for f in os.listdir(mod_res)}
    common_abs = os.path.abspath(common) + os.sep
    module_abs = os.path.abspath(module) + os.sep
    to_mod = set()
    for p, rm in plan.items():
        ap = os.path.abspath(p)
        in_common = ap.startswith(common_abs)
        # only files directly in CommonRes or inside the prepared folder are rewritten: a line
        # with a sub folder (load_resource = flora/oaks) stays as it is, the game's files are
        # never written
        if (in_common and os.path.dirname(ap) + os.sep != common_abs) or \
                (not in_common and not ap.startswith(module_abs)):
            res['collisions'].append(os.path.basename(p) + ' (sub folder or outside the module)')
            continue
        if in_common and os.path.basename(p).lower() in have:
            res['collisions'].append(os.path.basename(p))
            continue
        b = inventory[p]
        nb = trimmed_bytes(b, rm)
        verify(b, nb, rm)
        dst = os.path.join(mod_res, os.path.basename(p)) if in_common else p
        tmp = dst + '.tmp'
        with open(tmp, 'wb') as f:
            f.write(nb)
        os.replace(tmp, dst)
        if in_common:
            to_mod.add(p)
        saved = len(b.data) - len(nb)
        res['files'].append((os.path.basename(p), 'CommonRes' if in_common else 'module', len(rm), saved))
        res['bytes_saved'] += saved
        res['meshes_removed'] += len(rm)
    if to_mod:
        out = ini_b.splitlines(keepends=True)
        for (i, key, name), p in zip(lines, paths):
            if key == 'load_resource' and p in to_mod:
                m = LOAD.match(out[i])
                out[i] = out[i][:m.start(3)] + b'load_mod_resource' + out[i][m.end(3):]
                res['lines_changed'] += 1
        new = b''.join(out)
        if [(i, n) for i, k, n in load_lines(new)] != [(i, n) for i, k, n in lines]:
            raise ValueError('module.ini load lines changed order')
        with open(ini + '.tmp', 'wb') as f:
            f.write(new)
        os.replace(ini + '.tmp', ini)
    return res
