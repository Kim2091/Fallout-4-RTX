"""Exports one cell of the official game for the viewer host: geometry, materials, textures, references and lights.

    python -B tools/cell_viewer/cellview.py export --data "<game>/Data" --cell ConcordSpeakeasy

Everything is read from the official masters and archives in memory (tools/light_placement/game_data.py). The export
holds the game's own data (meshes and texture blocks), so it is written to the work folder only, which git ignores.

Files in <work>/<cell>/:
  host_scene.txt  what the host uploads and draws, one record per line (see write_host_scene)
  meshes.bin      remixapi_HardcodedVertex records and uint32 indices
  textures.bin    every texture's mips as stored in the archives (BC blocks, no decoding)
  scene.json      the same scene for people and agents: references, shapes, materials, lights
"""

import collections
import json
import math
import os
import struct
import sys
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.normpath(os.path.join(HERE, '..', '..'))
sys.path.insert(0, os.path.join(REPO, 'tools', 'light_placement'))

import game_data as gd  # noqa: E402
import geometry  # noqa: E402
import real_lights as rl  # noqa: E402
import fill_lights  # noqa: E402
import sources  # noqa: E402
import table as fixture_table  # noqa: E402

FIXTURE_TABLE = os.path.join(REPO, 'src', 'fixture_lights_data.inc')
FORMAT_VERSION = 1

# REFR flags.
REF_DELETED, REF_DISABLED = 0x20, 0x800

# DXGI format -> (remixapi_Format or 0, VkFormat or 0). A texture with a VkFormat goes through
# remixapi_TextureInfoHostImportEXT::vkFormat.
DXGI_TO_REMIX = {
    28: (37, 0), 29: (43, 0), 87: (44, 0), 91: (50, 0),
    71: (131, 0), 72: (132, 0),
    74: (0, 135), 75: (0, 136),
    77: (135, 0), 78: (136, 0),
    80: (0, 139),
    83: (139, 0),
    98: (145, 0), 99: (146, 0),
}
SRGB_TO_UNORM = {29: 28, 91: 87, 72: 71, 75: 74, 78: 77, 99: 98}
VK_BC1_RGBA_UNORM = 133
ENC_NONE, ENC_NORMAL_XY, ENC_SMOOTHNESS_IN_GREEN = 0, 1, 3

# NiAlphaProperty test function and blend factors to Vulkan (BsExtraction::ExtractAlphaState).
NI_TEST_TO_VK = (7, 1, 2, 3, 4, 5, 6, 0)
NI_BLEND_TO_VK = (1, 0, 2, 3, 4, 5, 6, 7, 8, 9, 14)

# Shader property flags as game_data reads them (flags1 | flags2 << 32).
SLSF1_OWN_EMIT = 1 << 22
SLSF2_DOUBLE_SIDED = 1 << 36
SLSF2_VERTEX_COLORS = 1 << 37

VERTEX = np.dtype([('pos', '<f4', 3), ('normal', '<f4', 3), ('uv', '<f4', 2), ('color', '<u4'),
                   ('pad', '<u4', 7)])
assert VERTEX.itemsize == 64


def fnv64(text):
    h = 0xCBF29CE484222325
    for b in text.encode('utf-8'):
        h = ((h ^ b) * 0x100000001B3) & 0xFFFFFFFFFFFFFFFF
    return h or 1


def enc(text):
    """A string as one whitespace-free token for host_scene.txt; '-' when empty."""
    if not text:
        return '-'
    out = []
    for ch in text:
        if ch == '%' or ch <= ' ' or ord(ch) > 126:
            out.extend('%%%02X' % b for b in ch.encode('utf-8'))
        else:
            out.append(ch)
    return ''.join(out)


def num(v):
    return '%.9g' % float(v)


def is_authored_glow(path):
    p = (path or '').lower()
    return '.dds' in p and 'defaulttexture' not in p and '_n.dds' not in p and 'flatflat' not in p


class Exporter:
    def __init__(self, world, out_dir, log=print):
        self.world, self.ar, self.out, self.log = world, world.archives, out_dir, log
        self.models, self.model_hash = {}, {}
        self.textures, self.texture_rows = {}, []
        self.materials, self.material_rows = {}, []
        self.meshes, self.mesh_rows = {}, []
        self.instances = []
        self.refs, self.lights = [], []
        self.missing_textures = set()
        self.skipped = collections.Counter()
        self.vertex_file = open(os.path.join(out_dir, 'meshes.bin'), 'wb')
        self.texture_file = open(os.path.join(out_dir, 'textures.bin'), 'wb')
        self.vertex_at = self.texture_at = 0
        self.fixture_table = fixture_table.read(FIXTURE_TABLE)

    # ---- models ----

    def model(self, path):
        if path not in self.models:
            entry = None
            data = self.ar.read(path)
            if data is not None:
                self.model_hash[path] = fixture_table.file_hash(data)
                try:
                    m = gd.Model(data, path)
                    entry = (m, geometry.surfaces(self.ar, m), geometry.on_state(m))
                except (ValueError, IndexError, struct.error) as e:
                    self.log('  unreadable model %s: %s' % (path, e))
            self.models[path] = entry
        return self.models[path]

    # ---- textures ----

    def texture(self, path, role, cutout=False):
        """The texture id of a Data path for a material slot, or -1."""
        if not path:
            return -1
        name = gd.normalize(path, 'textures/')
        key = (name, role, cutout)
        if key in self.textures:
            return self.textures[key]
        tid = -1
        blocks = self.ar.texture_blocks(name)
        if blocks is None:
            self.missing_textures.add(name)
        else:
            width, height, mips, fmt, data = blocks
            # The albedo goes UNORM, as the plugin uploads it (the path tracer linearizes it itself); normal and
            # spec maps are data. An emissive map keeps its own format.
            if role in ('albedo', 'normal', 'rough'):
                fmt = SRGB_TO_UNORM.get(fmt, fmt)
            remix_fmt, vk = DXGI_TO_REMIX.get(fmt, (0, 0))
            if fmt == 84 or (remix_fmt == 0 and vk == 0):
                self.skipped['texture format %d' % fmt] += 1
            else:
                # The mips the data holds in full, and no more (a cube map's other faces are left out).
                block = 8 if fmt in (71, 72, 80) else 16 if fmt in (74, 75, 77, 78, 83, 98, 99) else -4
                size = have = 0
                for m in range(mips):
                    w, h = max(1, width >> m), max(1, height >> m)
                    n = w * h * 4 if block < 0 else max(1, (w + 3) // 4) * max(1, (h + 3) // 4) * block
                    if size + n > len(data):
                        break
                    size, have = size + n, m + 1
                if not have:
                    self.skipped['texture data short'] += 1
                    self.textures[key] = -1
                    return -1
                mips, data = have, data[:size]
                if cutout and fmt == 71:
                    # BC1 with its 1-bit alpha, as the plugin uploads a cutout's diffuse.
                    remix_fmt, vk = 0, VK_BC1_RGBA_UNORM
                encoding = {'normal': ENC_NORMAL_XY, 'rough': ENC_SMOOTHNESS_IN_GREEN}.get(role, ENC_NONE)
                tid = len(self.texture_rows)
                self.texture_rows.append({
                    'id': tid, 'path': name, 'role': role, 'hash': fnv64('%s|%s|%d' % (name, role, cutout)),
                    'width': width, 'height': height, 'mips': mips, 'dxgi': fmt, 'format': remix_fmt,
                    'vkFormat': vk, 'encoding': encoding, 'offset': self.texture_at, 'size': len(data)})
                self.texture_file.write(data)
                self.texture_at += len(data)
        self.textures[key] = tid
        return tid

    # ---- materials ----

    def material(self, model, surf, state):
        """The material id of a submitted shape (an approximation of SubmitDrawable's material)."""
        shape = surf.shape
        s = shape.shader
        flags = s.get('flags', 0)
        mat = None
        if s['name'].lower().endswith(('.bgsm', '.bgem')):
            mat = gd.read_material(self.ar, s['name'])
        effect = mat['effect'] if mat else s['kind'] == 'BSEffectShaderProperty'
        textures = s.get('textures', [])
        albedo = normal = spec = glow = ''
        emissive_color, emissive_intensity, emissive_kind = (0.0, 0.0, 0.0), 0.0, 0
        two_sided = bool(mat['two_sided']) if mat else bool(flags & SLSF2_DOUBLE_SIDED)
        if effect:
            src = mat or s
            albedo = src.get('texture') or ''
            if 'colorwhite' in albedo.lower() or '.dds' not in albedo.lower():
                albedo = ''
            if surf.emitter:
                # Effect emitters glow with base texture x base color x scale (lighting_static.cpp).
                color = np.clip(np.asarray(src.get('color', (0, 0, 0)))[:3], 0, None)
                scale = max(state.get((shape.name, 'BSEffectShaderPropertyFloatController', 0),
                                      src.get('scale', 0.0)), 0.0)
                emissive_color = tuple(float(c) ** 2.2 for c in color)
                emissive_intensity, emissive_kind = float(scale), 2
                glow = albedo
            elif surf.mode == 'additive':
                # An additive visual effect glows with its base color x scale (Effects::ComputeFxEmission).
                color = np.clip(np.asarray(src.get('color', (0, 0, 0)))[:3], 0, None)
                scale = max(state.get((shape.name, 'BSEffectShaderPropertyFloatController', 0),
                                      src.get('scale', 0.0)), 0.0)
                emissive_color = tuple(float(c) ** 2.2 for c in color)
                emissive_intensity, emissive_kind = float(scale), 3
                glow = albedo
        else:
            if mat:
                albedo, normal, spec = mat.get('texture', ''), mat.get('normal', ''), mat.get('spec', '')
                emit = mat.get('emit', False)
                color, scale = tuple(mat.get('color', (0, 0, 0))), mat.get('scale', 0.0)
                glowmap = bool(mat.get('glowmap')) or s.get('type') == 2
                glow_path = mat.get('glow', '') if glowmap else ''
            else:
                albedo = textures[0] if textures else ''
                normal = textures[1] if len(textures) > 1 else ''
                spec = textures[7] if len(textures) > 7 else ''
                emit = bool(flags & SLSF1_OWN_EMIT)
                color, scale = tuple(s.get('color', (0, 0, 0))), s.get('scale', 0.0)
                glow_path = textures[2] if s.get('type') == 2 and len(textures) > 2 else ''
            scale = state.get((shape.name, 'BSLightingShaderPropertyFloatController', 11), scale)
            # BsExtraction::ExtractEmissiveData at its defaults (GlowMapEngineEmit on).
            emit_max = max(color) if color else 0.0
            c = emit_max * scale
            if emit:
                emissive_color, emissive_intensity, emissive_kind = tuple(float(x) for x in color[:3]), float(scale), 1
            if glow_path and is_authored_glow(glow_path) and emit_max > 1 / 255 and scale > 0:
                glow = glow_path
                emissive_intensity = c ** 2.2 if c <= 1.0 else c
                emissive_kind = 1
        if not (glow and emissive_intensity > 0) and not (emissive_kind and emissive_intensity > 0 and
                                                         max(emissive_color) > 0):
            glow, emissive_kind, emissive_intensity, emissive_color = '', 0, 0.0, (0.0, 0.0, 0.0)

        # Alpha state (BsExtraction::ExtractAlphaState, with the material's own values when it has a file).
        alpha_test = surf.mode == 'cutout'
        alpha_blend = surf.mode in ('blend', 'additive')
        flags_a = shape.alpha_flags
        test_op, ref = 7, 128
        if alpha_test:
            if mat:
                test_op, ref = 4, int(mat['ref'])
            else:
                func = (flags_a >> 10) & 7
                if func == 0 and shape.alpha_ref > 0:
                    func = 4
                test_op, ref = NI_TEST_TO_VK[func], int(shape.alpha_ref)
            if surf.emitter:
                ref = 127 if (mat and mat['blend']) or (flags_a & 1) else ref
        src_factor, dst_factor = 1, 0
        if alpha_blend:
            if mat:
                ni_src, ni_dst = int(mat['src']), int(mat['dst'])
            else:
                ni_src, ni_dst = (flags_a >> 1) & 0xF, (flags_a >> 5) & 0xF
            src_factor = NI_BLEND_TO_VK[ni_src] if ni_src < 11 else 1
            dst_factor = NI_BLEND_TO_VK[ni_dst] if ni_dst < 11 else 0

        albedo_id = self.texture(albedo, 'albedo', cutout=alpha_test)
        row = {
            'albedo': albedo_id,
            'normal': self.texture(normal, 'normal') if not effect else -1,
            'rough': self.texture(spec, 'rough') if not effect else -1,
            'emissive': (albedo_id if glow == albedo and effect else self.texture(glow, 'emissive')) if glow else -1,
            'emissiveColor': [round(float(x), 6) for x in emissive_color],
            'emissiveIntensity': round(float(emissive_intensity), 6), 'emissiveKind': emissive_kind,
            'alphaTest': int(alpha_test), 'alphaOp': test_op, 'alphaRef': max(0, min(255, ref)),
            'blend': int(alpha_blend), 'src': src_factor, 'dst': dst_factor,
            'vertexColors': int(bool(flags & SLSF2_VERTEX_COLORS)),
            'twoSided': int(two_sided), 'albedoConstant': [1.0, 1.0, 1.0],
            'roughnessConstant': 0.5 if spec else 0.8,
            'source': s['name'] or (textures[0] if textures else ''),
        }
        key = json.dumps({k: v for k, v in row.items() if k != 'source'}, sort_keys=True)
        if key not in self.materials:
            row['id'] = len(self.material_rows)
            row['hash'] = fnv64('material|' + key)
            self.materials[key] = row['id']
            self.material_rows.append(row)
        return self.materials[key]

    # ---- meshes ----

    def mesh(self, path, model, surf, state):
        shape = surf.shape
        key = (path, shape.block)
        if key in self.meshes:
            return self.meshes[key]
        mat_id = self.material(model, surf, state)
        mat = self.material_rows[mat_id]
        n = len(shape.points)
        v = np.zeros(n, VERTEX)
        v['pos'] = shape.points
        if shape.normals is not None:
            nrm = shape.normals @ shape.R.T
            nrm /= np.maximum(np.linalg.norm(nrm, axis=1, keepdims=True), 1e-8)
            v['normal'] = nrm
        else:
            v['normal'] = (0.0, 0.0, 1.0)
        if shape.uv is not None:
            v['uv'] = np.nan_to_num(shape.uv)
        if mat['vertexColors'] and shape.colors is not None:
            c = shape.colors.astype(np.uint32)
            # The runtime reads the dword as B8G8R8A8: red in bits 16-23.
            v['color'] = (c[:, 3] << 24) | (c[:, 0] << 16) | (c[:, 1] << 8) | c[:, 2]
        else:
            v['color'] = 0xFFFFFFFF
        # The X/Y swap of the instance transforms mirrors the mesh, so the winding is flipped.
        idx = shape.triangles[:, [0, 2, 1]].astype('<u4').ravel()
        vbytes, ibytes = v.tobytes(), idx.tobytes()
        mid = len(self.mesh_rows)
        source = shape.shader['name'] if shape.shader else ''
        material_file = gd.read_material(self.ar, source) if source.lower().endswith(('.bgsm', '.bgem')) else None
        if material_file:
            effect = bool(material_file['effect'])
        else:
            effect = bool(shape.shader and shape.shader['kind'] == 'BSEffectShaderProperty')
        self.mesh_rows.append({
            'id': mid, 'model': path, 'shape': shape.name, 'block': shape.block, 'material': mat_id,
            'source': source, 'effect': int(effect), 'emits': int(bool(mat['emissiveKind'] == 1)),
            'additive': int(surf.mode == 'additive'),
            'mode': surf.mode, 'why': surf.why, 'hash': fnv64('mesh|%s|%d' % (path, shape.block)),
            'vertexOffset': self.vertex_at, 'vertexCount': n,
            'indexOffset': self.vertex_at + len(vbytes), 'indexCount': len(idx)})
        self.vertex_file.write(vbytes)
        self.vertex_file.write(ibytes)
        self.vertex_at += len(vbytes) + len(ibytes)
        self.meshes[key] = mid
        return mid

    # ---- references ----

    def add_reference(self, ref):
        world = self.world
        base = world.bases.get(ref['base'])
        model_path = base['model'] if base else ''
        if model_path:
            self.model(model_path)
        self.refs.append({
            'form': ref['key'], 'base': ref['base'], 'type': base['type'] if base else '',
            'edid': base['edid'] if base else '', 'model': model_path,
            'modelHash': '%016X' % self.model_hash.get(model_path, 0) if model_path else '0',
            'pos': list(ref['pos']), 'rot': list(ref['rot']), 'scale': ref['scale'], 'flags': ref['flags']})
        if ref['flags'] & REF_DISABLED:
            self.skipped['initially disabled reference'] += 1
            return
        for base_key, path, R, T, S in rl.placements(world, ref):
            entry = self.model(path)
            if entry is None:
                self.skipped['model not readable'] += 1
                continue
            model, surfs, state = entry
            for surf in surfs:
                if surf.mode == 'skip':
                    self.skipped['shape: ' + (surf.why or 'skip')] += 1
                    continue
                if surf.mode == 'additive' and 'glow' not in (surf.shape.shader or {}).get('name', '').lower():
                    self.skipped['shape: additive effect'] += 1
                    continue
                if surf.shape.skinned:
                    self.skipped['shape: skinned'] += 1
                    continue
                if not len(surf.shape.triangles):
                    continue
                mid = self.mesh(path, model, surf, state)
                M = S * np.asarray(R, float)
                # Remix space is the game's with X and Y swapped (SemanticCapture::BuildRemixTransform).
                xf = np.zeros((3, 4))
                xf[:, :3] = M[[1, 0, 2], :]
                xf[:, 3] = np.asarray(T, float)[[1, 0, 2]]
                mat = self.material_rows[self.mesh_rows[mid]['material']]
                self.instances.append({'mesh': mid, 'ref': ref['key'], 'refIndex': len(self.refs) - 1,
                                       'doubleSided': mat['twoSided'],
                                       'transform': [round(float(x), 6) for x in xf.ravel()]})

    # ---- lights ----

    def runtime_form_id(self, form):
        plugin, local = form.split('|')
        local = int(local, 16)
        names = [os.path.basename(p).lower() for p in self.world.plugins]
        full = [n for n in names if not n.endswith('.esl')]
        light = [n for n in names if n.endswith('.esl')]
        if plugin in full:
            return (full.index(plugin) << 24) | local
        if plugin in light:
            return 0xFE000000 | (light.index(plugin) << 12) | (local & 0xFFF)
        return local

    def add_light(self, ref):
        world = self.world
        light = world.ligh.get(ref['base'])
        if light is None:
            return
        rec = world.records[ref['key']]
        over = fill_lights.ref_overrides(rec)
        has_xlig = any(t == 'XLIG' and len(v) >= 8 for t, v in rec.subs())
        xlig_fov = 0.0
        for t, v in rec.subs():
            if t == 'XLIG' and len(v) >= 4:
                xlig_fov, = struct.unpack_from('<f', v, 0)
        has_xrds = any(t == 'XRDS' and len(v) == 4 for t, v in rec.subs())
        R = gd.euler_matrix(ref['rot'])
        T, S = np.array(ref['pos'], float), float(ref['scale'])
        pos, direction, pos_source = T.copy(), R[:, 0].copy(), 'ref'
        attached = None
        flags = light['flags']
        # The plugin's spot rule with no BSLight (ExtractCellLights), with [Lights] UseRefOverrides on.
        engine_spot = bool(flags & 0x4000) or (bool(flags & 0x400) and light['fov'] + xlig_fov < 180.0)
        if light['model']:
            # The engine hangs the light at the model's attach point (sources.Source, 'ligh-model').
            entry = self.model(light['model'])
            if entry is not None:
                try:
                    data = self.ar.read(light['model'])
                    m = gd.Model(data, light['model'])
                    src = sources.Source('ligh-model', light['model'], '', m)
                    src.lights = [light]
                    sources.set_anchor(src, m.root)
                    pos = T + S * (R @ src.position)
                    direction = R @ src.direction
                    pos_source = 'attach point'
                    hit = fixture_table.match(self.fixture_table, src.anchor, src.position, engine_spot)
                    if hit is not None:
                        row, top, gain = hit
                        Rw = R @ top.R
                        attached = {'row': int(row), 'gain': float(gain),
                                    'origin': (T + S * (R @ top.T)).tolist(),
                                    'rowX': Rw[:, 0].tolist(), 'rowZ': Rw[:, 2].tolist(),
                                    'scale': float(S * top.S)}
                except (ValueError, IndexError, struct.error, KeyError) as e:
                    self.log('  light %s: attach point not built (%s)' % (ref['key'], e))
        norm = float(np.linalg.norm(direction)) or 1.0
        name = 'light|' + ref['key']
        self.lights.append({
            'form': ref['key'], 'base': ref['base'], 'edid': light['edid'], 'model': light['model'],
            'hasModel': int(bool(light['model'])), 'assetName': name, 'assetKey': rl.asset_key(name),
            'runtimeFormID': '%08X' % self.runtime_form_id(ref['key']), 'refFlags': ref['flags'],
            'flags': flags, 'radius': int(light['radius']), 'color': int(light['color']),
            'fade': float(light['fade']), 'fov': float(light['fov']),
            'xrds': float(over['xrds']) if has_xrds else None,
            'xligFade': float(over['xlig_fade']) if has_xlig else None,
            'xligFov': float(xlig_fov) if has_xlig else None,
            'gobo': light['gobo'], 'pos': pos.tolist(), 'refPos': list(ref['pos']), 'rot': list(ref['rot']),
            'dir': (direction / norm).tolist(), 'posSource': pos_source, 'attached': attached})

    # ---- output ----

    def close(self):
        self.vertex_file.close()
        self.texture_file.close()


def write_host_scene(path, ex, cell):
    """host_scene.txt: one record per line, tokens separated by spaces, strings as enc() tokens."""
    L = ['cellviewer %d' % FORMAT_VERSION, 'cell %s %s' % (enc(cell['edid']), enc(cell['key']))]
    for t in ex.texture_rows:
        L.append('texture %d %016X %d %d %d %d %d %d %d %d' % (
            t['id'], t['hash'], t['width'], t['height'], t['mips'], t['format'], t['vkFormat'], t['encoding'],
            t['offset'], t['size']))
    for m in ex.material_rows:
        L.append('material %d %016X %d %d %d %d %s %s %d %d %d %d %d %d %d %d %s %s' % (
            m['id'], m['hash'], m['albedo'], m['normal'], m['rough'], m['emissive'],
            ' '.join(num(x) for x in m['emissiveColor']), num(m['emissiveIntensity']), m['emissiveKind'],
            m['alphaTest'], m['alphaOp'], m['alphaRef'], m['blend'], m['src'], m['dst'], m['vertexColors'],
            ' '.join(num(x) for x in m['albedoConstant']), num(m['roughnessConstant'])))
    # A mesh line ends with its material path, shape name and flags, an instance line with its reference's index,
    # for the window rule (src/window_lights.h).
    for m in ex.mesh_rows:
        L.append('mesh %d %016X %d %d %d %d %d %s %s %d %d %d' % (
            m['id'], m['hash'], m['material'], m['vertexOffset'], m['vertexCount'], m['indexOffset'],
            m['indexCount'], enc(m.get('source', '')), enc(m.get('shape', '')), m.get('effect', 0), m.get('emits', 0),
            m.get('additive', 0)))
    for i in ex.instances:
        L.append('instance %d %d %s %d' % (i['mesh'], i['doubleSided'], ' '.join(num(x) for x in i['transform']),
                                           i.get('refIndex', -1)))
    for r in ex.refs:
        L.append('ref %s %s %s %s %d %s %s %s' % (
            enc(r['form']), enc(r['base']), enc(r['model']), r['modelHash'], r['flags'],
            ' '.join(num(x) for x in r['pos']), ' '.join(num(x) for x in r['rot']), num(r['scale'])))
    for li in ex.lights:
        def opt(v):
            return '-' if v is None else num(v)
        L.append('light %s %s %d %s %s %s %d %d %d %d %s %s %s %s %s %s %s %s %s' % (
            enc(li['form']), enc(li['base']), li['hasModel'], enc(li['assetName']), li['assetKey'],
            li['runtimeFormID'], li['refFlags'], li['flags'], li['radius'], li['color'], num(li['fade']),
            num(li['fov']), opt(li['xrds']), opt(li['xligFade']), opt(li['xligFov']), enc(li['gobo']),
            ' '.join(num(x) for x in li['pos']), ' '.join(num(x) for x in li['refPos']),
            ' '.join(num(x) for x in li['dir'])))
        a = li['attached']
        if a:
            L.append('attached %d %s %s %s %s %s' % (
                a['row'], num(a['gain']), ' '.join(num(x) for x in a['origin']),
                ' '.join(num(x) for x in a['rowX']), ' '.join(num(x) for x in a['rowZ']), num(a['scale'])))
    with open(path, 'w', encoding='ascii', newline='\n') as f:
        f.write('\n'.join(L) + '\n')


def find_cell(world, name):
    low = name.lower()
    hits = [k for k, c in world.cells.items() if c['edid'].lower() == low or k == low]
    if not hits:
        raise SystemExit('no cell with the editor ID or form key %r' % name)
    return hits[0]


def export(data_dir, cell_name, out_dir, log=print):
    t0 = time.time()
    world = rl.World(data_dir)
    log('records and archives loaded in %.0f s' % (time.time() - t0))
    key = find_cell(world, cell_name)
    cell = world.cells[key]
    if not cell['interior']:
        log('warning: %s is an exterior cell; terrain, LOD and neighbors are not exported' % cell['edid'])
    os.makedirs(out_dir, exist_ok=True)
    ex = Exporter(world, out_dir, log)
    refs = [r for r in world.refs if r['cell'] == key]
    t1 = time.time()
    for r in refs:
        ex.add_reference(r)
        if r['base'] in world.ligh:
            ex.add_light(r)
    ex.close()
    log('references %d, instances %d, meshes %d, materials %d, textures %d, lights %d (%.0f s)' % (
        len(refs), len(ex.instances), len(ex.mesh_rows), len(ex.material_rows), len(ex.texture_rows),
        len(ex.lights), time.time() - t1))
    write_host_scene(os.path.join(out_dir, 'host_scene.txt'), ex, cell)
    pts = np.array([r['pos'] for r in refs], float) if refs else np.zeros((1, 3))
    scene = {
        'format': FORMAT_VERSION, 'cell': {'edid': cell['edid'], 'key': key, 'interior': cell['interior']},
        'data': os.path.abspath(data_dir), 'exported': time.strftime('%Y-%m-%d %H:%M:%S'),
        'fixtureTable': fixture_table.digest(FIXTURE_TABLE),
        'fillTable': fixture_table.digest(fill_lights.DEFAULT_OUT),
        'bounds': {'min': pts.min(0).tolist(), 'max': pts.max(0).tolist()},
        'counts': {'references': len(refs), 'instances': len(ex.instances), 'meshes': len(ex.mesh_rows),
                   'materials': len(ex.material_rows), 'textures': len(ex.texture_rows), 'lights': len(ex.lights),
                   'triangles': int(sum(ex.mesh_rows[i['mesh']]['indexCount'] // 3 for i in ex.instances)),
                   'textureBytes': ex.texture_at, 'meshBytes': ex.vertex_at},
        'skipped': dict(sorted(ex.skipped.items())),
        'missingTextures': sorted(ex.missing_textures),
        'lights': ex.lights, 'references': ex.refs, 'materials': ex.material_rows,
        'textures': [{k: v for k, v in t.items() if k not in ('offset', 'hash')} for t in ex.texture_rows],
        'meshes': [{k: v for k, v in m.items() if not k.endswith(('Offset',)) and k != 'hash'}
                   for m in ex.mesh_rows],
    }
    with open(os.path.join(out_dir, 'scene.json'), 'w', encoding='utf-8') as f:
        json.dump(scene, f, indent=1)
    log('wrote %s (%.0f MiB of textures, %.0f MiB of meshes) in %.0f s' % (
        out_dir, ex.texture_at / 2 ** 20, ex.vertex_at / 2 ** 20, time.time() - t0))
    return scene
