"""Finds every way the official game makes a light.

A light comes from one generator (docs/LIGHTS.md). It is reached from a placed
LIGH reference, from an addon node in a model, and from code that hands it an
effect's model (explosions, projectiles, magic effects, hazards). The
generator takes the first NiLight below the attach node. A reference's load
also registers the NiPointLights of a model with BSXFlags bit 11
(0x1404FFF30 to 0x140520220).
"""

import collections
import concurrent.futures
import os
import struct

import numpy as np

import game_data as gd

ATTACH_NAMES = ('p-attachlightoverride', 'p-attachlight')

# Record types whose models are one-shot or carried effects.
EFFECT_TYPES = {'EXPL', 'PROJ', 'MGEF', 'HAZD', 'SPEL', 'ENCH', 'IPCT'}


def attach_node(model, start=None):
    """The generator's attach node below `start`: its transform, parent and name."""
    start = start or model.root
    subtree = []

    def collect(o):
        subtree.append(o)
        for k in o.kids:
            collect(k)

    collect(start)
    for wanted in ATTACH_NAMES:
        for o in subtree:
            if o.type not in gd.NODE_TYPES:
                continue
            for block in o.extra:
                for parent, name, rot, pos, scale in model.connects.get(block, ()):
                    # The name is matched after its two-character prefix.
                    if name[2:].lower() != wanted[2:]:
                        continue
                    node_name = 'p-' + wanted[2:]
                    for e in subtree:
                        if e.name.lower() == node_name and e.type in gd.NODE_TYPES:
                            return {'R': e.R, 'T': e.T, 'S': e.S, 'node': e, 'kind': wanted}
                    at = o
                    if parent:
                        for e in subtree:
                            if e.name.lower() == parent.lower() and e.type in gd.NODE_TYPES:
                                at = e
                                break
                    return {'R': at.R @ rot, 'T': at.T + at.S * (at.R @ pos),
                            'S': at.S * abs(scale), 'node': None, 'host': at, 'kind': wanted}
    return {'R': start.R, 'T': start.T, 'S': start.S, 'node': start,
            'kind': 'root' if start is model.root else 'node'}


def light_below(node):
    """The first NiLight below a node, which the generator uses in place of a new one."""
    if node is None:
        return None
    for k in node.kids:
        if k.type in gd.LIGHT_TYPES:
            return k
        hit = light_below(k) if k.type in gd.NODE_TYPES else None
        if hit is not None:
            return hit
    return None


_archives = None


def _open(data_dir):
    global _archives
    _archives = gd.Archives(data_dir)


def _scan(paths):
    out = []
    for path in paths:
        try:
            d = _archives.read(path)
            low = d.lower()
            if (b'bsvaluenode' not in low and b'light' not in low):
                continue
            # A block type or connect point is what matters, so names alone are not enough.
            if not any(t in low for t in (b'bsvaluenode', b'nipointlight', b'nispotlight',
                                          b'attachlight', b'niambientlight', b'nidirectionallight')):
                continue
            m = gd.Model(d, path)
            row = {'path': path, 'values': [], 'lights': [], 'attach': [], 'bsx': m.bsx}
            for o in m.order:
                if o.type == 'BSValueNode':
                    row['values'].append((o.name, o.value))
                elif o.type in gd.LIGHT_TYPES:
                    row['lights'].append((o.name, o.type))
            for points in m.connects.values():
                row['attach'] += [p[1] for p in points if 'attachlight' in p[1].lower()]
            if row['values'] or row['lights'] or row['attach']:
                out.append(row)
        except Exception as e:  # a model that does not parse is reported, never dropped
            out.append({'path': path, 'error': '%s: %s' % (type(e).__name__, e)})
    return out


def scan_models(data_dir, archives):
    paths = sorted(k for k in archives.general if k.endswith(('.nif', '.btr', '.bto')))
    chunks = [paths[i:i + 1500] for i in range(0, len(paths), 1500)]
    out, jobs = [], max(1, min(12, (os.cpu_count() or 2) // 2))
    with concurrent.futures.ProcessPoolExecutor(jobs, initializer=_open,
                                                initargs=(data_dir,)) as pool:
        for part in pool.map(_scan, chunks):
            out += part
    return len(paths), {r['path']: r for r in out}


def collect(data_dir):
    archives = gd.Archives(data_dir)
    records = {}
    plugins = gd.official_plugins(data_dir)
    for p in plugins:
        gd.load_records(p, records)

    inv = {'plugins': [os.path.basename(p).lower() for p in plugins],
           'damaged_archives': archives.damaged}
    ligh, addons = {}, {}
    users = collections.defaultdict(list)      # model: the base records that use it
    refs = []
    for key, r in records.items():
        if r.type == 'LIGH':
            ligh[key] = gd.parse_ligh(r)
    for key, r in records.items():
        if r.type in ('REFR', 'ACHR'):
            base = None
            pos = None
            scale = 1.0
            for tag, v in r.subs():
                if tag == 'NAME' and len(v) == 4:
                    base = r.form(struct.unpack('<I', v)[0])
                elif tag == 'XSCL':
                    scale, = struct.unpack('<f', v)
                elif tag == 'DATA' and len(v) == 24:
                    pos = struct.unpack('<6f', v)
            if base and pos:
                refs.append((key, base, r.cell, pos, scale, r.flags))
            continue
        edid, models, value, light = '', [], None, None
        for tag, v in r.subs():
            if tag == 'EDID':
                edid = gd.zstring(v)
            elif tag in ('MODL', 'MOD2', 'MOD3', 'MOD4', 'MOD5', 'NAM1', 'NAM2', 'DMDL', 'ANAM'):
                s = gd.zstring(v)
                if s.lower().endswith('.nif') and s.isprintable():
                    models.append(gd.normalize(s, 'meshes/'))
            elif r.type == 'ADDN' and tag == 'DATA' and len(v) == 4:
                value, = struct.unpack('<I', v)
            elif r.type == 'ADDN' and tag == 'LNAM' and len(v) == 4:
                light = r.form(struct.unpack('<I', v)[0])
        for m in set(models):
            users[m].append((key, r.type, edid))
        if r.type == 'ADDN' and value is not None:
            addons[value] = {'key': key, 'edid': edid, 'light': light,
                             'model': models[0] if models else ''}

    # Who names a LIGH, by any 4-byte field of any subrecord.
    by_local = collections.defaultdict(list)
    for key in ligh:
        by_local[int(key.split('|')[1], 16)].append(key)
    locals_ = np.array(sorted(by_local), dtype='<u4')
    lut = np.zeros(1 << 24, bool)
    lut[locals_] = True
    used = collections.defaultdict(set)
    for key, r in records.items():
        if r.type in ('REFR', 'ACHR', 'LIGH', 'CELL', 'WRLD', 'STAT', 'NPC_', 'SCOL', 'COBJ'):
            continue
        for tag, v in r.subs():
            if len(v) < 4 or tag in ('EDID', 'FULL', 'MODL', 'MODT', 'OBND'):
                continue
            for off in range(4):
                n = (len(v) - off) // 4
                if n <= 0:
                    break
                w = np.frombuffer(v, '<u4', n, off)
                w = w[w >> 24 < len(r.names)]
                for raw in w[lut[w & 0xFFFFFF]]:
                    target = r.form(int(raw))
                    if target in ligh:
                        used[target].add((r.type, key, tag))

    total, models = scan_models(data_dir, archives)
    inv.update(ligh=ligh, addons=addons, users=dict(users), refs=refs,
               used={k: sorted(v) for k, v in used.items()}, model_count=total, models=models,
               record_count=len(records),
               record_types={k: (r.type) for k, r in records.items() if r.type not in ('REFR', 'ACHR')})
    return archives, inv
