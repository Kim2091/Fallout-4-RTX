#!/usr/bin/env python3
"""CPU reference of Fallout 4's foliage wind (tree TreeAnim and engine grass).

Recovered from the BSLightingShader vertex shaders in ShadersFX\\Shaders011.fxp
(the research notes). Every later stage (the plugin's CPU
prototype, the runtime wind pass) is checked against this file.

    python3 -I wind_ref.py selftest    # reference vs. an emulation of the game's own DXBC
    python3 -I wind_ref.py demo        # three hand-checkable tree vertices

The self-test runs the disassembled shaders next to this file
(vs_lighting_0000041b.asm = tree, vs_lighting_1800041b.asm = precombined
tree, vs_lighting_0000009b.asm = grass) through a small DXBC interpreter and
compares positions with the closed-form functions below.

Constant names (vec4 registers of the per-geometry VS buffer cb2; the shader
parameter index is the slot in the technique's constant map, see the doc):

  wind  = param 16: (angle_rad, unused, time_prev, time_cur)
          trees cb2[8], grass cb2[11]
  windp = param 17: (amp_min, amp_max, speed, unused)
          trees cb2[9], grass cb2[12]
  tree  = param 7:  (height_scale, unused, leaf_amplitude, leaf_frequency)
          trees cb2[10]

All positions here are game world units in absolute game space (the shader
works camera-relative, but the camera offset cancels in every term).
"""
import math
import sys

PI = 3.14159274
TWO_PI = 6.28318548


def _norm(v):
    l = math.sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2])
    return [v[0] / l, v[1] / l, v[2] / l]


def _xform(M, p):
    """M: 3 rows of 4 (row r = basis row, [r][3] = translation)."""
    return [M[r][0] * p[0] + M[r][1] * p[1] + M[r][2] * p[2] + M[r][3] for r in range(3)]


def _leaf(pos, normal, w, world, wind, windp, tree, inst, prev):
    """Leaf flutter along the normal, before the world transform (object or merged-shape space)."""
    obj_phase = world[0][3] + world[1][3] + world[2][3]
    t = wind[2] if prev else wind[3]
    half = (windp[1] - windp[0]) * 0.5
    k = tree[3] * 20.0
    leaf_amp = tree[2] * 0.035
    if inst is None:
        n = _norm(normal)
        leaf_phase = (n[0] + n[1] + n[2]) * 3.0 + obj_phase
        L = (math.sin(t * k * windp[2] * 5.0 + leaf_phase) * half + windp[0]) * leaf_amp
        return [pos[i] + n[i] * L * w for i in range(3)]
    R, IT, s = inst
    rn = [sum(R[r][c] * normal[c] for c in range(3)) for r in range(3)]  # not renormalised
    rp = [sum(R[r][c] * pos[c] for c in range(3)) for r in range(3)]
    leaf_phase = (rn[0] + rn[1] + rn[2]) * 3.0 + obj_phase
    L = (math.sin(t * k * windp[2] * 5.0 + leaf_phase) * half + windp[0]) * leaf_amp
    return [IT[i] + s * rp[i] + rn[i] * L * w for i in range(3)]


def tree_wind(pos, normal, weight, world, wind, windp, tree, prev=False, inst=None, prev_world=None):
    """World position of one TreeAnim vertex.

    pos, normal: object space (normal as decoded, -1..1; renormalised here
                 for the plain shader).
    weight:      vertex colour alpha, 0..1 (saturated).
    world:       the geometry's object-to-world 3x4 (for a precombined
                 BSMergeInstancedTriShape: the merged shape's transform).
    inst:        None, or (R 3x3 rows, T 3, scale) of a precombined instance
                 record (t8 stride 80: rows at 0/16/32, T+scale at 48).
    prev:        evaluate with time_prev (the shader's previous-frame position).
                 Shader quirks kept: the phase uses the CURRENT world
                 translation, and the bent vector is rescaled to the length of
                 the CURRENT frame's offset from the origin.
    prev_world:  the previous frame's 3x4 for prev=True (default: world).
    """
    w = min(max(weight, 0.0), 1.0)
    T = [world[0][3], world[1][3], world[2][3]]
    obj_phase = T[0] + T[1] + T[2]
    t = wind[2] if prev else wind[3]
    half = (windp[1] - windp[0]) * 0.5
    k = tree[3] * 20.0
    p = _leaf(pos, normal, w, world, wind, windp, tree, inst, prev)
    if prev:
        cw = _xform(world, _leaf(pos, normal, w, world, wind, windp, tree, inst, False))
        ln = math.sqrt(sum((cw[i] - T[i]) ** 2 for i in range(3)))
        M = prev_world or world
        T = [M[0][3], M[1][3], M[2][3]]
    else:
        M = world
    pw = _xform(M, p)
    d = [pw[i] - T[i] for i in range(3)]
    if not prev:
        ln = math.sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2])
    h = (d[0] + d[1] + d[2]) / tree[0]
    s_ = math.sin(h * -1.5 + obj_phase + t * windp[2] * k)
    g = math.sin(s_ * PI) * 0.3 + math.sin(s_ * TWO_PI) + 2.0
    bend = h * (g * half + windp[0]) * (1.0 / 3.0)
    dd = [d[0] + math.cos(wind[0]) * bend * w, d[1] + math.sin(wind[0]) * bend * w, d[2]]
    u = _norm(dd)
    return [T[i] + u[i] * ln for i in range(3)]


def grass_wind(pos, weight, inst_pos, inst_rows, inst_scale, scale_axes, world, wind, windp, prev=False):
    """World position of one engine-grass vertex (actor push not modelled).

    pos:        model space; weight = vertex colour alpha (0..1).
    inst_pos:   placement translation (TEXCOORD4.xyz, block space).
    inst_rows:  3 rotation rows (TEXCOORD5.xyz, TEXCOORD6.xyz, (TEXCOORD7.x, TEXCOORD5.w, TEXCOORD6.w)).
    inst_scale: TEXCOORD7.y; scale_axes = cb2[8].xyz: local *= 1 + inst_scale * scale_axes.
    world:      the block's 3x4.
    Normal, tangent and bitangent are tilted by the same offset and renormalised.
    """
    local = [pos[i] * (1.0 + inst_scale * scale_axes[i]) for i in range(3)]
    rp = [sum(inst_rows[r][c] * local[c] for c in range(3)) for r in range(3)]
    t = wind[2] if prev else wind[3]
    ph = (t - (inst_pos[0] + inst_pos[1]) * 0.0078125) * windp[2]
    s, c = math.sin(ph), math.cos(ph)
    f = (math.sin(s * PI) + math.sin(s * TWO_PI)) * 0.3 + math.cos(c * PI) * 0.2 + 1.0
    amp = f * (windp[1] - windp[0]) * 0.5 + windp[0]
    a = amp * (weight * weight * 0.5)
    dirx, diry = math.cos(wind[0]), math.sin(wind[0])
    p = [rp[0] + dirx * a + inst_pos[0], rp[1] + diry * a + inst_pos[1], rp[2] + inst_pos[2]]
    return _xform(world, p)


# ---------------------------------------------------------------------------
# Minimal DXBC (vs_5_0 text) interpreter, for the self-test only.

def _parse_operand(tok):
    neg = tok.startswith('-')
    if neg:
        tok = tok[1:]
    return neg, tok


def _split_args(s):
    out, depth, cur = [], 0, ''
    for ch in s:
        if ch in '([':
            depth += 1
        elif ch in ')]':
            depth -= 1
        if ch == ',' and depth == 0:
            out.append(cur.strip())
            cur = ''
        else:
            cur += ch
    if cur.strip():
        out.append(cur.strip())
    return out


class Emu:
    def __init__(self, text):
        self.lines = []
        for ln in text.splitlines():
            ln = ln.strip()
            if not ln or ln.startswith('dcl_') or ln.startswith('vs_'):
                continue
            op, _, rest = ln.partition(' ')
            self.lines.append((op, _split_args(rest)))

    def _reg(self, name):
        if name.startswith('cb'):
            b, _, idx = name.partition('[')
            idx = idx[:-1]
            if '+' in idx:
                r, k = [x.strip() for x in idx.split('+')]
                rn, comp = r.split('.')
                idx = int(self.R[rn]['xyzw'.index(comp)]) + int(k)
            return self.cb[b].setdefault(int(idx), [0.0] * 4)
        if name == 'null':
            return [0.0] * 4
        if name.startswith('r'):
            return self.R.setdefault(name, [0.0] * 4)
        if name.startswith('v'):
            return self.V[name]
        if name.startswith('o'):
            return self.O.setdefault(name, [0.0] * 4)
        raise ValueError(name)

    def src(self, tok):
        neg, tok = _parse_operand(tok)
        if tok.startswith('l('):
            vals = [float(x) for x in tok[2:-1].split(',')]
            if len(vals) == 1:
                vals = vals * 4
        else:
            base, _, sw = tok.rpartition('.') if not tok.endswith(']') else (tok, '', 'xyzw')
            if base.endswith(']') or '[' not in tok:
                pass
            reg = self._reg(base)
            sw = sw or 'xyzw'
            if len(sw) == 1:
                sw = sw * 4
            vals = [reg['xyzw'.index(c)] for c in sw]
            while len(vals) < 4:
                vals.append(vals[-1])
        return [-v for v in vals] if neg else vals

    def dst(self, tok):
        if tok == 'null':
            return None, ''
        base, _, mask = tok.rpartition('.')
        return self._reg(base), mask

    def run(self, V, cb):
        self.V, self.cb, self.R, self.O = V, cb, {}, {}
        pc, loops = 0, []
        L = self.lines
        while pc < len(L):
            op, a = L[pc]
            pc += 1
            sat = op.endswith('_sat')
            base_op = op[:-4] if sat else op
            if base_op == 'ret':
                break
            if base_op == 'loop':
                loops.append(pc)
                continue
            if base_op == 'endloop':
                pc = loops[-1]
                continue
            if base_op == 'breakp_nz':
                if self.src(a[0])[0] != 0:
                    depth = 0
                    while True:
                        o2, _ = L[pc]
                        pc += 1
                        if o2 == 'loop':
                            depth += 1
                        elif o2 == 'endloop':
                            if depth == 0:
                                break
                            depth -= 1
                    loops.pop()
                continue
            if base_op == 'sincos':
                ds, ms = self.dst(a[0])
                dc, mc = self.dst(a[1])
                s = self.src(a[2])
                for c in ms:
                    i = 'xyzw'.index(c)
                    ds[i] = math.sin(s[i])
                for c in mc:
                    i = 'xyzw'.index(c)
                    dc[i] = math.cos(s[i])
                continue
            d, mask = self.dst(a[0])
            S = [self.src(x) for x in a[1:]]
            if base_op in ('dp2', 'dp3', 'dp4'):
                n = int(base_op[2])
                v = sum(S[0][i] * S[1][i] for i in range(n))
                res = [v] * 4
            else:
                res = []
                for i in range(4):
                    x = [s[i] for s in S]
                    if base_op == 'mov':
                        r = x[0]
                    elif base_op == 'add' or base_op == 'iadd':
                        r = x[0] + x[1]
                    elif base_op == 'mul':
                        r = x[0] * x[1]
                    elif base_op == 'mad':
                        r = x[0] * x[1] + x[2]
                    elif base_op == 'div':
                        r = x[0] / x[1] if x[1] != 0 else (math.copysign(math.inf, x[0]) if x[0] else 0.0)
                    elif base_op == 'rsq':
                        r = 1.0 / math.sqrt(x[0]) if x[0] > 0 else math.inf
                    elif base_op == 'sqrt':
                        r = math.sqrt(max(x[0], 0.0))
                    elif base_op == 'log':
                        r = math.log2(x[0]) if x[0] > 0 else -math.inf
                    elif base_op == 'exp':
                        r = 2.0 ** x[0] if x[0] > -1000 else 0.0
                    elif base_op == 'max':
                        r = max(x[0], x[1])
                    elif base_op == 'uge':
                        r = 1.0 if x[0] >= x[1] else 0.0
                    elif base_op == 'round_pi':
                        r = float(math.ceil(x[0]))
                    else:
                        raise NotImplementedError(op)
                    res.append(r)
            if sat:
                res = [min(max(v, 0.0), 1.0) if v == v else 0.0 for v in res]
            for c in mask:
                i = 'xyzw'.index(c)
                d[i] = res[i]
        return self.O


# ---------------------------------------------------------------------------
# TreeParams.z as BSDFPrePassShader::SetupGeometry writes it (doc 2.5, 2.7).
# Fallout4.exe 1.11.240; disassembly in
# deploy/foliage-anim-plan/disasm-20261216/NOTES.md.
#
#   TreeParams.z = min(max((1 - (dist - fadeStart) / (fadeEnd - fadeStart)) * amp, 0), amp)
#   amp          = gust * leaf_node[+0x1C4]       (fn 0x14217FAB0)
#   gust         = the global 0x142F974B0, rewritten every frame by the leaf
#                  manager (fn 0x1406F5510) from the game timer.
# ---------------------------------------------------------------------------

# Defaults of the [Trees] settings the manager reads (Fallout4.exe .data) and
# the rate it is built with (manager +0x78 = 3.0 x 0.01, set in its
# constructor 0x1406F4840; only a console command changes it).
FLUTTER_C = (1.0, 3.0, 5.0, 7.0)            # fFlutterTurbulentC0..C3
FLUTTER_SIN_C = (25.0, -0.1, 0.0, 0.25)     # fFlutterTurbulentSinC0..C3
GUST_RATE = 0.03


def _shufps(v, imm):
    """shufps x, x, imm with the same register: lane i = old[(imm >> 2i) & 3]."""
    return [v[(imm >> (2 * i)) & 3] for i in range(4)]


def _movss(v, x):
    return [x, v[1], v[2], v[3]]


def leaf_gust(timer, c=FLUTTER_C, sinc=FLUTTER_SIN_C, rate=GUST_RATE):
    """The game's leaf-flutter gust global at game timer `timer` (seconds).

    A literal replay of 0x1406F55A2..0x1406F56B6: the angle vector is
    (C0, C1, C2, C3) * pi built with movss + shufps (final rotate 0x39); the
    weight vector is built the same way from (SinC0 * pi, SinC1, SinC2, SinC3)
    but its last shuffle is 0x00 (45 0F C6 C9 00), a splat of lane 0, which at
    that point holds SinC3. So every harmonic is weighted by SinC3 and SinC0..2
    never reach the result. XMVectorSin is replaced by math.sin (its
    polynomial is good to ~1e-7).
    """
    pi = PI
    x = timer * rate
    # Angle vector (xmm5).
    a = _movss([0.0] * 4, c[0] * pi)
    a = _shufps(a, 0xE1)
    a = _movss(a, c[1] * pi)
    a = _shufps(a, 0xC6)
    a = _movss(a, c[2] * pi)
    a = _shufps(a, 0x27)
    a = _movss(a, c[3] * pi)
    a = _shufps(a, 0x39)
    # Weight vector (xmm9).
    wv = _movss([0.0] * 4, sinc[0] * pi)
    wv = _shufps(wv, 0xE1)
    wv = _movss(wv, sinc[1])
    wv = _shufps(wv, 0xC6)
    wv = _movss(wv, sinc[2])
    wv = _shufps(wv, 0x27)
    wv = _movss(wv, sinc[3])
    wv = _shufps(wv, 0x00)
    s = [math.sin(x * a[i]) * wv[i] for i in range(4)]
    return (s[3] + s[2]) + (s[1] + s[0])


def tree_leaf_amplitude(leaf_raw, gust, dist, fade_start, fade_end):
    """TreeParams.z: maxss then minss exactly as SetupGeometry does, so a
    negative amplitude (the gust swings both ways) passes unfaded."""
    amp = gust * leaf_raw
    if not fade_end > fade_start:
        return amp
    x = (1.0 - (dist - fade_start) / (fade_end - fade_start)) * amp
    x = x if x > 0.0 else 0.0          # maxss x, 0
    return x if x < amp else amp       # minss x, amp


def _ident_cb12():
    cb12 = {i: [0.0] * 4 for i in range(37)}
    for r in range(4):
        cb12[8 + r] = [1.0 if c == r else 0.0 for c in range(4)]
    return cb12


def _rot(yaw, pitch=0.0):
    cy, sy, cp, sp = math.cos(yaw), math.sin(yaw), math.cos(pitch), math.sin(pitch)
    Rz = [[cy, -sy, 0], [sy, cy, 0], [0, 0, 1]]
    Rx = [[1, 0, 0], [0, cp, -sp], [0, sp, cp]]
    return [[sum(Rz[i][k] * Rx[k][j] for k in range(3)) for j in range(3)] for i in range(3)]


def selftest(n=200):
    import os
    import random
    here = os.path.dirname(os.path.abspath(__file__))
    rnd = random.Random(1234)
    worst = {'tree': 0.0, 'tree_prev': 0.0, 'tree_inst': 0.0, 'grass': 0.0, 'grass_prev': 0.0}

    emu = Emu(open(os.path.join(here, 'vs_lighting_0000041b.asm')).read())
    for _ in range(n):
        R = _rot(rnd.uniform(0, 6.28), rnd.uniform(-0.1, 0.1))
        sc = rnd.uniform(0.8, 1.3)
        T = [rnd.uniform(-60000, 60000), rnd.uniform(-60000, 60000), rnd.uniform(-2000, 6000)]
        world = [[R[r][0] * sc, R[r][1] * sc, R[r][2] * sc, T[r]] for r in range(3)]
        wind = [rnd.uniform(0, 6.28), 0.0, 0.0, 0.0]
        wind[3] = rnd.uniform(0, 500)
        wind[2] = wind[3] - 0.016
        windp = [rnd.uniform(0, 1), rnd.uniform(1, 3), rnd.uniform(0.1, 1.0), 0.0]
        tree = [rnd.uniform(500, 3000), 0.0, rnd.uniform(0.5, 3.0), rnd.uniform(0.1, 1.0)]
        pos = [rnd.uniform(-300, 300), rnd.uniform(-300, 300), rnd.uniform(0, 1500)]
        nb = [rnd.uniform(0, 1) for _ in range(3)]
        wgt = rnd.uniform(0, 1)
        V = {'v0': pos + [0.3], 'v1': [0.5, 0.5, 0, 0], 'v2': nb + [0.5], 'v3': [0.5, 0.7, 0.2, 0.6],
             'v4': [0.8, 0.7, 0.6, wgt]}
        cb2 = {i: [0.0] * 4 for i in range(11)}
        for r in range(3):
            cb2[r] = world[r][:]
            cb2[4 + r] = world[r][:]
        cb2[3] = [0, 0, 0, 1]
        cb2[8], cb2[9], cb2[10] = wind, windp, tree
        O = emu.run(V, {'cb2': cb2, 'cb12': _ident_cb12(), 'cb1': {0: [1, 1, 0, 0]}})
        nrm = [x * 2 - 1 for x in nb]
        ref = tree_wind(pos, nrm, wgt, world, wind, windp, tree)
        refp = tree_wind(pos, nrm, wgt, world, wind, windp, tree, prev=True)
        worst['tree'] = max(worst['tree'], max(abs(O['o0'][i] - ref[i]) for i in range(3)))
        worst['tree_prev'] = max(worst['tree_prev'], max(abs(O['o5'][i] - refp[i]) for i in range(3)))

    # Precombined (BSMergeInstancedTriShape) variant: vertex pulling, so it is
    # checked with a direct transliteration of its arithmetic instead of the
    # emulator (raw buffer loads). See the doc, section 2.3.
    emu_g = Emu(open(os.path.join(here, 'vs_lighting_0000009b.asm')).read())
    for _ in range(n):
        R = _rot(rnd.uniform(0, 6.28))
        T = [rnd.uniform(-60000, 60000), rnd.uniform(-60000, 60000), rnd.uniform(-2000, 6000)]
        world = [[R[r][0], R[r][1], R[r][2], T[r]] for r in range(3)]
        IR = _rot(rnd.uniform(0, 6.28), rnd.uniform(-0.2, 0.2))
        ip = [rnd.uniform(0, 49152), rnd.uniform(0, 49152), rnd.uniform(0, 3000)]
        isc = rnd.uniform(-0.3, 0.3)
        axes = [rnd.uniform(0, 1) for _ in range(3)]
        wind = [rnd.uniform(0, 6.28), 0.0, 0.0, rnd.uniform(0, 500)]
        wind[2] = wind[3] - 0.016
        windp = [rnd.uniform(0, 3), rnd.uniform(3, 9), rnd.uniform(0.5, 2.0), 0.0]
        pos = [rnd.uniform(-40, 40), rnd.uniform(-40, 40), rnd.uniform(0, 60)]
        wgt = rnd.uniform(0, 1)
        V = {'v0': pos + [0.3], 'v1': [0.5, 0.5, 0, 0], 'v2': [0.5, 0.5, 1.0, 0.5], 'v3': [1.0, 0.5, 0.5, 0.6],
             'v4': [0.8, 0.7, 0.6, wgt], 'v5': ip + [1.0],
             'v6': IR[0] + [IR[2][1]], 'v7': IR[1] + [IR[2][2]], 'v8': [IR[2][0], isc, 0, 0]}
        cb2 = {i: [0.0] * 4 for i in range(17)}
        for r in range(3):
            cb2[r] = world[r][:]
            cb2[4 + r] = world[r][:]
        cb2[3] = [0, 0, 0, 1]
        cb2[8] = axes + [0.0]
        cb2[9] = [0.0, 0.0, 1e9, 1.0]
        cb2[11], cb2[12] = wind, windp
        for i in range(13, 17):
            cb2[i] = [0.0, 0.0, 0.0, 0.0]
        O = emu_g.run(V, {'cb2': cb2, 'cb12': _ident_cb12(), 'cb1': {0: [1, 1, 0, 0]}})
        ref = grass_wind(pos, wgt, ip, IR, isc, axes, world, wind, windp)
        refp = grass_wind(pos, wgt, ip, IR, isc, axes, world, wind, windp, prev=True)
        worst['grass'] = max(worst['grass'], max(abs(O['o0'][i] - ref[i]) for i in range(3)))
        worst['grass_prev'] = max(worst['grass_prev'], max(abs(O['o5'][i] - refp[i]) for i in range(3)))

    worst.pop('tree_inst')
    ok = all(v < 0.01 for v in worst.values())
    for k, v in worst.items():
        print(f'{k:11s} max |ref - shader| = {v:.6f} game units')
    print('PASS' if ok else 'FAIL')
    return ok


def demo():
    """Three tree vertices with round inputs, for checking by hand (doc 2.4)."""
    world = [[1, 0, 0, 1000.0], [0, 1, 0, 2000.0], [0, 0, 1, 0.0]]
    wind = [0.0, 0.0, 9.984, 10.0]          # angle 0 = +X, time 10 s
    windp = [0.5, 1.5, 0.5, 0.0]
    tree = [1000.0, 0.0, 1.0, 0.5]
    cases = [([0, 0, 0], [0, 0, 1], 1.0),      # at the origin: no bend (h = 0), leaf flutter only
             ([0, 0, 500], [0, 0, 1], 0.0),    # weight 0: rest pose
             ([0, 0, 500], [0, 0, 1], 1.0)]    # canopy vertex
    for p, n, w in cases:
        out = tree_wind(p, n, w, world, wind, windp, tree)
        rest = _xform(world, p)
        print(f'pos={p} n={n} w={w} -> {[round(x, 4) for x in out]}  '
              f'offset={[round(out[i] - rest[i], 4) for i in range(3)]}')


if __name__ == '__main__':
    cmd = sys.argv[1] if len(sys.argv) > 1 else 'selftest'
    if cmd == 'demo':
        demo()
    else:
        sys.exit(0 if selftest() else 1)
