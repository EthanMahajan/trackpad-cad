"""Pick a nearby visible surface in Fusion's assembly coordinate system."""

from math import isfinite
from time import perf_counter_ns

import adsk.core
import adsk.fusion

from .camera_math import Vec, orbit_pick_rays, ray_box_entry


def _vec(point):
    return Vec(point.x, point.y, point.z)


def _first_hit(component, origin, direction, world_transform=None):
    start = adsk.core.Point3D.create(*origin)
    ray = adsk.core.Vector3D.create(*direction)
    if world_transform is not None:
        inverse = world_transform.copy()
        if not inverse.invert() or not start.transformBy(inverse) or not ray.transformBy(inverse):
            return None
    hits = adsk.core.ObjectCollection.create()
    component.findBRepUsingRay(start, ray, adsk.fusion.BRepEntityTypes.BRepFaceEntityType, -1, True, hits)
    if not hits.count:
        return None
    point = adsk.core.Point3D.cast(hits.item(0))
    if point is None:
        return None
    if world_transform is not None and not point.transformBy(world_transform):
        return None
    position = _vec(point)
    return position if all(map(isfinite, position)) else None


def visible_orbit_pivot(root, eye, target, up, width, height, ortho):
    # Limit extra work after the center check on large assemblies. A single
    # synchronous call into Fusion may itself run longer than this budget.
    deadline = perf_counter_ns() + 20_000_000
    rays = orbit_pick_rays(eye, target, up, width, height, ortho)
    origin, direction = next(rays)
    center_hit = _first_hit(root, origin, direction)
    occurrences = root.allOccurrences
    visible_bounds = []
    for occurrence in occurrences:
        if perf_counter_ns() >= deadline:
            break
        if occurrence.isVisible:
            bounds = occurrence.boundingBox
            if bounds is not None:
                visible_bounds.append((occurrence, _vec(bounds.minPoint), _vec(bounds.maxPoint)))

    for index, (origin, direction) in enumerate(((origin, direction), *rays)):
        if index > 0 and perf_counter_ns() >= deadline:
            break
        hit = center_hit if index == 0 else _first_hit(root, origin, direction)
        distance = (hit - origin).dot(direction) if hit is not None else float('inf')
        candidates = []
        for occurrence, minimum, maximum in visible_bounds:
            entry = ray_box_entry(origin, direction, minimum, maximum)
            if entry is not None and entry < distance:
                candidates.append((entry, occurrence))
        for candidate_index, (entry, occurrence) in enumerate(sorted(candidates, key=lambda item: item[0])):
            if entry >= distance or (candidate_index > 0 and perf_counter_ns() >= deadline):
                break
            point = _first_hit(occurrence.component, origin, direction, occurrence.transform2)
            if point is not None:
                depth = (point - origin).dot(direction)
                if 0 < depth < distance:
                    hit, distance = point, depth
        if hit is not None:
            return hit
    return None
