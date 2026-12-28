"""Placed LIGH references without a model that serve a separate fixture beside them.

The game's records do not say which light belongs to which lamp. A light is a
fixture's own only where all of this holds:
  - the fixture's model has a rule (fixtures.PLACED), which gives its glow;
  - the light is not a fill by its flags (non-specular, ambient only) or name;
  - its offset from the glow, in the fixture's space, is an offset the model
    repeats across the game (a peak over all placements), or, for a pole lamp,
    on the pole's axis between that offset and the head;
  - no second light fits that fixture as well;
  - nothing of the cell stands inside the new emitter or between it and the
    game's position.
Every other placed light stays where the game has it, with the test it failed.
"""

import collections
import math
import re

import numpy as np

import emitters
import fitting
import fixtures
import game_data as gd
import geometry
import solve
from emitters import Emitter

# LIGH flags of lights that only fill: non-specular and ambient only.
FILL_FLAGS = 0x8000 | 0x100000
FILL_NAMES = re.compile(r'fill|bounce|amb|fog|caustic|water|fungus|godray|skylight|sunlight|moon|'
                        r'fire(?!01nsflicker|01ns)|explo|muzzle|lightning', re.I)

REACH = 200.0            # from a glowing piece to a light that may be its own
PEAK = 14.0              # around an offset, for the count of placements that repeat it
PEAK_MIN = 5             # placements that make an offset a pattern
PEAK_SHARE = 0.4         # of the main peak, for another offset to count
NEAR_OFFSET = 30.0       # offsets within this are at the fixture itself
FAR_MIN = 12             # placements that make a farther offset a pattern
FAR_SECOND_MIN = 25      # and those that make it a second pattern
FAR_SECOND_SHARE = 0.6
PEAKS_MAX = 3
TIE = 0.15               # scores this close are two lights for one fixture
TOGETHER = 6.0           # lights this close are one fixture's pair
FIXTURES_MAX = 10        # per light
WORLD_TYPES = {'STAT', 'SCOL', 'MSTT', 'DOOR', 'FURN', 'ACTI', 'CONT', 'TERM'}


def fill_reason(light):
    if light['flags'] & FILL_FLAGS:
        return 'a fill light (non-specular or ambient only)'
    if FILL_NAMES.search(light['edid']):
        return 'a fill or effect light by its name'
    return None


class FixtureModel:
    def __init__(self, archives, path, rule, refs):
        self.path, self.rule, self.refs = path, rule, refs
        self.surfs = geometry.surfaces(archives, gd.Model(archives.read(path), path))
        self.fx = solve.Fixture(self.surfs)
        self.why = ''
        kind, select, o = rule.parts[0]
        if kind == 'exact':
            self.centers = np.array([o['center']], float)
        else:
            sels = self.fx.pieces(select, o.get('split', True), o.get('gap', 0.3))
            self.centers = np.array([s.center for s in sels]).reshape(-1, 3)
            if not sels:
                self.why = 'no glowing geometry in the model'
        self.peaks, self.tol = [], []
        self.spot_peaks, self.spot_tol = [], []  # offsets only spots repeat
        self.fits = {}

    def learn(self, offsets, spot_offsets=()):
        """The offsets that repeat. `offsets` holds (fixture index, offset) of every light,
        `spot_offsets` those of the spots alone."""
        self.peaks, self.tol = self._learn(offsets)
        # A spot can repeat an offset of its own that the round lights beside the same
        # fixtures hide: the hanging ceiling lamp has a round light at the bulb and a spot at
        # the top of the shade, 13 units apart. A spot peak outside every shared peak's
        # tolerance counts for spots.
        for p, t in zip(*self._learn(spot_offsets)):
            if self.peaks and all(np.linalg.norm(p - q) > tq for q, tq in zip(self.peaks, self.tol)):
                self.spot_peaks.append(p)
                self.spot_tol.append(t)

    def _learn(self, offsets):
        peaks, tol = [], []
        if not offsets:
            return peaks, tol
        who = np.array([o[0] for o in offsets])
        e = np.array([o[1] for o in offsets])
        counts = np.array([len(set(who[(np.abs(e - p) < PEAK).all(1) &
                                       (np.linalg.norm(e - p, axis=1) < PEAK)]))
                           for p in e])
        main = int(counts.max())
        if main < PEAK_MIN:
            return peaks, tol
        for i in np.argsort(-counts, kind='stable'):
            if counts[i] < max(PEAK_MIN, PEAK_SHARE * main) or len(peaks) >= PEAKS_MAX:
                break
            if any(np.linalg.norm(e[i] - p) < 2 * PEAK for p in peaks):
                continue
            near = np.linalg.norm(e - e[i], axis=1) < PEAK
            p = np.median(e[near], 0)
            far = float(np.linalg.norm(p))
            if far > NEAR_OFFSET:
                if not peaks and counts[i] < FAR_MIN:
                    break
                if peaks and (counts[i] < FAR_SECOND_MIN or counts[i] < FAR_SECOND_SHARE * main):
                    continue
            peaks.append(p)
            tol.append(float(np.clip(0.15 * far + 8, 10, 22)))
        return peaks, tol

    def fit(self, pieces, spot_axis=None):
        """The emitters for a set of pieces, in the model's space, at weight 1."""
        key = (pieces, None if spot_axis is None else tuple(np.round(spot_axis, 2)))
        if key in self.fits:
            return self.fits[key]
        rule = self.rule
        if spot_axis is not None:
            kind, select, o = rule.parts[0]
            if kind == 'exact':
                self.fits[key] = (None, 'a spot beside a fixed disk')
                return self.fits[key]
            opts = {k: v for k, v in o.items() if k in ('split', 'gap')}
            opts['radius'] = 3.0 if kind != 'flame' else 1.3
            opts.setdefault('split', True)
            rule = fixtures.Rule(fixtures.FIX, '', [('lens', select, opts)], **rule.opts)
        keep = None
        if len(pieces) < len(self.centers):
            wanted = self.centers[list(pieces)]
            keep = lambda sel: bool((np.linalg.norm(wanted - sel.center, axis=1) < 0.01).any())
        origin = self.centers[list(pieces)].mean(0)
        light = origin + (self.peaks[0] if self.peaks else 0)
        fit, why = solve.fit_parts(self.fx, rule, light, spot_axis, 45.0, 8.0, (), keep)
        if fit is None:
            self.fits[key] = (None, why)
            return self.fits[key]
        emits, picked = fit
        exact = rule.parts[0][0] == 'exact'
        seen, bad = [], []
        cone = None if spot_axis is None else (spot_axis, 45.0)
        for e, sel in zip(emits, picked):
            if not exact:
                flat = e.kind in ('disk', 'rect')
                hits = self.fx.fitter.intruders(e, None if flat else sel)
                if hits:
                    bad.append('fixture geometry inside the emitter')
            seen.append(emitters.visible(e, self.fx.scene, 256, cone))
        share = float(np.mean(seen))
        need = solve.SEE_OUT_SHADED if rule.opts.get('shaded') else solve.SEE_OUT
        if share < need:
            bad.append('only %.2f of the light gets out of the fixture' % share)
        self.fits[key] = (None, '; '.join(sorted(set(bad)))) if bad else ((emits, picked, share), '')
        return self.fits[key]

    def score(self, e, spot=False):
        """0 at a repeated offset, up to 1 for an offset that is still the fixture's own."""
        peaks, tol = self.peaks, self.tol
        if spot:
            peaks, tol = peaks + self.spot_peaks, tol + self.spot_tol
        best = float(min(np.linalg.norm(e - p) / t for p, t in zip(peaks, tol)))
        if best <= 1 or not self.rule.opts.get('floor'):
            return best
        # A pole lamp's light hangs on the pole, from its usual height up to the head.
        p, tol = self.peaks[0], self.tol[0]
        on_axis = e - p * float(np.clip(e @ p / max(float(p @ p), 1e-6), 0, 1))
        return 1.0 if np.linalg.norm(on_axis) <= tol else best


class World:
    """The solid geometry of a cell, from its references' models."""

    def __init__(self, archives, inv):
        self.archives = archives
        self.model_of = {}
        for path, users in inv['users'].items():
            for key, kind, _ in users:
                if kind in WORLD_TYPES and key not in self.model_of:
                    self.model_of[key] = path
        # A base with several model fields keeps its first, which MODL is.
        self.cache = {}
        self.cells = collections.defaultdict(list)
        for r in inv['refs']:
            if r[1] in self.model_of and not r[5] & 0x820:
                self.cells[r[2]].append(r)
        self.boxes = {}

    def model(self, path):
        hit = self.cache.get(path)
        if hit is not None:
            return hit
        tris = []
        try:
            d = self.archives.read(path)
            if d:
                m = gd.Model(d, path)
                for o in m.shapes():
                    s = o.shader
                    if not len(o.triangles) or s is None or o.skinned or o.flags & 1:
                        continue
                    if s['kind'] != 'BSLightingShaderProperty' or geometry.is_editor_marker(o):
                        continue
                    if s['flags'] & (1 << 15 | 1 << 26 | 1 << 27) or o.alpha_flags & 1:
                        continue  # refraction, decals and blends
                    if s['name'].lower().endswith('.bgsm'):
                        mat = gd.read_material(self.archives, s['name'])
                        if mat and (mat['decal'] or mat['blend'] or mat['refraction']):
                            continue
                    tris.append(o.points[o.triangles].astype(np.float32))
        except (ValueError, IndexError, OSError):
            tris = []
        t = np.concatenate(tris) if tris else np.zeros((0, 3, 3), np.float32)
        radius = float(np.linalg.norm(t.reshape(-1, 3), axis=1).max()) if len(t) else 0.0
        hit = self.cache[path] = (t, t.min(1), t.max(1), radius)
        return hit

    def around(self, cell, lo, hi, skip):
        """The world triangles that touch a box."""
        refs = self.cells.get(cell, [])
        if cell not in self.boxes:
            pos = np.array([r[3][:3] for r in refs]).reshape(-1, 3)
            reach = np.array([self.model(self.model_of[r[1]])[3] * r[4] for r in refs])
            self.boxes[cell] = (pos, reach)
        pos, reach = self.boxes[cell]
        if not len(refs):
            return np.zeros((0, 3, 3))
        gap = np.maximum(0, np.maximum(lo - pos, pos - hi))
        out = []
        center, half = (lo + hi) / 2, float(np.linalg.norm(hi - lo)) / 2
        hits = np.nonzero((gap * gap).sum(1) <= reach * reach)[0]
        # A switchable fixture stands twice at one place, lit and unlit (CeilingLampOn over
        # CeilingLamp), and the game shows one of them at a time: the skipped fixture's twin
        # is not geometry around its light.
        twins = [np.array(refs[i][3], float) for i in hits if refs[i][0] in skip]
        for i in hits:
            r = refs[i]
            if r[0] in skip:
                continue
            if any(np.abs(np.array(r[3], float) - t).max() < 0.01 for t in twins):
                continue
            tris, tlo, thi, _ = self.model(self.model_of[r[1]])
            if not len(tris):
                continue
            rot = gd.euler_matrix(r[3][3:])
            local = (center - np.array(r[3][:3])) @ rot / r[4]
            h = half / r[4]
            near = (tlo <= local + h).all(1) & (thi >= local - h).all(1)
            if near.any():
                w = np.array(r[3][:3]) + r[4] * (tris[near].astype(float) @ rot.T)
                keep = (w.min(1) <= hi).all(1) & (w.max(1) >= lo).all(1)
                out.append(w[keep])
        return np.concatenate(out) if out else np.zeros((0, 3, 3))


def _segments_clear(starts, end, tris):
    """Whether any segment from `starts` reaches `end` through the triangles."""
    if not len(tris):
        return True
    a, e1, e2 = tris[:, 0], tris[:, 1] - tris[:, 0], tris[:, 2] - tris[:, 0]
    for o in starts:
        d = end - o
        h = np.cross(d, e2)
        det = (e1 * h).sum(1)
        ok = np.abs(det) > 1e-9
        inv = 1 / np.where(ok, det, 1)
        s = o - a
        u = inv * (s * h).sum(1)
        q = np.cross(s, e1)
        v = inv * (q @ d)
        t = inv * (e2 * q).sum(1)
        # The game's point may itself lie on a surface.
        if not (ok & (u >= 0) & (v >= 0) & (u + v <= 1) & (t > 0.002) & (t < 0.98)).any():
            return True
    return False


class Pairing:
    def __init__(self, archives, inv):
        self.archives, self.inv = archives, inv
        self.ligh = inv['ligh']
        self.world = World(archives, inv)
        self.models = {}
        self.open_models = collections.Counter()
        self.status = {}          # light reference: (status, why)
        self.placed = {}          # light reference: the result
        self.ambiguous = {}

    def find_models(self):
        by_model = collections.defaultdict(list)
        for r in self.inv['refs']:
            if r[5] & 0x20:
                continue
            path = self.world.model_of.get(r[1])
            if path:
                by_model[path].append(r)
        for path, refs in sorted(by_model.items()):
            rule = fixtures.rule_for(fixtures.PLACED, path) or fixtures.rule_for(fixtures.PLACED_OPEN, path)
            if rule is None or self.archives.read(path) is None:
                continue
            if rule.action == fixtures.OPEN:
                fm = FixtureModel(self.archives, path, fixtures.Rule(
                    fixtures.OPEN, '', [fixtures.part('bulb', 'glow', split=False)]), refs)
                fm.why = rule.why
            else:
                fm = FixtureModel(self.archives, path, rule, refs)
            if len(fm.centers):
                self.models[path] = fm

    def candidates(self):
        self.lights = {}
        by_cell = collections.defaultdict(list)
        for r in self.inv['refs']:
            base = self.ligh.get(r[1])
            if base is None or base['model'] or r[5] & 0x20:
                continue
            self.lights[r[0]] = r
            why = fill_reason(base)
            if why:
                self.status[r[0]] = (fixtures.LEAVE, why)
            else:
                self.status[r[0]] = (fixtures.LEAVE, 'no fixture with a repeated offset beside it')
                by_cell[r[2]].append(r)
        pos = {c: np.array([r[3][:3] for r in ls]) for c, ls in by_cell.items()}
        self.near = []
        for path, fm in self.models.items():
            offsets = []
            for r in fm.refs:
                ls = by_cell.get(r[2])
                if not ls:
                    continue
                rot, origin, scale = gd.euler_matrix(r[3][3:]), np.array(r[3][:3]), r[4]
                w = origin + scale * (fm.centers @ rot.T)
                d = np.linalg.norm(pos[r[2]][:, None] - w[None], axis=2)
                for i in np.nonzero(d.min(1) <= REACH * scale)[0]:
                    q = (pos[r[2]][i] - origin) @ rot / scale
                    piece = int(d[i].argmin())
                    e = q - fm.centers[piece]
                    offsets.append((len(self.near), e))
                    self.near.append((path, r, ls[i], piece, e))
            # One vote per placement.
            votes = [(int(self.near[n][1][0].split('|')[1], 16), e) for n, e in offsets]
            spots = [v for v, (n, _) in zip(votes, offsets) if self.ligh[self.near[n][2][1]]['spot']]
            fm.learn(votes, spots)

    def claims(self):
        by_fixture = collections.defaultdict(list)
        for path, fref, lref, piece, e in self.near:
            fm = self.models[path]
            if not fm.peaks:
                continue
            spot = self.ligh[lref[1]]['spot']
            score = fm.score(e, spot)
            if score > 1:
                continue
            key = (fref[0], spot, piece if fm.rule.opts.get('reach') else -1)
            # Matched only through a spot's own offset: such a spot claims the fixture only
            # where no light at a shared offset does.
            own = spot and fm.score(e) > 1
            by_fixture[key].append((float(score), path, fref, lref, piece, own))
        self.claimed = collections.defaultdict(dict)  # light: fixture: (path, reference, piece)
        for key, cands in sorted(by_fixture.items()):
            if not all(c[5] for c in cands):
                cands = [c for c in cands if not c[5]]
            cands.sort(key=lambda c: (c[0], c[3][0]))
            best = cands[0]
            fm = self.models[best[1]]
            at = np.array(best[3][3][:3])
            pair = [c for c in cands if np.linalg.norm(np.array(c[3][3][:3]) - at) <= TOGETHER]
            rivals = [c for c in cands if c not in pair and c[0] - best[0] < TIE]
            if fm.rule.action == fixtures.OPEN:
                for c in pair:
                    self.ambiguous.setdefault(c[3][0], 'beside %s: %s' % (
                        c[1].rsplit('/', 1)[-1], fm.why))
                continue
            if rivals:
                for c in pair + rivals:
                    self.ambiguous[c[3][0]] = 'two lights fit one %s as well' % c[1].rsplit('/', 1)[-1]
                continue
            for c in pair:
                self.claimed[c[3][0]][c[2][0]] = (c[1], c[2], c[4])
        # A fixture of several bulbs shares them among the lights that claimed it.
        self.pieces = {}
        owners = collections.defaultdict(dict)
        for lkey, fx in self.claimed.items():
            if lkey in self.ambiguous:
                continue
            for fkey, (path, fref, piece) in fx.items():
                owners[(fkey, self.ligh[self.lights[lkey][1]]['spot'])][lkey] = (path, fref)
        for (fkey, spot), who in sorted(owners.items()):
            path, fref = next(iter(who.values()))
            fm = self.models[path]
            rot, origin, scale = gd.euler_matrix(fref[3][3:]), np.array(fref[3][:3]), fref[4]
            w = origin + scale * (fm.centers @ rot.T)
            keys = sorted(who)
            pos = np.array([self.lights[k][3][:3] for k in keys])
            d = np.linalg.norm(w[:, None] - pos[None], axis=2)
            got = collections.defaultdict(list)
            for p in range(len(w)):
                close = d[p].min()
                if len(w) > 1 and fm.rule.opts.get('reach') and close > REACH * scale:
                    continue
                for j in np.nonzero(d[p] <= close + TOGETHER)[0]:
                    got[keys[j]].append(p)
            for k in keys:
                self.pieces[(k, fkey)] = tuple(got[k]) if got[k] else (int(d[:, keys.index(k)].argmin()),)

    def resolve(self):
        for lkey in sorted(set(self.claimed) | set(self.ambiguous)):
            why = self.ambiguous.get(lkey)
            if why is None:
                why = self._resolve(lkey)
            if why:
                self.status[lkey] = (fixtures.OPEN, why)
            else:
                self.status[lkey] = (fixtures.FIX, '')

    def _resolve(self, lkey):
        lref = self.lights[lkey]
        base = self.ligh[lref[1]]
        fx = self.claimed[lkey]
        if len(fx) > FIXTURES_MAX:
            return 'more than %d fixtures claim the light' % FIXTURES_MAX
        light = np.array(lref[3][:3])
        axis = gd.euler_matrix(lref[3][3:])[:, 0] if base['spot'] else None
        links, world = [], []
        floor = None
        shaded = False
        for fkey, (path, fref, _) in sorted(fx.items()):
            fm = self.models[path]
            rot, origin, scale = gd.euler_matrix(fref[3][3:]), np.array(fref[3][:3]), fref[4]
            local_axis = None if axis is None else axis @ rot
            if axis is not None:
                # A spot of a fixture points out of it.
                q = (light - origin) @ rot / scale - fm.centers.mean(0)
                if np.linalg.norm(q) > 8 and q @ local_axis < 0.5 * np.linalg.norm(q):
                    return 'the spot does not point out of %s' % path.rsplit('/', 1)[-1]
            fit, why = fm.fit(self.pieces[(lkey, fkey)], local_axis)
            if fit is None:
                return '%s: %s' % (path.rsplit('/', 1)[-1], why)
            emits, _, seen = fit
            shaded |= bool(fm.rule.opts.get('shaded'))
            if fm.rule.opts.get('floor') and len(fx) == 1:
                floor = float(origin[2])
            links.append({'fixture': fkey, 'base': fref[1], 'model': path, 'emits': emits, 'seen': seen,
                          'light': (light - origin) @ rot / scale, 'scale': scale,
                          'pieces': self.pieces[(lkey, fkey)]})
            world.append([e.scaled(rot, origin, scale) for e in emits])
        flat = [e for w in world for e in w]
        pieces = sum(e.weight for e in flat)
        for e in flat:
            e.weight /= pieces
        spot = axis if base['spot'] and all(e.kind == 'sphere' for e in flat) else None
        rule = fitting.balance(flat, light, floor, spot)
        if not all(math.isfinite(e.k) and e.k > 0 for e in flat):
            return 'no radiance scale'

        lo = np.min([e.bounds()[0] for e in flat] + [light], 0) - 1
        hi = np.max([e.bounds()[1] for e in flat] + [light], 0) + 1
        tris = self.world.around(lref[2], lo, hi, set(fx))
        for e in flat:
            small = e
            if e.kind == 'sphere' and e.a > 0.6:
                small = Emitter('sphere', e.c, e.a - 0.15)
            if emitters.inside(small, tris).any():
                return 'other geometry of the cell is inside the emitter'
            starts = [e.c + e.axis * 0.4]
            if e.kind != 'sphere':
                side = e.a * 0.4 + 0.1
                starts += [starts[0] + e.x * side, starts[0] - e.x * side]
            else:
                starts += [e.c + e.x * e.a, e.c - e.x * e.a, e.c + e.y * e.a, e.c - e.y * e.a]
            if np.linalg.norm(light - e.c) > 8 and not _segments_clear(starts, light, tris):
                return 'cell geometry stands between the fixture and the light'
        at = 0
        for ln, w in zip(links, world):
            first, unit = w[0], ln['emits'][0]
            # One gain per link: each emitter's k is this times its own weight over its projected area.
            ln['gain'] = first.k * first.projected / unit.weight
            ln['world'] = w
            at += len(w)
        self.placed[lkey] = {'ref': lref, 'base': base, 'links': links, 'spot': base['spot'],
                             'rule': rule, 'flux': fitting.flux_ratio(flat), 'emitters': at,
                             'shaded': shaded, 'world_tris': len(tris),
                             'moved': float(np.linalg.norm(light - np.mean([e.c for e in flat], 0)))}
        return None


def pair(archives, inv):
    p = Pairing(archives, inv)
    p.find_models()
    p.candidates()
    p.claims()
    p.resolve()
    return p
