"""Camera movement in Fusion world units, independent of the Fusion runtime."""

from math import cos, exp, hypot, sin
from typing import NamedTuple


class Vec(NamedTuple):
    x: float
    y: float
    z: float

    def __add__(self, other):
        return Vec(self.x + other.x, self.y + other.y, self.z + other.z)

    def __sub__(self, other):
        return self + other * -1

    def __mul__(self, scale):
        return Vec(self.x * scale, self.y * scale, self.z * scale)

    def dot(self, other):
        return self.x * other.x + self.y * other.y + self.z * other.z

    def cross(self, other):
        return Vec(self.y * other.z - self.z * other.y,
                   self.z * other.x - self.x * other.z,
                   self.x * other.y - self.y * other.x)

    def unit(self):
        return self * (1 / hypot(*self))


def rotate(vector, axis, angle):
    return (vector * cos(angle) + axis.cross(vector) * sin(angle) +
            axis * (axis.dot(vector) * (1 - cos(angle))))


def transform(eye, target, up, width, height, anchor, translation, orbit, log_zoom, ortho):
    """Pan and free orbit, then zoom about the target-plane point under the cursor."""
    offset = eye - target
    back = offset.unit()
    right = up.cross(back).unit()
    up = back.cross(right)
    if orbit[0] or orbit[1]:
        angle = hypot(*orbit)
        axis = (right * -orbit[1] + up * -orbit[0]) * (1 / angle)
        offset = rotate(offset, axis, angle)
        right = rotate(right, axis, angle)
        up = offset.unit().cross(right)

    # Trackpad Y and viewport Y increase downwards, while camera up points up.
    world_pan = right * (-translation[0] * width) + up * (translation[1] * width)
    factor = exp(-max(-0.35, min(0.35, log_zoom)))
    cursor_offset = right * (anchor[0] * width) + up * (-anchor[1] * height)
    target = target + world_pan + cursor_offset * (1 - factor)
    eye = target + offset * (1 if ortho else factor)
    return eye, target, up, width * factor, height * factor
