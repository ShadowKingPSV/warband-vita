"""Distance models for a mod's trees, bushes and rocks (Data/flora_kinds.txt), on the prepared copy.

Terrain_generator::build_flora_meshes_for_set merges the last distance model of every plant into
big meshes. A plant without distance models goes into them whole (72 bytes a corner in RAM, and all of
it is drawn at any distance). Android's own plants have about 60 corners; 1257 AD has trees of 1000 to
1900, and a village with 66 of its snowy pines was 11 MB.

 - misnamed models: rglResource_manager::get_meta_mesh_lods takes "<name>.lod<1-4>[.<part>]" as a
   distance model and everything else that starts with "<name>." as a part of the full one. 1257 AD
   has "snowy_pine_2.1.lod2": full, middle and far model were drawn on top of each other. Taken out.
   Some trees have a trunk with right names and leaves with wrong ones ("tree_20_b.lod2" and
   "tree_20_b.1.lod2"): without the leaves only a bare trunk is left far away. The leaves get the right
   name; or, for a plant whose last model has more than FAR_MAX corners, all of its distance models are made new.
 - plants above MIN corners without distance models get .lod1, .lod2 and .lod3. Leaves are small
   separate cards: a part of them is kept, spread evenly, and enlarged to cover the same area
   (.lod2 and .lod3: one quad a card). Trunks and rocks go through decimate.reduce().
   A leaf is often two cards, front and back: they are kept or dropped together.
   The far batch is lit by the normal (vs_flora_billboards), the near plants are not (vs_flora): .lod3's
   leaves get normals that point up and away from the trunk, or half of them were nearly black.
"""
import math
import os
import re
import struct

import brf
import decimate

U = struct.Struct('<I')
MIS = re.compile(r'^(.+)\.(\d+)\.lod([1-9])$', re.I)
MIN = 150               # corners of the whole plant
FAR_MAX = 400           # corners of a plant's last distance model, when some of it has a wrong name
CARD = 14               # faces of a leaf card at most
# (part of the leaf cards kept, leaf corners at most, quads, part of the trunk's faces kept, faces at most)
LEVEL = ((0.60, 420, False, 0.60, 160), (0.45, 260, True, 0.30, 60), (0.25, 124, True, 0.12, 24))
GROW = 2.2
ROUND, PAST = 1.15, 1.1
POLES = 12                  # trunks kept as poles in a far model
CUTS = 16                   # places where a trunk is measured


def names(flora_kinds):
    """Mesh names (lower case) of flora_kinds.txt, lines " <mesh> <body or 0>"."""
    out = set()
    with open(flora_kinds, encoding='latin1') as f:
        for l in f:
            c = l.split()
            if l[:1] == ' ' and len(c) == 2 and c[0] != '0' and (c[1] == '0' or c[1].lower().startswith('bo_')):
                out.add(c[0].lower())
    return out


def _area(p, f):
    a, b, c = (p[i] for i in f)
    r = [b[i] - a[i] for i in range(3)]
    s = [c[i] - a[i] for i in range(3)]
    n = (r[1] * s[2] - r[2] * s[1], r[2] * s[0] - r[0] * s[2], r[0] * s[1] - r[1] * s[0])
    return (n[0] ** 2 + n[1] ** 2 + n[2] ** 2) ** .5 / 2, n


class Card:
    __slots__ = ('faces', 'area', 'mid', 'size', 'n', 'back')      # back: the same leaf seen from behind


def cards(m):
    """The faces of a mesh as connected pieces."""
    pos = [struct.unpack('<3f', p) for p in m.pos]
    at = [pos[U.unpack_from(v)[0]] for v in m.vert]     # by corner
    par = list(range(len(at)))

    def root(a):
        while par[a] != a:
            par[a] = par[par[a]]
            a = par[a]
        return a
    for a, b, c in m.faces:
        par[root(a)] = root(b)
        par[root(b)] = root(c)
    by = {}
    for f in m.faces:
        by.setdefault(root(f[0]), []).append(f)
    out = []
    for fs in by.values():
        k = Card()
        k.faces, k.area, k.n, k.back = fs, 0., [0.] * 3, None
        c = [0.] * 3
        for f in fs:
            a, n = _area(at, f)
            k.area += a
            for i in range(3):
                k.n[i] += n[i]
                c[i] += a * sum(at[j][i] for j in f) / 3
        if k.area <= 1e-12:
            continue
        k.mid = [x / k.area for x in c]
        p = [at[j] for f in fs for j in f]
        k.size = max(max(q[i] for q in p) - min(q[i] for q in p) for i in range(3))
        out.append(k)
    return out, at


def _pairs(ks):
    """Front and back cards put together."""
    out, by = [], {}
    for k in ks:
        c = [round(x / (0.04 * k.size + 1e-6)) for x in k.mid]
        for d in ((x, y, z) for x in (0, -1, 1) for y in (0, -1, 1) for z in (0, -1, 1)):
            o = by.get(tuple(c[i] + d[i] for i in range(3)))
            if o and o.back is None and abs(o.area - k.area) < 0.03 * k.area and \
                    sum(o.n[i] * k.n[i] for i in range(3)) < 0:
                o.back = k
                break
        else:
            by[tuple(c)] = k
            out.append(k)
    return out


def _part(m, verts, pos, faces):
    r = decimate.Parts.__new__(decimate.Parts)
    r.name, r.flags, r.material, r.bones, r.frames = m.name, m.flags, m.material, [], []
    r.pos, r.vert, r.faces = pos, verts, faces
    return r


def _sub(m, faces):
    """The mesh with only these faces."""
    vs = sorted({c for f in faces for c in f})
    ps = sorted({U.unpack_from(m.vert[c])[0] for c in vs})
    pi, vi = {p: i for i, p in enumerate(ps)}, {c: i for i, c in enumerate(vs)}
    return _part(m, [U.pack(pi[U.unpack_from(m.vert[c])[0]]) + m.vert[c][4:] for c in vs], [m.pos[p] for p in ps],
                 [tuple(vi[c] for c in f) for f in faces])


def _join(m, l):
    pos, vert, faces = [], [], []
    for r in l:
        p0, v0 = len(pos), len(vert)
        pos += r.pos
        vert += [U.pack(U.unpack_from(v)[0] + p0) + v[4:] for v in r.vert]
        faces += [tuple(c + v0 for c in f) for f in r.faces]
    return _part(m, vert, pos, faces)


def _morton(p, lo, sz):
    r = 0
    q = [min(1023, int((p[i] - lo[i]) / (sz[i] or 1) * 1023)) for i in range(3)]
    for b in range(9, -1, -1):
        for v in q:
            r = r << 1 | (v >> b & 1)
    return r


def _quad(m, at, k):
    """The card's corners farthest out on the texture, as a quad (or triangle) facing the same way."""
    c = sorted({x for f in k.faces for x in f})
    uv = {x: struct.unpack_from('<2f', m.vert[x], 20) for x in c}
    q = []
    for g in (lambda x: uv[x][0] + uv[x][1], lambda x: uv[x][1] - uv[x][0],
              lambda x: -uv[x][0] - uv[x][1], lambda x: uv[x][0] - uv[x][1]):
        x = min(c, key=g)
        if x not in q:
            q.append(x)
    if len(q) < 3:
        return k.faces, k.area
    fs = [(q[0], q[i], q[i + 1]) for i in range(1, len(q) - 1)]
    a, n = zip(*(_area(at, f) for f in fs))
    if sum(a) < 0.3 * k.area:       # a bent card: its texture corners do not span it
        return k.faces, k.area
    if sum(sum(x[i] for x in n) * k.n[i] for i in range(3)) < 0:
        fs = [(x, z, y) for x, y, z in fs]
    return fs, sum(a)


def _lit(p, axes):
    """The normal of a far leaf corner: up and away from its trunk (as bytes)."""
    ax = min(axes, key=lambda q: (q[0] - p[0]) ** 2 + (q[1] - p[1]) ** 2)
    o = [p[0] - ax[0], p[1] - ax[1]]
    l = (o[0] ** 2 + o[1] ** 2) ** .5 or 1.
    return struct.pack('<3f', *(x / 1.077 for x in (0.4 * o[0] / l, 0.4 * o[1] / l, 1.)))


def thin(m, at, leaves, axes, part, cap, quads, far_lit):
    """part of the leaf cards (at most cap corners), each enlarged to the area of those it stands for.
    It grows from its end farthest from the trunk inwards: the outline of the tree stays."""
    lo = [min(k.mid[i] for k in leaves) for i in range(3)]
    sz = [max(k.mid[i] for k in leaves) - lo[i] for i in range(3)]
    leaves = sorted(leaves, key=lambda k: _morton(k.mid, lo, sz))
    per = sum((4 if quads else len({c for f in k.faces for c in f})) * (2 if k.back and not far_lit else 1)
              for k in leaves) / len(leaves)
    n = max(1, min(len(leaves), int(min(len(leaves) * part, cap / per) + .5)))
    vert, pos, faces = [], [], []
    for g in range(n):
        l = leaves[g * len(leaves) // n:(g + 1) * len(leaves) // n]
        k = max(l, key=lambda x: x.area)
        tot = sum(x.area for x in l)
        fs, a = _quad(m, at, k) if quads else (k.faces, k.area)
        s = min(GROW, (tot / a) ** .5)
        ax = min(axes, key=lambda q: (q[0] - k.mid[0]) ** 2 + (q[1] - k.mid[1]) ** 2)
        tip = max((at[c] for f in fs for c in f), key=lambda q: (q[0] - ax[0]) ** 2 + (q[1] - ax[1]) ** 2)
        far = ((tip[0] - ax[0]) ** 2 + (tip[1] - ax[1]) ** 2) ** .5
        if ((k.mid[0] - ax[0]) ** 2 + (k.mid[1] - ax[1]) ** 2) ** .5 < 0.3 * far:
            tip, s = k.mid, min(s, ROUND)       # goes round the trunk
        else:                                   # up to a little past the trunk
            u = [(tip[i] - ax[i]) / far for i in (0, 1)]
            span = far - min((at[c][0] - ax[0]) * u[0] + (at[c][1] - ax[1]) * u[1] for f in fs for c in f)
            s = max(1., min(s, PAST * far / span))
        sides = [fs]
        if k.back and not far_lit:
            sides.append(_quad(m, at, k.back)[0] if quads else k.back.faces)
        ix = {}
        for f in (f for q in sides for f in q):
            for c in f:
                if c not in ix:
                    ix[c] = len(vert)
                    p = at[c]
                    p = [tip[i] + (p[i] - tip[i]) * s for i in range(3)]
                    v = m.vert[c][4:]
                    if far_lit:
                        v = v[:4] + _lit(p, [ax]) + v[16:]
                    vert.append(U.pack(len(pos)) + v)
                    pos.append(struct.pack('<3f', *p))
            faces.append(tuple(ix[c] for c in f))
            if far_lit:                     # seen from both sides with the same corners
                faces.append((ix[f[0]], ix[f[2]], ix[f[1]]))
    return _part(m, vert, pos, faces)


def _light(m, axes, every):
    """Far normals for the big leaf cards: every piece when the trunk is another mesh, else the flat ones."""
    ks, at = cards(m)
    on = {c for k in ks if every or sum(x * x for x in k.n) ** .5 > 0.5 * sum(
        sum(x * x for x in _area(at, f)[1]) ** .5 for f in k.faces) for f in k.faces for c in f}
    return _part(m, [v[:8] + _lit(at[c], axes) + v[20:] if c in on else v for c, v in enumerate(m.vert)], m.pos, m.faces)


def _cut(tri, uv, ax, h):
    """Where a plane cuts a round piece: (middle, radius, least u, greatest u, v), or None."""
    tot, mid, us, v = 0., [0., 0., 0.], [], 0.
    for f, p in tri:
        q = []
        for a, b in ((0, 1), (1, 2), (2, 0)):
            x, y = p[a][ax] - h, p[b][ax] - h
            if (x < 0) != (y < 0):
                t = x / (x - y)
                q.append(([p[a][i] + t * (p[b][i] - p[a][i]) for i in range(3)],
                          [uv[f[a]][i] + t * (uv[f[b]][i] - uv[f[a]][i]) for i in (0, 1)]))
        if len(q) == 2:
            l = sum((q[0][0][i] - q[1][0][i]) ** 2 for i in range(3)) ** .5
            tot += l
            for i in range(3):
                mid[i] += l * (q[0][0][i] + q[1][0][i]) / 2
            v += l * (q[0][1][1] + q[1][1][1]) / 2
            us += [q[0][1][0], q[1][1][0]]
    if tot < 1e-6:
        return None
    return [x / tot for x in mid], tot / (2 * math.pi), min(us), max(us), v / tot


def _pole(m, at, k, bends):
    """A three-sided pole in place of a long thin round piece (a trunk), or None. It follows the piece with up
    to this many bends: the engine draws the far trunks near by too, where they must stay inside the real ones."""
    cs = sorted({c for f in k.faces for c in f})
    if len(cs) < 6 or k.area > 0.12 * k.size ** 2:      # 2 pi r l: a flat branch card is wider
        return None
    ax = max(range(3), key=lambda i: max(at[c][i] for c in cs) - min(at[c][i] for c in cs))
    lo, hi = min(at[c][ax] for c in cs), max(at[c][ax] for c in cs)
    uv = {c: struct.unpack_from('<2f', m.vert[c], 20) for c in cs}
    tri = [(f, [at[c] for c in f]) for f in k.faces]
    cut = [_cut(tri, uv, ax, lo + (hi - lo) * min(max(i / CUTS, 0.004), 0.985)) for i in range(CUTS + 1)]
    if not cut[0] or not cut[-1]:
        return None
    cut = [c for c in cut if c]
    mean = k.area / (2 * math.pi * k.size)

    def off(a, b):
        """The greatest distance of the piece's middle line from the straight line between two cuts."""
        p, q = cut[a][0], cut[b][0]
        r = (0., a)
        for i in range(a + 1, b):
            t = (cut[i][0][ax] - p[ax]) / ((q[ax] - p[ax]) or 1.)
            r = max(r, (sum((cut[i][0][x] - p[x] - t * (q[x] - p[x])) ** 2 for x in range(3)) ** .5, i))
        return r
    use = [0, len(cut) - 1]
    for _ in range(bends):
        l, i = max(off(a, b) for a, b in zip(use, use[1:]))
        if l < 0.3 * mean:
            break
        use = sorted(use + [i])
    if len(use) == 3:               # one bend: put where it helps most
        use[1] = min(range(1, len(cut) - 1), key=lambda i: max(off(0, i)[0], off(i, use[2])[0]))
    ends = [cut[i] for i in use]
    d = [ends[-1][0][i] - ends[0][0][i] for i in range(3)]
    l = sum(x * x for x in d) ** .5
    d = [x / l for x in d]
    a = [0., 0., 0.]
    a[(ax + 1) % 3] = 1.
    x = sum(a[i] * d[i] for i in range(3))
    a = [a[i] - x * d[i] for i in range(3)]
    l = sum(x * x for x in a) ** .5
    a = [x / l for x in a]
    b = [d[1] * a[2] - d[2] * a[1], d[2] * a[0] - d[0] * a[2], d[0] * a[1] - d[1] * a[0]]
    pos, vert = [], []
    u0, u1 = ends[0][2], ends[0][3]
    for mid, r, _, _, v in ends:
        r = min(max(r, 0.4 * mean), 2 * mean)
        for t in range(3):
            w = t * 2 * math.pi / 3
            n = [a[i] * math.cos(w) + b[i] * math.sin(w) for i in range(3)]
            vert.append(U.pack(len(pos)) + m.vert[cs[0]][4:8] + struct.pack('<5f', *n, u0 + (u1 - u0) * t / 2, v) + m.vert[cs[0]][28:])
            pos.append(struct.pack('<3f', *(mid[i] + r * n[i] for i in range(3))))
    fs = []
    for r in range(0, len(pos) - 3, 3):
        for t in range(3):
            u = (t + 1) % 3
            fs += [(r + t, r + u, r + u + 3), (r + t, r + u + 3, r + t + 3)]

    def out(v, p, faces):
        """Do the faces look the way their corners' normals do?"""
        return sum(sum(_area(p, f)[1][i] * struct.unpack_from('<3f', v[f[0]], 8)[i] for i in range(3)) for f in faces) > 0
    if out(vert, [struct.unpack('<3f', x) for x in pos], fs) != out(m.vert, at, k.faces):
        fs = [(x, z, y) for x, y, z in fs]
    return _part(m, vert, pos, fs)


def _wood(w, t, n, bends):
    """The wood in about t faces. n long pieces: when each would get too few, they become poles."""
    if len(w.faces) <= t:
        return w
    if n < 2 or t >= 10 * n:
        return decimate.reduce(w, t) or w
    ks, at = cards(w)
    big = max(k.size for k in ks)
    poles, rest = [], []
    for k in sorted(ks, key=lambda k: -k.area):
        p = _pole(w, at, k, bends) if k.size > 0.25 * big and len(poles) < POLES else None
        if p:
            poles.append(p)
        elif len(poles) < POLES:
            rest += k.faces
    if not poles:
        return decimate.reduce(w, t) or w
    l = poles
    if rest:
        r = _sub(w, rest)
        q = max(8, t // 3)
        l.append((decimate.reduce(r, q) or r) if len(r.faces) > q else r)
    return _join(w, l)


def trunks_of(m):
    """Middles of the big pieces of a mesh: the trunks, when the leaves are another mesh."""
    ks, _ = cards(m)
    big = max((k.size for k in ks), default=0)
    return [k.mid for k in ks if k.size > 0.5 * big]


def levels(m, trunks=()):
    """The three distance models of one mesh (Parts), or None when it cannot be done."""
    if m.frames or m.bones or len(m.vert[0]) < 28:
        return None
    ks, at = cards(m)
    if not ks:
        return None
    big = max(max(p[i] for p in at) - min(p[i] for p in at) for i in range(3))
    leaves = [k for k in ks if len(k.faces) <= CARD and k.size < 0.45 * big]
    if len(leaves) < 12:
        leaves = []
    ids = {id(k) for k in leaves}
    wood = [f for k in ks if id(k) not in ids for f in k.faces]
    wood = _sub(m, wood) if wood else None
    # the trunks, seen from above (z is up); a plant can be a group of trees
    axes = trunks or [k.mid for k in ks if id(k) not in ids and k.size > 0.2 * big] or \
        [[sum(k.mid[i] * k.area for k in ks) / sum(k.area for k in ks) for i in range(3)]]
    leaves = _pairs(leaves)
    stems = sum(1 for k in ks if id(k) not in ids and k.size > 0.3 * big)
    out, w = [], wood
    for part, cap, quads, wp, wcap in LEVEL:
        l = []
        if wood:
            t = max(8, min(24, 6 * stems), min(wcap, int(len(wood.faces) * wp)))
            w = _wood(wood, t, stems, 2) if stems > 1 else (decimate.reduce(w, t) or w) if len(w.faces) > t else w
            if part == LEVEL[-1][0]:
                w = _light(w, axes, bool(trunks))
            l.append(w)
        if leaves:
            l.append(thin(m, at, leaves, axes, part, cap, quads, part == LEVEL[-1][0]))
        out.append(_join(m, l))
    return out


def new_bytes(b, plants, log):
    """The BRF's bytes with the misnamed models renamed or taken out and the missing ones added, or None."""
    mesh = {m.name.lower() for m in b.meshes}
    drop, name, own, mis, total = set(), {}, {}, {}, {}
    for i, m in enumerate(b.meshes):
        n = m.name.lower()
        g = MIS.match(n)
        if g and '%s.%s' % (g.group(1), g.group(2)) in mesh:
            mis.setdefault(g.group(1), []).append((i, g.group(2), int(g.group(3))))
            continue
        r, lod, _ = decimate.split_name(n)
        if lod:
            own.setdefault(r, {}).setdefault(int(lod), []).append(i)
        else:
            total[r] = total.get(r, 0) + m.vertices
    for r, l in mis.items():
        o = own.get(r, {})
        last = max(o, default=0)
        far = sum(b.meshes[i].vertices for i in o.get(last, [])) + sum(b.meshes[i].vertices for i, _, k in l if k == last)
        if not o or r in plants and far > FAR_MAX:
            drop.update(i for i, _, _ in l)
            drop.update(i for k in o.values() for i in k)
            own.pop(r, None)
            continue
        for i, part, k in l:                    # a level the trunk does not have: leaves alone, not wanted
            t = '%s.lod%d.%s' % (b.meshes[i].name[:len(r)], k, part)
            if k in o and t.lower() not in mesh:
                name[i] = t
            else:
                drop.add(i)
    lods = set(own)
    wood = {m.name.lower(): m for m in b.meshes}       # the plant's first mesh: its trunk
    extra = {}
    for i, m in enumerate(b.meshes):
        r, lod, part = decimate.split_name(m.name)
        k = r.lower()
        if i in drop or i in name or lod or k not in plants or k in lods or total[k] <= MIN:
            continue
        try:
            p = decimate.Parts(b.data, m)
            if part and k in wood:
                l = levels(p, trunks_of(decimate.Parts(b.data, wood[k])))
            else:
                l = levels(p)
        except (ValueError, struct.error, IndexError):
            l = None
        log.append((m.name, m.vertices, [len(x.vert) for x in l] if l else None))
        if l:
            extra[i] = [x.build(('%s.lod%d%s' % (r, j + 1, part)).encode('latin1')) for j, x in enumerate(l)]
    done = {decimate.split_name(b.meshes[i].name.lower())[0] for i in extra}
    fail = {decimate.split_name(n.lower())[0] for n, _, g in log if not g}
    for i in [i for i in extra if decimate.split_name(b.meshes[i].name.lower())[0] in fail]:
        del extra[i]            # all parts of a plant or none: a distance model without its trunk is worse
    if not extra and not drop and not name:
        return None, 0, 0, 0
    out, last, k = [], 0, 0
    for sec, hs, rs, end, recs in b.sections:
        if sec != 'mesh':
            continue
        body, cnt = [], 0
        for r in recs:
            if k not in drop:
                rec = b.data[r[1]:r[2]]
                if k in name:                       # a record starts with its name
                    old = U.unpack_from(rec)[0]
                    if rec[4:4 + old].decode('latin1') != b.meshes[k].name:
                        raise ValueError('%s: a mesh record without its name' % b.label)
                    t = name[k].encode('latin1')
                    rec = U.pack(len(t)) + t + rec[4 + old:]
                body.append(rec)
                body += extra.get(k, [])
                cnt += 1 + len(extra.get(k, []))
            k += 1
        out += [b.data[last:rs - 4], U.pack(cnt)] + body
        last = end
    out.append(b.data[last:])
    new = b''.join(out)
    nb = brf.BRF(new, b.label + ' (plants)')      # must read back
    if len(nb.meshes) != len(b.meshes) - len(drop) + sum(map(len, extra.values())):
        raise ValueError('%s: mesh count after the plants' % b.label)
    if not {n.lower() for n in name.values()} <= {m.name.lower() for m in nb.meshes}:
        raise ValueError('%s: renamed models after the plants' % b.label)
    return new, len(drop), len(name), len(done - fail)


def run(out, flora_kinds, warnings):
    """Every BRF of the module's Resource folder."""
    plants, log, gone, named, made = names(flora_kinds), [], 0, 0, 0
    res = os.path.join(out, 'Resource')
    for n in sorted(os.listdir(res)) if os.path.isdir(res) else ():
        if not n.lower().endswith('.brf'):
            continue
        try:
            new, d, t, a = new_bytes(brf.read(os.path.join(res, n)), plants, log)
        except (brf.BRFError, ValueError) as e:
            warnings.append('plants of %s left as they are: %s' % (n, e))
            continue
        if new:
            tmp = os.path.join(res, n + '.tmp')
            with open(tmp, 'wb') as f:
                f.write(new)
            os.replace(tmp, os.path.join(res, n))
            gone, named, made = gone + d, named + t, made + a
    if gone:
        warnings.append('%d plant distance models with a name the engine draws with the full one taken out' % gone)
    if named:
        warnings.append('%d such models given the right name (their trunks had it)' % named)
    if made:
        big = sorted((x for x in log if x[2]), key=lambda x: -x[1])[:5]
        warnings.append('%d plants given distance models (%s)' % (
            made, ', '.join('%s %d -> %s' % (n, v, '/'.join(map(str, g))) for n, v, g in big)))
    return gone, made, log
