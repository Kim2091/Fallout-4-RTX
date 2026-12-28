"""Turns a fixture rule and a model into checked emitters."""

import math
import re
from functools import lru_cache

import numpy as np

import emitters
import fitting
import fixtures
import geometry
from emitters import Emitter

# The plugin's defaults for the sphere it sends without a correction.
RADIUS_FRACTION, MATCH, NEAR_BOOST, MAX_RADIUS = 0.025, 0.5, 64.0, 24.0

# What an emitter must keep.
SEE_OUT = 0.35           # of its light out of the fixture
SEE_OUT_SHADED = 0.08    # under a shade, where only the opening lets it out
SEE_OUT_AS_TODAY = 0.8   # or this much of what got out before
NEAR_GLOW = 8.0          # from the emitter's surface to the glow it stands for


def sphere_radius(fo4_radius):
    """The emitter radius the plugin gives a light with this FO4 radius."""
    r = max(fo4_radius * RADIUS_FRACTION, 0.5)
    return max(r, min(MATCH * fo4_radius / math.sqrt(NEAR_BOOST), MAX_RADIUS))


class Result:
    def __init__(self, status, why=''):
        self.status, self.why = status, why
        self.emits, self.checks = [], []
        self.selected = []       # per emitter, the Selection it covers
        self.rule = ''           # how the radiance was set
        self.flux = self.seen = self.seen_before = 0.0
        self.moved = 0.0
        self.before_inside = 0
        self.before_radius = 0.0
        self.shapes = []


class Fixture:
    """One model's submitted surfaces."""

    def __init__(self, surfs):
        self.surfs = surfs
        self.scene = geometry.Scene(surfs)
        self.fitter = fitting.Fitter(self.scene)

    def select(self, pattern):
        s = self.scene
        if pattern == 'glow':
            return np.nonzero(s.glow)[0]
        glow_only = pattern.startswith('g:')
        rx = re.compile(pattern[2:] if glow_only else pattern, re.I)
        wanted = np.array([bool(rx.fullmatch(x.name)) for x in s.surfs], bool)
        if not len(s.owner):
            return np.zeros(0, int)
        mask = wanted[s.owner]
        if glow_only:
            mask = mask & s.glow
        return np.nonzero(mask)[0]

    @lru_cache(maxsize=None)
    def pieces(self, select, split, gap):
        index = self.select(select)
        if not len(index):
            return []
        if not split:
            return [fitting.Selection(self.scene, index)]
        groups = fitting.components(self.scene.tris[index], gap)
        sels = [fitting.Selection(self.scene, index[g]) for g in groups]
        biggest = max(np.linalg.norm(s.hi - s.lo) for s in sels)
        return [s for s in sels if np.linalg.norm(s.hi - s.lo) >= 0.18 * biggest]


def piece_direction(sel, want, light):
    toward = light - sel.center
    if isinstance(want, str) and want == 'light':
        # The side of the piece's thinnest box axis that faces the game's light.
        axis = int((sel.hi - sel.lo).argmin())
        d = np.zeros(3)
        d[axis] = 1.0 if toward[axis] >= 0 else -1.0
        return d
    if isinstance(want, str) and want == 'normal':
        p = sel.points - sel.points.mean(0)
        d = np.linalg.eigh(p.T @ p)[1][:, 0]
        return d if d @ toward >= 0 else -d
    return np.asarray(want, float)


def fit_parts(fx, rule, light, spot_axis=None, cone=45.0, default=8.0, siblings=(), keep_piece=None):
    """The emitters of a rule, or a reason there are none."""
    out, picked = [], []
    fitter = fx.fitter
    for kind, select, o in rule.parts:
        if kind == 'exact':
            e = Emitter('disk', o['center'], o['radius'], axis=o['dir'], x=o['x'])
            out.append(e)
            index = fx.select(select)
            picked.append(fitting.Selection(fx.scene, index) if len(index) else None)
            continue
        if select is None:
            if kind == 'keep':
                e = fitter.keep(light, default)
            else:
                start = light
                r = o['radius']
                if spot_axis is None:
                    return None, 'the light is not a spot'
                if o.get('ahead'):
                    start = light + np.asarray(spot_axis) * r
                e = fitter.lens(start, spot_axis, r, o.get('push', 24.0), cone)
            if e is None:
                return None, 'no clear place for the emitter'
            out.append(e)
            picked.append(None)
            continue
        default_split = kind in ('bulb', 'tube', 'lamp', 'rect', 'disk', 'flame', 'lens')
        sels = fx.pieces(select, o.get('split', default_split), o.get('gap', 0.3))
        if 'near' in o:
            index = fx.select(select)
            if len(index):
                d = geometry.distances(light, fx.scene.tris[index])
                close = fx.scene.tris[index]
                keep = np.abs(close - light).max((1, 2)) <= o['near']
                keep |= d <= o['near'] * 0.3
                sels = [fitting.Selection(fx.scene, index[keep])] if keep.any() else []
        if not sels:
            return None, 'no glowing geometry matches %s' % select
        if o.get('count') and len(sels) != o['count']:
            return None, '%d pieces where %d were expected' % (len(sels), o['count'])
        if o.get('mine') and len(siblings) > 1:
            # Each piece goes to the nearest of the model's lights. A light with none takes its nearest.
            mine = [s for s in sels if np.linalg.norm(s.center - light) <=
                    min(np.linalg.norm(s.center - p) for p in siblings) + 1e-3]
            sels = mine or [min(sels, key=lambda s: np.linalg.norm(s.center - light))]
        if keep_piece is not None:
            sels = [s for s in sels if keep_piece(s)]
            if not sels:
                continue
        for sel in sels:
            e = None
            several = None
            if kind == 'bulb':
                e = fitter.bulb(sel, o.get('radius'))
            elif kind == 'flame':
                r = 1.3
                top = sel.center.copy()
                top[2] = sel.hi[2] + r + 0.3
                e = fitter.keep(top, r)
            elif kind == 'tube':
                several = fitter.tube(sel, o.get('axis'))
            elif kind == 'lamp':
                ball = fitter.bulb(sel)
                options = [x for x in (fitter.tube(sel, o.get('axis')), [ball] if ball else None) if x]
                if options:
                    seen = [sum(y.weight * emitters.visible(y, fx.scene, 128) for y in x) for x in options]
                    several = options[int(np.argmax(np.round(seen, 1)))]
            elif kind in ('rect', 'disk'):
                d = piece_direction(sel, o['dir'], light)
                e = fitter.flat(sel, kind, d, o.get('size'), o.get('push', 6.0), o.get('fill', 0.94))
                fill = o.get('fill', 0.94)
                while e is None and fill > 0.5:
                    fill -= 0.14
                    e = fitter.flat(sel, kind, d, None, o.get('push', 6.0), fill)
            elif kind == 'lens':
                axis = np.asarray(spot_axis if spot_axis is not None else piece_direction(sel, 'normal', light))
                front = float((sel.points @ axis).max())
                r = min(o['radius'], float(np.sort(sel.hi - sel.lo)[1]) / 2)
                start = sel.center + axis * (front - sel.center @ axis + r + fitting.GAP)
                e = fitter.lens(start, axis, r, o.get('push', 24.0), cone)
            if e is not None:
                several = [e]
            if not several:
                return None, 'no %s fits %s clear of the fixture' % (kind, select)
            out += several
            picked += [sel] * len(several)
    if not out:
        return None, 'no piece of the fixture belongs to this light'
    # A piece's weight is 1, shared by its emitters.
    total = sum(e.weight for e in out)
    for e in out:
        e.weight /= total
    return (out, picked), ''


def solve(fx, rule, light, radius, spot_axis=None, cone=45.0, floor=None, siblings=(),
          keep_piece=None, distance=fitting.RECEIVER):
    """Fits and checks one light of one fixture."""
    res = Result(fixtures.FIX)
    res.before_radius = before_r = sphere_radius(radius)
    cone_arg = (spot_axis, cone) if spot_axis is not None else None
    game = Emitter('sphere', light, before_r)
    fit, why = fit_parts(fx, rule, light, spot_axis, cone, before_r, siblings, keep_piece)
    if fit is None:
        res.status, res.why = fixtures.OPEN, why
        return res
    res.emits, res.selected = fit
    exact = rule.parts[0][0] == 'exact'
    flat = [e for e in res.emits if e.kind != 'sphere']
    at = light
    if exact and 'light_height' in rule.parts[0][2]:
        # The confirmed street lamp, on its axis.
        at = np.array([0.0, 0.0, rule.parts[0][2]['light_height']])
        floor = 0.0
    res.rule = fitting.balance(res.emits, at, floor, spot_axis if not flat else None, distance)
    res.moved = float(np.linalg.norm(light - sum(e.c * e.weight for e in res.emits)))
    res.seen_before = emitters.visible(game, fx.scene, 256, cone_arg)
    glow = fx.scene.tris[fx.scene.glow]
    shaded = rule.opts.get('shaded', False)
    bad = []
    seen = 0.0
    for e, sel in zip(res.emits, res.selected):
        hits = fx.fitter.intruders(e, sel if not (exact or e.kind in ('disk', 'rect')) else None)
        vis = emitters.visible(e, fx.scene, 256, cone_arg)
        seen += vis * e.weight
        target = sel.tris if sel is not None else glow
        gap = None
        if len(target):
            gap = float(geometry.distances(e.c, target).min())
            if e.kind in ('sphere', 'cylinder'):
                gap = max(gap - e.a, 0.0)
        res.checks.append({'inside': len(hits), 'seen': vis, 'gap': gap})
        if hits and not exact:
            names = {fx.surfs[fx.scene.owner[i]].name for i in hits}
            bad.append('%s inside the emitter' % ', '.join(sorted(names)))
        if sel is not None and gap is not None and not exact:
            limit = NEAR_GLOW + (max(e.a, e.b) / 2 if e.kind != 'sphere' else 0)
            if rule.parts[0][0] == 'lens':
                limit += 12
            if gap > limit:
                bad.append('%.1f from the glow' % gap)
    res.seen = seen
    one_piece = len({id(s) for s in res.selected}) == 1
    if (one_piece and not shaded and res.rule in ('flux', 'intensity along the emitters') and
            res.seen_before > 0.5 and SEE_OUT <= seen < 0.9 * res.seen_before):
        # The fixture's own cage or socket shades the smaller emitter, so as much gets out as before.
        for e in res.emits:
            e.k *= min(res.seen_before / seen, 2.0)
        res.rule += ', for the same light out'
    if 'gain' in rule.opts:
        for e in res.emits:
            e.k *= rule.opts['gain']
        res.rule += ', times %.4g' % rule.opts['gain']
    res.flux = fitting.flux_ratio(res.emits)
    need = SEE_OUT_SHADED if shaded else SEE_OUT
    if seen < need and seen < SEE_OUT_AS_TODAY * res.seen_before:
        bad.append('only %.2f of its light gets out' % seen)
    elif seen < SEE_OUT_SHADED:
        bad.append('sealed, %.2f of its light gets out' % seen)
    if not all(math.isfinite(e.k) and e.k > 0 for e in res.emits):
        bad.append('no radiance scale')
    if bad:
        res.status, res.why = fixtures.OPEN, '; '.join(sorted(set(bad)))
    return res


def check_unchanged(fx, rule, light, radius, spot_axis=None, cone=45.0):
    """Verifies a light that the rules call already correct."""
    res = Result(fixtures.SAME, rule.why)
    res.before_radius = r = sphere_radius(radius)
    game = Emitter('sphere', light, r)
    cone_arg = (spot_axis, cone) if spot_axis is not None else None
    res.seen = res.seen_before = emitters.visible(game, fx.scene, 256, cone_arg)
    hits = fx.fitter.intruders(game, None)
    res.before_inside = len(hits)
    if rule.opts.get('reference'):
        return res
    if hits:
        res.status, res.why = fixtures.OPEN, rule.why + ', but the %.1f sphere holds fixture geometry' % r
    elif res.seen < SEE_OUT:
        res.status, res.why = fixtures.OPEN, rule.why + ', but only %.2f gets out' % res.seen
    return res
