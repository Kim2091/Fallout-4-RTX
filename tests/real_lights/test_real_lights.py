"""Offline tests for the fake-light classifier and the real-light placement math.

    python -B -m unittest discover -s tests/real_lights -v

No game data is needed. The USD test runs when usd-core (pxr) is installed and is skipped otherwise.
"""
import importlib.util
import math
import os
import sys
import tempfile
import types
import unittest

import numpy as np

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..', 'tools', 'light_placement'))

import fake_lights as fl  # noqa: E402
import fill_lights as fill  # noqa: E402
import game_data as gd  # noqa: E402
import real_lights as rl  # noqa: E402


class Classify(unittest.TestCase):
    CASES = [
        # shape, texture, effect, falloff, soft, decal, expected
        ('BeamLarge:0', 'textures/effects/misttilelight_d.dds', True, True, True, False, 'light_cone'),
        ('Beam005:0', 'textures/effects/glowspotlinear.dds', True, True, True, False, 'light_cone'),
        ('GlowMesh001:0', 'textures/effects/glowsoft01.dds', True, True, True, False, 'glow_card'),
        ('Spotlight_LightOn:1', 'textures/effects/glowspotlinear.dds', True, False, False, False, 'glow_card'),
        ('EmergencyLightOn01:16', 'textures/effects/glowspotlinear.dds', True, False, False, True, 'glow_decal'),
        ('GlowFlareLower:0', 'textures/effects/lensflare01_d.dds', True, False, True, False, 'halo_flare'),
        ('MistMesh004:0', 'textures/effects/misttilelight_d.dds', True, True, True, False, 'mist_fog'),
        ('WindowGlow:31', '', True, True, True, False, 'sun_shaft'),
        ('GlowMesh050:0', 'textures/effects/glowfillrnd.dds', True, False, True, False, 'fill_card'),
        ('Plane014:0', 'textures/effects/dripsplash.dds', True, True, True, False, None),
        ('Orb:0', 'textures/effects/colorwhitealphautility_d.dds', True, True, True, False, 'falloff_card'),
        # Not fake lights: a lamp's own bulb surface, fire, weapons, lit geometry, chemistry glassware.
        ('SubLightGlow', 'textures/effects/colorwhiteutility.dds', True, False, False, True, None),
        ('FlameL:0', 'textures/effects/fireflamepart01atlas.dds', True, True, True, False, None),
        ('LaserBeam:0', 'textures/effects/glowsoft01.dds', True, True, True, False, None),
        ('TritiumDot005:0', 'textures/effects/glowspotlinear.dds', True, False, False, False, None),
        ('CeilingLampOn:2', 'textures/lightfixtureglass01_d.dds', False, False, False, False, None),
        ('ChemistrySetBeaker03:0', 'textures/effects/misttilelight_d.dds', True, False, False, False, 'mist_fog'),
        ('HitWindowGlass01Fogged:39', 'textures/architecture/capsules/capglasstile01_d.dds', True, False, False,
         False, None),
        ('Puddles:2', 'textures/landscape/glowingseamuckwater02_d.dds', True, False, True, False, None),
    ]

    def test_cases(self):
        for shape, texture, effect, falloff, soft, decal, want in self.CASES:
            with self.subTest(shape=shape):
                self.assertEqual(fl.classify(shape, texture, effect, falloff, soft, decal), want)

    def test_plugin_rule_mirror(self):
        # The plugin drops beams and glow sprites, keeps a lamp's own bulb surface.
        self.assertTrue(fl.plugin_hides('BeamLarge:0', 'textures/effects/misttilelight_d.dds', True, True, True))
        self.assertTrue(fl.plugin_hides('GlowMesh:0', 'textures/effects/glowsoft01.dds', True, False, False))
        self.assertFalse(fl.plugin_hides('SubLightGlow', 'textures/effects/colorwhiteutility.dds', True, False,
                                         False))
        self.assertFalse(fl.plugin_hides('BeamLarge:0', 'x.dds', False, True, True))

    def test_lamp_names(self):
        self.assertTrue(fl.is_lamp('meshes/setdressing/lightfixtures/ceilinglampon.nif'))
        self.assertTrue(fl.is_lamp('meshes/effects/ambient/emergencylightbeamshort.nif'))
        self.assertFalse(fl.is_lamp('meshes/effects/steamvaultvent.nif'))
        self.assertFalse(fl.is_lamp('meshes/effects/ambient/glowfillcloudy.nif'))
        self.assertTrue(fl.names_lamp('meshes/effects/ambient/emergencylightbeamshort.nif'))
        self.assertFalse(fl.names_lamp('meshes/effects/ambient/lightbeamthindusty01.nif'))


class Geometry(unittest.TestCase):
    def cone(self, apex, axis, length, radius, n=24):
        axis = np.asarray(axis, float) / np.linalg.norm(axis)
        u = np.cross(axis, [0.3, 0.5, 0.8])
        u /= np.linalg.norm(u)
        v = np.cross(axis, u)
        ring = [np.asarray(apex) + axis * length + radius * (math.cos(t) * u + math.sin(t) * v)
                for t in np.linspace(0, 2 * math.pi, n, endpoint=False)]
        tip = [np.asarray(apex) + 0.5 * (math.cos(t) * u + math.sin(t) * v)
               for t in np.linspace(0, 2 * math.pi, n, endpoint=False)]
        return np.array(ring + tip)

    def test_cone_apex_axis_angle(self):
        pts = self.cone([10, 20, 300], [0.2, 0.1, -1], 200, 60)
        g = fl.shape_geometry(pts)
        axis = np.array([0.2, 0.1, -1]) / np.linalg.norm([0.2, 0.1, -1])
        self.assertGreater(float(np.dot(g['axis'], axis)), 0.999)
        self.assertLess(np.linalg.norm(np.array(g['apex']) - [10, 20, 300]), 2.0)
        self.assertAlmostEqual(g['length'], 200, delta=1)
        self.assertAlmostEqual(g['half_angle'], math.degrees(math.atan2(59.5, 200)), delta=1.0)

    def test_flat_card_center(self):
        pts = np.array([[-10, 0, -5], [10, 0, -5], [10, 0, 15], [-10, 0, 15]], float)
        g = fl.shape_geometry(pts)
        np.testing.assert_allclose(g['center'], [0, 0, 5])


class Math(unittest.TestCase):
    def test_asset_keys_match_the_docs(self):
        self.assertEqual(rl.asset_key('meshes/landscape/plants/fern01.nif|fern01:0|0'), 'B869AD88B49D4A81')
        self.assertEqual(rl.light_key('fallout4.esm|01a2b3'), 'light_67E6E264E6A0B5C4')
        self.assertEqual(rl.light_key('Fallout4.esm|1A2B3'), 'light_67E6E264E6A0B5C4')

    def test_engine_matched_is_the_plugin_formula(self):
        # A fade-1, 256-unit light: emitter 256/16 = 16, intensity 0.1138 x 0.5625 x 8^2.
        r, i = rl.engine_matched(256, 1.0)
        self.assertAlmostEqual(r, 16.0)
        self.assertAlmostEqual(i, 0.1138 * 0.5625 * 64, places=5)
        # The near-field growth stops at MaxEmitterRadius 24; 0.025 x radius wins past 960 units.
        r, i = rl.engine_matched(512, 0.5)
        self.assertAlmostEqual(r, 24.0)
        self.assertAlmostEqual(i, 0.1138 * 0.5 * 0.5625 * (256 / 24) ** 2, places=4)
        r, i = rl.engine_matched(1024, 0.5)
        self.assertAlmostEqual(r, 25.6)

    def test_orient_turns_minus_z_onto_the_direction(self):
        for d in ([0, 0, -1], [0, 0, 1], [1, 0, 0], [0.3, -0.8, -0.5], [-0.69, -0.55, -0.46]):
            d = np.array(d, float) / np.linalg.norm(d)
            q = rl.orient_quat(d)
            np.testing.assert_allclose(rl.quat_rotate(q, [0, 0, -1]), d, atol=1e-9)

    def test_remix_axes_swap_x_and_y(self):
        np.testing.assert_allclose(rl.to_remix([1, 2, 3]), [2, 1, 3])

    def test_collection_part_placement(self):
        world = types.SimpleNamespace(
            bases={'s|1': {'type': 'SCOL', 'model': 'meshes/scol/x.nif', 'edid': 'S'},
                   'p|2': {'type': 'STAT', 'model': 'meshes/lamp.nif', 'edid': 'Lamp'}},
            scol={'s|1': [('p|2', (100, 0, 0, 0, 0, math.pi / 2), 2.0)]})
        ref = {'base': 's|1', 'pos': (1000, 0, 0), 'rot': (0, 0, math.pi / 2), 'scale': 1.0}
        (base, model, R, T, S), = rl.placements(world, ref)
        self.assertEqual((base, model, S), ('p|2', 'meshes/lamp.nif', 2.0))
        # The part sits 100 units along the collection's turned +X.
        np.testing.assert_allclose(T, [1000, 0, 0] + gd.euler_matrix((0, 0, math.pi / 2)) @ [100, 0, 0],
                                   atol=1e-9)
        np.testing.assert_allclose(R, gd.euler_matrix((0, 0, math.pi / 2)) @ gd.euler_matrix((0, 0, math.pi / 2)),
                                   atol=1e-12)


def light(ref, pos, radius=256, flags=0, model='', disabled=False, parent=None, is_fill=False):
    return {'ref': ref, 'pos': np.array(pos, float), 'radius': radius, 'flags': flags, 'edid': ref, 'model': model,
            'color': 0, 'disabled': disabled, 'parent': parent, 'spot': bool(flags & rl.F_SPOT), 'fill': is_fill}


class Decisions(unittest.TestCase):
    def test_cover(self):
        site = {'center': np.zeros(3)}
        self.assertIsNotNone(rl.covering_light(site, [light('a|1', [0, 0, 100])]))
        self.assertIsNotNone(rl.covering_light(site, [light('a|1', [0, 0, 200], radius=512)]))
        self.assertIsNone(rl.covering_light(site, [light('a|1', [0, 0, 200], radius=256)]))
        self.assertIsNone(rl.covering_light(site, [light('a|1', [0, 0, 300], radius=4096)]))

    def test_anchor_skips_lights_that_move_or_go_out(self):
        site = {'center': np.zeros(3)}
        lights = [light('a|1', [0, 0, 10], flags=rl.F_SPOT), light('a|2', [0, 0, 20], model='m.nif'),
                  light('a|3', [0, 0, 30], disabled=True), light('a|4', [0, 0, 40], parent='a|9'),
                  light('a|5', [0, 0, 50], flags=rl.F_FLICKER), light('a|6', [0, 0, 60]),
                  light('a|7', [0, 0, 70])]
        best, d = rl.anchor_for(site, lights, {'a|6'}, math.inf)
        self.assertEqual((best['ref'], d), ('a|7', 70.0))
        self.assertIsNone(rl.anchor_for(site, lights, set(), 25.0))

    def test_fill_lights_light_nothing_and_carry_nothing(self):
        site = {'center': np.zeros(3)}
        lights = [light('a|1', [0, 0, 10], is_fill=True), light('a|2', [0, 0, 120])]
        L, d = rl.covering_light(site, lights)
        self.assertEqual((L['ref'], d), ('a|2', 120.0))
        self.assertIsNone(rl.covering_light(site, lights[:1]))
        best, d = rl.anchor_for(site, lights, set(), math.inf)
        self.assertEqual(best['ref'], 'a|2')


class FillLights(unittest.TestCase):
    def ligh(self, flags=0, gobo='', model=''):
        return {'flags': flags, 'gobo': gobo, 'model': model}

    def test_rule(self):
        self.assertTrue(fill.rule_catches(0x8000, ''))
        self.assertTrue(fill.rule_catches(0x100000, ''))
        self.assertTrue(fill.rule_catches(0, 'Textures\GOBO\BounceLightGobo02_d.dds'))
        self.assertFalse(fill.rule_catches(0x4000, 'Textures\GOBO\BldPlugGoboA_d.dds'))

    def test_classifier_table_and_fade_cap(self):
        c = fill.Classifier({'a|000001': fill.FILL, 'a|000002': fill.ANCHOR}, max_fade=2.0)
        self.assertTrue(c.candidate('a|000001', self.ligh(), 0.2))
        self.assertFalse(c.candidate('a|000002', self.ligh(0x8000), 0.2))
        self.assertTrue(c.candidate('a|000003', self.ligh(0x8000), 2.0))
        self.assertFalse(c.candidate('a|000003', self.ligh(0x8000), 2.5))
        self.assertTrue(c.candidate('a|000003', self.ligh(0x8000), 2.5, capped=False))
        self.assertFalse(c.candidate('a|000003', self.ligh(0x8000, model='m.nif'), 0.2))
        self.assertFalse(c.candidate('a|000003', self.ligh(), 0.2))

    def test_table_round_trip(self):
        rows = {'fallout4.esm|044cab': fill.FILL, 'dlccoast.esm|000123': fill.ANCHOR}
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, 'fill.inc')
            fill.write_table(path, rows)
            self.assertEqual(fill.read_table(path), rows)


@unittest.skipUnless(importlib.util.find_spec('pxr'), 'usd-core is not installed')
class Usd(unittest.TestCase):
    def test_child_light_lands_at_the_fixture(self):
        from pxr import Gf, Usd as PxrUsd, UsdGeom

        anchor = light('fallout4.esm|0abcde', [1000, -2000, 300])
        site = {'center': np.array([1040, -1980, 350.0]), 'shape': 'spot', 'axis': np.array([0.3, -0.2, -0.93]),
                'half_angle': 20.0, 'reach': 200.0, 'color': np.array([1, 0.9, 0.8]), 'strength': 1.0,
                'ref': 'fallout4.esm|012345', 'model': 'meshes/x.nif', 'index': 0, 'base_edid': 'X',
                'kinds': {'light_cone': 1}, 'in_collection': False}
        args = types.SimpleNamespace(fade=0.6, intensity=1.0, unit_scale=1.0)
        row = {'action': 'add', 'anchor': anchor['ref'], 'anchor_prim': rl.light_key(anchor['ref']),
               'light': rl.new_light(site, anchor, args), 'prim': 'real_0123456789ABCDEF', 'site': site,
               'unhidden': []}
        text = rl.usda({'cell Test': {'rows': [row], 'lights': 1}})
        with tempfile.TemporaryDirectory() as d:
            path = os.path.join(d, 'mod.usda')
            with open(path, 'w', newline='\n') as f:
                f.write(text)
            stage = PxrUsd.Stage.Open(path)
            parent = stage.GetPrimAtPath('/RootNode/lights/' + row['anchor_prim'])
            self.assertTrue(parent.IsValid())
            prim = parent.GetChild(row['prim'])
            self.assertEqual(prim.GetTypeName(), 'SphereLight')
            m = UsdGeom.Xformable(prim).ComputeLocalToWorldTransform(PxrUsd.TimeCode.Default())
            # Remix adds the anchor's position (X and Y swapped) to the child's.
            world_pos = np.array(m.ExtractTranslation()) + rl.to_remix(anchor['pos'])
            np.testing.assert_allclose(world_pos, rl.to_remix(site['center']), atol=1e-3)
            aim = np.array(m.TransformDir(Gf.Vec3d(0, 0, -1)))
            np.testing.assert_allclose(aim / np.linalg.norm(aim), rl.to_remix(site['axis'] / np.linalg.norm(
                site['axis'])), atol=1e-5)
            self.assertAlmostEqual(prim.GetAttribute('inputs:shaping:cone:angle').Get(), 20.0, places=4)


if __name__ == '__main__':
    unittest.main()
