"""Reads the official game's records, models, materials and textures.

Every file is read in memory. Nothing is written next to the game or unpacked.
The formats are read field by field, with no code or tables from other tools.
"""

import io
import os
import re
import struct
import zlib
from functools import lru_cache

import numpy as np


def normalize(path, root=''):
    """A Data-relative path, lowercase with forward slashes."""
    p = re.sub('/+', '/', path.replace('\\', '/').lower()).lstrip('/')
    i = p.find('data/')
    if i == 0 or (i > 0 and p[i - 1] == '/'):
        p = p[i + 5:]
    if root and not p.startswith(root):
        j = p.find('/' + root)
        p = p[j + 1:] if j >= 0 else root + p
    return p


def is_official(name):
    """The base game, its DLC and Creation Club content."""
    n = os.path.basename(name).lower()
    return (n.startswith(('fallout4 - ', 'fallout4.esm', 'dlcrobot', 'dlccoast', 'dlcnukaworld',
                          'dlcworkshop0')) or
            re.match(r'cc[a-z]{3,4}fo4\d{3}-', n) is not None)


def official_plugins(data_dir):
    masters = ['fallout4.esm', 'dlcrobot.esm', 'dlcworkshop01.esm', 'dlccoast.esm',
               'dlcworkshop02.esm', 'dlcworkshop03.esm', 'dlcnukaworld.esm']
    have = {f.lower(): os.path.join(data_dir, f) for f in os.listdir(data_dir)
            if f.lower().endswith(('.esm', '.esp', '.esl'))}
    out = [have[m] for m in masters if m in have]
    out += [have[n] for n in sorted(have) if n.startswith('cc') and is_official(n)]
    return out


class Archives:
    """The official archives. An original kept as .vortex_backup wins over its replacement."""

    def __init__(self, data_dir):
        self.general, self.textures = {}, {}
        self.damaged = []  # archives whose name table could not be read in full
        names = {}
        for f in os.listdir(data_dir):
            low = f.lower()
            if low.endswith('.ba2') and is_official(low):
                names.setdefault(low, f)
        for f in os.listdir(data_dir):
            low = f.lower()
            if low.endswith('.ba2.vortex_backup') and is_official(low):
                names[low[:-len('.vortex_backup')]] = f
        masters = [os.path.basename(p).lower()[:-4] for p in official_plugins(data_dir)]

        def rank(name):
            stem = name.split(' - ')[0]
            load = masters.index(stem) if stem in masters else len(masters)
            # The game reads one plugin's archives in name order, and the first one holds.
            return (load, [-ord(ch) for ch in name] + [1])

        order = sorted(names, key=rank)
        for low in order:
            if 'voices' in low or 'sounds' in low:
                continue
            path = os.path.join(data_dir, names[low])
            try:
                self._index(path)
            except struct.error:
                self.damaged.append(os.path.basename(path))

    def _index(self, path):
        with open(path, 'rb') as f:
            magic, _, kind, count, name_at = struct.unpack('<4sI4sIQ', f.read(24))
            if magic != b'BTDX':
                raise ValueError('not an archive: ' + path)
            if kind == b'GNRL':
                recs = [struct.unpack('<I4sIIQIII', f.read(36))[4:7] for _ in range(count)]
            elif kind == b'DX10':
                recs = []
                for _ in range(count):
                    head = struct.unpack('<I4sIBBHHHBBH', f.read(24))
                    chunks = [struct.unpack('<QIIHHI', f.read(24)) for _ in range(head[4])]
                    recs.append((head, chunks))
            else:
                return
            f.seek(name_at)
            table = self.general if kind == b'GNRL' else self.textures
            for rec in recs:
                n, = struct.unpack('<H', f.read(2))
                table[normalize(f.read(n).decode('latin1'))] = (path, rec)

    def read(self, name):
        hit = self.general.get(name)
        if not hit:
            return None
        path, (at, packed, size) = hit
        with open(path, 'rb') as f:
            f.seek(at)
            d = f.read(packed or size)
        return zlib.decompress(d) if packed else d

    def alpha(self, name):
        """The alpha channel of a small mip, 0..1, or None."""
        image = self.image(name)
        return None if image is None else image[:, :, 3]

    def luminance(self, name):
        image = self.image(name)
        return None if image is None else image[:, :, :3].max(2)

    def texture_blocks(self, name):
        """Every mip of a texture as stored: (width, height, mips, DXGI format, bytes), or None."""
        hit = self.textures.get(name)
        if not hit:
            return None
        path, (head, chunks) = hit
        height, width, mips, fmt = head[6], head[7], head[8], head[9]
        parts = []
        with open(path, 'rb') as f:
            for at, packed, full, first, last, _ in sorted(chunks, key=lambda c: c[3]):
                f.seek(at)
                d = f.read(packed or full)
                parts.append(zlib.decompress(d) if packed else d)
        return width, height, mips, fmt, b''.join(parts)

    @lru_cache(maxsize=4096)
    def image(self, name):
        """A small mip as RGBA 0..1, or None."""
        hit = self.textures.get(name)
        if not hit:
            return None
        from PIL import Image

        path, (head, chunks) = hit
        height, width, mips, fmt = head[6], head[7], head[8], head[9]
        want = 0
        while want + 1 < mips and max(width >> want, height >> want) > 256:
            want += 1
        if fmt in (28, 29, 87, 91):
            block = -4
        elif fmt in (71, 72, 80, 81):
            block = 8
        elif fmt in (74, 75, 77, 78, 83, 84, 98, 99):
            block = 16
        else:
            return None
        for at, packed, full, first, last, _ in chunks:
            if not first <= want <= last:
                continue
            with open(path, 'rb') as f:
                f.seek(at)
                d = f.read(packed or full)
            if packed:
                d = zlib.decompress(d)
            p = 0
            for m in range(first, want + 1):
                w, h = max(1, width >> m), max(1, height >> m)
                if block < 0:
                    n = w * h * 4
                else:
                    n = max(1, (w + 3) // 4) * max(1, (h + 3) // 4) * block
                if m < want:
                    p += n
            raw = d[p:p + n]
            if block < 0:
                return np.frombuffer(raw, np.uint8).reshape(h, w, 4) / 255.0
            dds = struct.pack('<4s7I44x', b'DDS ', 124, 0x81007, h, w, n, 1, 1)
            dds += struct.pack('<II4s20x', 32, 4, b'DX10')
            dds += struct.pack('<5I', 0x1000, 0, 0, 0, 0)
            dds += struct.pack('<5I', fmt, 3, 0, 1, 0) + raw
            try:
                image = Image.open(io.BytesIO(dds))
                return np.asarray(image.convert('RGBA')) / 255.0
            except (OSError, ValueError, NotImplementedError):
                return None
        return None


# ---- plugins ----

def subrecords(body):
    p, big, out = 0, None, []
    while p + 6 <= len(body):
        tag = body[p:p + 4]
        n, = struct.unpack_from('<H', body, p + 4)
        p += 6
        if tag == b'XXXX':
            big, = struct.unpack_from('<I', body, p)
            p += n
            continue
        if big is not None:
            n, big = big, None
        out.append((tag.decode('latin1'), body[p:p + n]))
        p += n
    return out


def zstring(b):
    return b.split(b'\0', 1)[0].decode('latin1')


class Record:
    __slots__ = ('key', 'type', 'flags', 'plugin', 'names', 'cell', '_body', '_packed')

    def __init__(self, key, kind, flags, plugin, names, cell, body):
        self.key, self.type, self.flags, self.plugin = key, kind, flags, plugin
        self.names, self.cell = names, cell
        self._body, self._packed = body, bool(flags & 0x40000)

    def body(self):
        return zlib.decompress(self._body[4:]) if self._packed else self._body

    def subs(self):
        return subrecords(self.body())

    def form(self, raw):
        if not raw or raw == 0xFFFFFFFF:
            return None
        return form_key(self.names, raw)


def form_key(names, raw):
    """'<plugin>|<local id>', as AssetKeys::FormName writes it."""
    return '%s|%06x' % (names[min(raw >> 24, len(names) - 1)], raw & 0xFFFFFF)


SKIP_GROUPS = {b'DIAL', b'NAVI', b'SNDR'}
SKIP_RECORDS = {b'NAVM', b'LAND', b'INFO', b'DIAL', b'NAVI'}


def load_records(path, records, worlds=None):
    """Adds a plugin's records to `records`. A later plugin's override wins.

    `worlds`, when given, gets each exterior CELL's worldspace: cell key to WRLD key."""
    plugin = os.path.basename(path).lower()
    with open(path, 'rb') as f:
        d = f.read()
    _, size = struct.unpack_from('<4sI', d, 0)
    masters = [zstring(v).lower() for t, v in subrecords(d[24:24 + size]) if t == 'MAST']
    names = masters + [plugin]

    def walk(p, end, cell, world):
        while p + 24 <= end:
            tag, n = struct.unpack_from('<4sI', d, p)
            if tag == b'GRUP':
                label = d[p + 8:p + 12]
                kind, = struct.unpack_from('<I', d, p + 12)
                if not (kind == 0 and label in SKIP_GROUPS):
                    inner, inner_world = cell, world
                    if kind in (6, 8, 9):
                        inner = form_key(names, struct.unpack('<I', label)[0])
                    elif kind == 1:
                        inner_world = form_key(names, struct.unpack('<I', label)[0])
                    walk(p + 24, p + n, inner, inner_world)
                p += n
                continue
            flags, fid = struct.unpack_from('<II', d, p + 8)
            if tag not in SKIP_RECORDS:
                key = form_key(names, fid)
                records[key] = Record(key, tag.decode('latin1'), flags, plugin, names, cell,
                                      d[p + 24:p + 24 + n])
                if worlds is not None and tag == b'CELL' and world:
                    worlds[key] = world
            p += 24 + n

    walk(24 + size, len(d), None, None)


def euler_matrix(r):
    """A reference's rotation for column vectors, from its clockwise angles."""
    sx, sy, sz = np.sin(r)
    cx, cy, cz = np.cos(r)
    x = np.array([[1, 0, 0], [0, cx, sx], [0, -sx, cx]])
    y = np.array([[cy, 0, -sy], [0, 1, 0], [sy, 0, cy]])
    z = np.array([[cz, sz, 0], [-sz, cz, 0], [0, 0, 1]])
    return x @ y @ z


def parse_ligh(rec):
    out = {'key': rec.key, 'edid': '', 'model': '', 'radius': 0, 'fade': 1.0, 'flags': 0,
           'fov': 90.0, 'color': 0, 'plugin': rec.plugin, 'gobo': ''}
    for tag, v in rec.subs():
        if tag == 'EDID':
            out['edid'] = zstring(v)
        elif tag == 'MODL' and zstring(v):
            out['model'] = normalize(zstring(v), 'meshes/')
        elif tag == 'NAM0':
            out['gobo'] = zstring(v)
        elif tag == 'FNAM' and len(v) == 4:
            out['fade'], = struct.unpack('<f', v)
        elif tag == 'DATA' and len(v) >= 24:
            _, out['radius'], out['color'], out['flags'], _, fov = struct.unpack_from('<iIIIff', v)
            out['fov'] = fov or 90.0
    spot = bool(out['flags'] & 0x4000) or (bool(out['flags'] & 0x400) and out['fov'] < 180)
    out['spot'] = spot and not out['flags'] & 0x800
    return out


# ---- models ----

NODE_TYPES = {
    'NiNode', 'BSFadeNode', 'BSLeafAnimNode', 'BSTreeNode', 'NiBillboardNode', 'BSValueNode',
    'NiSwitchNode', 'BSOrderedNode', 'BSMultiBoundNode', 'BSRangeNode', 'BSBlastNode',
    'BSDamageStage', 'BSDebrisNode', 'BSMasterParticleSystem', 'BSFaceGenNiNode', 'NiLODNode',
    'BSWeakReferenceNode',
}
SHAPE_TYPES = {'BSTriShape', 'BSSubIndexTriShape', 'BSMeshLODTriShape', 'BSDynamicTriShape',
               'BSMeshSimplificationTriShape'}
LIGHT_TYPES = {'NiPointLight', 'NiSpotLight', 'NiDirectionalLight', 'NiAmbientLight'}
OTHER_OBJECTS = {'NiParticleSystem', 'BSStripParticleSystem'}


class Cursor:
    def __init__(self, d, p=0):
        self.d, self.p = d, p

    def get(self, fmt):
        s = struct.Struct('<' + fmt)
        v = s.unpack_from(self.d, self.p)
        self.p += s.size
        return v if len(v) > 1 else v[0]

    def many(self, fmt, n):
        v = struct.unpack_from('<%d%s' % (n, fmt), self.d, self.p)
        self.p += n * struct.calcsize(fmt)
        return v

    def text(self, width='I'):
        n = self.get(width)
        if n > len(self.d) - self.p:
            raise ValueError('string runs past the end')
        v = self.d[self.p:self.p + n]
        self.p += n
        return zstring(v)


class Obj:
    """One node, shape or light of a model, with its transform in the root's space."""

    def __init__(self, block, kind):
        self.block, self.type = block, kind
        self.name = ''
        self.extra, self.children, self.kids = [], [], []
        self.controller = -1
        self.parent = None
        self.points, self.local_points = np.zeros((0, 3)), np.zeros((0, 3))
        self.triangles = np.zeros((0, 3), dtype=np.int32)
        self.uv = None
        self.normals = None  # unit vectors in the shape's own space, or None
        self.colors = None   # RGBA bytes per vertex, or None
        self.shader = None
        self.alpha_flags, self.alpha_ref = 0, 0
        self.skinned = False
        self.value = None
        self.switch = None
        self.num_triangles = self.num_vertices = 0
        self.center, self.bound_radius = np.zeros(3), 0.0

    def to_world(self, p):
        return self.T + self.S * (np.asarray(p) @ self.R.T)

    def ancestors(self):
        o = self
        while o is not None:
            yield o
            o = o.parent


def quat_matrix(q):
    w, x, y, z = q
    return np.array([[1 - 2 * (y * y + z * z), 2 * (x * y - w * z), 2 * (x * z + w * y)],
                     [2 * (x * y + w * z), 1 - 2 * (x * x + z * z), 2 * (y * z - w * x)],
                     [2 * (x * z - w * y), 2 * (y * z + w * x), 1 - 2 * (x * x + y * y)]])


class Model:
    def __init__(self, d, path=''):
        self.path = path
        c = Cursor(d, d.index(b'\n') + 1)
        c.get('I')
        c.get('B')
        c.get('I')
        count = c.get('I')
        self.bsver = c.get('I')
        c.text('B')
        if self.bsver > 130:
            c.get('I')
        if self.bsver < 131:
            c.text('B')
        c.text('B')
        if self.bsver >= 103:
            c.text('B')
        types = [c.text() for _ in range(c.get('H'))]
        index = c.many('H', count)
        sizes = c.many('I', count)
        strings = c.get('I')
        c.get('I')
        self.strings = [c.text() for _ in range(strings)]
        groups = c.get('I')
        c.p += 4 * groups
        self.blocks = []
        p = c.p
        for i, n in zip(index, sizes):
            self.blocks.append((types[i & 0x7FFF], p, n))
            p += n
        if p > len(d):
            raise ValueError('block table runs past the end')
        self.d = d
        self.objects = {}
        self.connects = {}
        self.animated = set()
        self.bsx = 0
        self.poses = []   # (sequence, object, translations, quaternions) a transform track sets
        self.tracks = []  # (sequence, object, controller type, variable, first key, last key, highest key)
        for i, (kind, at, size) in enumerate(self.blocks):
            if kind in NODE_TYPES | SHAPE_TYPES | LIGHT_TYPES | OTHER_OBJECTS:
                self.objects[i] = self._object(i, kind, at)
            elif kind == 'BSConnectPoint::Parents':
                self.connects[i] = self._connects(at)
            elif kind == 'BSXFlags':
                self.bsx, = struct.unpack_from('<I', self.d, at + 4)
            elif kind == 'NiControllerSequence':
                self._sequence(at, at + size)
        if 0 not in self.objects:
            raise ValueError('no root node (%s)' % (self.blocks[0][0] if self.blocks else 'empty'))
        self.root = self.objects[0]
        self._place(self.root, None, set())
        self.order = []
        self._order(self.root)

    def string(self, i):
        return self.strings[i] if 0 <= i < len(self.strings) else ''

    def _object(self, i, kind, at):
        o = Obj(i, kind)
        c = Cursor(self.d, at)
        o.name = self.string(c.get('i'))
        o.extra = c.many('i', c.get('I'))
        o.controller = c.get('i')
        o.flags = c.get('I')
        o.lt = np.array(c.get('3f'))
        o.lr = np.array(c.get('9f')).reshape(3, 3)
        o.ls = c.get('f')
        c.get('i')
        if kind in NODE_TYPES:
            o.children = c.many('i', c.get('I'))
            if kind == 'BSValueNode':
                o.value = c.get('I')
            elif kind == 'NiSwitchNode':
                c.get('H')
                o.switch = c.get('I')
        elif kind in SHAPE_TYPES:
            self._shape(o, c)
        return o

    def _shape(self, o, c):
        bound = c.get('4f')
        o.center, o.bound_radius = np.array(bound[:3]), bound[3]
        skin, shader, alpha = c.get('3i')
        o.skinned = skin >= 0
        desc = c.get('Q')
        o.num_triangles, o.num_vertices, size = c.get('IHI')
        stride = (desc & 0xF) * 4
        attrs = desc >> 44
        if size and o.num_vertices and stride:
            at, n = c.p, o.num_vertices
            full = bool(attrs & 0x400)
            raw = np.frombuffer(self.d, np.uint8, n * stride, at).reshape(n, stride)
            width = 12 if full else 6
            o.local_points = np.frombuffer(raw[:, :width].tobytes(),
                                           '<f4' if full else '<f2').reshape(n, 3).astype(float)
            uv_at = ((desc >> 8) & 0xF) * 4
            if attrs & 2 and uv_at + 4 <= stride:
                o.uv = np.frombuffer(raw[:, uv_at:uv_at + 4].tobytes(),
                                     '<f2').reshape(n, 2).astype(float)
            normal_at = ((desc >> 16) & 0xF) * 4
            if attrs & 8 and normal_at + 4 <= stride:
                o.normals = raw[:, normal_at:normal_at + 3].astype(float) / 127.5 - 1.0
            color_at = ((desc >> 24) & 0xF) * 4
            if attrs & 0x20 and color_at + 4 <= stride:
                o.colors = raw[:, color_at:color_at + 4].copy()
            o.triangles = np.frombuffer(self.d, '<u2', o.num_triangles * 3,
                                        at + n * stride).reshape(o.num_triangles, 3).astype(np.int32)
            if o.triangles.size and o.triangles.max() >= n:
                raise ValueError('index past the vertices in ' + o.name)
        if 0 <= shader < len(self.blocks):
            o.shader = self._shader(shader)
        if 0 <= alpha < len(self.blocks) and self.blocks[alpha][0] == 'NiAlphaProperty':
            a = Cursor(self.d, self.blocks[alpha][1])
            a.get('i')
            n = a.get('I')
            a.p += 4 * n + 4
            o.alpha_flags, o.alpha_ref = a.get('HB')

    def _shader(self, i):
        kind, at, size = self.blocks[i]
        if kind not in ('BSLightingShaderProperty', 'BSEffectShaderProperty'):
            return {'kind': kind, 'name': '', 'flags': 0, 'controlled': False}
        c = Cursor(self.d, at)
        effect = kind == 'BSEffectShaderProperty'
        shader_type = 0
        if not effect and 83 <= self.bsver < 140:
            shader_type = c.get('I')
        name = self.string(c.get('i'))
        n = c.get('I')
        c.p += 4 * n
        controller = c.get('i')
        s = {'kind': kind, 'name': name, 'flags': 0, 'type': shader_type,
             'controlled': controller >= 0}
        if self.bsver >= 132:
            return s
        f1, f2 = c.get('II')
        s['flags'] = f1 | f2 << 32
        c.p += 16
        if effect:
            s['texture'] = c.text()
            s['lighting'] = (c.get('I') >> 8) & 0xFF
            s['falloff'] = c.get('4f')
            s['color'] = c.get('4f')
            s['scale'] = c.get('f')
        else:
            tset = c.get('i')
            s['color'] = c.get('3f')
            s['scale'] = c.get('f')
            c.get('i')
            c.get('I')
            s['alpha'] = c.get('f')
            if 0 <= tset < len(self.blocks) and self.blocks[tset][0] == 'BSShaderTextureSet':
                t = Cursor(self.d, self.blocks[tset][1])
                s['textures'] = [t.text() for _ in range(t.get('I'))]
        return s

    def _connects(self, at):
        c = Cursor(self.d, at)
        c.get('i')
        out = []
        for _ in range(c.get('I')):
            parent = c.text()
            name = c.text()
            rot = quat_matrix(c.get('4f'))
            out.append((parent, name, rot, np.array(c.get('3f')), c.get('f')))
        return out

    def _sequence(self, at, end):
        # The objects a sequence drives, with the controller's type.
        c = Cursor(self.d, at)
        sequence = self.string(c.get('i'))
        n = c.get('I')
        c.get('I')
        for _ in range(n):
            if c.p + 29 > end:
                break
            interp, ctl = c.get('ii')
            c.p += 1  # priority
            names = c.get('5i')
            target, kind = self.string(names[0]), self.string(names[2])
            self.animated.add((target, kind))
            variable, keys = -1, self._keys(interp)
            if 'Transform' in kind:
                self.poses.append((sequence, target) + self._pose(interp))
            if 0 <= ctl < len(self.blocks) and kind.startswith('BS') and 'ShaderProperty' in kind:
                at_ctl, size = self.blocks[ctl][1:]
                if size >= 34:
                    variable, = struct.unpack_from('<I', self.d, at_ctl + 30)
            if keys:
                self.tracks.append((sequence, target, kind, variable, keys[0], keys[-1], max(keys)))

    def _pose(self, interp):
        """The translations and rotations of a transform track. None means unknown."""
        if not 0 <= interp < len(self.blocks) or self.blocks[interp][0] != 'NiTransformInterpolator':
            return None, None
        c = Cursor(self.d, self.blocks[interp][1])
        t, q = c.get('3f'), c.get('4f')
        c.get('f')
        data = c.get('i')
        move, turn = [], []
        if 0 <= data < len(self.blocks) and self.blocks[data][0] == 'NiTransformData':
            k = Cursor(self.d, self.blocks[data][1])
            n = k.get('I')
            if n:
                mode = k.get('I')
                if mode not in (1, 2, 3, 5) or n > 65536:
                    return None, None
                for _ in range(n):
                    k.get('f')
                    turn.append(k.get('4f'))
                    if mode == 3:
                        k.p += 12
            n = k.get('I')
            if n:
                mode = k.get('I')
                if mode not in (1, 2, 3, 5) or n > 65536:
                    return None, None
                for _ in range(n):
                    k.get('f')
                    move.append(k.get('3f'))
                    k.p += {2: 24, 3: 12}.get(mode, 0)
        if not move and abs(t[0]) < 1e30:
            move.append(t)
        if not turn and abs(q[0]) < 1e30:
            turn.append(q)
        return move, turn

    def _keys(self, interp):
        """A float or bool interpolator's values."""
        if not 0 <= interp < len(self.blocks):
            return []
        kind, at, size = self.blocks[interp]
        c = Cursor(self.d, at)
        if kind == 'NiFloatInterpolator':
            value, data, fmt = c.get('f'), c.get('i'), 'f'
        elif kind in ('NiBoolInterpolator', 'NiBoolTimelineInterpolator'):
            value, data, fmt = c.get('B'), c.get('i'), 'B'
        else:
            return []
        out = []
        if 0 <= data < len(self.blocks) and self.blocks[data][0] in ('NiFloatData', 'NiBoolData'):
            k = Cursor(self.d, self.blocks[data][1])
            n = k.get('I')
            if 0 < n < 4096:
                mode = k.get('I')
                extra = {2: 2, 3: 3}.get(mode, 0)
                for _ in range(n):
                    k.get('f')
                    out.append(float(k.get(fmt)))
                    k.p += extra * struct.calcsize('<' + fmt)
        if out:
            return out
        return [float(value)] if abs(value) < 1e30 and value in (0, 1) or fmt == 'f' and abs(value) < 1e6 else []

    def _place(self, o, parent, seen):
        seen.add(o.block)
        o.parent = parent
        if parent is None:
            # The reference's transform takes the place of the root's own.
            o.R, o.T, o.S = np.eye(3), np.zeros(3), 1.0
        else:
            o.R = parent.R @ o.lr
            o.T = parent.T + parent.S * (parent.R @ o.lt)
            o.S = parent.S * o.ls
        if len(o.local_points):
            o.points = o.to_world(o.local_points)
        for b in o.children:
            kid = self.objects.get(b)
            if kid is not None and kid.block not in seen:
                o.kids.append(kid)
                self._place(kid, o, seen)

    def _order(self, o):
        self.order.append(o)
        for k in o.kids:
            self._order(k)

    def moving(self):
        """Nodes that leave their authored pose while the model is on."""
        by_name = {}
        for o in self.order:
            by_name.setdefault(o.name, o)
        has_on = any(p[0].lower() == 'on' for p in self.poses)
        out = set()
        for sequence, name, move, turn in self.poses:
            if has_on and sequence.lower() != 'on':
                continue
            o = by_name.get(name)
            if o is None or o is self.root:
                continue
            if move is None:
                out.add(name)
            elif any(np.abs(np.subtract(t, o.lt)).max() > 0.5 for t in move):
                out.add(name)
            elif any(np.abs(quat_matrix(np.divide(q, np.linalg.norm(q))) - o.lr).max() > 0.02 for q in turn):
                out.add(name)
        return out

    def shapes(self):
        return [o for o in self.order if o.type in SHAPE_TYPES]

    def lights(self):
        return [o for o in self.order if o.type in LIGHT_TYPES]


# ---- materials ----

@lru_cache(maxsize=65536)
def read_material(archives, name):
    d = archives.read(normalize(name, 'materials/'))
    if d is None or d[:4] not in (b'BGSM', b'BGEM'):
        return None
    c = Cursor(d, 4)
    ver = c.get('I')
    m = {'effect': d[:4] == b'BGEM', 'version': ver}
    c.p += 4 + 16
    m['alpha'] = c.get('f')
    blend, m['src'], m['dst'] = c.get('BII')
    m['blend'] = bool(blend)
    m['ref'], test = c.get('BB')
    m['test'] = bool(test)
    c.p += 4  # depth write and test, screen-space reflections
    decal, two_sided, _, _ = c.get('4B')
    m['decal'], m['two_sided'] = bool(decal), bool(two_sided)
    refract, _, _ = c.get('BBf')
    m['refraction'] = bool(refract)
    if ver < 10:
        c.p += 5  # environment mapping
    else:
        c.p += 1  # depth bias
    m['palette'] = bool(c.get('B'))
    if ver >= 6:
        c.p += 1
    if ver > 2:
        m['unparsed'] = True
        m['texture'] = c.text()
        return m
    if m['effect']:
        m['texture'] = c.text()
        for _ in range(4):
            c.text()
        _, _, falloff, _, pal_alpha, soft = c.get('6B')
        m.update(falloff=bool(falloff), palette_alpha=bool(pal_alpha), soft=bool(soft))
        m['color'] = c.get('3f')
        m['scale'] = c.get('f')
        c.p += 16
        m['influence'] = c.get('f')
        return m
    slots = [c.text() for _ in range(9)]
    m['texture'], m['glow'] = slots[0], slots[5]
    m['normal'], m['spec'] = slots[1], slots[2]
    c.p += 1 + 1 + 4 + 4  # editor alpha, rim lighting, rim and back light power
    c.p += 1 + 4  # subsurface
    c.p += 1 + 12  # specular enabled and color
    m['specular_mult'] = c.get('f')
    m['smoothness'] = c.get('f')
    c.p += 4 + 24  # fresnel, wetness
    c.text()
    c.p += 1  # anisotropic
    emit = c.get('B')
    m['color'] = c.get('3f') if emit else (0.0, 0.0, 0.0)
    m['scale'] = c.get('f')
    m['emit'] = bool(emit)
    # Normals, external emittance, back lighting and five shadow and fade switches.
    c.p += 8
    m['glowmap'] = bool(c.get('B'))
    return m
