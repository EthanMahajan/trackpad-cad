from math import exp, hypot, isclose, pi, radians, sin
from pathlib import Path
import sys
import unittest
from types import SimpleNamespace
from unittest.mock import Mock, PropertyMock, patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'integrations/fusion'))
from TrackpadCAD.camera_math import Vec, Y_UP, Z_UP, orbit_pick_rays, ray_box_entry, transform, zoom_anchor_on_target_plane
from TrackpadCAD.navigation_settings import camera_options, response_options

with patch.dict(sys.modules, {name: Mock() for name in ('adsk', 'adsk.core', 'adsk.fusion')}):
    from TrackpadCAD import orbit_picking


class CameraMathTest(unittest.TestCase):
    def setUp(self):
        self.eye = Vec(0, 0, 10)
        self.target = Vec(0, 0, 0)
        self.up = Vec(0, 1, 0)

    def check_vector(self, actual, expected):
        self.assertTrue(all(isclose(a, e, abs_tol=1e-10) for a, e in zip(actual, expected)),
                        (actual, expected))

    def screen_position(self, point, eye, target, up):
        right = up.cross((eye - target).unit()).unit()
        return (point - target).dot(right), -(point - target).dot(up)

    def test_custom_pivot_stays_fixed_in_camera_space(self):
        pivot = Vec(2, -1, 3)
        for axis in (None, Y_UP, Z_UP):
            for ortho in (True, False):
                with self.subTest(axis=axis, ortho=ortho):
                    eye, target, up, _, _ = transform(
                        self.eye, self.target, self.up, 10, 5, (0, 0), (0, 0), (.25, .15), 0, ortho,
                        orbit_up=axis, orbit_pivot=pivot)
                    before = self.screen_position(pivot, self.eye, self.target, self.up)
                    after = self.screen_position(pivot, eye, target, up)
                    for expected, actual in zip(before, after):
                        self.assertAlmostEqual(actual, expected)
                    self.assertAlmostEqual(hypot(*(eye - pivot)), hypot(*(self.eye - pivot)))

    def test_fusion_profile_defaults_and_signed_legacy_gains(self):
        default = camera_options({})
        self.assertEqual((default.style, default.center, default.zoom_target), ('constrained', 'automatic', 'cursor'))
        self.assertEqual(response_options({}, 'pan')['style'], 'linear')
        migrated = camera_options({'camera_pan_gain': -2.625, 'camera_zoom_gain': -1.15, 'invert_pan_x': True})
        self.assertEqual(migrated.gains, (2.625, 3.4, 1.15))
        self.assertEqual(migrated.directions, (1, -1, 1, 1, -1))

    def test_independent_response_profiles(self):
        data = {'pan_response': {'style': 'motivity', 'midpoint': .8, 'growth': 1.25, 'limit': 2},
                'zoom_response': {'style': 'smoothstep'}}
        self.assertEqual(response_options(data, 'pan'), data['pan_response'])
        self.assertEqual(response_options(data, 'zoom'), {'style': 'smoothstep', 'midpoint': 1, 'growth': 1, 'limit': 1.5})
        for curve in ({'style': 'unknown'}, {'midpoint': 0}, {'growth': float('nan')}, {'limit': 6}):
            with self.subTest(curve=curve), self.assertRaises(ValueError):
                response_options({'pan_response': curve}, 'pan')

    def test_orbit_pick_rays_and_assembly_bounds(self):
        for ortho in (True, False):
            rays = list(orbit_pick_rays(self.eye, self.target, self.up, 10, 5, ortho))
            self.assertEqual(rays[0], (self.eye, Vec(0, 0, -1)))
            origin, direction = rays[1]
            cross_target_plane = origin + direction * (-origin.z / direction.z)
            self.check_vector(cross_target_plane, Vec(.8, 0, 0))
        direction = Vec(0, 0, -1)
        self.assertEqual(ray_box_entry(self.eye, direction, Vec(-1, -1, 2), Vec(1, 1, 4)), 6)
        self.assertIsNone(ray_box_entry(self.eye, direction, Vec(2, -1, 2), Vec(4, 1, 4)))
        self.assertIsNone(ray_box_entry(self.eye, direction, Vec(-1, -1, 12), Vec(1, 1, 14)))

    def test_occurrence_bounds_revalidate_geometry_placement_and_visibility(self):
        occurrence = Mock(fullPathName='Part:1', isVisible=True)
        occurrence.component.revisionId = 'A'
        occurrence.transform2.asArray.return_value = [1, 0, 0]
        box = PropertyMock(return_value=SimpleNamespace(minPoint=self.target, maxPoint=self.eye))
        type(occurrence).boundingBox = box
        cache = {}
        def collect():
            return orbit_picking._visible_bounds([occurrence], cache, float('inf'))
        self.assertEqual(collect(), collect())
        self.assertEqual(box.call_count, 1)
        occurrence.component.revisionId = 'B'
        collect()
        occurrence.transform2.asArray.return_value = [1, 0, 2]
        collect()
        occurrence.isVisible = False
        self.assertEqual(collect(), [])
        self.assertFalse(cache)
        occurrence.isVisible = True
        collect()
        self.assertEqual(box.call_count, 4)

    def test_center_hit_skips_neighbor_rays_and_expensive_pick_respects_budget(self):
        root = SimpleNamespace(allOccurrences=[])
        def pick():
            return orbit_picking.visible_orbit_pivot(root, self.eye, self.target, self.up, 10, 5, True, {})
        with patch.object(orbit_picking, '_first_hit', return_value=self.target) as intersect:
            self.assertEqual(pick(), self.target)
            self.assertEqual(intersect.call_count, 1)
        candidate = (Mock(), Mock(), Vec(-1, -1, 2), Vec(1, 1, 4))
        with patch.object(orbit_picking, '_visible_bounds', return_value=[candidate]), \
             patch.object(orbit_picking, 'perf_counter_ns', side_effect=[0, 1, 21_000_000, 21_000_000]), \
             patch.object(orbit_picking, '_first_hit', return_value=None) as intersect:
            self.assertIsNone(pick())
            self.assertEqual(intersect.call_count, 1)

    def test_diagonal_pan_in_camera_space(self):
        eye, target, up, width, height = transform(
            self.eye, self.target, self.up, 10, 5, (.2, .3), (.1, .15), (0, 0), 0, True)
        self.check_vector(eye, Vec(-1, 1.5, 10))
        self.check_vector(target, Vec(-1, 1.5, 0))
        self.check_vector(up, self.up)
        self.assertEqual((width, height), (10, 5))
        projected_x, projected_y = self.screen_position(self.target, eye, target, up)
        self.assertGreater(projected_x, 0)
        self.assertGreater(projected_y, 0)

    def test_free_orbit_preserves_pivot_radius_and_orthonormal_orientation(self):
        eye, target, up, _, _ = transform(
            self.eye, self.target, self.up, 10, 5, (0, 0), (0, 0), (pi / 2, pi / 4), 0, True)
        self.assertEqual(target, self.target)
        self.assertAlmostEqual((eye - target).dot(eye - target), 100)
        self.assertAlmostEqual(up.dot(eye - target), 0)
        self.assertAlmostEqual(up.dot(up), 1)
        self.assertNotAlmostEqual(up.x, 0)

    def test_grab_direction_and_reversal_in_free_orbit(self):
        for dx, dy in ((.3, 0), (0, .3), (.3, .3), (-.3, -.3)):
            with self.subTest(dx=dx, dy=dy):
                eye, target, up, _, _ = transform(
                    self.eye, self.target, self.up, 10, 5, (0, 0), (0, 0), (dx, dy), 0, True)
                x, y = self.screen_position(Vec(0, 0, 2), eye, target, up)
                self.assertGreater(x * dx + y * dy, 0)
                self.assertAlmostEqual(x * dy, y * dx)
                restored_eye, restored_target, restored_up, _, _ = transform(
                    eye, target, up, 10, 5, (0, 0), (0, 0), (-dx, -dy), 0, True)
                self.check_vector(restored_eye, self.eye)
                self.check_vector(restored_target, self.target)
                self.check_vector(restored_up, self.up)

    def test_constrained_yaw_preserves_elevation_and_uses_the_model_up_axis(self):
        for model_up, horizontal in ((Y_UP, Z_UP), (Z_UP, Vec(0, -1, 0))):
            with self.subTest(model_up=model_up):
                target = Vec(1, 2, 3)
                original_offset = horizontal * 8 + model_up * 6
                eye, new_target, up, _, _ = transform(
                    target + original_offset, target, model_up, 10, 5, (0, 0), (0, 0), (.4, 0), 0, True,
                    orbit_up=model_up)
                self.check_vector(new_target, target)
                self.assertAlmostEqual(hypot(*(eye - target)), 10)
                self.assertAlmostEqual((eye - target).dot(model_up), 6)
                right = up.cross((eye - target).unit())
                self.assertAlmostEqual(right.dot(model_up), 0)
                self.assertGreater(up.dot(model_up), 0)

    def test_constrained_pitch_changes_elevation_without_flipping_the_view(self):
        eye, target, up, _, _ = transform(
            self.eye, self.target, self.up, 10, 5, (0, 0), (0, 0), (0, .3), 0, True, orbit_up=Y_UP)
        self.assertAlmostEqual(eye.y / 10, sin(.3))
        for sign in (1, -1):
            with self.subTest(sign=sign):
                eye, target, up, _, _ = transform(
                    Y_UP * (10 * sign), self.target, Z_UP, 10, 5, (0, 0), (0, 0), (.5, sign), 0, True,
                    orbit_up=Y_UP)
                self.assertAlmostEqual(eye.y / 10, sign * sin(radians(89.9)))
                self.assertGreater(up.y, 0)
                right = up.cross((eye - target).unit())
                self.assertAlmostEqual(right.y, 0)
                moved_eye, _, moved_up, _, _ = transform(
                    eye, target, up, 10, 5, (0, 0), (0, 0), (0, -.2 * sign), 0, True,
                    orbit_up=Y_UP)
                self.assertLess(abs(moved_eye.y), abs(eye.y))
                self.assertGreater(moved_up.y, 0)

    def test_cursor_anchoring_in_orthographic_and_perspective_cameras(self):
        for orthographic in (False, True):
            with self.subTest(orthographic=orthographic):
                eye, target, _, width, height = transform(
                    self.eye, self.target, self.up, 10, 5, (.2, .3), (0, 0), (0, 0), .21, orthographic)
                fixed_world_point = target + Vec(.2 * width, -.3 * height, 0)
                self.check_vector(fixed_world_point, Vec(2, -1.5, 0))
                self.assertAlmostEqual(eye.z, 10 if orthographic else 10 * exp(-.21))
                self.assertAlmostEqual(width, 10 * exp(-.21))

    def test_center_zoom_preserves_the_view_target(self):
        for orthographic in (False, True):
            with self.subTest(orthographic=orthographic):
                eye, target, up, width, height = transform(
                    self.eye, self.target, self.up, 10, 5, (0, 0), (0, 0), (0, 0), .21, orthographic)
                self.check_vector(target, self.target)
                self.check_vector(up, self.up)
                self.assertAlmostEqual(eye.z, 10 if orthographic else 10 * exp(-.21))
                self.assertAlmostEqual(width, 10 * exp(-.21))
                self.assertAlmostEqual(height, 5 * exp(-.21))

    def test_cursor_zoom_uses_the_projected_ray_at_arbitrary_depth(self):
        offset = Vec(2, -1.5, 0)
        for orthographic in (False, True):
            for depth in (.35, 1.4):
                with self.subTest(orthographic=orthographic, depth=depth):
                    point = (offset + self.eye * (1 - depth) if orthographic
                             else self.eye + (offset - self.eye) * depth)
                    measured = zoom_anchor_on_target_plane(point, self.eye, self.target, orthographic)
                    self.check_vector(measured, offset)
                    eye, target, _, width, height = transform(
                        self.eye, self.target, self.up, 10, 5, (0, 0), (0, 0), (0, 0), .21,
                        orthographic, cursor_offset=measured)
                    if orthographic:
                        self.check_vector(target + Vec(.2 * width, -.3 * height, 0), offset)
                    else:
                        self.assertLess(hypot(*(offset - self.eye).cross(offset - eye)), 1e-9)


if __name__ == '__main__':
    unittest.main()
