"""A run's outputs from the host's: the contact sheet, per-view statistics, lights.json, and the before/after compare.

Needs numpy and Pillow (installed dependencies, not part of the repo).
"""

import json
import math
import os

import numpy as np
from PIL import Image, ImageDraw, ImageFont

TILE = (960, 540)
LUMA = np.array([0.2126, 0.7152, 0.0722])


def _font(size):
    for name in ('arial.ttf', 'segoeui.ttf', 'DejaVuSans.ttf'):
        try:
            return ImageFont.truetype(name, size)
        except OSError:
            continue
    return ImageFont.load_default()


def _label(img, lines):
    d = ImageDraw.Draw(img)
    font = _font(18)
    y = 6
    for text in lines:
        box = d.textbbox((8, y), text, font=font)
        d.rectangle((box[0] - 4, box[1] - 2, box[2] + 4, box[3] + 2), fill=(0, 0, 0))
        d.text((8, y), text, fill=(255, 255, 255), font=font)
        y = box[3] + 6


def camera_label(cam):
    p = cam['pos']
    return '%s  (%.0f, %.0f, %.0f)  yaw %.0f  pitch %.0f  fov %.0f' % (
        cam['name'], p[0], p[1], p[2], cam['yaw'], cam['pitch'], cam['fov'])


def contact_sheet(run_dir, cameras, title):
    tiles = []
    for cam in cameras:
        path = os.path.join(run_dir, cam['name'] + '.png')
        img = Image.open(path).convert('RGB').resize(TILE, Image.LANCZOS) if os.path.exists(path) else \
            Image.new('RGB', TILE, (60, 0, 0))
        _label(img, [camera_label(cam)] + ([] if os.path.exists(path) else ['no image']))
        tiles.append(img)
    cols = 2 if len(tiles) <= 4 else 4
    rows = max(1, math.ceil(len(tiles) / cols))
    bar = 32
    sheet = Image.new('RGB', (cols * TILE[0], rows * TILE[1] + bar), (20, 20, 20))
    ImageDraw.Draw(sheet).text((8, 6), title, fill=(255, 255, 255), font=_font(20))
    for i, t in enumerate(tiles):
        sheet.paste(t, ((i % cols) * TILE[0], bar + (i // cols) * TILE[1]))
    out = os.path.join(run_dir, 'sheet.png')
    sheet.save(out)
    return out


def image_stats(path):
    a = np.asarray(Image.open(path).convert('RGB'), float)
    luma = a @ LUMA
    return {'meanLuma': round(float(luma.mean()), 2), 'medianLuma': round(float(np.median(luma)), 2),
            'p95Luma': round(float(np.percentile(luma, 95)), 2),
            'clippedShare': round(float((a.max(2) >= 254).mean()), 4),
            'nearBlackShare': round(float((luma < 8).mean()), 4)}


def flux(light):
    """A relative flux estimate: luminance of the radiance times pi times the emitting area (one side), times
    the share of directions a spot's cone keeps (its softness left out)."""
    L = float(np.dot(light['radiance'], LUMA))
    r = light['radius']
    shape = light['shape']
    if shape == 'sphere':
        area = 4 * math.pi * r * r
    elif shape == 'disk':
        area = math.pi * r * r
    elif shape == 'rect':
        area = light['size'][0] * light['size'][1]
    else:
        area = 2 * math.pi * r * light['size'][1]
    cone = (1 - math.cos(math.radians(light['coneHalfAngle']))) / 2 if light['spot'] else 1.0
    return math.pi * L * area * cone


def lights_json(run_dir, scene):
    with open(os.path.join(run_dir, 'lights_host.json'), encoding='utf-8') as f:
        host = json.load(f)
    by_form = {L['form']: L for L in scene['lights']}
    emitters = {}
    for r in host['remixLights']:
        r['flux'] = round(flux(r), 3)
        emitters.setdefault(r['form'], []).append(r)
    rows, totals = [], {}
    for h in host['lights']:
        src = by_form.get(h['form'], {})
        cls = h['class']
        kind = 'off' if h['gate'] != 'submitted' else 'dropped ' + cls if h['dropped'] else 'sent ' + (
            'window' if h['fixture'] == 'window' else 'fixture' if h['fixture'] != 'none' else cls)
        ems = emitters.get(h['form'], [])
        row = {
            'form': h['form'], 'edid': src.get('edid', ''), 'base': src.get('base', ''),
            'key': 'light_' + src.get('assetKey', ''), 'status': kind, 'gate': h['gate'], 'class': cls,
            'sent': h['sent'], 'dropped': h['dropped'], 'fixture': h['fixture'], 'fixtureWhy': h['fixtureWhy'],
            'position': h['position'], 'radius': h['radius'], 'fade': h['fade'], 'spot': h['spot'],
            'coneFull': h['coneFull'], 'flags': '0x%X' % src.get('flags', 0), 'gobo': src.get('gobo', ''),
            'model': src.get('model', ''), 'emitters': ems, 'flux': round(sum(e['flux'] for e in ems), 3)}
        rows.append(row)
        t = totals.setdefault(kind, {'lights': 0, 'emitters': 0, 'flux': 0.0})
        t['lights'] += 1
        t['emitters'] += len(ems)
        t['flux'] = round(t['flux'] + row['flux'], 3)
    out = {'cell': host['cell'], 'settings': host['settings'], 'totals': dict(sorted(totals.items())),
           'remixLightCount': len(host['remixLights']), 'lights': rows}
    with open(os.path.join(run_dir, 'lights.json'), 'w', encoding='utf-8') as f:
        json.dump(out, f, indent=1)
    return out


def visible_lights(cam, lights, aspect):
    """The sent lights inside a view's frustum (no occlusion test)."""
    yaw, pitch = math.radians(cam['yaw']), math.radians(cam['pitch'])
    fwd = np.array([math.sin(yaw) * math.cos(pitch), math.cos(yaw) * math.cos(pitch), math.sin(pitch)])
    right = np.array([math.cos(yaw), -math.sin(yaw), 0.0])
    up = np.cross(right, fwd)
    th = math.tan(math.radians(cam['fov']) / 2)
    tv = th / aspect
    out = []
    for L in lights:
        if not L['sent']:
            continue
        d = np.asarray(L['position']) - np.asarray(cam['pos'])
        z = d @ fwd
        if z > 1 and abs(d @ right) <= th * z and abs(d @ up) <= tv * z:
            out.append(L['form'])
    return out


def finish(run_dir, scene, cameras, title, aspect):
    stats = {}
    lights = lights_json(run_dir, scene)
    for cam in cameras:
        path = os.path.join(run_dir, cam['name'] + '.png')
        s = image_stats(path) if os.path.exists(path) else {'missing': True}
        s['lightsInView'] = visible_lights(cam, lights['lights'], aspect)
        stats[cam['name']] = s
    with open(os.path.join(run_dir, 'stats.json'), 'w', encoding='utf-8') as f:
        json.dump(stats, f, indent=1)
    if any(os.path.exists(os.path.join(run_dir, c['name'] + '.png')) for c in cameras):
        contact_sheet(run_dir, cameras, title)
    return lights, stats


# ---- compare ----

def psnr(a, b):
    mse = float(((a - b) ** 2).mean())
    return 99.0 if mse <= 1e-12 else 10 * math.log10(255.0 ** 2 / mse)


HEAT_FULL = 64.0   # |luma difference| (0..255) that maps to white
HEAT_FLOOR = 3.0   # smaller blurred differences show black: path tracing noise
HEAT_BLUR = 9      # box blur, pixels, before the floor
HEAT_LABEL = ['difference |dLuma| (0..255 scale)', 'blur %d px, black below %g, white at %g' % (HEAT_BLUR, HEAT_FLOOR, HEAT_FULL)]


def box_blur(a, n):
    """A box blur of width n (odd) with edges clamped."""
    r = n // 2
    p = np.pad(a, r, mode='edge')
    c = np.cumsum(np.cumsum(p, 0), 1)
    c = np.pad(c, ((1, 0), (1, 0)))
    return (c[n:, n:] - c[:-n, n:] - c[n:, :-n] + c[:-n, :-n]) / (n * n)


def heat(diff):
    """|difference| in luma as a black-red-yellow-white image on a fixed scale: noise is blurred and floored."""
    d = box_blur(diff, HEAT_BLUR)
    d = np.where(d < HEAT_FLOOR, 0.0, d)
    t = np.clip(d / HEAT_FULL, 0, 1)
    rgb = np.stack([np.clip(3 * t, 0, 1), np.clip(3 * t - 1, 0, 1), np.clip(3 * t - 2, 0, 1)], -1)
    return Image.fromarray((rgb * 255).astype(np.uint8))


def light_changes(before, after):
    def index(doc):
        out = {}
        for L in doc['lights']:
            for e in L['emitters']:
                out[(L['form'], e['emitter'])] = e
        return out
    a, b = index(before), index(after)
    changes = {'added': sorted('%s#%d' % k for k in b.keys() - a.keys()),
               'removed': sorted('%s#%d' % k for k in a.keys() - b.keys()), 'changed': []}
    for k in sorted(a.keys() & b.keys()):
        x, y = a[k], b[k]
        moved = float(np.linalg.norm(np.subtract(x['position'], y['position'])))
        if moved > 0.5 or abs(x['flux'] - y['flux']) > 1e-3 * max(1.0, x['flux']) or x['shape'] != y['shape']:
            changes['changed'].append({'light': '%s#%d' % k, 'moved': round(moved, 2), 'shape': [x['shape'], y['shape']],
                                       'flux': [x['flux'], y['flux']]})
    return changes


def compare(cell_dir, before, after, cameras):
    runs = os.path.join(cell_dir, 'runs')
    out_dir = os.path.join(runs, 'compare_%s_%s' % (before, after))
    os.makedirs(out_dir, exist_ok=True)
    rows, report = [], {'before': before, 'after': after, 'views': {}}
    small = (640, 360)
    for cam in cameras:
        pa = os.path.join(runs, before, cam['name'] + '.png')
        pb = os.path.join(runs, after, cam['name'] + '.png')
        if not (os.path.exists(pa) and os.path.exists(pb)):
            report['views'][cam['name']] = {'missing': True}
            continue
        a = np.asarray(Image.open(pa).convert('RGB'), float)
        b = np.asarray(Image.open(pb).convert('RGB'), float)
        if a.shape != b.shape:
            report['views'][cam['name']] = {'sizeDiffers': True}
            continue
        d = np.abs(a @ LUMA - b @ LUMA)
        report['views'][cam['name']] = {
            'psnr': round(psnr(a, b), 2), 'meanLumaBefore': round(float((a @ LUMA).mean()), 2),
            'meanLumaAfter': round(float((b @ LUMA).mean()), 2), 'meanAbsLumaDiff': round(float(d.mean()), 3),
            'changedShare': round(float((d > 4).mean()), 4)}
        tiles = [Image.fromarray(a.astype(np.uint8)), Image.fromarray(b.astype(np.uint8)), heat(d)]
        row = Image.new('RGB', (3 * small[0], small[1]))
        for i, t in enumerate(tiles):
            t = t.resize(small, Image.LANCZOS)
            _label(t, ([cam['name'] + ' before'], [cam['name'] + ' after'], HEAT_LABEL)[i])
            row.paste(t, (i * small[0], 0))
        rows.append(row)
    if rows:
        img = Image.new('RGB', (3 * small[0], small[1] * len(rows)))
        for i, r in enumerate(rows):
            img.paste(r, (0, i * small[1]))
        img.save(os.path.join(out_dir, 'compare.png'))
    la, lb = (os.path.join(runs, r, 'lights.json') for r in (before, after))
    if os.path.exists(la) and os.path.exists(lb):
        with open(la, encoding='utf-8') as f:
            da = json.load(f)
        with open(lb, encoding='utf-8') as f:
            db = json.load(f)
        report['lights'] = light_changes(da, db)
        report['totals'] = {'before': da['totals'], 'after': db['totals']}
    with open(os.path.join(out_dir, 'compare.json'), 'w', encoding='utf-8') as f:
        json.dump(report, f, indent=1)
    return out_dir, report
