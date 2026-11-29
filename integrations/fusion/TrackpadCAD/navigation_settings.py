"""Settings validation and defaults shared by the Fusion dialog and adapter."""

import math
from typing import NamedTuple


SENSITIVITY_FIELDS = (
    ('camera_pan_gain', 'Pan sensitivity (%)', 1.05),
    ('camera_orbit_radians', 'Orbit sensitivity (%)', 3.4),
    ('camera_zoom_gain', 'Zoom sensitivity (%)', 1.15),
)
DIRECTION_FIELDS = (
    ('invert_pan_x', 'Invert pan X'),
    ('invert_pan_y', 'Invert pan Y'),
    ('invert_orbit_x', 'Invert orbit X'),
    ('invert_orbit_y', 'Invert orbit Y'),
    ('invert_zoom', 'Invert pinch zoom'),
)
ORBIT_STYLES = {
    'Constrained (Fusion up)': 'constrained',
    'Constrained (Y up)': 'constrained_y',
    'Constrained (Z up)': 'constrained_z',
    'Free': 'free',
}
ORBIT_CENTERS = {
    'Automatic (near view center)': 'automatic',
    'View center': 'view', 'Model center': 'model', 'Selected point': 'selection',
}
ZOOM_TARGETS = {'Cursor': 'cursor', 'View center': 'center'}
CURVE_CHOICES = {
    'Linear': 'linear', 'Natural': 'natural', 'Capped Power': 'capped_power',
    'Smoothstep': 'smoothstep', 'Motivity': 'motivity',
}
CURVE_IDS = {'linear': 0, 'natural': 3, 'capped_power': 4, 'smoothstep': 5, 'motivity': 6}
CURVE_DEFAULTS = {
    'pan': {'style': 'linear', 'midpoint': .75, 'growth': 1.0, 'limit': 1.5},
    'zoom': {'style': 'linear', 'midpoint': 1.0, 'growth': 1.0, 'limit': 1.5},
}
CURVE_RANGES = {'midpoint': (.05, 30), 'growth': (.1, 5), 'limit': (1, 5)}


class CameraOptions(NamedTuple):
    gains: tuple
    directions: tuple
    style: str
    center: str
    zoom_target: str


def camera_options(data):
    gains = tuple(float(data.get(key, default)) for key, _, default in SENSITIVITY_FIELDS)
    if any(not math.isfinite(gain) or gain == 0 or abs(gain) > 20 for gain in gains):
        raise ValueError('Camera gains must be finite, nonzero and within ±20')
    directions = []
    for (key, _), gain in zip(DIRECTION_FIELDS, (gains[0], gains[0], gains[1], gains[1], gains[2])):
        inverted = data.get(key, False)
        if not isinstance(inverted, bool):
            raise ValueError(f'{key} must be true or false')
        # Fold the legacy signed camera gain into the displayed direction.
        directions.append(-1 if inverted != (gain < 0) else 1)
    return CameraOptions(
        tuple(map(abs, gains)), tuple(directions),
        choice(data, 'orbit_style', ORBIT_STYLES, 'constrained'),
        choice(data, 'orbit_center', ORBIT_CENTERS, 'automatic'),
        choice(data, 'zoom_target', ZOOM_TARGETS, 'cursor'),
    )


def choice(data, key, choices, default):
    value = data.get(key, default)
    if value not in choices.values():
        raise ValueError(f'Invalid {key}: {value}')
    return value


def response_options(data, gesture):
    default = CURVE_DEFAULTS[gesture]
    curve = data.get(f'{gesture}_response', {})
    if not isinstance(curve, dict):
        raise ValueError(f'{gesture}_response must be an object')
    result = {'style': choice(curve, 'style', CURVE_CHOICES, default['style'])}
    for key, (minimum, maximum) in CURVE_RANGES.items():
        value = float(curve.get(key, default[key]))
        if not minimum <= value <= maximum:
            raise ValueError(f'{gesture} {key} must be between {minimum} and {maximum}')
        result[key] = value
    return result
