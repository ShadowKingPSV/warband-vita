"""World map trees: keep the module's or use Native's (measured rule).

The engine builds the world map mesh (build_map_mesh) from one corner (rglCorner,
72 B) per tree mesh vertex per placed tree, in blocks of at most 65536 corners.
Gekokujo's map trees have twice Native's vertices; on the Vita that step needed 13
big blocks instead of Native's 2 and ran the heap out (MOD_ARASTIRMA.md 12-22).
With load_resource = map_tree_meshes (Native's CommonRes trees) it was back to 2.

Rule: sum the vertices of the tree meshes the module asks for (map_tree_a.. up to
map_tree_types, and the snow/steppe/desert sets) in the module's map_tree_meshes
BRF and in Native's. If the module's sum is more than ratio (default 1.3) times
Native's, and Native has every one of those names, the line becomes load_resource.
Setting map_tree_types to 0 is not an option: the game then spun in a CPU loop.
"""
import os
import re
import shutil
import string
import struct

import brf
import materials
import meshtrim

SETS = (('map_tree_types', 'map_tree_'), ('map_snow_tree_types', 'snow_tree_'),
        ('map_steppe_tree_types', 'steppe_tree_'), ('map_desert_tree_types', 'desert_tree_'))
DEFAULTS = {'map_tree_types': 17, 'map_snow_tree_types': 3, 'map_steppe_tree_types': 5,
            'map_desert_tree_types': 4}


def wanted(ini_text):
    out = []
    for key, prefix in SETS:
        m = re.search(r'^\s*%s\s*=\s*(\d+)' % key, ini_text, re.M | re.I)
        n = int(m.group(1)) if m else DEFAULTS[key]
        out += [prefix + string.ascii_lowercase[i] for i in range(min(n, 26))]
    return out


def counts(path, names):
    b = brf.read(path)
    by = {m.name.lower(): m for m in b.meshes}
    have = [n for n in names if n in by]
    return (sum(by[n].vertices for n in have), sum(by[n].faces for n in have), have,
            [m.name.lower() for m in b.meshes])


def decide(module, common, mode='auto', ratio=1.3):
    """Measure, maybe switch the module.ini line. Returns a dict for the report."""
    ini = os.path.join(module, 'module.ini')
    with open(ini, 'rb') as f:
        ini_b = f.read()
    text = ini_b.decode('latin1')
    names = wanted(text)
    r = {'mode': mode, 'ratio_limit': ratio, 'switched': False, 'names': len(names)}
    lines = meshtrim.load_lines(ini_b)
    tl = [(i, k, n) for i, k, n in lines if n.lower() == 'map_tree_meshes']
    nat = meshtrim.find_ci(common, 'map_tree_meshes.brf')
    if not nat:
        r['why'] = 'Native map_tree_meshes.brf not found'
        return r
    nv, nf, nhave, _ = counts(nat, names)
    r['native'] = (nv, nf)
    if len(tl) != 1:
        r['why'] = 'module.ini has %d map_tree_meshes lines; left as is' % len(tl)
        return r
    i, key, name = tl[0]
    if key == 'load_resource':
        r['why'] = 'already Native trees (load_resource)'
        r['mod'] = (nv, nf)
        return r
    mp = meshtrim.resolve(key, name, module, common)
    if not mp:
        r['why'] = 'module map_tree_meshes.brf not found'
        return r
    try:
        mv_, mf, mhave, all_mod = counts(mp, names)
    except brf.BRFError as e:
        r['why'] = 'kept: the module\'s map_tree_meshes.brf cannot be read (%s)' % e
        return r
    r['mod'] = (mv_, mf)
    r['ratio'] = mv_ / nv if nv else 0
    # tree names defined by other loaded files too (which copy wins is not known)
    others = []
    for j, k, n in lines:
        if (j, k, n) == tl[0]:
            continue
        p = meshtrim.resolve(k, n, module, common)
        if not p:
            continue
        try:
            b = brf.read(p)
        except brf.BRFError:
            continue
        if any(m.name.lower() in names for m in b.meshes):
            others.append(n)
    r['others'] = others
    missing = [n for n in names if n not in nhave]
    # the module's file may hold more than trees: switching must not lose a mesh Native lacks
    nat_all = set(counts(nat, names)[3])
    extra = [n for n in all_mod if n not in nat_all]
    if mode == 'mod':
        r['why'] = 'kept (--trees mod)'
        return r
    if missing:
        r['why'] = 'Native lacks %s; kept' % ', '.join(missing[:5])
        return r
    if extra:
        r['why'] = 'kept: the module\'s map_tree_meshes.brf also holds %s (not in Native\'s)' % ', '.join(extra[:5])
        return r
    if mode == 'auto' and r['ratio'] <= ratio:
        r['why'] = 'kept: %.2fx Native vertices (limit %.2fx)' % (r['ratio'], ratio)
        return r
    out = ini_b.splitlines(keepends=True)
    m = meshtrim.LOAD.match(out[i])
    out[i] = out[i][:m.start(3)] + b'load_resource' + out[i][m.end(3):]
    with open(ini + '.tmp', 'wb') as f:
        f.write(b''.join(out))
    os.replace(ini + '.tmp', ini)
    r['switched'] = True
    r['why'] = ('Native trees: %.2fx Native vertices (limit %.2fx)' % (r['ratio'], ratio)) if mode == 'auto' \
        else 'Native trees (--trees native)'
    return r


OWN = 'vita_map_trees'
EARLY = 'vita_map_skin'
SKIN = 'vtree'          # as long as 'trees': the mesh records keep their size


def own_skin(module, common, main_tex):
    """Native's tree meshes with a mod's trees.dds: another atlas layout (Gekokujo's map showed
    slices of snowy trees), and the mod's other meshes need that file. The trees go into
    Resource/vita_map_trees.brf with a texture of their own. build_map_mesh (0x31123c) puts all placed
    trees into one mesh with the material "map_trees" whatever the meshes name, and get_material
    returns the first one loaded: Resource/vita_map_skin.brf has it with the new texture and is
    loaded right before materials. Returns a line for the
    report or None when there is nothing to do."""
    ini = meshtrim.find_ci(module, 'module.ini')
    with open(ini, 'rb') as f:
        lines = f.read().splitlines(keepends=True)
    at = [(i, m) for i, m in ((i, meshtrim.LOAD.match(l)) for i, l in enumerate(lines))
          if m and re.search(rb'load_resource[ \t]*=[ \t]*map_tree_meshes\b', lines[i], re.I)]
    if len(at) != 1 or not meshtrim.find_ci(os.path.join(module, 'Textures'), 'trees.dds'):
        return None
    src, tex = meshtrim.find_ci(common, 'map_tree_meshes.brf'), meshtrim.find_ci(main_tex, 'trees.dds')
    if not src or not tex:
        return None
    nat = brf.read(src)
    old, new = materials.s('trees'), materials.s(SKIN)
    want = sum(m.material == 'trees' for m in nat.meshes)
    if not want or nat.data.count(old) != want or nat.data[:9] != materials.s('rfver ')[:9]:
        raise ValueError('map_tree_meshes.brf: %d trees materials, %d found' % (want, nat.data.count(old)))
    fl, t, tail = materials.record(meshtrim.find_ci(common, 'materials.brf'), 'trees')
    t = [t[0], SKIN if t[1].lower().startswith('trees') else t[1]] + t[2:]
    head = materials.s('rfver ') + struct.pack('<I', 1)
    if not nat.data.startswith(head):
        raise ValueError('map_tree_meshes.brf: unexpected header')
    mfl, mt, mtail = materials.record(meshtrim.find_ci(common, 'materials.brf'), 'map_trees')
    mt = [mt[0], SKIN if mt[1].lower().startswith('trees') else mt[1]] + mt[2:]
    before = [i for i, l in enumerate(lines) if re.match(rb'\s*load_(mod_|module_)?resource[ \t]*=[ \t]*materials\b', l, re.I)]
    if len(before) != 1 or before[0] >= at[0][0]:
        raise ValueError('module.ini: no single materials line before map_tree_meshes')
    skin = head + materials.s('texture') + struct.pack('<I', 1) + materials.s(SKIN + '.dds') + struct.pack('<I', 0) + \
        materials.s('material') + struct.pack('<I', 2) + b''.join(
            materials.s(n) + struct.pack('<I', f) + b''.join(materials.s(x) for x in tx) + tl
            for n, f, tx, tl in ((SKIN, fl, t, tail), ('map_trees', mfl, mt, mtail))) + materials.s('end')
    data = head + nat.data[len(head):].replace(old, new)
    got = brf.BRF(data, OWN)
    if [m.name for m in got.meshes] != [m.name for m in nat.meshes] or len(brf.BRF(skin, EARLY).materials) != 2 or \
            sum(m.material == SKIN for m in got.meshes) != want:
        raise ValueError('%s.brf does not read back' % OWN)
    for n, d in ((OWN, data), (EARLY, skin)):
        with open(os.path.join(module, 'Resource', n + '.brf'), 'wb') as f:
            f.write(d)
    shutil.copyfile(tex, os.path.join(module, 'Textures', SKIN + '.dds'))
    i = at[0][0]
    lines[i] = re.sub(rb'load_resource([ \t]*=[ \t]*)map_tree_meshes', rb'load_mod_resource\1' + OWN.encode(), lines[i],
                      flags=re.I)
    j = before[0]
    lines.insert(j, b'load_mod_resource = ' + EARLY.encode() + lines[j][len(lines[j].rstrip(b'\r\n')):])
    with open(ini, 'wb') as f:
        f.write(b''.join(lines))
    return '%d Native trees with their own texture (%s.brf)' % (want, OWN)
