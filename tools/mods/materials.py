"""Materials a PC mod's meshes use but no loaded BRF file defines (the PC game's materials.brf has
more of them than the Android one, e.g. trees2). The engine falls back to its untextured `default`
material: the mesh is drawn flat white. When a loaded BRF registers a texture of the same name and the
file exists, a material is written into Resource/vita_materials.brf, a copy of a record of the
Android materials.brf with the name and the diffuse texture replaced."""
import os
import re
import struct

import brf
import meshtrim

NAME = 'vita_materials'
PLANT = 'tree_f'        # flora_shader, alpha tested, two sided
PLAIN = 'objects'       # everything else


def s(t):
    b = t.encode('latin1')
    return struct.pack('<I', len(b)) + b


def record(path, name):
    """(flags, [shader, 5 textures], 16 bytes) of a material in a BRF file."""
    b = brf.read(path)
    for sec, _, pos, _, recs in b.sections:
        if sec != 'material':
            continue
        d = b.data
        p = pos
        for _ in range(len(b.materials)):
            def st():
                nonlocal p
                n = struct.unpack_from('<I', d, p)[0]
                p += 4 + n
                return d[p - n:p].decode('latin1')
            nm = st()
            fl = struct.unpack_from('<I', d, p)[0]
            p += 4
            tex = [st() for _ in range(6)]
            tail = d[p:p + 16]
            p += 16
            if nm == name:
                return fl, tex, tail
    raise ValueError('no material %s in %s' % (name, path))


def run(out, common, main_tex, data_fallback, brfs):
    """brfs: the loaded BRF files. Returns {'made': [(name, template, meshes)], 'left': [...]}."""
    have = {m[0] for b in brfs for m in b.materials}
    texs = {(t[0].lower() if t[0].lower().endswith('.dds') else t[0].lower() + '.dds')
            for b in brfs for t in b.textures}
    use = {}
    for b in brfs:
        for m in b.meshes:
            if m.material not in have:
                use.setdefault(m.material, []).append(m.name)
    p = next(filter(None, (meshtrim.find_ci(d, 'flora_kinds.txt')
                           for d in [os.path.join(out, 'Data')] + data_fallback)), None)
    plants = set()
    if p:
        with open(p, encoding='latin1') as f:
            plants = set(re.findall(r'^ (\S+)\s+(?:bo_\S+|0)\s*$', f.read().replace('\r', ''), re.M))
    r = {'made': [], 'left': []}
    body = b''
    src = meshtrim.find_ci(common, 'materials.brf')
    for name in sorted(use):
        t = name.lower() + '.dds'
        if t not in texs or not (meshtrim.find_ci(os.path.join(out, 'Textures'), t) or
                                 meshtrim.find_ci(main_tex, t)):
            r['left'].append((name, len(use[name])))
            continue
        tpl = PLANT if any(n.split('.')[0] in plants for n in use[name]) else PLAIN
        fl, tex, tail = record(src, tpl)
        tex = [tex[0], name] + ['none'] * 4
        body += s(name) + struct.pack('<I', fl) + b''.join(s(x) for x in tex) + tail
        r['made'].append((name, tpl, len(use[name])))
    if not r['made']:
        return r
    data = s('rfver ') + struct.pack('<I', 1) + s('material') + struct.pack('<I', len(r['made'])) + body + s('end')
    got = brf.BRF(data, NAME).materials
    if [g[0] for g in got] != [m[0] for m in r['made']]:
        raise ValueError('vita_materials.brf does not read back')
    ini = meshtrim.find_ci(out, 'module.ini')
    with open(ini, 'rb') as f:
        txt = f.read()
    line = re.search(rb'^[ \t]*load_(?:mod_)?resource[ \t]*=[ \t]*materials\b[^\n]*\n', txt, re.M | re.I)
    if not line:
        raise ValueError('module.ini has no materials line')
    if (b'= ' + NAME.encode()) not in txt:
        nl = b'\r\n' if line.group(0).endswith(b'\r\n') else b'\n'
        txt = txt[:line.end()] + b'load_mod_resource = ' + NAME.encode() + nl + txt[line.end():]
        with open(ini, 'wb') as f:
            f.write(txt)
    with open(os.path.join(out, 'Resource', NAME + '.brf'), 'wb') as f:
        f.write(data)
    return r
