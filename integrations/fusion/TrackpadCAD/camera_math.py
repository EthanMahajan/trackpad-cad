"""Camera movement in Fusion world units, independent of the Fusion runtime."""

from math import atan2, cos, exp, hypot, radians, sin
from typing import NamedTuple


class Vec(NamedTuple):
    x: float
    y: float
    z: float

    def __add__(self, other):
        return Vec(self.x + other.x, self.y + other.y, self.z + other.z)

    def __sub__(self, other):
        return Vec(self.x - other.x, self.y - other.y, self.z - other.z)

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


Y_UP = Vec(0, 1, 0)
Z_UP = Vec(0, 0, 1)


def rotate(vector, axis, angle):
    cosine = cos(angle)
    return (vector * cosine + axis.cross(vector) * sin(angle) +
            axis * (axis.dot(vector) * (1 - cosine)))


def constrained_orbit(back, right, model_up, yaw, pitch):
    vertical = back.dot(model_up)
    horizontal = back - model_up * vertical
    horizontal_length = hypot(*horizontal)
    # When starting from a top or bottom view, use the current screen right
    # to choose which way to leave the pole.
    heading = horizontal.unit() if horizontal_length > 1e-10 else right.cross(model_up).unit()
    heading = rotate(heading, model_up, -yaw)
    limit = radians(89.9)
    elevation = max(-limit, min(limit, atan2(vertical, horizontal_length) + pitch))
    back = heading * cos(elevation) + model_up * sin(elevation)
    right = model_up.cross(heading).unit()
    return back, right


def zoom_anchor_on_target_plane(point, eye, target, ortho):
    """Intersect Fusion's cursor ray with the plane through the camera target."""
    offset = eye - target
    back = offset.unit()
    if ortho:
        delta = point - target
        return delta - back * delta.dot(back)
    ray = point - eye
    depth = ray.dot(back)
    if abs(depth) < 1e-10:
        return None
    return offset - ray * (offset.dot(back) / depth)


def orbit_pick_rays(eye, target, up, width, height, ortho):
    """Aim at the view center, then test four nearby points if it is empty."""
    forward = (target - eye).unit()
    right = forward.cross(up).unit()
    vertical = right.cross(forward)
    yield eye, forward
    for offset in (right * (width * .08), right * (-width * .08),
                   vertical * (height * .08), vertical * (-height * .08)):
        yield ((eye + offset, forward) if ortho else (eye, (target + offset - eye).unit()))


def ray_box_entry(origin, direction, minimum, maximum):
    """Distance along a ray to the first possible surface in an axis-aligned box."""
    entry, exit_at = 0, float('inf')
    for start, step, lo, hi in zip(origin, direction, minimum, maximum):
        if abs(step) < 1e-12:
            if start < lo or start > hi:
                return None
            continue
        a, b = (lo - start) / step, (hi - start) / step
        entry, exit_at = max(entry, min(a, b)), min(exit_at, max(a, b))
        if entry > exit_at:
            return None
    return entry


def transform(eye, target, up, width, height, anchor, translation, orbit, log_zoom, ortho,
              *, orbit_up=None, orbit_pivot=None, cursor_offset=None):
    """Pan and orbit, then zoom about the target-plane point under the cursor."""
    offset = eye - target
    back = offset.unit()
    right = up.cross(back).unit()
    up = back.cross(right)
    if orbit[0] or orbit[1]:
        if orbit_pivot is not None:
            difference = target - orbit_pivot
            pivot_right, pivot_up, pivot_back = difference.dot(right), difference.dot(up), difference.dot(back)
        if orbit_up is None:
            angle = hypot(*orbit)
            axis = (right * -orbit[1] + up * -orbit[0]) * (1 / angle)
            offset = rotate(offset, axis, angle)
            right = rotate(right, axis, angle)
            back = offset.unit()
        else:
            back, right = constrained_orbit(back, right, orbit_up, *orbit)
            offset = back * hypot(*offset)
        up = back.cross(right)
        if orbit_pivot is not None:
            target = orbit_pivot + right * pivot_right + up * pivot_up + back * pivot_back

    # Trackpad Y and viewport Y increase downwards, while camera up points up.
    if translation[0] or translation[1]:
        world_pan = right * (-translation[0] * width) + up * (translation[1] * width)
        target = target + world_pan
    if not log_zoom:
        return target + offset, target, up, width, height
    factor = exp(-max(-0.35, min(0.35, log_zoom)))
    if cursor_offset is None:
        cursor_offset = right * (anchor[0] * width) + up * (-anchor[1] * height)
    target = target + cursor_offset * (1 - factor)
    eye = target + offset * (1 if ortho else factor)
    return eye, target, up, width * factor, height * factor
