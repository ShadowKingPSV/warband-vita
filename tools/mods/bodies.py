"""Lighter collision bodies for a mod's rocks and trees. Some PC mods use the visible model itself as the
collision body (a pebble of 557 faces, placed 71 times in one village). Every face costs about 700 bytes
per placed object, so plant bodies above CAP faces are reduced to it with the edge collapse of decimate.py:
the points that stay are the author's. The Android game's own bodies are no replacement: the mod's rock of
the same name can be another, larger model."""
import collections
import os
import struct

import brf
import decimate

CAP = 100
REACH = 3.0             # metres above the ground where a player or a horse meets the body
DRIFT = 1.2             # metres the surface may move there; otherwise fewer faces go
U = struct.Struct('<I')


def _str(d, p):
    n = U.unpack_from(d, p)[0]
    return d[p + 4:p + 4 + n], p + 4 + n


def _drift(pts, old, new_pts, new):
    """How far old surface points within REACH are from the new surface, at most."""
    P = [struct.unpack('<3f', p) for p in pts]
    R = [struct.unpack('<3f', p) for p in new_pts]
    q = P + [tuple(sum(P[c][k] for c in f) / 3 for k in range(3)) for f in old]
    q = [x for x in q if -0.5 <= x[2] <= REACH]
    grid = [(i / 6, j / 6) for i in range(7) for j in range(7 - i)]
    s = [tuple(a[k] + (b[k] - a[k]) * u + (c[k] - a[k]) * v for k in range(3))
         for a, b, c in ([R[i] for i in f] for f in new) for u, v in grid]
    worst = 0.
    for x in q[::max(1, len(q) // 100)]:
        worst = max(worst, min((x[0] - y[0]) ** 2 + (x[1] - y[1]) ** 2 + (x[2] - y[2]) ** 2 for y in s))
    return worst ** .5


def shrink(raw, cap):
    """The body record with at most about cap faces, or None. Only a plain manifold is taken."""
    name, p = _str(raw, 0)
    kind, p = _str(raw, p)
    if kind != b'manifold':
        return None
    n = U.unpack_from(raw, p)[0]
    pts = [raw[p + 4 + 12 * i:p + 16 + 12 * i] for i in range(n)]
    p += 4 + 12 * n
    count = U.unpack_from(raw, p)[0]
    p += 4
    heads, tris = collections.Counter(), []
    for _ in range(count):
        heads[raw[p:p + 8]] += 1
        k = U.unpack_from(raw, p + 8)[0]
        v = struct.unpack_from('<%dI' % k, raw, p + 12)
        p += 12 + 4 * k
        tris += [(v[0], v[i], v[i + 1]) for i in range(1, k - 1)]
    if p != len(raw):
        return None
    m = decimate.Parts.__new__(decimate.Parts)
    m.name, m.flags, m.material, m.bones, m.frames = b'', 0, b'', [], []
    m.pos, m.faces = pts, tris
    m.vert = [U.pack(i) + bytes(24) for i in range(n)]
    for want in (cap, cap * 3 // 2, cap * 2):
        r = decimate.reduce(m, want)
        if not r or len(r.faces) > count * 0.8:
            return None
        index = [U.unpack_from(v)[0] for v in r.vert]
        if _drift(pts, tris, r.pos, [[index[c] for c in f] for f in r.faces]) <= DRIFT:
            break
    else:
        return None
    head = heads.most_common(1)[0][0]
    a = [U.pack(len(name)), name, U.pack(len(kind)), kind, U.pack(len(r.pos))] + r.pos + [U.pack(len(r.faces))]
    return b''.join(a + [head + struct.pack('<4I', 3, *(index[c] for c in f)) for f in r.faces])


def plant_bodies(module):
    names = set()
    path = os.path.join(module, 'Data', 'flora_kinds.txt')
    if os.path.exists(path):
        with open(path, encoding='latin1') as f:
            names = {a[1].lower() for a in (l.split() for l in f if l[:1] in ' \t') if len(a) >= 2}
    return names - {'0'}


def run(module, brfs, cap=CAP):
    """Rewrites the module's own files. Returns [(name, faces before, faces after)]."""
    names, done = plant_bodies(module), []
    root = os.path.abspath(module) + os.sep
    for b in brfs:
        path = os.path.abspath(str(b.label))
        if not path.startswith(root):
            continue
        out, last = [], 0
        for sec, _, _, _, recs in b.sections:
            for name, s, e in recs if sec == 'body' else ():
                old = b.bodies[name]
                new = shrink(b.data[s:e], cap) if name.lower() in names and old > cap * 1.2 else None
                if new:
                    out += [b.data[last:s], new]
                    last = e
                    done.append((name, old, U.unpack_from(new, 0)[0]))
        if out:
            data = b''.join(out + [b.data[last:]])
            back = brf.BRF(data, path)
            if list(back.bodies) != list(b.bodies) or len(back.meshes) != len(b.meshes):
                raise brf.BRFError('%s: records lost' % path)
            done = [(n, o, back.bodies.get(n, c)) for n, o, c in done]
            os.remove(path)             # may be a hard link
            with open(path, 'wb') as f:
                f.write(data)
    return done
