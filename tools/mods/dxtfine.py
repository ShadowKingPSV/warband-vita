"""Downscaling of DXT pictures with a careful colour encoder (skies, backdrops, pictures without mips).

make_vtex.py's encoder is the port's own, made to run while the game loads: it rounds the lightest and the
darkest colour of a 4x4 block to 5/6/5 bits and takes the two as they come. In a smooth dark sky every block
gets its own tint of green or violet that way, large squares over the whole screen. Here the two colours are
chosen so that the block's texels, the ones mixed from both included, come out right.
"""
import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'extras', 'scripts'))
import make_vtex as mv      # noqa: E402

E5 = [c * 255 // 31 for c in range(32)]
E6 = [c * 255 // 63 for c in range(64)]
W = (1.0, 0.0, 2 / 3, 1 / 3)            # part of the first colour by index
FLAT = 1.5                              # brightness range of a block that gets one colour
SUM = [[(b >> 0 & 3 == j) + 0 for j in range(4)] for b in range(4)]


def _counts(texels):
    """For an index byte (4 texels): how often each index occurs in the given ones."""
    return [tuple(sum(1 for t in texels if b >> 2 * t & 3 == j) for j in range(4)) for b in range(256)]


ROW, LEFT, RIGHT = _counts(range(4)), _counts((0, 1)), _counts((2, 3))


def _single(e):
    """By value x 4: the two end colours whose 2:1 mix is nearest to it, close to each other."""
    out = []
    for v in range(1021):
        x, best = v / 4, None
        for a in range(len(e)):
            if abs(e[a] - x) > 20:
                continue
            for b in range(max(0, a - 2), min(len(e), a + 3)):
                d = (abs((2 * e[a] + e[b]) / 3 - x) + 0.02 * abs(a - b), a, b)
                if best is None or d < best:
                    best = d
        out.append(best[1:])
    return out


S5, S6 = _single(E5), _single(E6)


def _pal(c0, c1):
    a = (E5[c0[0]], E6[c0[1]], E5[c0[2]])
    b = (E5[c1[0]], E6[c1[1]], E5[c1[2]])
    return (a, b, tuple((2 * x + y) // 3 for x, y in zip(a, b)), tuple((x + 2 * y) // 3 for x, y in zip(a, b)))


def _nearest(px, pal):
    """(squared error, indices) of the texels with this palette"""
    err, idx = 0.0, []
    (r0, g0, b0), (r1, g1, b1), (r2, g2, b2), (r3, g3, b3) = pal
    for r, g, b in px:
        d0 = (r - r0) * (r - r0) + (g - g0) * (g - g0) + (b - b0) * (b - b0)
        d1 = (r - r1) * (r - r1) + (g - g1) * (g - g1) + (b - b1) * (b - b1)
        d2 = (r - r2) * (r - r2) + (g - g2) * (g - g2) + (b - b2) * (b - b2)
        d3 = (r - r3) * (r - r3) + (g - g3) * (g - g3) + (b - b3) * (b - b3)
        d, i = d0, 0
        if d1 < d:
            d, i = d1, 1
        if d2 < d:
            d, i = d2, 2
        if d3 < d:
            d, i = d3, 3
        err += d
        idx.append(i)
    return err, idx


def _fit(px, idx):
    """The two end colours (5/6/5 bits) with the least squared error for these indices, or None."""
    aa = ab = bb = 0.0
    ax, bx = [0.0] * 3, [0.0] * 3
    for p, i in zip(px, idx):
        w = W[i]
        v = 1 - w
        aa += w * w
        ab += w * v
        bb += v * v
        for k in 0, 1, 2:
            ax[k] += w * p[k]
            bx[k] += v * p[k]
    det = aa * bb - ab * ab
    if det < 1e-6:
        return None
    c0, c1 = [], []
    for k, e in enumerate((E5, E6, E5)):
        n = len(e) - 1
        a = (ax[k] * bb - bx[k] * ab) / det
        b = (bx[k] * aa - ax[k] * ab) / det
        i, j = int(a * n / 255), int(b * n / 255)
        best = None
        for p in range(max(0, min(i - 1, n)), max(0, min(i + 2, n)) + 1):
            for q in range(max(0, min(j - 1, n)), max(0, min(j + 2, n)) + 1):
                x, y = e[p], e[q]
                d = aa * x * x + 2 * ab * x * y + bb * y * y - 2 * ax[k] * x - 2 * bx[k] * y
                if best is None or d < best[0]:
                    best = (d, p, q)
        c0.append(best[1])
        c1.append(best[2])
    return c0, c1


def colour(px, dxt1):
    """The 8 colour bytes of 16 texels (r, g, b as numbers 0-255)."""
    m = [sum(p[k] for p in px) / 16 for k in (0, 1, 2)]
    pick = [(S5, S6, S5)[k][min(1020, max(0, int(m[k] * 4 + .5)))] for k in (0, 1, 2)]
    c0, c1 = [p[0] for p in pick], [p[1] for p in pick]
    pal = _pal(c0, c1)
    q = pal[2]
    best = (sum((p[0] - q[0]) ** 2 + (p[1] - q[1]) ** 2 + (p[2] - q[2]) ** 2 for p in px), c0, c1, [2] * 16)
    lum = [p[0] + 2 * p[1] + p[2] for p in px]
    if max(lum) - min(lum) > 4 * FLAT or best[0] > 16 * FLAT * FLAT:
        # the line through the texels: the direction the colours vary most in
        d = [(p[0] - m[0], p[1] - m[1], p[2] - m[2]) for p in px]
        rr = sum(x * x for x, _, _ in d)
        gg = sum(y * y for _, y, _ in d)
        zz = sum(z * z for _, _, z in d)
        rg = sum(x * y for x, y, _ in d)
        rz = sum(x * z for x, _, z in d)
        gz = sum(y * z for _, y, z in d)
        a = max((rr, rg, rz), (rg, gg, gz), (rz, gz, zz), key=lambda v: v[0] ** 2 + v[1] ** 2 + v[2] ** 2)
        for _ in range(4):
            a = (rr * a[0] + rg * a[1] + rz * a[2], rg * a[0] + gg * a[1] + gz * a[2], rz * a[0] + gz * a[1] + zz * a[2])
            s = max(abs(a[0]), abs(a[1]), abs(a[2]))
            if s < 1e-9:
                break
            a = (a[0] / s, a[1] / s, a[2] / s)
        t = [x * a[0] + y * a[1] + z * a[2] for x, y, z in d]
        lo, hi = min(t), max(t)
        if hi - lo > 1e-6:
            idx = [(1, 3, 2, 0)[int((x - lo) / (hi - lo) * 3 + .5)] for x in t]
            for _ in range(3):
                f = _fit(px, idx)
                if not f:
                    break
                e, n = _nearest(px, _pal(*f))
                if e < best[0]:
                    best = (e, f[0], f[1], n)
                if n == idx:
                    break
                idx = n
    _, c0, c1, idx = best
    a = c0[0] << 11 | c0[1] << 5 | c0[2]
    b = c1[0] << 11 | c1[1] << 5 | c1[2]
    if dxt1 and a < b:                          # a > b: four colours; equal: every texel is the first colour
        a, b, idx = b, a, [i ^ 1 for i in idx]
    if a == b:
        idx = [0] * 16
    return struct.pack('<HHI', a, b, sum(i << 2 * k for k, i in enumerate(idx)))


def _opaque_sums(src, w, h, f):
    """Sums of the texels f x f of a DXT1 picture without transparent ones: rows of [r, g, b], or None."""
    bw = w // 4
    ow, oh = w // f, h // f
    out = [[None] * ow for _ in range(oh)]
    pals = {}
    un = struct.Struct('<I4B').unpack_from
    for by in range(h // 4):
        for bx in range(bw):
            c, i0, i1, i2, i3 = un(src, (by * bw + bx) * 8)
            p = pals.get(c)
            if p is None:
                p = pals[c] = [tuple(x) for x in mv.decode_block(struct.pack('<IBBBB', c, 0xE4, 0, 0, 0), mv.FMT_DXT1_RGBA)[:4]]
            if not p[3][3] and any(ROW[i][3] for i in (i0, i1, i2, i3)):
                return None
            if f == 2:
                quads = ((0, 0, LEFT[i0], LEFT[i1]), (0, 1, RIGHT[i0], RIGHT[i1]),
                         (1, 0, LEFT[i2], LEFT[i3]), (1, 1, RIGHT[i2], RIGHT[i3]))
                for y, x, u, v in quads:
                    n = [a + b for a, b in zip(u, v)]
                    out[by * 2 + y][bx * 2 + x] = [sum(n[j] * p[j][k] for j in (0, 1, 2, 3)) for k in (0, 1, 2)]
                continue
            n0 = ROW[i0][0] + ROW[i1][0] + ROW[i2][0] + ROW[i3][0]
            n1 = ROW[i0][1] + ROW[i1][1] + ROW[i2][1] + ROW[i3][1]
            n2 = ROW[i0][2] + ROW[i1][2] + ROW[i2][2] + ROW[i3][2]
            n3 = 16 - n0 - n1 - n2
            row, x = out[by * 4 // f], bx * 4 // f
            a = row[x]
            if a is None:
                a = row[x] = [0, 0, 0]
            for k in (0, 1, 2):
                a[k] += n0 * p[0][k] + n1 * p[1][k] + n2 * p[2][k] + n3 * p[3][k]
    return out


def downscale(fmt, src, w, h, steps):
    """The level halved `steps` times (box filter): (bytes, width, height), or None when it cannot be done here."""
    f = 1 << steps
    nw, nh = w // f, h // f
    if steps < 1 or w & 3 or h & 3 or w % f or h % f or nw & 3 or nh & 3:
        return None
    if fmt == mv.FMT_DXT1_RGBA:
        rows = _opaque_sums(src, w, h, f)
        if rows is None:
            return None
        n = f * f
        out = bytearray()
        for y in range(0, nh, 4):
            for x in range(0, nw, 4):
                out += colour([(p[0] / n, p[1] / n, p[2] / n) for r in rows[y:y + 4] for p in r[x:x + 4]], True)
        return bytes(out), nw, nh
    out, bw = bytearray(), w // 4               # DXT3 and DXT5: the alpha part as make_vtex.py makes it
    n = f * f
    for by in range(nh // 4):
        for bx in range(nw // 4):
            acc = [[0, 0, 0, 0] for _ in range(16)]
            for sy in range(f):
                for sx in range(f):
                    o = ((by * f + sy) * bw + bx * f + sx) * 16
                    for i, p in enumerate(mv.decode_block(src[o:o + 16], fmt)):
                        a = acc[(sy * 4 + (i >> 2)) // f * 4 + (sx * 4 + (i & 3)) // f]
                        a[0] += p[0]
                        a[1] += p[1]
                        a[2] += p[2]
                        a[3] += p[3]
            out += mv.encode_block([[0, 0, 0, (a[3] + n // 2) // n] for a in acc], fmt)[:8]
            out += colour([(a[0] / n, a[1] / n, a[2] / n) for a in acc], False)
    return bytes(out), nw, nh
