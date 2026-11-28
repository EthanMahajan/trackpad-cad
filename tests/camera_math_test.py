from math import exp, isclose, pi
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'integrations/fusion/TrackpadCAD'))
from camera_math import Vec, transform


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

    def test_cursor_anchoring_in_orthographic_and_perspective_cameras(self):
        for orthographic in (False, True):
            with self.subTest(orthographic=orthographic):
                eye, target, _, width, height = transform(
                    self.eye, self.target, self.up, 10, 5, (.2, .3), (0, 0), (0, 0), .21, orthographic)
                fixed_world_point = target + Vec(.2 * width, -.3 * height, 0)
                self.check_vector(fixed_world_point, Vec(2, -1.5, 0))
                self.assertAlmostEqual(eye.z, 10 if orthographic else 10 * exp(-.21))
                self.assertAlmostEqual(width, 10 * exp(-.21))


if __name__ == '__main__':
    unittest.main()
