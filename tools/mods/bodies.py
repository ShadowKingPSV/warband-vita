"""Lighter collision bodies for a mod's rocks and trees. Some PC mods use the visible model itself as the
collision body (a pebble of 557 faces, placed 71 times in one village). Every face costs about 700 bytes
per placed object, so plant bodies above CAP faces are reduced to it with the edge collapse of decimate.py:
the points that stay are the author's. The Android game's own bodies are no replacement: the mod's rock of
the same name can be another, larger model."""
import collections
import os
import re
import struct

import brf
import decimate
import props

CAP = 100
REACH = 3.0             # metres above the ground where a player or a horse meets the body
DRIFT = 1.2             # metres a plant's surface may move there; otherwise fewer faces go
TIGHT = 0.15            # the same for scene props
WEIGHT = 2000           # faces one scene must place of a game body before the module gets its own copy
STEPS = (0.12, 0.2, 0.3, 0.45, 0.65)    # share of a prop's faces tried, in this order
U = struct.Struct('<I')


def _str(d, p):
    n = U.unpack_from(d, p)[0]
    return d[p + 4:p + 4 + n], p + 4 + n


def _dist2(p, t):
    """Squared distance of a point to a triangle (Ericson, Real-Time Collision Detection 5.1.5)."""
    (ax, ay, az), (bx, by, bz), (cx, cy, cz) = t
    ux, uy, uz, vx, vy, vz = bx - ax, by - ay, bz - az, cx - ax, cy - ay, cz - az
    wx, wy, wz = p[0] - ax, p[1] - ay, p[2] - az
    d1, d2 = ux * wx + uy * wy + uz * wz, vx * wx + vy * wy + vz * wz
    uu, uv, vv = ux * ux + uy * uy + uz * uz, ux * vx + uy * vy + uz * vz, vx * vx + vy * vy + vz * vz
    d3, d4, d5, d6 = d1 - uu, d2 - uv, d1 - uv, d2 - vv
    va, vb, vc = d3 * d6 - d5 * d4, d5 * d2 - d1 * d6, d1 * d4 - d3 * d2
    if d1 <= 0 and d2 <= 0:
        g, h = 0., 0.
    elif d3 >= 0 and d4 <= d3:
        g, h = 1., 0.
    elif vc <= 0 and d1 >= 0 and d3 <= 0:
        g, h = d1 / (d1 - d3) if d1 != d3 else 0., 0.
    elif d6 >= 0 and d5 <= d6:
        g, h = 0., 1.
    elif vb <= 0 and d2 >= 0 and d6 <= 0:
        g, h = 0., d2 / (d2 - d6) if d2 != d6 else 0.
    elif va <= 0 and d4 >= d3 and d5 >= d6:
        k = (d4 - d3) + (d5 - d6)
        h = (d4 - d3) / k if k else 0.
        g = 1 - h
    else:
        k = va + vb + vc
        g, h = (vb / k, vc / k) if k else (0., 0.)
    x, y, z = wx - g * ux - h * vx, wy - g * uy - h * vy, wz - g * uz - h * vz
    return x * x + y * y + z * z


def _samples(tris, step):
    """Points on the triangles about step metres apart."""
    for a, b, c in tris:
        side = max(sum((p[k] - q[k]) ** 2 for k in range(3)) for p, q in ((a, b), (b, c), (c, a))) ** .5
        n = max(1, min(12, int(side / step) + 1))
        for i in range(n + 1):
            for j in range(n + 1 - i):
                u, v = i / n, j / n
                yield tuple(a[k] + (b[k] - a[k]) * u + (c[k] - a[k]) * v for k in range(3))


def _within(points, tris, limit, most=400):
    """True if every sampled point lies within limit metres of the triangles."""
    points = list(points)
    for x in points[::max(1, len(points) // most)]:
        if not any(_dist2(x, t) <= limit * limit for t in tris):
            return False
    return True


def _drop_parts(where, polys):
    """Leaves out separate parts (a beam on a wall) that lie within TIGHT of what stays, small ones first."""
    at, top = {}, list(range(len(polys)))

    def find(i):
        while top[i] != i:
            top[i] = top[top[i]]
            i = top[i]
        return i
    for i, (_, f) in enumerate(polys):
        for c in f:
            k = tuple(round(x, 3) for x in where[c])
            top[find(i)] = find(at.setdefault(k, i))
    parts = collections.defaultdict(list)
    for i in range(len(polys)):
        parts[find(i)].append(i)
    fan = [[tuple(where[c] for c in (f[0], f[j], f[j + 1])) for j in range(1, len(f) - 1)] for _, f in polys]

    def size(l):
        q = [where[c] for i in l for c in polys[i][1]]
        return sum((max(x[k] for x in q) - min(x[k] for x in q)) ** 2 for k in range(3))
    keep = set(range(len(polys)))
    for l in sorted(parts.values(), key=size)[:-1]:
        rest = [t for i in keep.difference(l) for t in fan[i]]
        if _within(_samples([t for i in l for t in fan[i]], 0.3), rest, TIGHT, 60):
            keep.difference_update(l)
    return [polys[i] for i in sorted(keep)]


def _quads(faces, where):
    """Pairs of triangles in one plane become one four-cornered face."""
    def normal(f):
        a, b, c = (where[i] for i in f[:3])
        u, v = [b[k] - a[k] for k in range(3)], [c[k] - a[k] for k in range(3)]
        n = (u[1] * v[2] - u[2] * v[1], u[2] * v[0] - u[0] * v[2], u[0] * v[1] - u[1] * v[0])
        l = sum(x * x for x in n) ** .5 or 1.
        return tuple(x / l for x in n)
    edge, used, out = {}, set(), []
    for i, f in enumerate(faces):
        for j in range(3):
            edge[f[j], f[(j + 1) % 3]] = i
    for i, f in enumerate(faces):
        if i in used:
            continue
        used.add(i)
        g = f
        for j in range(3):
            a, b, c = f[j], f[(j + 1) % 3], f[(j + 2) % 3]
            k = edge.get((b, a))
            if k is None or k in used:
                continue
            d = [x for x in faces[k] if x not in (a, b)]
            n = normal(f)
            if len(d) != 1 or sum(x * y for x, y in zip(n, normal(faces[k]))) < 0.9998:
                continue
            q = (a, d[0], b, c)
            if all(sum(x * y for x, y in zip(n, normal((q[m], q[(m + 1) % 4], q[(m + 2) % 4])))) > 0.99
                   for m in range(4)):
                used.add(k)
                g = q
                break
        out.append(g)
    return out


def _write(name, kind, pts, polys):
    """polys: [(8 byte head, corners)]. Points nobody uses are left out."""
    use = sorted({c for _, f in polys for c in f})
    to = {c: i for i, c in enumerate(use)}
    a = [U.pack(len(name)), name, U.pack(len(kind)), kind, U.pack(len(use))] + [pts[c] for c in use]
    return b''.join(a + [U.pack(len(polys))] + [
        h + struct.pack('<%dI' % (len(f) + 1), len(f), *(to[c] for c in f)) for h, f in polys])


def shrink(raw, plant):
    """The body record with fewer faces, or None. Only a plain manifold is taken. A plant may change by
    DRIFT up to REACH above the ground; a prop by TIGHT anywhere and in both directions, so that doorways
    stay open and floors stay where they are."""
    name, p = _str(raw, 0)
    kind, p = _str(raw, p)
    if kind != b'manifold':
        return None
    n = U.unpack_from(raw, p)[0]
    pts = [raw[p + 4 + 12 * i:p + 16 + 12 * i] for i in range(n)]
    p += 4 + 12 * n
    count = U.unpack_from(raw, p)[0]
    p += 4
    polys = []
    for _ in range(count):
        head = raw[p:p + 8]
        k = U.unpack_from(raw, p + 8)[0]
        v = struct.unpack_from('<%dI' % k, raw, p + 12)
        p += 12 + 4 * k
        polys.append((head, v))
    if p != len(raw):
        return None
    where = [struct.unpack('<3f', q) for q in pts]
    best = None
    if not plant:
        polys = _drop_parts(where, polys)
        if len(polys) <= count * 0.9:
            best = _write(name, kind, pts, polys)
    tris = [(v[0], v[i], v[i + 1]) for _, v in polys for i in range(1, len(v) - 1)]
    m = decimate.Parts.__new__(decimate.Parts)
    m.name, m.flags, m.material, m.bones, m.frames = b'', 0, b'', [], []
    m.pos, m.faces = pts, tris
    m.vert = [U.pack(i) + bytes(24) for i in range(n)]
    old = [tuple(where[c] for c in f) for f in tris]
    if plant:
        probe = [x for x in _samples(old, 0.5) if -0.5 <= x[2] <= REACH]
    else:
        probe = list(_samples(old, 0.3))
    for want in (CAP, CAP * 3 // 2, CAP * 2) if plant else [max(12, int(count * k)) for k in STEPS]:
        r = decimate.reduce(m, want)
        if not r:
            break
        index = [U.unpack_from(v)[0] for v in r.vert]
        now = [struct.unpack('<3f', q) for q in r.pos]
        faces = [tuple(index[c] for c in f) for f in r.faces]
        quads = _quads(faces, now)
        if len(quads) > len(polys) * 0.9:
            break
        new = [tuple(now[c] for c in f) for f in faces]
        if _within(probe, new, DRIFT if plant else TIGHT) and (plant or _within(_samples(new, 0.3), old, TIGHT)):
            head = collections.Counter(h for h, _ in polys).most_common(1)[0][0]
            return _write(name, kind, r.pos, [(head, f) for f in quads])
    return best


def plant_bodies(module):
    names = set()
    path = os.path.join(module, 'Data', 'flora_kinds.txt')
    if os.path.exists(path):
        with open(path, encoding='latin1') as f:
            names = {a[1].lower() for a in (l.split() for l in f if l[:1] in ' \t') if len(a) >= 2}
    return names - {'0'}


def prop_bodies(module):
    """scene prop -> its collision body."""
    with open(os.path.join(module, 'scene_props.txt'), encoding='latin1') as f:
        return {a[0].lower(): a[4].lower() for a in (l.split() for l in f if l.startswith('spr_')) if len(a) >= 5}


def used(module, bodies_of):
    """body -> the most times one scene places it."""
    most = collections.Counter()
    folder = os.path.join(module, 'SceneObj')
    for f in sorted(os.listdir(folder)) if os.path.isdir(folder) else ():
        if not f.lower().endswith('.sco'):
            continue
        n = collections.Counter()
        try:
            for _, x in props.sco_objects(os.path.join(folder, f)):
                n[bodies_of.get(x.lower(), '')] += 1
        except (struct.error, ValueError, IndexError):
            continue
        for k, v in n.items():
            most[k] = max(most[k], v)
    return most


def run(module, brfs):
    """Rewrites the module's own files. A game file with bodies that weigh in this module's scenes gets a copy
    with simpler ones in the module's Resource folder. Returns [(name, faces before, faces after)]."""
    plants, things, done = plant_bodies(module), prop_bodies(module), []
    most = used(module, things)
    names = set(things.values()) - {'0'}
    root = os.path.abspath(module) + os.sep
    seen, moved = set(), []
    for b in brfs:
        path = os.path.abspath(str(b.label))
        own = path.startswith(root)
        out, last, mine = [], 0, []
        for sec, _, _, _, recs in b.sections:
            for name, s, e in recs if sec == 'body' else ():
                old, k = b.bodies[name], name.lower()
                if k in seen or old <= CAP * 1.2 or k not in plants and k not in names:
                    continue
                seen.add(k)
                if not own and (k in plants or old * most[k] < WEIGHT):
                    continue
                new = shrink(b.data[s:e], k in plants)
                if new:
                    out += [b.data[last:s], new]
                    last = e
                    mine.append((name, old))
        if out:
            data = b''.join(out + [b.data[last:]])
            back = brf.BRF(data, path)
            if list(back.bodies) != list(b.bodies) or len(back.meshes) != len(b.meshes):
                raise brf.BRFError('%s: records lost' % path)
            done += [(n, o, back.bodies[n]) for n, o in mine]
            if own:
                os.remove(path)             # may be a hard link
            else:
                path = os.path.join(module, 'Resource', os.path.basename(path))
                if os.path.exists(path):
                    continue
                moved.append(os.path.splitext(os.path.basename(path))[0].lower())
            with open(path, 'wb') as f:
                f.write(data)
    if moved:
        ini = os.path.join(module, 'module.ini')
        with open(ini, encoding='latin1', newline='') as f:
            text = f.read()
        for n in moved:
            text, k = re.subn(r'(?im)^([ \t]*)load_resource([ \t]*=[ \t]*%s[ \t]*\r?$)' % re.escape(n),
                              r'\1load_mod_resource\2', text)
            if k != 1:
                raise ValueError('module.ini: load_resource = %s found %d times' % (n, k))
        os.remove(ini)
        with open(ini, 'w', encoding='latin1', newline='') as f:
            f.write(text)
    return done
