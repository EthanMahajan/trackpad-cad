"""Pick a nearby visible surface in Fusion's assembly coordinate system."""

from math import isfinite
from itertools import chain
from time import perf_counter_ns

import adsk.core
import adsk.fusion

from .camera_math import Vec, orbit_pick_rays, ray_box_entry


def _vec(point):
    return Vec(point.x, point.y, point.z)


def _first_hit(component, origin, direction, deadline, world_transform=None):
    start = adsk.core.Point3D.create(*origin)
    ray = adsk.core.Vector3D.create(*direction)
    if world_transform is not None:
        inverse = world_transform.copy()
        if not inverse.invert() or not start.transformBy(inverse) or not ray.transformBy(inverse):
            return None
    hits = adsk.core.ObjectCollection.create()
    if perf_counter_ns() >= deadline:
        return None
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


def _visible_bounds(occurrences, cache, deadline):
    result = []
    for occurrence in occurrences:
        if perf_counter_ns() >= deadline:
            break
        try:
            path = occurrence.fullPathName
            if not occurrence.isVisible:
                cache.pop(path, None)
                continue
            component = occurrence.component
            transform = occurrence.transform2
            signature = (component.revisionId, tuple(transform.asArray()))
            cached = cache.get(path)
            if cached is None or cached[0] != signature:
                if perf_counter_ns() >= deadline:
                    break
                bounds = occurrence.boundingBox
                if bounds is None:
                    cache.pop(path, None)
                    continue
                cached = cache[path] = (signature, _vec(bounds.minPoint), _vec(bounds.maxPoint))
            result.append((component, transform, cached[1], cached[2]))
        except (RuntimeError, AttributeError):
            # Skip occurrences invalidated during an assembly rebuild or edit.
            continue
    return result


def visible_orbit_pivot(root, eye, target, up, width, height, ortho, cache):
    # Limit extra work after the center check on large assemblies. A single
    # synchronous call into Fusion may itself run longer than this budget.
    deadline = perf_counter_ns() + 20_000_000
    rays = orbit_pick_rays(eye, target, up, width, height, ortho)
    origin, direction = next(rays)
    center_hit = _first_hit(root, origin, direction, deadline)
    remaining = deadline - perf_counter_ns()
    if remaining <= 0:
        return center_hit
    # Reserve a share of the remaining time for a real surface intersection.
    try:
        occurrences = root.allOccurrences
    except (RuntimeError, AttributeError):
        return center_hit
    visible_bounds = _visible_bounds(occurrences, cache, deadline - remaining // 2)

    for index, (origin, direction) in enumerate(chain(((origin, direction),), rays)):
        if index > 0 and perf_counter_ns() >= deadline:
            break
        hit = center_hit if index == 0 else _first_hit(root, origin, direction, deadline)
        distance = (hit - origin).dot(direction) if hit is not None else float('inf')
        candidates = []
        for component, transform, minimum, maximum in visible_bounds:
            entry = ray_box_entry(origin, direction, minimum, maximum)
            if entry is not None and entry < distance:
                candidates.append((entry, component, transform))
        for entry, component, transform in sorted(candidates, key=lambda item: item[0]):
            if entry >= distance or perf_counter_ns() >= deadline:
                break
            point = _first_hit(component, origin, direction, deadline, transform)
            if point is not None:
                depth = (point - origin).dot(direction)
                if 0 < depth < distance:
                    hit, distance = point, depth
        if hit is not None:
            return hit
    return None
