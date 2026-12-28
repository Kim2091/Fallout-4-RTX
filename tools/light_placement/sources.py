"""Each place in a model where the engine puts a light, built as the engine builds it."""

import numpy as np

import game_data as gd
import geometry
import inventory


class Source:
    def __init__(self, path, host, node, model):
        self.path = path          # ligh-model, addon or nif-light
        self.host = host          # the model's path
        self.node = node          # the addon node or NiLight that makes it, '' for a LIGH model
        self.model = model        # with the addon's and its light's models attached
        self.lights = []          # the LIGH records that use it
        self.addon = ''
        self.users = []
        self.anchor = None        # the NiLight's parent: name, R, T, S and the node it hangs from
        self.local = np.zeros(3)  # the NiLight in the anchor's space
        self.axis = np.array([1.0, 0, 0])  # the NiLight's +X in the anchor's space
        self.stored = False       # a light stored in the model
        self._surfaces = None

    @property
    def key(self):
        return '%s|%s|%s' % (self.path, self.host, self.node)

    @property
    def position(self):
        a = self.anchor
        return a['T'] + a['S'] * (a['R'] @ self.local)

    @property
    def direction(self):
        return self.anchor['R'] @ self.axis

    @property
    def spot(self):
        return self.path != 'nif-light' and any(x['spot'] for x in self.lights)

    @property
    def radius(self):
        return float(np.median([x['radius'] for x in self.lights])) if self.lights else 256.0

    def to_anchor(self, p):
        a = self.anchor
        return (np.asarray(p) - a['T']) @ a['R'] / a['S']

    def vector_to_anchor(self, v):
        return np.asarray(v) @ self.anchor['R']

    def surfaces(self, archives):
        if self._surfaces is None:
            self._surfaces = geometry.surfaces(archives, self.model)
        return self._surfaces


def attach_model(model, node, child):
    """Hangs a copy of `child` below `node`, as the addon path does."""
    root = child.root
    node.kids.append(root)

    def place(o, parent):
        o.parent = parent
        o.R = parent.R @ o.lr
        o.T = parent.T + parent.S * (parent.R @ o.lt)
        o.S = parent.S * o.ls
        if len(o.local_points):
            o.points = o.to_world(o.local_points)
        for k in o.kids:
            place(k, o)

    place(root, node)
    offset = 100000 * (1 + max(model.objects) // 100000)

    def renumber(o):
        o.block += offset
        o.children = [c + offset if c >= 0 else c for c in o.children]
        o.extra = [e + offset if e >= 0 else e for e in o.extra]
        model.objects[o.block] = o
        for k in o.kids:
            renumber(k)

    renumber(root)
    model.connects.update({k + offset: v for k, v in child.connects.items()})
    model.animated |= child.animated
    model.tracks += child.tracks
    model.poses += child.poses
    model.order = []
    model._order(model.root)


def set_anchor(src, start):
    at = inventory.attach_node(src.model, start)
    node = at['node']
    light = inventory.light_below(node)
    if light is not None:
        set_light(src, light)
        return
    host = node if node is not None else at['host']
    name = node.name if node is not None else 'p-' + at['kind'][2:]
    src.anchor = {'name': name, 'R': at['R'], 'T': at['T'], 'S': at['S'], 'host': host,
                  'kind': at['kind'], 'created': node is None}


def set_light(src, light):
    p = light.parent
    src.anchor = {'name': p.name, 'R': p.R, 'T': p.T, 'S': p.S, 'host': p, 'kind': 'stored light',
                  'created': False}
    src.local = np.array(light.lt, float)
    src.axis = light.lr[:, 0].copy()
    src.stored = True


def build(archives, inv):
    """Every attach source, and the ones that could not be built."""
    ligh, addons, users = inv['ligh'], inv['addons'], inv['users']
    out, failed = [], []

    def load(path):
        d = archives.read(path)
        if d is None:
            raise FileNotFoundError(path)
        return gd.Model(d, path)

    by_model = {}
    for x in ligh.values():
        if x['model']:
            by_model.setdefault(x['model'], []).append(x)
    used = set()
    for path, bases in sorted(by_model.items()):
        try:
            m = load(path)
            s = Source('ligh-model', path, '', m)
            s.lights, s.users = bases, users.get(path, [])
            set_anchor(s, m.root)
            if s.stored:
                node = inventory.attach_node(m)['node']
                used.add((path, inventory.light_below(node).block))
            out.append(s)
        except Exception as e:
            failed.append(('ligh-model', path, '', '%s: %s' % (type(e).__name__, e),
                           [x['key'] for x in bases]))

    for path, row in sorted(inv['models'].items()):
        values = [v for v in row.get('values', ()) if addons.get(v[1], {}).get('light')]
        if values:
            try:
                nodes = [o.block for o in load(path).order if o.type == 'BSValueNode' and
                         addons.get(o.value, {}).get('light')]
            except Exception as e:
                failed.append(('addon', path, '', repr(e), []))
                nodes = []
            seen = {}
            for block in nodes:
                m = load(path)
                node = m.objects[block]
                n = seen[node.name] = seen.get(node.name, -1) + 1
                label = '%s#%d' % (node.name, n)
                add = addons[node.value]
                light = ligh.get(add['light'])
                s = Source('addon', path, label, m)
                s.users, s.addon = users.get(path, []), add['edid']
                try:
                    if light is None:
                        raise ValueError('the LNAM is not a LIGH')
                    s.lights = [light]
                    for k in list(node.kids):
                        if k.name.startswith('BASE'):
                            k.flags |= 1
                    attached = [add['model']]
                    if not light['flags'] & 0x20:
                        attached.append(light['model'])
                    for child in attached:
                        if child and archives.read(child) is not None:
                            attach_model(m, node, load(child))
                    set_anchor(s, node)
                    out.append(s)
                except Exception as e:
                    failed.append(('addon', path, label, '%s: %s' % (type(e).__name__, e),
                                   [add['light']]))
        if row.get('lights') and row.get('bsx', 0) & 0x800:
            try:
                blocks = [o.block for o in load(path).lights() if o.type == 'NiPointLight']
            except Exception as e:
                failed.append(('nif-light', path, '', repr(e), []))
                continue
            for block in blocks:
                if (path, block) in used:
                    continue
                m = load(path)
                light = m.objects[block]
                s = Source('nif-light', path, '%s#%d' % (light.name, block), m)
                s.users = users.get(path, [])
                set_light(s, light)
                out.append(s)
    return out, failed
