"""Offline tests for lightgen.py's transform math against the runtime's conventions. No game data, no GPU.

    python -B -m unittest discover -s tests/cell_viewer -v
"""
import os
import sys
import unittest

import numpy as np

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'tools', 'cell_viewer'))

import lightgen as lg  # noqa: E402

RNG = np.random.default_rng(7)


def random_dirs(n):
    d = RNG.normal(size=(n, 3))
    fixed = np.array([[0, 0, 1.0], [0, 0, -1.0], [1.0, 0, 0], [0, 1.0, 0], [0.01, 0, 1.0], [0, 0.02, -1.0]])
    return np.vstack([fixed, d / np.linalg.norm(d, axis=1, keepdims=True)])


class Orientation(unittest.TestCase):
    def test_turns_minus_z_onto_direction(self):
        for d in random_dirs(200):
            d = d / np.linalg.norm(d)
            R = lg.quat_matrix(lg.get_orientation((0, 0, -1.0), d))
            self.assertTrue(np.allclose(R @ np.array([0, 0, -1.0]), d, atol=1e-6), d)
            self.assertTrue(np.allclose(R.T @ R, np.eye(3), atol=1e-6))
            self.assertAlmostEqual(np.linalg.det(R), 1.0, places=6)


def emitter(shape, pos, direction=None, spot=False):
    e = {'shape': shape, 'position': list(pos), 'axis': [0, 0, 0], 'spot': spot, 'spotDirection': [0, 0, 0],
         'radiance': [1, 1, 1], 'flux': 100.0}
    if direction is not None:
        if shape == 'sphere':
            e['spotDirection'] = list(direction)
        else:
            e['axis'] = list(direction)
    return e


class RoundTrip(unittest.TestCase):
    """The local matrix lightgen writes, read back the way the runtime reads it, lands where it was asked."""

    def parents(self):
        out = [emitter('sphere', (10, 20, 30)), emitter('cylinder', (-5, 4, 100))]
        for d in random_dirs(20):
            out.append(emitter('sphere', RNG.normal(size=3) * 300, d, spot=True))
            out.append(emitter('rect', RNG.normal(size=3) * 300, d))
            out.append(emitter('disk', RNG.normal(size=3) * 300, d))
        return out

    def test_all_shapes_under_all_parents(self):
        for parent in self.parents():
            R, T = lg.parent_frame(parent)
            for n in random_dirs(10):
                c = RNG.normal(size=3) * 500
                for shape in ('rect', 'disk', 'cylinder', 'sphere'):
                    axes = lg.world_frame(shape, n)
                    self.assertAlmostEqual(np.linalg.det(axes), 1.0, places=6)
                    m = lg.local_matrix(R, T, axes, c)
                    self.assertAlmostEqual(np.linalg.det(m[:3, :3]), 1.0, places=6)
                    pos, facing, xaxis = lg.apply_runtime(m, R, T, shape)
                    self.assertTrue(np.allclose(pos, c, atol=1e-6))
                    if shape in ('rect', 'disk'):
                        self.assertTrue(np.allclose(facing, n / np.linalg.norm(n), atol=1e-6))
                    if shape == 'cylinder':
                        self.assertTrue(np.allclose(xaxis, n / np.linalg.norm(n), atol=1e-6))

    def test_parent_frame_swaps_axes(self):
        R, T = lg.parent_frame(emitter('sphere', (1, 2, 3)))
        self.assertTrue(np.allclose(T, [2, 1, 3]))
        self.assertTrue(np.allclose(R, np.eye(3)))
        # A spot pointing along game +X points along Remix +Y.
        R, _ = lg.parent_frame(emitter('sphere', (0, 0, 0), (1, 0, 0), spot=True))
        self.assertTrue(np.allclose(R @ [0, 0, -1.0], [0, 1, 0], atol=1e-6))

    def test_rect_width_is_horizontal(self):
        axes = lg.world_frame('rect', np.array([0, 1.0, 0]))
        self.assertAlmostEqual(abs(axes[2, 0]), 0.0, places=9)  # X has no z: width runs horizontally
        self.assertTrue(np.allclose(axes[:, 2], -lg.remix([0, 1.0, 0])))  # -Z faces along the normal


class Sources(unittest.TestCase):
    def test_flat_fit_faces_the_light(self):
        u, v = np.meshgrid(np.linspace(-40, 40, 9), np.linspace(-30, 30, 7))
        pts = np.column_stack([np.full(u.size, 100.0), u.ravel(), v.ravel() + 200])
        fit = lg._describe(pts, np.array([150.0, 0, 200]))
        self.assertEqual(fit['kind'], 'flat')
        self.assertTrue(np.allclose(fit['normal'], [1, 0, 0], atol=1e-6))
        self.assertAlmostEqual(fit['size'][0], 80, places=4)
        self.assertAlmostEqual(fit['size'][1], 60, places=4)
        self.assertTrue(np.allclose(fit['center'], [100, 0, 200], atol=1e-6))

    def test_tube_fit(self):
        t = np.linspace(-60, 60, 50)
        ring = np.array([[np.cos(a) * 2, np.sin(a) * 2] for a in np.linspace(0, 6.28, 8)])
        pts = np.array([[x, 10 + r[0], 300 + r[1]] for x in t for r in ring])
        fit = lg._describe(pts, np.zeros(3))
        self.assertEqual(fit['kind'], 'tube')
        self.assertAlmostEqual(abs(fit['axis'][0]), 1.0, places=6)
        self.assertAlmostEqual(fit['length'], 120, places=4)

    def test_merge_blocks(self):
        a = 'over "light_A"\n{\n    float inputs:intensity = 0\n    def RectLight "one"\n    {\n    }\n}'
        b = 'over "light_A"\n{\n    float inputs:intensity = 0\n    def DiskLight "two"\n    {\n    }\n}'
        merged = lg.merge_blocks([a, b])
        self.assertEqual(len(merged), 1)
        self.assertEqual(merged[0].count('inputs:intensity = 0'), 1)
        self.assertIn('"one"', merged[0])
        self.assertIn('"two"', merged[0])


if __name__ == '__main__':
    unittest.main()
