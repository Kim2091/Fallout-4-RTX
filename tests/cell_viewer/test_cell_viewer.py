"""Offline tests for the cell viewer's CPU parts. No game data and no GPU are needed.

    python -B -m unittest discover -s tests/cell_viewer -v
"""
import math
import os
import sys
import tempfile
import unittest

import numpy as np

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'tools', 'cell_viewer'))

import cameras  # noqa: E402
import cellview  # noqa: E402
import export_cell  # noqa: E402
import sheet  # noqa: E402


class Ini(unittest.TestCase):
    def test_edits(self):
        with tempfile.TemporaryDirectory() as d:
            src, dst = os.path.join(d, 'a.ini'), os.path.join(d, 'b.ini')
            with open(src, 'w') as f:
                f.write('[Lights]\n; FillLights=2\nFillLights=1\nOther=3\n[Emissive]\nIntensity=1\n')
            cellview.edit_ini(src, dst, ['Lights.FillLights=0', 'Emissive.Scale=2', 'New.Key=x'])
            ini = cellview.read_ini(dst)
            self.assertEqual(ini['Lights']['FillLights'], '0')
            self.assertEqual(ini['Lights']['Other'], '3')
            self.assertEqual(ini['Emissive']['Scale'], '2')
            self.assertEqual(ini['New']['Key'], 'x')


class Cameras(unittest.TestCase):
    def test_vectors(self):
        cam = {'pos': [10.0, 20.0, 30.0], 'yaw': 33.0, 'pitch': -12.0, 'fov': 80.0}
        pos, fwd, up, right, fov_y = cameras.vectors(cam, 16 / 9)
        self.assertEqual(list(pos), [20.0, 10.0, 30.0])
        for v in (fwd, up, right):
            self.assertAlmostEqual(float(np.linalg.norm(v)), 1.0, places=6)
        self.assertAlmostEqual(float(fwd @ up), 0.0, places=6)
        self.assertAlmostEqual(float(fwd @ right), 0.0, places=6)
        # The swapped space is left-handed: right x up is the backward direction there.
        self.assertTrue(np.allclose(np.cross(right, up), fwd))
        self.assertAlmostEqual(fov_y, math.degrees(2 * math.atan(math.tan(math.radians(40)) * 9 / 16)), places=4)

    def test_parse_and_look(self):
        c = cameras.parse_camera('0,0,0@0,100,0:70')
        self.assertAlmostEqual(c['yaw'], 0.0)
        self.assertAlmostEqual(c['pitch'], 0.0)
        self.assertEqual(c['fov'], 70.0)
        c = cameras.parse_camera('1,2,3:90,10')
        self.assertEqual((c['yaw'], c['pitch']), (90.0, 10.0))

    def test_split_groups(self):
        pts = [np.array([x * 100.0, 0, 0]) for x in range(30)]
        groups = cameras.clusters(pts, [1.0] * 30)
        self.assertTrue(all(len(g) <= cameras.SPLIT_COUNT for g in groups))
        self.assertEqual(sorted(i for g in groups for i in g), list(range(30)))


class Export(unittest.TestCase):
    def test_tokens(self):
        self.assertEqual(export_cell.enc(''), '-')
        self.assertEqual(export_cell.enc('a b%c'), 'a%20b%25c')

    def test_spike_scene(self):
        with tempfile.TemporaryDirectory() as d:
            views = cellview.spike_scene(d)
            self.assertEqual(len(views), 2)
            lines = open(os.path.join(d, 'host_scene.txt')).read().split('\n')
            self.assertEqual(lines[0], 'cellviewer %d' % export_cell.FORMAT_VERSION)
            light = [ln for ln in lines if ln.startswith('light ')][0].split()
            self.assertEqual(len(light), 26)
            size = os.path.getsize(os.path.join(d, 'meshes.bin'))
            self.assertEqual(size, 2 * (24 * 64 + 36 * 4))


class Flux(unittest.TestCase):
    def test_shapes(self):
        base = {'radiance': [1.0, 1.0, 1.0], 'radius': 2.0, 'size': [3.0, 4.0], 'spot': False,
                'coneHalfAngle': 0.0}
        self.assertAlmostEqual(sheet.flux(dict(base, shape='sphere')), math.pi * 4 * math.pi * 4, places=4)
        self.assertAlmostEqual(sheet.flux(dict(base, shape='rect')), math.pi * 12, places=4)
        spot = sheet.flux(dict(base, shape='sphere', spot=True, coneHalfAngle=90.0))
        self.assertAlmostEqual(spot, sheet.flux(dict(base, shape='sphere')) / 2, places=4)


if __name__ == '__main__':
    unittest.main()
