"""Optional: clear the collision body of scene props nothing places or names.

scene_props.txt gives each prop a collision body (5th field). The engine reads all
of them at boot. A prop that no scene (SceneObj/*.sco, by index or name) places and
no script names (an spr_ constant, 15 << 56 | index, in any module .txt) only costs
memory, so its body field becomes 0. Gekokujo: 75 props, ~20k collision faces,
~6.4 MB of heap estimated. Since source/propbody.c frees the boot copy of every
prop body anyway, the gain on the port is small; that is why this is opt-in
(--slim-props). Nothing is changed if any SCO file does not parse.
"""
import os
import re
import struct

SPR = 15


def read_props(path):
    with open(path, 'rb') as f:
        lines = f.read().splitlines(keepends=True)
    props = []                              # (line index, ident, body)
    for i, ln in enumerate(lines):
        w = ln.split()
        if w and w[0].startswith(b'spr_'):
            if len(w) != 6:
                raise ValueError('scene_props.txt line %d: %d fields' % (i + 1, len(w)))
            props.append((i, w[0].decode('latin1').lower(), w[4]))
    return lines, props


def sco_objects(path, want=0):
    """(index, name) of a scene's objects of one kind: 0 scene props, 4 plants."""
    with open(path, 'rb') as f:
        d = f.read()
    magic, version, count = struct.unpack_from('<iII', d)
    if magic != -717:
        # old headerless meeting scenes: entry points only
        if magic > 0 and len(d) == 4 + magic * 68:
            return
        raise ValueError('unknown SCO layout')
    if version not in (2, 3, 4):
        raise ValueError('SCO version %d' % version)
    pos = 12
    for _ in range(count):
        kind, index, length = struct.unpack_from('<II52xI', d, pos)
        pos += 64
        name = d[pos:pos + length]
        pos += length + 8 + (12 if version >= 3 else 0)
        if pos > len(d) or kind > 5:
            raise ValueError('bad SCO record')
        if kind == want:
            yield index, name.decode('latin1').lower()


def run(module):
    sp = os.path.join(module, 'scene_props.txt')
    lines, props = read_props(sp)
    lookup = {ident: k for k, (_, ident, _) in enumerate(props)}
    used = set()
    sdir = os.path.join(module, 'SceneObj')
    for f in sorted(os.listdir(sdir)):
        if not f.lower().endswith('.sco'):
            continue
        try:
            for idx, name in sco_objects(os.path.join(sdir, f)):
                used.add(idx)
                if name in lookup:
                    used.add(lookup[name])
        except (ValueError, struct.error) as e:
            return {'changed': 0, 'why': 'not changed: %s: %s' % (f, e)}
    for r, _, fs in os.walk(module):
        for f in fs:
            if not f.lower().endswith('.txt'):
                continue
            with open(os.path.join(r, f), 'rb') as fh:
                for tok in re.findall(rb'\d{18,}', fh.read()):
                    v = int(tok)
                    if v >> 56 == SPR:
                        used.add(v - (SPR << 56))
    changed = 0
    for k, (i, ident, body) in enumerate(props):
        if k in used or body == b'0':
            continue
        f = list(re.finditer(rb'\S+', lines[i]))
        s, e = f[4].span()
        lines[i] = lines[i][:s] + b'0' + lines[i][e:]
        changed += 1
    if changed:
        with open(sp + '.tmp', 'wb') as f:
            f.write(b''.join(lines))
        os.replace(sp + '.tmp', sp)
    return {'changed': changed, 'props': len(props), 'used': len(used & set(range(len(props)))),
            'why': '%d of %d props had no reference; %d body fields cleared' %
                   (len(props) - len(used & set(range(len(props)))), len(props), changed)}
