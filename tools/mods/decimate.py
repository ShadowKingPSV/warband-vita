"""Simpler models for a mod's items: PC mods ship weapons, helmets and horses without distance
models (Nordlar: a mace of 12544 triangles and no .lodN), and the Vita draws every one of them in
full (15 fps in a 50 man battle). Two things, on the prepared copy only:

 - item meshes above CAP triangles are reduced to it,
 - item meshes above MIN_LOD triangles without any .lodN get .lod1, .lod2 and .lod3.

Edges are collapsed onto one of their two ends (quadric error, seams and borders held), so every
vertex that stays is one of the author's: bone weights, texture coordinates, normals and animation
frames are taken over as they are. A mesh the reader cannot take apart completely stays unchanged.
"""
import heapq
import struct

import brf

U = struct.Struct('<I')
CAP = {'weapon': 1200, 'head': 2200, 'body': 3000, 'horse': 3000}
MIN_LOD = 300
RATIO = (0.5, 0.25, 0.1)
FLOOR = 40


class Parts:
    """A mesh record taken apart. build() gives the same bytes back when nothing changed."""

    def __init__(self, data, m):
        self.d, self.p = data, m.start
        self.name = self.s()
        self.flags, self.material = self.u(), self.s()
        self.pos = self.arr(12)
        self.bones = [(self.u(), self.arr(8)) for _ in range(self.u())]
        self.frames = [(self.u(), self.arr(12), self.arr(12)) for _ in range(self.u())]
        nv, end = self.u(), m.end
        left = end - self.p - 4 - 12 * m.faces
        if not nv or left % nv or m.vertices != nv:
            raise ValueError('layout')
        st = left // nv
        self.vert = [data[self.p + i * st:self.p + (i + 1) * st] for i in range(nv)]
        self.p += left
        if self.u() != m.faces:
            raise ValueError('faces')
        self.faces = list(struct.iter_unpack('<3I', data[self.p:self.p + 12 * m.faces]))
        if self.build() != data[m.start:end]:
            raise ValueError('round trip')

    def u(self):
        self.p += 4
        return U.unpack_from(self.d, self.p - 4)[0]

    def s(self):
        n = self.u()
        self.p += n
        return self.d[self.p - n:self.p]

    def arr(self, st):
        n = self.u()
        self.p += n * st
        return [self.d[self.p - (n - i) * st:self.p - (n - i - 1) * st] for i in range(n)]

    def build(self, name=None):
        a = lambda x: U.pack(len(x)) + b''.join(x)
        n = self.name if name is None else name
        return b''.join([U.pack(len(n)), n, U.pack(self.flags), U.pack(len(self.material)), self.material,
                         a(self.pos), U.pack(len(self.bones))] +
                        [U.pack(b) + a(w) for b, w in self.bones] + [U.pack(len(self.frames))] +
                        [U.pack(t) + a(p) + a(q) for t, p, q in self.frames] +
                        [a(self.vert), U.pack(len(self.faces))] + [struct.pack('<3I', *f) for f in self.faces])


def reduce(m, target):
    """A Parts with at most about target faces, or None."""
    pos = [struct.unpack('<3f', p) for p in m.pos]
    vp = [U.unpack_from(v)[0] for v in m.vert]
    uv = [struct.unpack_from('<2f', v, 20) for v in m.vert]
    np_, nv = len(pos), len(vp)
    if any(p >= np_ for p in vp) or any(i >= nv for f in m.faces for i in f):
        return None
    if any(len(p) not in (0, np_) or len(q) not in (0, nv) for _, p, q in m.frames):
        return None
    # points at the same place are one point (split along seams by some exporters)
    rep, w = {}, []
    for i, p in enumerate(pos):
        w.append(rep.setdefault(p, i))
    faces = {i: list(f) for i, f in enumerate(m.faces) if len({w[vp[c]] for c in f}) == 3}
    at = {}
    for i, f in faces.items():
        for c in f:
            at.setdefault(w[vp[c]], set()).add(i)

    def plane(f):
        a, b, c = (pos[w[vp[k]]] for k in f)
        x, y, z = (b[i] - a[i] for i in range(3))
        r, s, t = (c[i] - a[i] for i in range(3))
        n = (y * t - z * s, z * r - x * t, x * s - y * r)
        l = (n[0] ** 2 + n[1] ** 2 + n[2] ** 2) ** .5
        return (n[0] / l, n[1] / l, n[2] / l, l / 2) if l > 1e-14 else (0., 0., 0., 0.)

    Q = {p: [0.] * 10 for p in at}

    def add(p, n, o, k):
        a, b, c = n
        d = -(a * o[0] + b * o[1] + c * o[2])
        q = Q[p]
        for i, v in enumerate((a * a, a * b, a * c, a * d, b * b, b * c, b * d, c * c, c * d, d * d)):
            q[i] += k * v

    edges = {}
    for i, f in faces.items():
        n = plane(f)
        for j in range(3):
            c, e = f[j], f[(j + 1) % 3]
            add(w[vp[c]], n[:3], pos[w[vp[c]]], n[3])
            a, b = w[vp[c]], w[vp[e]]
            edges.setdefault((min(a, b), max(a, b)), []).append((n, (c, e) if a < b else (e, c)))
    for (a, b), l in edges.items():     # borders and texture seams stay where they are
        if len(l) == 2 and l[0][1] == l[1][1]:
            continue
        e = [pos[b][i] - pos[a][i] for i in range(3)]
        for n, _ in l:
            x = (e[1] * n[2] - e[2] * n[1], e[2] * n[0] - e[0] * n[2], e[0] * n[1] - e[1] * n[0])
            s = (x[0] ** 2 + x[1] ** 2 + x[2] ** 2) ** .5
            if s > 1e-12:
                x = tuple(v / s for v in x)
                for p in (a, b):
                    add(p, x, pos[a], 3 * sum(v * v for v in e))

    def err(q, p):
        x, y, z = p
        return (q[0] * x * x + 2 * q[1] * x * y + 2 * q[2] * x * z + 2 * q[3] * x + q[4] * y * y +
                2 * q[5] * y * z + 2 * q[6] * y + q[7] * z * z + 2 * q[8] * z + q[9])

    def cost(a, b):                     # a goes onto b
        l = sum((pos[a][i] - pos[b][i]) ** 2 for i in range(3))
        return max(0., err([x + y for x, y in zip(Q[a], Q[b])], pos[b])) + l * l * 1e-3

    heap, stamp = [], dict.fromkeys(at, 0)

    def push(a, b):
        for x, y in ((a, b), (b, a)):
            heapq.heappush(heap, (cost(x, y), x, y, stamp[x], stamp[y]))

    for a, b in edges:
        push(a, b)
    while len(faces) > target and heap:
        _, a, b, sa, sb = heapq.heappop(heap)
        if stamp.get(a) != sa or stamp.get(b) != sb:
            continue
        gone = at[a] & at[b]
        move = at[a] - gone
        if not gone:
            continue
        na = {w[vp[c]] for i in at[a] for c in faces[i]} - {a}
        nb = {w[vp[c]] for i in at[b] for c in faces[i]} - {b}
        if len(na & nb) > len(gone):    # would fold the surface onto itself
            continue
        to = {}
        for i in gone:                  # the corner of b on the same side of a seam
            ca = [c for c in faces[i] if w[vp[c]] == a][0]
            to[ca] = [c for c in faces[i] if w[vp[c]] == b][0]
        cb = {c for i in at[b] for c in faces[i] if w[vp[c]] == b}
        ok, new = True, {}
        for i in move:
            f = faces[i]
            g = []
            for c in f:
                if w[vp[c]] == a:
                    if c not in to:
                        to[c] = min(cb, key=lambda k: (uv[k][0] - uv[c][0]) ** 2 + (uv[k][1] - uv[c][1]) ** 2)
                    c = to[c]
                g.append(c)
            n, o = plane(g), plane(f)
            if n[3] <= 0 or (o[3] > 0 and n[0] * o[0] + n[1] * o[1] + n[2] * o[2] < 0.2):
                ok = False              # a face would turn over
                break
            new[i] = g
        if not ok:
            continue
        for i in gone:
            for c in faces.pop(i):
                at[w[vp[c]]].discard(i)
        faces.update(new)
        at[b] |= move
        del at[a], stamp[a]
        Q[b] = [x + y for x, y in zip(Q[a], Q[b])]
        stamp[b] += 1
        for p in {w[vp[c]] for i in at[b] for c in faces[i]} - {b}:
            push(p, b)
    if not faces:
        return None
    r = Parts.__new__(Parts)
    r.name, r.flags, r.material = m.name, m.flags, m.material
    vs = sorted({c for f in faces.values() for c in f})
    ps = sorted({vp[c] for c in vs})
    pi, vi = {p: i for i, p in enumerate(ps)}, {c: i for i, c in enumerate(vs)}
    r.pos = [m.pos[p] for p in ps]
    r.bones = []
    for b, l in m.bones:
        k = [U.pack(pi[U.unpack_from(x)[0]]) + x[4:] for x in l if U.unpack_from(x)[0] in pi]
        if k:
            r.bones.append((b, k))
    r.frames = [(t, [p[i] for i in ps] if p else [], [q[i] for i in vs] if q else []) for t, p, q in m.frames]
    r.vert = [U.pack(pi[vp[c]]) + m.vert[c][4:] for c in vs]
    r.faces = [tuple(vi[c] for c in faces[i]) for i in sorted(faces)]
    return r


KIND = {1: 'horse', 2: 'weapon', 3: 'weapon', 4: 'weapon', 7: 'weapon', 8: 'weapon', 9: 'weapon',
        10: 'weapon', 12: 'head', 13: 'body', 14: 'body', 15: 'body', 16: 'weapon', 17: 'weapon'}


def item_meshes(path):
    """mesh name (lower case) -> kind, from item_kinds1.txt (goods and books are only in the inventory)."""
    out = {}
    with open(path, encoding='latin1') as f:
        for l in f:
            a = l.split()
            if len(a) < 8 or not a[0].startswith('itm_') or not a[3].isdigit():
                continue
            k = int(a[3])
            if len(a) <= 4 + 2 * k or not a[4 + 2 * k].isdigit():
                continue
            kind = KIND.get(int(a[4 + 2 * k]) & 0xff)
            for n in a[4:4 + 2 * k:2] if kind else ():
                n = n.lower()
                out.setdefault(n, kind)
                if n.endswith('_l'):    # gloves: the item names the left one, the game draws both
                    out.setdefault(n[:-1] + 'r', kind)
    return out


def split_name(n):
    """'x.lod1.2' -> ('x', 1, '.2'); 'x.2' -> ('x', 0, '.2')"""
    part, lod = '', 0
    base, dot, t = n.rpartition('.')
    if dot and t.isdigit():
        n, part = base, '.' + t
    base, dot, t = n.rpartition('.')
    if dot and t.lower().startswith('lod') and t[3:].isdigit():
        n, lod = base, int(t[3:])
    return n, lod, part


def new_bytes(b, items, log):
    """The file's bytes with reduced and added meshes, or None when nothing changes."""
    total, lods = {}, set()
    for m in b.meshes:
        n, lod, _ = split_name(m.name.lower())
        if lod:
            lods.add(n)
        else:
            total[n] = total.get(n, 0) + m.faces
    repl, extra = {}, {}
    for i, m in enumerate(b.meshes):
        n, lod, part = split_name(m.name)
        k = n.lower()
        kind = items.get(k)
        if lod or not kind:
            continue
        cap, add = CAP[kind], k not in lods and total[k] > MIN_LOD
        if total[k] <= cap * 1.1 and not add:
            continue
        try:
            p = Parts(b.data, m)
        except (ValueError, struct.error, IndexError):
            log.append((m.name, m.faces, None))
            continue
        base, share = p, m.faces / total[k]
        if total[k] > cap * 1.1:
            r = reduce(p, max(FLOOR, int(cap * share)))
            if r and len(r.faces) < m.faces:
                base = r
                repl[i] = r.build()
        got = [len(base.faces)]
        if add:
            q, extra[i] = base, []
            for j, f in enumerate(RATIO):
                r = reduce(q, max(FLOOR, int(len(base.faces) * f)))
                q = r or q
                extra[i].append(q.build(('%s.lod%d%s' % (n, j + 1, part)).encode('latin1')))
                got.append(len(q.faces))
        log.append((m.name, m.faces, got))
    if not repl and not extra:
        return None
    out, last, k = [], 0, 0
    for sec, hs, rs, end, recs in b.sections:
        if sec != 'mesh':
            continue
        body, cnt = [], 0
        for r in recs:
            body.append(repl.get(k, b.data[r[1]:r[2]]))
            body += extra.get(k, [])
            cnt += 1 + len(extra.get(k, []))
            k += 1
        out += [b.data[last:rs - 4], U.pack(cnt)] + body
        last = end
    out.append(b.data[last:])
    new = b''.join(out)
    nb = brf.BRF(new, b.label + ' (reduced)')      # must read back
    if len(nb.meshes) != len(b.meshes) + sum(map(len, extra.values())):
        raise ValueError('%s: mesh count after reducing' % b.label)
    return new
