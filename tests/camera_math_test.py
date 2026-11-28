from math import exp, hypot, isclose, pi, radians, sin
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'integrations/fusion/TrackpadCAD'))
from camera_math import Vec, Y_UP, Z_UP, transform, zoom_anchor_on_target_plane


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
