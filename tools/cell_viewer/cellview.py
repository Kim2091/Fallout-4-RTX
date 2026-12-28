"""FO4 cell viewer: one cell of the game, path traced through Remix with the plugin's lights, with no game running.

    python -B tools/cell_viewer/cellview.py setup --data "<game>/Data" --runtime <runtime dir> [--rtx-conf <file>]
    python -B tools/cell_viewer/cellview.py export ConcordSpeakeasy
    python -B tools/cell_viewer/cellview.py cameras ConcordSpeakeasy [--auto 4] [--camera x,y,z:yaw,pitch[:fov]] ...
    python -B tools/cell_viewer/cellview.py lights ConcordSpeakeasy --run before [--set Lights.FillLights=0]
    python -B tools/cell_viewer/cellview.py render ConcordSpeakeasy --run before [--set Section.Key=value] ...
    python -B tools/cell_viewer/cellview.py compare ConcordSpeakeasy before after
    python -B tools/cell_viewer/cellview.py spike

export, cameras, lights and compare run on the CPU. render and spike create a Vulkan device: only the main session
runs them, with the user's OK (see README.md). tools/cell_viewer/README.md describes the inputs and outputs.
"""

import argparse
import configparser
import hashlib
import json
import math
import os
import shutil
import subprocess
import sys
import time
import types

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.normpath(os.path.join(HERE, '..', '..'))
sys.path.insert(0, HERE)

import cameras as cams  # noqa: E402
import export_cell  # noqa: E402
import sheet  # noqa: E402

LOCAL = os.path.join(HERE, 'local.json')
DEFAULT_WORK = os.path.join(HERE, 'work')
HOST_DIR = os.path.join(HERE, 'host')
HOST_EXE = os.path.join(HOST_DIR, 'out', 'cellview_host.exe')
HOST_SOURCES = [os.path.join(HOST_DIR, 'cellview_host.cpp'), os.path.join(HOST_DIR, 'shim', 'f4se', 'PluginAPI.h')] + [
    os.path.join(REPO, p) for p in (
        'src/config.cpp', 'src/config.h', 'src/light_record.h', 'src/fixture_lights.h', 'src/fill_lights.h',
        'src/light_follow.h', 'src/fixture_lights_data.inc', 'src/fill_lights_data.inc', 'src/window_lights.h',
        'src/window_lights_data.inc', 'extern/remix/remix_c.h')]
DEFAULT_INI = os.path.join(REPO, 'FO4RemixPlugin.ini')
CALIBRATE_START = 8.0     # stops the exposure calibration starts from
CALIBRATE_TARGET = 100.0  # the median pixel (sRGB luma, 0..255) a calibrated exposure gives over all views
WARMUP = 'warmup 30 3 300'  # frames per camera, seconds of no shader work, timeout in seconds
# Added to the run's rtx.conf: the runtime finishes its shader prewarm before the first frame.
RTX_CONF_LINES = ['rtx.initializer.asyncShaderFinalizing = False']
DEFAULT_FRAMES = 300


def local():
    if os.path.exists(LOCAL):
        with open(LOCAL, encoding='utf-8') as f:
            return json.load(f)
    return {}


def setting(args, name, env):
    v = getattr(args, name, None) or os.environ.get(env) or local().get(name)
    return v


def cell_dir(args):
    if os.path.isdir(args.cell) and os.path.exists(os.path.join(args.cell, 'host_scene.txt')):
        return os.path.abspath(args.cell)
    return os.path.abspath(os.path.join(args.work or DEFAULT_WORK, args.cell))


def load_json(path, default=None):
    if not os.path.exists(path):
        return default
    with open(path, encoding='utf-8') as f:
        return json.load(f)


def save_json(path, doc):
    with open(path, 'w', encoding='utf-8') as f:
        json.dump(doc, f, indent=1)


def digest(path):
    with open(path, 'rb') as f:
        return hashlib.sha256(f.read()).hexdigest()[:16]


# ---- the host ----

def ensure_host():
    """Builds the host when it is missing or older than a source it compiles (CPU only, seconds)."""
    if os.path.exists(HOST_EXE):
        built = os.path.getmtime(HOST_EXE)
        if all(os.path.getmtime(p) <= built for p in HOST_SOURCES):
            return
    print('building the host (tools/cell_viewer/host/build_host.bat)')
    r = subprocess.run(['cmd', '/c', os.path.join(HOST_DIR, 'build_host.bat')], capture_output=True, text=True)
    if r.returncode != 0:
        print(r.stdout + r.stderr)
        raise SystemExit('the host did not build')


# ---- run preparation ----

def edit_ini(src, dst, sets):
    """A copy of the plugin ini with Section.Key=value edits."""
    with open(src, encoding='utf-8', errors='replace') as f:
        lines = f.read().splitlines()
    for item in sets:
        if '=' not in item or '.' not in item.split('=', 1)[0]:
            raise SystemExit('--set takes Section.Key=value, not %r' % item)
        name, value = item.split('=', 1)
        section, key = name.split('.', 1)
        at_section, done, insert_at = False, False, None
        for i, line in enumerate(lines):
            s = line.strip()
            if s.startswith('['):
                if at_section:
                    break
                at_section = s[1:s.find(']')].lower() == section.lower()
                if at_section:
                    insert_at = i + 1
                continue
            if at_section and not s.startswith((';', '#')) and '=' in s and \
                    s.split('=', 1)[0].strip().lower() == key.lower():
                lines[i] = '%s=%s' % (s.split('=', 1)[0].strip(), value)
                done = True
                break
        if not done:
            if insert_at is None:
                lines += ['', '[%s]' % section, '%s=%s' % (key, value)]
            else:
                lines.insert(insert_at, '%s=%s' % (key, value))
    with open(dst, 'w', encoding='utf-8', newline='\r\n') as f:
        f.write('\n'.join(lines) + '\n')


def read_ini(path):
    p = configparser.ConfigParser(strict=False, interpolation=None, inline_comment_prefixes=(';',))
    p.optionxform = str
    try:
        p.read(path, encoding='utf-8')
    except configparser.Error:
        pass
    return p


def tok(text):
    return export_cell.enc(str(text))


def write_run_file(path, cdir, run_dir, runtime, rtx_conf, mods, size, sets, cameras, frames, extra=(), shots=None):
    aspect = size[0] / size[1]
    L = ['scene ' + tok(cdir), 'runtime ' + tok(runtime), 'ini ' + tok(os.path.join(run_dir, 'FO4RemixPlugin.ini')),
         'logs ' + tok(os.path.join(run_dir, 'logs')), 'out ' + tok(run_dir),
         'cache ' + tok(os.path.join(os.path.dirname(cdir), '_remix_cache')),
         'size %d %d' % size, 'frametime %.6g' % (1000.0 / 60.0)]
    if rtx_conf:
        L.append('rtxconf ' + tok(rtx_conf))
    if mods:
        L.append('mods ' + tok(os.path.abspath(mods)))
    for k, v in sets:
        L.append('set %s %s' % (tok(k), tok(v)))
    L += list(extra)
    for cam in cameras:
        pos, fwd, up, right, fov_y = cams.vectors(cam, aspect)
        want = (shots or {}).get(cam['name'], [frames])
        L.append('camera %s %s %s %s %s %.6g 10 100000 %s' % (
            tok(cam['name']), *(' '.join('%.6g' % x for x in v) for v in (pos, fwd, up, right)), fov_y,
            ','.join(str(n) for n in want)))
    with open(path, 'w', encoding='ascii', newline='\n') as f:
        f.write('\n'.join(L) + '\n')


def prepare(args, cdir, lights_only=False):
    scene = load_json(os.path.join(cdir, 'scene.json'))
    if scene is None:
        raise SystemExit('no export at %s; run "cellview.py export %s" first' % (cdir, args.cell))
    run_dir = os.path.join(cdir, 'runs', args.run)
    if os.path.exists(run_dir) and any(f.endswith('.png') for f in os.listdir(run_dir)) and not args.force \
            and not lights_only:
        raise SystemExit('run %r has images already; pick another --run name or pass --force' % args.run)
    os.makedirs(run_dir, exist_ok=True)
    ini_src = os.path.abspath(args.ini or local().get('ini') or DEFAULT_INI)
    edit_ini(ini_src, os.path.join(run_dir, 'FO4RemixPlugin.ini'), args.set or [])
    cameras = load_json(os.path.join(cdir, 'cameras.json'))
    if not cameras:
        cameras = cams.auto(cdir, 4)
        save_json(os.path.join(cdir, 'cameras.json'), cameras)
    if args.views:
        wanted = args.views.split(',')
        cameras = [c for c in cameras if c['name'] in wanted]
    size = tuple(int(v) for v in args.size.lower().split('x'))
    viewer = load_json(os.path.join(cdir, 'viewer.json'), {})
    exposure = args.exposure if args.exposure is not None else viewer.get('exposure', 'calibrate')
    if args.exposure not in (None, 'auto', 'calibrate') and 'exposure' not in viewer:
        viewer['exposure'] = float(args.exposure)
        save_json(os.path.join(cdir, 'viewer.json'), viewer)
    sets, extra = [], [WARMUP, 'hour %g' % args.hour]
    if str(exposure) == 'calibrate':
        # The host finds the locked exposure from the scene; finish saves it to viewer.json for later runs.
        sets += [('rtx.autoExposure.enabled', 'False'), ('rtx.tonemap.exposureBias', '%g' % CALIBRATE_START)]
        extra.append('calibrate %g %g 6 60' % (CALIBRATE_START, CALIBRATE_TARGET))
    elif str(exposure) != 'auto':
        # Locked exposure: the same image brightness for the same light, so runs compare.
        sets += [('rtx.autoExposure.enabled', 'False'), ('rtx.tonemap.exposureBias', '%g' % float(exposure))]
    if args.mode == 'reference':
        sets += [('rtx.useDenoiserReferenceMode', 'True'),
                 ('rtx.accumulation.numberOfFramesToAccumulate', str(args.frames))]
    for item in args.rtx or []:
        k, v = item.split('=', 1)
        sets.append((k.strip(), v.strip()))
    runtime = setting(args, 'runtime', 'CELLVIEW_RUNTIME')
    if not runtime and not lights_only:
        raise SystemExit('no runtime folder: pass --runtime or run "cellview.py setup --runtime <dir>"')
    src_conf = setting(args, 'rtx_conf', 'CELLVIEW_RTX_CONF')
    rtx_conf = os.path.join(run_dir, 'rtx.conf')
    text = ''
    if src_conf and os.path.exists(src_conf):
        with open(src_conf, encoding='utf-8', errors='replace') as f:
            text = f.read().rstrip('\n') + '\n'
    # The sun for the hour, as the plugin pushes it (weather_bridge.cpp, PushTimeOfDay).
    sun = ['rtx.atmosphere.sunElevation = %.3f' % (math.sin((args.hour - 6.0) / 12.0 * math.pi) * 90.0),
           'rtx.atmosphere.sunRotation = %.3f' % (args.hour / 24.0 * 360.0)]
    with open(rtx_conf, 'w', encoding='utf-8') as f:
        f.write(text + '# Added by the cell viewer.\n' + '\n'.join(RTX_CONF_LINES + sun) + '\n')
    run_file = os.path.join(run_dir, 'run.txt')
    write_run_file(run_file, cdir, run_dir, os.path.abspath(runtime) if runtime else '-', rtx_conf, args.mods, size,
                   sets, cameras, args.frames, extra)
    ini = read_ini(os.path.join(run_dir, 'FO4RemixPlugin.ini'))
    run_doc = {
        'command': ' '.join(sys.argv), 'when': time.strftime('%Y-%m-%d %H:%M:%S'), 'cell': scene['cell'],
        'ini': ini_src, 'iniEdits': args.set or [], 'lightsIni': dict(ini['Lights']) if 'Lights' in ini else {},
        'rtxConf': src_conf, 'rtxConfAdded': RTX_CONF_LINES + sun, 'hour': args.hour, 'runtime': runtime, 'configVariables': dict(sets),
        'hostLines': extra, 'exposure': exposure,
        'mode': args.mode, 'frames': args.frames, 'size': list(size), 'mods': args.mods, 'cameras': cameras,
        'tables': {'fixture': digest(os.path.join(REPO, 'src', 'fixture_lights_data.inc')),
                   'fill': digest(os.path.join(REPO, 'src', 'fill_lights_data.inc')),
                   'window': digest(os.path.join(REPO, 'src', 'window_lights_data.inc'))},
        'export': scene.get('exported'),
    }
    if runtime and os.path.exists(os.path.join(runtime, 'd3d9.dll')):
        st = os.stat(os.path.join(runtime, 'd3d9.dll'))
        run_doc['runtimeDll'] = {'size': st.st_size, 'modified': time.strftime('%Y-%m-%d %H:%M:%S',
                                                                                time.localtime(st.st_mtime))}
    save_json(os.path.join(run_dir, 'run.json'), run_doc)
    return scene, run_dir, run_file, cameras, size


def host_command(run_file, lights_only=False):
    return [HOST_EXE, run_file] + (['--lights-only'] if lights_only else [])


def game_running():
    """Whether Fallout 4 runs: the viewer never renders while the game holds the GPU."""
    out = subprocess.run(['tasklist', '/FI', 'IMAGENAME eq Fallout4.exe', '/NH'], capture_output=True, text=True,
                         timeout=30).stdout
    return 'Fallout4.exe' in out


def run_host(cmd, run_dir, name):
    if '--lights-only' not in cmd and game_running():
        raise SystemExit('Fallout 4 is running; not rendering. Try again once the game is closed.')
    with open(os.path.join(run_dir, name), 'w', encoding='utf-8') as log:
        r = subprocess.run(cmd, stdout=log, stderr=subprocess.STDOUT)
    if r.returncode != 0:
        with open(os.path.join(run_dir, name), encoding='utf-8', errors='replace') as f:
            print(f.read()[-3000:])
        raise SystemExit('the host failed (exit %d); see %s' % (r.returncode, os.path.join(run_dir, name)))


def save_calibration(cdir, run_dir):
    """The exposure the host calibrated in this run, saved as the cell's exposure when it has none yet."""
    report = load_json(os.path.join(run_dir, 'host_report.json'), {})
    ev = report.get('calibratedExposure')
    if ev is None:
        return None
    ev = round(float(ev), 2)
    path = os.path.join(cdir, 'viewer.json')
    viewer = load_json(path, {})
    if 'exposure' not in viewer:
        viewer['exposure'] = ev
        viewer['exposureFrom'] = os.path.basename(run_dir)
        save_json(path, viewer)
        print('exposure %+.2f stops saved for this cell (%s)' % (ev, path))
    return ev


def finish(cdir, run_dir):
    scene = load_json(os.path.join(cdir, 'scene.json'))
    run_doc = load_json(os.path.join(run_dir, 'run.json'))
    size = run_doc['size']
    calibrated = save_calibration(cdir, run_dir)
    if calibrated is not None:
        run_doc['exposure'] = calibrated
        run_doc['exposureCalibrated'] = True
        save_json(os.path.join(run_dir, 'run.json'), run_doc)
    title = '%s  run %s  hour %s  exposure %s  %s  %d frames  FillLights=%s WindowLights=%s' % (
        scene['cell']['edid'], os.path.basename(run_dir), run_doc.get('hour', 12), run_doc['exposure'],
        run_doc['mode'], run_doc['frames'], run_doc['lightsIni'].get('FillLights', '?'),
        run_doc['lightsIni'].get('WindowLights', '?'))
    lights, stats = sheet.finish(run_dir, scene, run_doc['cameras'], title, size[0] / size[1])
    print('lights: %s' % json.dumps(lights['totals']))
    print('wrote %s' % ', '.join(f for f in ('sheet.png', 'lights.json', 'stats.json', 'run.json')
                                 if os.path.exists(os.path.join(run_dir, f))))


# ---- commands ----

def cmd_setup(args):
    doc = local()
    for k in ('data', 'runtime', 'rtx_conf', 'ini'):
        v = getattr(args, k)
        if v:
            doc[k] = os.path.abspath(v)
    save_json(LOCAL, doc)
    print(json.dumps(doc, indent=1))


def cmd_export(args):
    data = setting(args, 'data', 'CELLVIEW_DATA')
    if not data:
        raise SystemExit('no game Data folder: pass --data or run "cellview.py setup --data <dir>"')
    export_cell.export(data, args.cell, cell_dir(args))


def cmd_cameras(args):
    cdir = cell_dir(args)
    views = []
    if args.auto:
        views += cams.auto(cdir, args.auto, args.fov)
    for i, text in enumerate(args.camera or []):
        c = cams.parse_camera(text, args.fov)
        c['name'] = 'view_%02d' % (len(views) + 1)
        views.append(c)
    if not views:
        raise SystemExit('no cameras: pass --auto N and/or --camera')
    save_json(os.path.join(cdir, 'cameras.json'), views)
    for c in views:
        print(sheet.camera_label(c))


def cmd_lights(args):
    cdir = cell_dir(args)
    ensure_host()
    scene, run_dir, run_file, cameras, size = prepare(args, cdir, lights_only=True)
    run_host(host_command(run_file, True), run_dir, 'host_lights_log.txt')
    doc = sheet.lights_json(run_dir, scene)
    print('lights: %s' % json.dumps(doc['totals']))
    print('wrote %s' % os.path.join(run_dir, 'lights.json'))


def cmd_render(args):
    cdir = cell_dir(args)
    ensure_host()
    scene, run_dir, run_file, cameras, size = prepare(args, cdir)
    cmd = host_command(run_file)
    if args.dry_run:
        print('prepared %s' % run_dir)
        print('GPU step (main session only):')
        print('  "%s" "%s"' % tuple(cmd))
        print('then: python -B tools/cell_viewer/cellview.py finish %s --run %s' % (args.cell, args.run))
        return
    run_host(cmd, run_dir, 'host_log.txt')
    finish(cdir, run_dir)


def cmd_finish(args):
    cdir = cell_dir(args)
    finish(cdir, os.path.join(cdir, 'runs', args.run))


def cmd_compare(args):
    cdir = cell_dir(args)
    cameras = load_json(os.path.join(cdir, 'runs', args.before, 'run.json'))['cameras']
    out_dir, report = sheet.compare(cdir, args.before, args.after, cameras)
    print(json.dumps(report['views'], indent=1))
    if 'lights' in report:
        L = report['lights']
        print('lights: %d added, %d removed, %d changed' % (len(L['added']), len(L['removed']), len(L['changed'])))
    print('wrote %s' % out_dir)


def spike_scene(out_dir):
    """A box room with a cube and one placed light, as a cell export."""
    os.makedirs(out_dir, exist_ok=True)
    lo, hi = np.array([-400.0, -400.0, 0.0]), np.array([400.0, 400.0, 300.0])

    def box(lo, hi, inward):
        c = np.array([[lo[0], lo[1], lo[2]], [hi[0], lo[1], lo[2]], [hi[0], hi[1], lo[2]], [lo[0], hi[1], lo[2]],
                      [lo[0], lo[1], hi[2]], [hi[0], lo[1], hi[2]], [hi[0], hi[1], hi[2]], [lo[0], hi[1], hi[2]]])
        faces = [((0, 3, 2, 1), (0, 0, -1)), ((4, 5, 6, 7), (0, 0, 1)), ((0, 1, 5, 4), (0, -1, 0)),
                 ((2, 3, 7, 6), (0, 1, 0)), ((1, 2, 6, 5), (1, 0, 0)), ((3, 0, 4, 7), (-1, 0, 0))]
        verts, idx = [], []
        for quad, n in faces:
            q = list(quad)[::-1] if inward else list(quad)
            nn = -np.array(n, float) if inward else np.array(n, float)
            base = len(verts)
            for k, vi in enumerate(q):
                verts.append((c[vi], nn, ((k in (1, 2)) * 1.0, (k in (2, 3)) * 1.0)))
            # The spike's instances are double-sided, so the winding does not matter.
            idx += [(base, base + 2, base + 1), (base, base + 3, base + 2)]
        return verts, idx

    meshes, blob, at = [], open(os.path.join(out_dir, 'meshes.bin'), 'wb'), 0
    for mid, (v, i) in enumerate((box(lo, hi, True), box(np.array([0.0, -50, 0]), np.array([120.0, 70, 120]), False))):
        arr = np.zeros(len(v), export_cell.VERTEX)
        arr['pos'] = [p for p, _, _ in v]
        arr['normal'] = [n for _, n, _ in v]
        arr['uv'] = [u for _, _, u in v]
        arr['color'] = 0xFFFFFFFF
        ib = np.array(i, '<u4').ravel()
        meshes.append({'id': mid, 'hash': 0x5000 + mid, 'material': 0, 'vertexOffset': at, 'vertexCount': len(v),
                       'indexOffset': at + arr.nbytes, 'indexCount': len(ib)})
        blob.write(arr.tobytes())
        blob.write(ib.tobytes())
        at += arr.nbytes + ib.nbytes
    blob.close()
    open(os.path.join(out_dir, 'textures.bin'), 'wb').close()
    material = {'id': 0, 'hash': 0x6000, 'albedo': -1, 'normal': -1, 'rough': -1, 'emissive': -1,
                'emissiveColor': [0, 0, 0], 'emissiveIntensity': 0.0, 'emissiveKind': 0, 'alphaTest': 0, 'alphaOp': 7,
                'alphaRef': 0, 'blend': 0, 'src': 1, 'dst': 0, 'vertexColors': 0, 'twoSided': 0,
                'albedoConstant': [0.7, 0.7, 0.7], 'roughnessConstant': 0.8}
    swap = [0, 1, 0, 0, 1, 0, 0, 0, 0, 0, 1, 0]
    light = {'form': 'cellviewerspike.esp|000801', 'base': 'cellviewerspike.esp|000800', 'edid': 'SpikeLight',
             'model': '', 'hasModel': 0, 'assetName': 'light|cellviewerspike.esp|000801',
             'assetKey': '%016X' % export_cell.fnv64('light|cellviewerspike.esp|000801'), 'runtimeFormID': '00000801',
             'refFlags': 0, 'flags': 0, 'radius': 600, 'color': 0xFFFFFF, 'fade': 1.0, 'fov': 90.0, 'xrds': None,
             'xligFade': None, 'xligFov': None, 'gobo': '', 'pos': [-150.0, 100.0, 260.0],
             'refPos': [-150.0, 100.0, 260.0], 'rot': [0, 0, 0], 'dir': [1.0, 0.0, 0.0], 'posSource': 'ref',
             'attached': None}
    # A spot, so lightgen's conventions get checked under a rotated parent too.
    d = np.array([0.3, 0.2, -0.93])
    spot = dict(light, form='cellviewerspike.esp|000802', edid='SpikeSpot', assetName='light|cellviewerspike.esp|000802',
                assetKey='%016X' % export_cell.fnv64('light|cellviewerspike.esp|000802'), runtimeFormID='00000802',
                flags=0x4000, radius=500, fov=70.0, pos=[150.0, -150.0, 280.0], refPos=[150.0, -150.0, 280.0],
                dir=list(d / np.linalg.norm(d)))
    ex = types.SimpleNamespace(texture_rows=[], material_rows=[material], mesh_rows=meshes,
                               instances=[{'mesh': 0, 'doubleSided': 1, 'transform': swap},
                                          {'mesh': 1, 'doubleSided': 1, 'transform': swap}],
                               refs=[], lights=[light, spot])
    cell = {'edid': 'CellViewerSpike', 'key': 'cellviewerspike.esp|000001'}
    export_cell.write_host_scene(os.path.join(out_dir, 'host_scene.txt'), ex, cell)
    save_json(os.path.join(out_dir, 'scene.json'), {
        'format': export_cell.FORMAT_VERSION, 'cell': dict(cell, interior=True), 'exported': 'spike',
        'lights': [light, spot], 'materials': [material], 'references': []})
    views = [{'name': 'view_01', 'pos': [-330.0, -330.0, 120.0], 'yaw': 0, 'pitch': 0, 'fov': 80.0, 'auto': False},
             {'name': 'view_02', 'pos': [330.0, 330.0, 200.0], 'yaw': 0, 'pitch': 0, 'fov': 80.0, 'auto': False}]
    for v, target in zip(views, ([60.0, 10.0, 60.0], [-100.0, -100.0, 40.0])):
        v['yaw'], v['pitch'] = (round(x, 2) for x in cams.look(v['pos'], target))
    save_json(os.path.join(out_dir, 'cameras.json'), views)
    return views


def cmd_spike(args):
    work = args.work or DEFAULT_WORK
    cdir = os.path.abspath(os.path.join(work, '_spike'))
    views = spike_scene(cdir)
    ensure_host()
    args.cell, args.run, args.force, args.views, args.set, args.rtx, args.mods, args.ini = (
        cdir, 'spike', True, None, [], [], None, None)
    args.mode, args.frames = 'game', DEFAULT_FRAMES
    scene, run_dir, run_file, cameras, size = prepare(args, cdir)
    # The first view saves after 30, 100, 300 and 1000 frames to measure convergence; the second after 300 frames
    # checks a second camera in the same process.
    runtime = setting(args, 'runtime', 'CELLVIEW_RUNTIME')
    run_doc = load_json(os.path.join(run_dir, 'run.json'))
    write_run_file(run_file, cdir, run_dir, os.path.abspath(runtime), os.path.join(run_dir, 'rtx.conf'), None, size,
                   run_doc['configVariables'].items(), views, DEFAULT_FRAMES, run_doc['hostLines'],
                   shots={'view_01': [30, 100, 300, 1000], 'view_02': [300]})
    cmd = host_command(run_file)
    if args.dry_run:
        print('prepared %s' % run_dir)
        print('GPU step (main session only):')
        print('  "%s" "%s"' % tuple(cmd))
        print('then: python -B tools/cell_viewer/cellview.py spike-report')
        return
    run_host(cmd, run_dir, 'host_log.txt')
    spike_report(run_dir)


def spike_report(run_dir):
    from PIL import Image
    ref = os.path.join(run_dir, 'view_01_f1000.png')
    out = {'host': load_json(os.path.join(run_dir, 'host_report.json'))}
    for name in sorted(os.listdir(run_dir)):
        if name.startswith('view_') and name.endswith('.png'):
            out.setdefault('images', {})[name] = sheet.image_stats(os.path.join(run_dir, name))
    if os.path.exists(ref):
        b = np.asarray(Image.open(ref).convert('RGB'), float)
        for n in (30, 100, 300):
            p = os.path.join(run_dir, 'view_01_f%d.png' % n)
            if os.path.exists(p):
                a = np.asarray(Image.open(p).convert('RGB'), float)
                out['psnrVs1000_f%d' % n] = round(sheet.psnr(a, b), 2)
    save_json(os.path.join(run_dir, 'spike.json'), out)
    print(json.dumps(out, indent=1))


def cmd_spike_report(args):
    spike_report(os.path.abspath(os.path.join(args.work or DEFAULT_WORK, '_spike', 'runs', 'spike')))


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--work', help='work folder (default tools/cell_viewer/work, git-ignored)')
    sub = ap.add_subparsers(dest='command', required=True)

    p = sub.add_parser('setup', help='remember the game Data folder, runtime folder and rtx.conf (local.json)')
    p.add_argument('--data')
    p.add_argument('--runtime')
    p.add_argument('--rtx-conf', dest='rtx_conf')
    p.add_argument('--ini', help='the plugin ini runs start from (default: the repo FO4RemixPlugin.ini)')
    p.set_defaults(func=cmd_setup)

    p = sub.add_parser('export', help='export a cell from the game files (CPU)')
    p.add_argument('cell', help='editor ID or form key, e.g. ConcordSpeakeasy')
    p.add_argument('--data')
    p.set_defaults(func=cmd_export)

    p = sub.add_parser('cameras', help='write cameras.json (CPU)')
    p.add_argument('cell')
    p.add_argument('--auto', type=int, default=0, help='this many cameras around the light groups')
    p.add_argument('--camera', action='append', help='x,y,z:yaw,pitch[:fov] or x,y,z@tx,ty,tz[:fov], game units')
    p.add_argument('--fov', type=float, default=cams.DEFAULT_FOV, help='horizontal field of view (default 80)')
    p.set_defaults(func=cmd_cameras)

    def run_args(p):
        p.add_argument('cell')
        p.add_argument('--run', required=True, help='run name, e.g. before or after')
        p.add_argument('--set', action='append', help='plugin ini edit, Section.Key=value (repeatable)')
        p.add_argument('--ini', help='the plugin ini to start from')
        p.add_argument('--rtx', action='append', help='runtime option, key=value, set through the API (repeatable)')
        p.add_argument('--rtx-conf', dest='rtx_conf', help='rtx.conf to copy into the run')
        p.add_argument('--runtime', help='folder with the runtime d3d9.dll and its DLLs')
        p.add_argument('--mods', help='a folder of Remix mods (each with its mod.usda) for this run')
        p.add_argument('--views', help='comma list of camera names (default all)')
        p.add_argument('--frames', type=int, default=DEFAULT_FRAMES, help='frames per view (default 300)')
        p.add_argument('--size', default='1280x720')
        p.add_argument('--exposure', default=None,
                       help='locked exposure in stops, calibrate (found from the scene) or auto '
                            '(default: viewer.json, else calibrate)')
        p.add_argument('--mode', choices=('game', 'reference'), default='game')
        p.add_argument('--hour', type=float, default=12.0,
                       help='game hour: the sun and the colors of window and daylight lights (default 12)')
        p.add_argument('--force', action='store_true', help='overwrite a run that has images')

    p = sub.add_parser('lights', help='the plugin\'s light decisions for a run, lights.json only (CPU)')
    run_args(p)
    p.set_defaults(func=cmd_lights)

    p = sub.add_parser('render', help='render the views (GPU: main session only)')
    run_args(p)
    p.add_argument('--dry-run', action='store_true', help='prepare the run and print the host command')
    p.set_defaults(func=cmd_render)

    p = sub.add_parser('finish', help='sheet, stats and lights.json from a run the host finished (CPU)')
    p.add_argument('cell')
    p.add_argument('--run', required=True)
    p.set_defaults(func=cmd_finish)

    p = sub.add_parser('compare', help='before/after images and light changes (CPU)')
    p.add_argument('cell')
    p.add_argument('before')
    p.add_argument('after')
    p.set_defaults(func=cmd_compare)

    p = sub.add_parser('spike', help='box room spike: start time, frame rate, convergence (GPU: main session only)')
    p.add_argument('--runtime')
    p.add_argument('--rtx-conf', dest='rtx_conf')
    p.add_argument('--size', default='1280x720')
    p.add_argument('--exposure', default=None)
    p.add_argument('--dry-run', action='store_true')
    p.set_defaults(func=cmd_spike)

    p = sub.add_parser('spike-report', help='the spike\'s numbers from its outputs (CPU)')
    p.set_defaults(func=cmd_spike_report)

    args = ap.parse_args(argv)
    args.func(args)


if __name__ == '__main__':
    main()
