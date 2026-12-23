"""BRF reader for the mod tools (Warband resource files, rfver 1).

Reads every section the game's BRF files use (mesh, material, shader, texture, body,
skeleton, skeleton_anim) and keeps, per record, its name, byte range and the few
numbers the tools need (mesh vertex and face counts, texture flags, material
textures). Records are not decoded further; payloads are skipped in place, so a
record's bytes can be copied out unchanged (meshtrim.py).
"""
import struct

UINT = struct.Struct('<I')


class BRFError(ValueError):
    pass


class Mesh:
    __slots__ = ('name', 'start', 'end', 'flags', 'material', 'positions', 'vertices', 'faces', 'frames')

    @property
    def size(self):
        return self.end - self.start


class BRF:
    """Parse a whole file. sections: list of (name, header_start, records_start, end, records)."""

    def __init__(self, data, label=''):
        self.data = data
        self.label = label
        self.pos = 0
        self.old = not data.startswith(b'rfver', 4)
        self.sections = []
        self.meshes = []
        self.textures = []        # (name, flags)
        self.materials = []       # (name, [texture names])
        self.colour, self.maps = set(), set()   # texture names in the diffuse/env and in the bump/spec slots
        self.bodies = {}          # name -> face count
        self.corners = 0          # polygon corners of the body being read
        self.body_corners = {}    # name -> polygon corners
        try:
            self._parse()
        except (struct.error, IndexError, UnicodeDecodeError) as e:
            raise BRFError('%s: %s at %d' % (label, e, self.pos))

    def _skip(self, n):
        self.pos += n
        if self.pos > len(self.data):
            raise BRFError('%s: past the end' % self.label)

    def _u32(self):
        v = UINT.unpack_from(self.data, self.pos)[0]
        self.pos += 4
        return v

    def _str(self):
        n = self._u32()
        if n > 4096:
            raise BRFError('%s: bad string length %d at %d' % (self.label, n, self.pos))
        s = self.pos
        self._skip(n)
        return self.data[s:self.pos].decode('latin1')

    def _array(self, stride):
        n = self._u32()
        self._skip(n * stride)
        return n

    def _mesh(self, m):
        m.flags = self._u32()
        m.material = self._str()
        m.positions = self._array(12)
        for _ in range(self._u32()):           # bone weights
            self._skip(4)
            self._array(8)
        m.frames = self._u32()                 # vertex animation frames
        for _ in range(m.frames):
            self._skip(4)
            self._array(12)
            self._array(12)
        stride = 28                            # position index, colour, normal, uv
        if m.flags & 0x10000:
            stride += 13                       # tangent + sign
        if not m.flags & 0x20000:
            stride += 8                        # second uv
        if self.old:                           # no rfver section (Floris, 1257AD trees): no tangents
            stride = 36
        # Some mod meshes (Nordlar: vertex-animated armours with flags 0x30000) store a
        # different vertex layout than their flags say. The stride is accepted when what
        # follows the face array is a string (next record name or section name); else the
        # other layouts are tried. Same check for every mesh, so a wrong guess cannot pass
        # silently into the next record.
        at = self.pos
        # Second round: a next name with bytes above ASCII (1257AD has Chinese ones), every index checked.
        order = [stride] + [x for x in (36, 28, 41, 49) if x != stride]
        for s, wide in [(x, False) for x in order] + [(x, True) for x in order]:
            self.pos = at
            nv = self._u32()
            p = self.pos + nv * s
            if p + 4 > len(self.data):
                continue
            nf = UINT.unpack_from(self.data, p)[0]
            q = p + 4 + nf * 12
            if self._string_at(q, wide) and self._fits(self.pos, nv, s, m.positions, p + 4, nf, wide):
                m.vertices, m.faces, self.pos = nv, nf, q
                return
        raise BRFError('%s: mesh %s: no vertex layout fits' % (self.label, m.name))

    def _fits(self, vp, nv, s, positions, fp, nf, every=False):
        """Position indices of the vertices and vertex indices of the faces are in range (all of a
        small mesh or with every, about 64 samples of a big one)."""
        u = UINT.unpack_from
        return (all(u(self.data, vp + i * s)[0] < positions for i in range(0, nv, 1 if every else max(1, nv // 64))) and
                all(u(self.data, fp + i * 4)[0] < nv for i in range(0, nf * 3, 1 if every else max(1, nf * 3 // 64))))

    def _string_at(self, q, wide=False):
        d = self.data
        if q + 4 > len(d):
            return False
        if d.startswith(b'\xff\xff\xff\xff', q):
            q += 4
            if q + 4 > len(d):
                return False
        n = UINT.unpack_from(d, q)[0]
        return 0 < n < 256 and q + 4 + n <= len(d) and all(32 <= c < 127 or wide and c > 127 for c in d[q + 4:q + 4 + n])

    def _body(self):
        kind = self._str()
        faces = 0
        if kind == 'composite':
            for _ in range(self._u32()):
                faces += self._body()
        elif kind == 'manifold':
            self._array(12)
            n = self._u32()
            faces += n
            for _ in range(n):
                self._skip(8)
                self.corners += self._array(4)
        elif kind == 'face':
            self.corners += self._array(12)
            faces += 1
            self._skip(4)
        elif kind == 'sphere':
            self._skip(20)
        elif kind == 'capsule':
            self._skip(32)
        else:
            raise BRFError('%s: unknown body part %r' % (self.label, kind[:40]))
        return faces

    def _parse(self):
        d = self.data
        while True:
            hs = self.pos
            if d.startswith(b'\xff\xff\xff\xff', self.pos):
                self._skip(4)
            sec = self._str().strip()
            if sec == 'end':
                if self.pos != len(d):
                    raise BRFError('%s: data after end' % self.label)
                self.sections.append((sec, hs, self.pos, self.pos, []))
                return
            n = self._u32()
            if sec == 'rfver':
                if n != 1:
                    raise BRFError('%s: rfver %d' % (self.label, n))
                self.sections.append((sec, hs, self.pos, self.pos, []))
                continue
            rs = self.pos
            recs = []
            for _ in range(n):
                start = self.pos
                name = self._str()
                if sec == 'mesh':
                    m = Mesh()
                    m.name, m.start = name, start
                    self._mesh(m)
                    m.end = self.pos
                    self.meshes.append(m)
                elif sec == 'texture':
                    self.textures.append((name, self._u32()))
                elif sec == 'material':
                    self._skip(4)
                    tex = [self._str() for _ in range(6)]
                    self._skip(16)
                    # shader, diffuse, diffuse2, bump, env, spec
                    self.materials.append((name, [t for t in tex[1:] if t and t.lower() != 'none']))
                    self.colour |= {tex[i].lower().removesuffix('.dds') + '.dds' for i in (1, 2, 4)}
                    self.maps |= {tex[i].lower().removesuffix('.dds') + '.dds' for i in (3, 5)}
                elif sec == 'shader':
                    # only core_shaders.brf has them (loaded by the engine, not module.ini)
                    raise BRFError('%s: shader section not read' % self.label)
                elif sec == 'body':
                    self.corners = 0
                    self.bodies[name] = self._body()
                    self.body_corners[name] = self.corners
                elif sec == 'skeleton':
                    for _ in range(self._u32()):
                        self._skip(4)
                        self._str()
                        self._skip(52)
                elif sec == 'skeleton_anim':
                    for _ in range(self._u32()):
                        self._array(20)
                    self._array(16)
                else:
                    raise BRFError('%s: unknown section %r' % (self.label, sec[:40]))
                recs.append((name, start, self.pos))
            self.sections.append((sec, hs, rs, self.pos, recs))


def read(path):
    with open(path, 'rb') as f:
        return BRF(f.read(), path)
