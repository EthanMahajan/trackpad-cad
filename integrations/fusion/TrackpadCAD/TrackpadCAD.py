"""Fusion's UI and viewport adapter for the optional native navigation DLL."""

import ctypes
import json
import math
from pathlib import Path
from time import perf_counter_ns
import traceback
from ctypes import wintypes

import adsk.core
import adsk.fusion

from .camera_math import Vec, Y_UP, Z_UP, transform, zoom_anchor_on_target_plane
from .navigation_settings import (
    CURVE_CHOICES, CURVE_DEFAULTS, CURVE_IDS, CURVE_RANGES, DIRECTION_FIELDS, ORBIT_CENTERS,
    ORBIT_STYLES, SENSITIVITY_FIELDS, ZOOM_TARGETS, camera_options, response_options,
)
from .orbit_picking import visible_orbit_pivot


COMMAND_ID = 'TrackpadCADNavigationToggle'
SETTINGS_ID = 'TrackpadCADNavigationSettings'
RESUME_EVENT_ID = 'TrackpadCADResumeNavigation'
DESIGN_WORKSPACE_ID = 'FusionSolidEnvironment'
HERE = Path(__file__).resolve().parent
PROFILE_FILE = HERE / 'profile.json'
ORBIT_AXES = {'constrained_y': Y_UP, 'constrained_z': Z_UP}
_bindings = []
_native = None
_controls = []
_definitions = []
_execute = None
_camera_options = None
_model_up = Z_UP
_orbit_gesture = None
_orbit_pivot = None
_orbit_bounds = {}
_diagnostics = False
_navigation_enabled = False
_resume_event_registered = False
_resume_pending = False
_attach_us = 0
_readback_changes = 0
_viewport_refreshes = 0
_scene_update_peak_us = 0
_cursor_zoom_updates = 0
_cursor_zoom_peak_drift = 0.0
_orbit_pick_hits = 0
_orbit_pick_peak_us = 0
_orbit_pivot_peak_drift = 0.0
_camera_failure_reasons = {}
_last_camera_failure = None

CameraUpdate = ctypes.CFUNCTYPE(wintypes.BOOL, ctypes.c_int, ctypes.c_double, ctypes.c_double,
                               ctypes.c_double, wintypes.HWND, wintypes.LONG, wintypes.LONG)
_user32 = ctypes.windll.user32
_user32.ScreenToClient.argtypes = (wintypes.HWND, ctypes.POINTER(wintypes.POINT))
_user32.GetClientRect.argtypes = (wintypes.HWND, ctypes.POINTER(wintypes.RECT))


class Counters(ctypes.Structure):
    _fields_ = [(key, ctypes.c_uint64) for key in (
        'pointer_messages', 'accepted_frames', 'claimed_gestures', 'camera_updates', 'camera_failures',
        'down_messages', 'out_of_bounds', 'other_window', 'modal_or_mouse', 'synthetic_frames',
        'synthetic_error', 'camera_peak_microseconds', 'queued_pointers', 'frame_query_failures',
        'frame_query_error', 'interrupted_streams', 'raw_available', 'raw_frames', 'raw_gestures',
        'pan_updates', 'orbit_updates', 'zoom_updates', 'shift_frames', 'camera_queue_peak_microseconds',
        'camera_total_microseconds', 'stale_input_frames', 'stale_camera_batches',
        'camera_updates_over_17ms', 'camera_updates_over_33ms', 'raw_decode_peak_microseconds',
        'command_boundaries', 'owned_foreground_updates', 'first_camera_microseconds',
        'first_camera_after_command_peak_microseconds')]


class HealthCounters(ctypes.Structure):
    _fields_ = [(key, ctypes.c_uint64) for key in (
        'raw_pointer_fallbacks', 'recovered_stalls', 'pruned_held_pointers', 'pruned_targets',
        'geometry_updates', 'hotkey_failures', 'raw_class_reused', 'raw_registration_lost')]


class Profile(ctypes.Structure):
    _fields_ = [
        ('pan_pixels', ctypes.c_double),
        ('orbit_pixels', ctypes.c_double),
        ('wheel_detents', ctypes.c_double),
        ('smoothing', ctypes.c_double),
        ('arbitration', ctypes.c_int),
        ('inertia_mask', ctypes.c_int),
        ('diagnostics', ctypes.c_int),
    ]


class SpeedCurve(ctypes.Structure):
    _fields_ = [('style', ctypes.c_int), ('midpoint', ctypes.c_double),
                ('growth', ctypes.c_double), ('limit', ctypes.c_double)]


def read_settings():
    return json.loads(PROFILE_FILE.read_text(encoding='utf-8'))


def configure_curves(pan, zoom):
    curves = [SpeedCurve(CURVE_IDS[data['style']], data['midpoint'], data['growth'], data['limit'])
              for data in (pan, zoom)]
    if not _native.cad_set_viewport_curves(*(ctypes.byref(curve) for curve in curves)):
        raise RuntimeError('Fusion’s navigation bridge could not apply the response curves.')


def read_profile(data):
    profile = Profile(
        float(data['pan_pixels']),
        float(data['orbit_pixels']),
        float(data['wheel_detents']),
        float(data['smoothing_hz']),
        {'simultaneous': 0, 'dominant': 1, 'adaptive': 2}[data['arbitration']],
        0,
        int(data.get('diagnostics') is True),
    )
    for bit, key in enumerate(('pan_inertia', 'orbit_inertia', 'zoom_inertia')):
        if not isinstance(data[key], bool):
            raise ValueError(f'{key} must be true or false')
        if data[key]:
            profile.inertia_mask |= 1 << bit
    backend = data['backend']
    if backend not in ('camera', 'native'):
        raise ValueError('backend must be camera or native')
    return profile, backend, camera_options(data), data.get('diagnostics') is True


def _record_camera_failure(reason):
    global _last_camera_failure
    _last_camera_failure = reason
    if _diagnostics:
        _camera_failure_reasons[reason] = _camera_failure_reasons.get(reason, 0) + 1


def report_diagnostics():
    if not _diagnostics or _native is None:
        return
    counts = Counters()
    _native.cad_counters(ctypes.byref(counts))
    values = {key: getattr(counts, key) for key, _ in Counters._fields_}
    if hasattr(_native, 'cad_health_counters'):
        health = HealthCounters()
        _native.cad_health_counters(ctypes.byref(health))
        values['health'] = {key: getattr(health, key) for key, _ in HealthCounters._fields_}
    p95, peak = ctypes.c_uint64(), ctypes.c_uint64()
    for first_orbit, label in ((False, 'batch'), (True, 'first_orbit')):
        _native.cad_batch_latency(first_orbit, ctypes.byref(p95), ctypes.byref(peak))
        values[f'{label}_to_refresh_p95_microseconds'] = p95.value
        values[f'{label}_to_refresh_peak_microseconds'] = peak.value
    values['active'] = bool(_native.cad_active())
    values['attach_microseconds'] = _attach_us
    values['camera_readback_changes'] = _readback_changes
    values['viewport_refreshes'] = _viewport_refreshes
    values['scene_update_peak_microseconds'] = _scene_update_peak_us
    values['cursor_zoom_updates'] = _cursor_zoom_updates
    values['cursor_zoom_peak_drift_pixels'] = _cursor_zoom_peak_drift
    values['orbit_pick_hits'] = _orbit_pick_hits
    values['orbit_pick_peak_microseconds'] = _orbit_pick_peak_us
    values['orbit_pivot_peak_drift_pixels'] = _orbit_pivot_peak_drift
    values['camera_failure_reasons'] = dict(_camera_failure_reasons)
    values['last_camera_failure'] = _last_camera_failure
    try:
        path = HERE / 'navigation-diagnostics.json'
        temporary = path.with_suffix('.tmp')
        temporary.write_text(json.dumps(values, indent=2), encoding='utf-8')
        temporary.replace(path)
    except OSError:
        pass


def xyz(point):
    return Vec(point.x, point.y, point.z)


def resolve_pivot(app, center, eye, target, up, width, height, ortho):
    design = adsk.fusion.Design.cast(app.activeProduct)
    root = design.rootComponent if design is not None else None
    if center == 'automatic':
        return visible_orbit_pivot(root, eye, target, up, width, height, ortho, _orbit_bounds) if root is not None else None
    if center == 'selection':
        selections = app.userInterface.activeSelections
        for index in range(selections.count - 1, -1, -1):
            selection = selections.item(index)
            if selection.entity.objectType in (
                    adsk.fusion.BRepFace.classType(), adsk.fusion.BRepEdge.classType(),
                    adsk.fusion.BRepVertex.classType()):
                if selection.point is not None:
                    point = xyz(selection.point)
                    if all(map(math.isfinite, point)):
                        return point
    bounds = root.boundingBox if root is not None else None
    if bounds is not None:
        minimum, maximum = xyz(bounds.minPoint), xyz(bounds.maxPoint)
        if minimum != maximum and all(map(math.isfinite, (*minimum, *maximum))):
            return (minimum + maximum) * .5
    return None


def current_orbit_pivot(app, center, eye, target, up, width, height, ortho):
    global _orbit_gesture, _orbit_pivot, _orbit_pick_hits, _orbit_pick_peak_us
    if center == 'view':
        return None
    gesture = _native.cad_viewport_gesture_id()
    if gesture != _orbit_gesture:
        _orbit_gesture = gesture
        started = perf_counter_ns() if _diagnostics else None
        try:
            _orbit_pivot = resolve_pivot(app, center, eye, target, up, width, height, ortho)
        except (RuntimeError, AttributeError):
            # A feature preview or automation edit can temporarily hide geometry from the API.
            _orbit_pivot = None
        if started is not None:
            _orbit_pick_hits += _orbit_pivot is not None
            _orbit_pick_peak_us = max(_orbit_pick_peak_us, (perf_counter_ns() - started) // 1000)
    return _orbit_pivot


def cursor_in_view(viewport, target, canvas, x, y):
    # Fusion's projection APIs can use framebuffer pixels while its viewport
    # width and screen coordinate helpers report DPI-scaled units.
    center = viewport.modelToViewSpace(target)
    if center is None or center.x <= 0 or center.y <= 0:
        return None
    point = wintypes.POINT(x, y)
    bounds = wintypes.RECT()
    if (_user32.ScreenToClient(canvas, ctypes.byref(point)) and
            _user32.GetClientRect(canvas, ctypes.byref(bounds))):
        width, height = bounds.right, bounds.bottom
        if (0 <= point.x < width and 0 <= point.y < height and
                math.isclose(width * center.y, height * center.x, rel_tol=.025)):
            return adsk.core.Point2D.create(point.x * 2 * center.x / width,
                                          point.y * 2 * center.y / height)
    anchor = viewport.screenToView(adsk.core.Point2D.create(x, y))
    if anchor is not None and 0 <= anchor.x < 2 * center.x and 0 <= anchor.y < 2 * center.y:
        return anchor
    return None


@CameraUpdate
def update_camera(drag, dx, dy, log_zoom, canvas, x, y):
    global _readback_changes, _viewport_refreshes, _cursor_zoom_updates, _cursor_zoom_peak_drift
    global _scene_update_peak_us, _orbit_gesture, _orbit_pivot_peak_drift
    app = adsk.core.Application.get()
    try:
        if _camera_options is None:
            _record_camera_failure('no_options')
            return False
        viewport = app.activeViewport
        if not viewport:
            _record_camera_failure('no_viewport')
            return False
        camera = viewport.camera
        target_point = camera.target
        eye, target, up = xyz(camera.eye), xyz(target_point), xyz(camera.upVector)
        old_eye, old_target = eye, target
        distance = math.hypot(*(eye - target))
        if not (distance > 1e-9 and math.hypot(*up) > 1e-9):
            _record_camera_failure('degenerate_camera')
            return False
        if math.hypot(*up.cross(eye - target)) <= 1e-9 * distance * math.hypot(*up):
            _record_camera_failure('collinear_up')
            return False
        # Check cameraType explicitly: Fusion throws RuntimeError when calling
        # getExtents() on a PerspectiveCameraType in newer API versions.
        cam_type = camera.cameraType
        if cam_type == adsk.core.CameraTypes.OrthographicCameraType:
            ok, width, height = camera.getExtents()
            if not ok:
                _record_camera_failure('get_extents_false')
                return False
            ortho = True
        elif cam_type == adsk.core.CameraTypes.PerspectiveWithOrthoFacesCameraType:
            try:
                ok, width, height = camera.getExtents()
                ortho = bool(ok)
            except RuntimeError:
                ortho = False
        else:
            ortho = False
        if not ortho:
            view_height = viewport.height
            angle = camera.perspectiveAngle
            if not view_height or not (0 < angle < math.pi):
                _record_camera_failure('invalid_perspective')
                return False
            height = 2 * distance * math.tan(angle / 2)
            width = height * viewport.width / view_height
        if not (0 < width < 1e12 and 0 < height < 1e12):
            _record_camera_failure('invalid_extents')
            return False
        old_extents = (width, height)
        (pan_gain, orbit_gain, zoom_gain), directions, style, orbit_center, zoom_target = _camera_options
        pan_x, pan_y, orbit_x, orbit_y, zoom_sign = directions
        if drag == 2:
            log_zoom = 0
        anchor = cursor_offset = None
        if log_zoom and zoom_target == 'cursor':
            anchor = cursor_in_view(viewport, target_point, canvas, x, y)
            if anchor is not None:
                point = viewport.viewToModelSpace(anchor)
                if point is not None:
                    cursor_offset = zoom_anchor_on_target_plane(xyz(point), eye, target, ortho)
                    if cursor_offset is not None and not math.hypot(*cursor_offset) <= math.hypot(width, height):
                        cursor_offset = None
        pan = (0, 0)
        if drag == 1:
            _orbit_gesture = None
            pan = (dx * pan_gain * pan_x, dy * pan_gain * pan_y)
            # Bound catch-up motion after a slow render, even at high sensitivity.
            pan_length = math.hypot(*pan)
            if pan_length > .075:
                pan = (pan[0] * .075 / pan_length, pan[1] * .075 / pan_length)
        orbit = (dx * orbit_gain * orbit_x, dy * orbit_gain * orbit_y) if drag == 2 else (0, 0)
        orbit_up = (_model_up if style == 'constrained' else ORBIT_AXES.get(style)) if drag == 2 else None
        orbit_pivot = (current_orbit_pivot(app, orbit_center, eye, target, up, width, height, ortho)
                       if drag == 2 else None)
        pivot_point = adsk.core.Point3D.create(*orbit_pivot) if _diagnostics and orbit_pivot is not None else None
        pivot_screen = viewport.modelToViewSpace(pivot_point) if pivot_point is not None else None
        eye, target, up, width, height = transform(
            eye, target, up, width, height, (0, 0), pan, orbit, log_zoom * zoom_gain * zoom_sign, ortho,
            orbit_up=orbit_up, orbit_pivot=orbit_pivot, cursor_offset=cursor_offset)
        camera.isSmoothTransition = False
        if eye != old_eye:
            camera.eye = adsk.core.Point3D.create(*eye)
        if target != old_target:
            camera.target = adsk.core.Point3D.create(*target)
        if drag == 2:
            camera.upVector = adsk.core.Vector3D.create(*up)
        if ortho and log_zoom and not camera.setExtents(width, height):
            _record_camera_failure('set_extents_false')
            return False
        scene_started = perf_counter_ns() if _diagnostics else None
        viewport.camera = camera
        # A Win32 paint can update hover highlights without redrawing Fusion's
        # scene. Refresh explicitly after each coalesced camera update.
        if not viewport.refresh():
            _record_camera_failure('refresh_false')
            return False
        if _diagnostics and scene_started is not None:
            _scene_update_peak_us = max(_scene_update_peak_us, (perf_counter_ns() - scene_started) // 1000)
            _viewport_refreshes += 1
            current = viewport.camera
            if (xyz(current.eye) != old_eye or xyz(current.target) != old_target or
                    (ortho and log_zoom and current.getExtents()[1:] != old_extents)):
                _readback_changes += 1
            if cursor_offset is not None:
                projected = viewport.modelToViewSpace(adsk.core.Point3D.create(*(old_target + cursor_offset)))
                if projected is not None:
                    _cursor_zoom_updates += 1
                    drift = math.hypot(projected.x - anchor.x, projected.y - anchor.y)
                    _cursor_zoom_peak_drift = max(_cursor_zoom_peak_drift, drift)
            if pivot_screen is not None:
                projected = viewport.modelToViewSpace(pivot_point)
                if projected is not None:
                    _orbit_pivot_peak_drift = max(_orbit_pivot_peak_drift,
                        math.hypot(projected.x - pivot_screen.x, projected.y - pivot_screen.y))
        return True
    except Exception as exc:
        _record_camera_failure(f'exception:{type(exc).__name__}')
        app.log('Trackpad CAD camera update failed.\n' + traceback.format_exc())
        return False


def bind(event, handler):
    if not event.add(handler):
        raise RuntimeError('Fusion rejected the event handler')
    _bindings.append((event, handler))


def design_view_ready(app):
    workspace = app.userInterface.activeWorkspace
    viewport = app.activeViewport
    return (workspace and workspace.id == DESIGN_WORKSPACE_ID and viewport and
            viewport.width >= 200 and viewport.height >= 200)


def attach_view(app):
    global _camera_options, _diagnostics, _model_up, _attach_us
    global _readback_changes, _viewport_refreshes, _cursor_zoom_updates, _cursor_zoom_peak_drift
    global _scene_update_peak_us, _orbit_gesture, _orbit_pick_hits, _orbit_pick_peak_us, _orbit_pivot_peak_drift
    started = perf_counter_ns()
    _orbit_bounds.clear()
    if not design_view_ready(app):
        raise RuntimeError('Open a Design viewport before enabling Trackpad CAD.')
    data = read_settings()
    profile, backend, _camera_options, _diagnostics = read_profile(data)
    curves = [response_options(data, gesture) for gesture in ('pan', 'zoom')]
    orientation = app.preferences.generalPreferences.defaultModelingOrientation
    _model_up = Y_UP if orientation == adsk.core.DefaultModelingOrientations.YUpModelingOrientation else Z_UP
    _readback_changes = _viewport_refreshes = _cursor_zoom_updates = 0
    _scene_update_peak_us = 0
    _cursor_zoom_peak_drift = 0.0
    _orbit_gesture = None
    _orbit_pick_hits = _orbit_pick_peak_us = 0
    _orbit_pivot_peak_drift = 0.0
    _camera_failure_reasons.clear()
    _last_camera_failure = None
    update = update_camera if backend == 'camera' else CameraUpdate()
    result = _native.cad_attach(ctypes.byref(profile), update)
    if result:
        raise RuntimeError(f'Could not attach to the Fusion viewport. Windows error {result}.')
    try:
        configure_curves(*curves)
    except RuntimeError:
        _native.cad_detach()
        raise
    app.log(f'Trackpad CAD enabled ({backend}) in the central Fusion viewport. Ctrl+Alt+F12 disables it.')
    _attach_us = (perf_counter_ns() - started) // 1000
    report_diagnostics()


def toggle():
    global _navigation_enabled
    app = adsk.core.Application.get()
    _navigation_enabled = False
    if _native.cad_active():
        detach_view()
        app.log('Trackpad CAD disabled.')
    else:
        _native.cad_reset_viewport_suspend()
        attach_view(app)
        _navigation_enabled = True


class ToggleExecuted(adsk.core.CommandEventHandler):
    def notify(self, args):
        try:
            toggle()
        except Exception as error:
            adsk.core.Application.get().userInterface.messageBox(str(error), 'Trackpad CAD')


class ToggleCreated(adsk.core.CommandCreatedEventHandler):
    def notify(self, args):
        args.command.execute.add(_execute)


class SettingsDialog:
    choices = (
        ('orbit_style', 'Orbit behavior', ORBIT_STYLES, 'style'),
        ('orbit_center', 'Orbit center', ORBIT_CENTERS, 'center'),
        ('zoom_target', 'Zoom target', ZOOM_TARGETS, 'zoom_target'),
    )

    def __init__(self, command, data):
        inputs = command.commandInputs
        self.controls = {}
        self.initial_values = {}
        options = camera_options(data)
        nav = inputs.addTabCommandInput('navigation_tab', 'Navigation').children
        for (key, label, default), gain in zip(SENSITIVITY_FIELDS, options.gains):
            percent = gain / default * 100
            field = nav.addFloatSpinnerCommandInput(key, label, '', min(percent, 25), max(percent, 400), 5, percent)
            field.tooltip = '100% is the default.'
            self.controls[key] = field
            self.initial_values[key] = field.value, gain
        for key, label, choices, property_name in self.choices:
            self.add_choice(nav, key, label, choices, getattr(options, property_name))
        self.controls['orbit_center'].tooltip = (
            'Automatic holds nearby visible geometry in place. If the view center is empty, it checks around it.')
        for (key, label), sign in zip(DIRECTION_FIELDS, options.directions):
            self.controls[key] = nav.addBoolValueInput(key, label, True, '', sign < 0)
        nav.addBoolValueInput('reset_navigation', 'Reset defaults', False)
        for gesture in ('pan', 'zoom'):
            response = response_options(data, gesture)
            tab = inputs.addTabCommandInput(f'{gesture}_tab', f'{gesture.title()} response').children
            self.add_choice(tab, f'{gesture}_curve', 'Speed curve', CURVE_CHOICES, response['style'])
            midpoint_units = 'cm/s' if gesture == 'pan' else 'log spacing/s'
            scale = 10 if gesture == 'pan' else 1
            for key, label, factor in (
                ('midpoint', f'Midpoint speed ({midpoint_units})', scale),
                ('growth', 'Growth rate', 1),
                ('limit', 'Sensitivity limit (Motivity)', 1),
            ):
                minimum, maximum = CURVE_RANGES[key]
                field = tab.addFloatSpinnerCommandInput(f'{gesture}_{key}', label, '',
                    minimum * factor, maximum * factor, .05, response[key] * factor)
                self.controls[f'{gesture}_{key}'] = field
            self.controls[f'{gesture}_curve'].tooltip = (
                'Motivity gives 1x sensitivity at the midpoint. A limit of 2 gives 0.5x to 2x.')
            self.enable_curve_fields(gesture)

    def add_choice(self, inputs, key, label, values, current):
        field = inputs.addDropDownCommandInput(key, label, adsk.core.DropDownStyles.TextListDropDownStyle)
        for title, value in values.items():
            field.listItems.add(title, value == current)
        self.controls[key] = field

    def select(self, key, choices, value):
        self.controls[key].listItems.item(list(choices.values()).index(value)).isSelected = True

    def enable_curve_fields(self, gesture):
        enabled = self.controls[f'{gesture}_curve'].selectedItem.name != 'Linear'
        for key in CURVE_RANGES:
            self.controls[f'{gesture}_{key}'].isEnabled = enabled

    def reset(self):
        for key, _, _ in SENSITIVITY_FIELDS:
            self.controls[key].value = 100
        defaults = camera_options({})
        for key, _, choices, property_name in self.choices:
            self.select(key, choices, getattr(defaults, property_name))
        for key, _ in DIRECTION_FIELDS:
            self.controls[key].value = False
        for gesture, default in CURVE_DEFAULTS.items():
            self.select(f'{gesture}_curve', CURVE_CHOICES, default['style'])
            for key in CURVE_RANGES:
                factor = 10 if key == 'midpoint' and gesture == 'pan' else 1
                self.controls[f'{gesture}_{key}'].value = default[key] * factor
            self.enable_curve_fields(gesture)

    def save_to(self, data):
        for key, _, default in SENSITIVITY_FIELDS:
            percent = self.controls[key].value
            old_percent, gain = self.initial_values[key]
            data[key] = gain if percent == old_percent else default * percent / 100
        for key, _, choices, _ in self.choices:
            data[key] = choices[self.controls[key].selectedItem.name]
        for key, _ in DIRECTION_FIELDS:
            data[key] = bool(self.controls[key].value)
        for gesture in CURVE_DEFAULTS:
            curve = {'style': CURVE_CHOICES[self.controls[f'{gesture}_curve'].selectedItem.name]}
            for key in CURVE_RANGES:
                divisor = 10 if key == 'midpoint' and gesture == 'pan' else 1
                curve[key] = self.controls[f'{gesture}_{key}'].value / divisor
            data[f'{gesture}_response'] = curve


class SettingsChanged(adsk.core.InputChangedEventHandler):
    def __init__(self, dialog):
        super().__init__()
        self.dialog = dialog

    def notify(self, args):
        key = args.input.id
        if key == 'reset_navigation':
            self.dialog.reset()
        elif key in ('pan_curve', 'zoom_curve'):
            self.dialog.enable_curve_fields(key.split('_')[0])


class SettingsExecuted(adsk.core.CommandEventHandler):
    def __init__(self, dialog):
        super().__init__()
        self.dialog = dialog

    def notify(self, args):
        global _camera_options, _orbit_gesture
        try:
            data = read_settings()
            self.dialog.save_to(data)
            new_options = camera_options(data)
            curves = [response_options(data, gesture) for gesture in ('pan', 'zoom')]
            temporary = PROFILE_FILE.with_suffix('.tmp')
            temporary.write_text(json.dumps(data, indent=2) + '\n', encoding='utf-8')
            temporary.replace(PROFILE_FILE)
            _camera_options = new_options
            _orbit_gesture = None
            if _native is not None and _native.cad_active():
                configure_curves(*curves)
        except Exception as error:
            adsk.core.Application.get().userInterface.messageBox(str(error), 'Trackpad CAD Settings')


class SettingsCreated(adsk.core.CommandCreatedEventHandler):
    def notify(self, args):
        try:
            command = args.command
            command.setDialogInitialSize(425, 530)
            dialog = SettingsDialog(command, read_settings())
            self.execute = SettingsExecuted(dialog)
            self.changed = SettingsChanged(dialog)
            command.execute.add(self.execute)
            command.inputChanged.add(self.changed)
        except Exception as error:
            adsk.core.Application.get().userInterface.messageBox(str(error), 'Trackpad CAD Settings')


def detach_view():
    _orbit_bounds.clear()
    report_diagnostics()
    _native.cad_detach()


class DocumentDeactivating(adsk.core.DocumentEventHandler):
    def notify(self, args):
        if _native is not None and _native.cad_active():
            detach_view()


def request_resume():
    global _resume_pending
    if (not _navigation_enabled or _resume_pending or _native is None or
            _native.cad_navigation_suspended() or _native.cad_active()):
        return
    _resume_pending = True
    try:
        adsk.core.Application.get().fireCustomEvent(RESUME_EVENT_ID)
    except Exception as error:
        _resume_pending = False
        if _diagnostics:
            adsk.core.Application.get().log(f'Trackpad CAD resume queue failed. {error}')


class DocumentActivated(adsk.core.DocumentEventHandler):
    def notify(self, args):
        request_resume()


class WorkspaceActivated(adsk.core.WorkspaceEventHandler):
    def notify(self, args):
        if args.workspace.id == DESIGN_WORKSPACE_ID:
            request_resume()
        elif _native is not None and _native.cad_active():
            detach_view()


class StartupCompleted(adsk.core.ApplicationEventHandler):
    def notify(self, args):
        request_resume()


class CommandBoundary(adsk.core.ApplicationCommandEventHandler):
    def notify(self, args):
        global _orbit_gesture
        _orbit_gesture = None
        _orbit_bounds.clear()
        if _native is not None:
            _native.cad_command_boundary()


class CommandTerminated(CommandBoundary):
    def notify(self, args):
        super().notify(args)
        # Fusion can finish replacing its canvas after the command event.
        request_resume()


class ResumeNavigation(adsk.core.CustomEventHandler):
    def notify(self, args):
        global _resume_pending
        _resume_pending = False
        if (not _navigation_enabled or _native is None or _native.cad_navigation_suspended() or
                _native.cad_active()):
            return
        app = adsk.core.Application.get()
        try:
            if app.isStartupComplete and design_view_ready(app):
                attach_view(app)
        except Exception as error:
            app.log(f'Trackpad CAD could not attach to the Design viewport. {error}')


def add_control(ui, panel, command_id, name, description, created, *, promote=False):
    definition = ui.commandDefinitions.addButtonDefinition(command_id, name, description)
    _definitions.append(definition)
    bind(definition.commandCreated, created)
    control = panel.controls.addCommand(definition)
    _controls.append(control)
    if promote:
        control.isPromoted = True


def run(context):
    global _native, _execute, _navigation_enabled, _resume_event_registered
    app = adsk.core.Application.get()
    ui = app.userInterface
    try:
        _native = ctypes.CDLL(str(HERE / 'fusion-navigation-recovery.dll'))
        _native.cad_attach.argtypes = [ctypes.POINTER(Profile), CameraUpdate]
        _native.cad_attach.restype = wintypes.DWORD
        _native.cad_detach.argtypes = []
        _native.cad_detach.restype = None
        _native.cad_active.argtypes = []
        _native.cad_active.restype = wintypes.BOOL
        _native.cad_navigation_suspended.argtypes = []
        _native.cad_navigation_suspended.restype = wintypes.BOOL
        _native.cad_reset_viewport_suspend.argtypes = []
        _native.cad_reset_viewport_suspend.restype = None
        _native.cad_command_boundary.argtypes = []
        _native.cad_command_boundary.restype = None
        _native.cad_counters.argtypes = [ctypes.POINTER(Counters)]
        _native.cad_batch_latency.argtypes = [wintypes.BOOL, ctypes.POINTER(ctypes.c_uint64), ctypes.POINTER(ctypes.c_uint64)]
        _native.cad_batch_latency.restype = None
        _native.cad_counters.restype = None
        if hasattr(_native, 'cad_health_counters'):
            _native.cad_health_counters.argtypes = [ctypes.POINTER(HealthCounters)]
            _native.cad_health_counters.restype = None
        _native.cad_viewport_gesture_id.argtypes = []
        _native.cad_viewport_gesture_id.restype = ctypes.c_uint64
        _native.cad_set_viewport_curves.argtypes = [ctypes.POINTER(SpeedCurve), ctypes.POINTER(SpeedCurve)]
        _native.cad_set_viewport_curves.restype = wintypes.BOOL
        workspace = ui.workspaces.itemById(DESIGN_WORKSPACE_ID)
        panel = workspace.toolbarPanels.itemById('SolidScriptsAddinsPanel') if workspace else None
        if panel is None:
            raise RuntimeError('Fusion’s Design Utilities panel is unavailable.')
        _execute = ToggleExecuted()
        add_control(ui, panel, COMMAND_ID, 'Toggle Trackpad CAD',
                    'Turn navigation in the central Design viewport on or off.', ToggleCreated(), promote=True)
        add_control(ui, panel, SETTINGS_ID, 'Trackpad CAD Settings',
                    'Set directions, orbit and zoom behavior, and speed response.', SettingsCreated())
        resume_event = app.registerCustomEvent(RESUME_EVENT_ID)
        if resume_event is None:
            raise RuntimeError('Fusion could not register the navigation resume event.')
        _resume_event_registered = True
        bind(resume_event, ResumeNavigation())
        bind(app.documentDeactivating, DocumentDeactivating())
        bind(app.documentActivated, DocumentActivated())
        bind(ui.workspaceActivated, WorkspaceActivated())
        bind(ui.commandStarting, CommandBoundary())
        bind(ui.commandTerminated, CommandTerminated())
        bind(app.startupCompleted, StartupCompleted())
        _native.cad_reset_viewport_suspend()
        _navigation_enabled = True
        if app.isStartupComplete:
            request_resume()
    except Exception:
        stop(context)
        ui.messageBox(traceback.format_exc(), 'Trackpad CAD')


def stop(context):
    global _native, _execute, _navigation_enabled, _resume_event_registered, _resume_pending
    _navigation_enabled = False
    _resume_pending = False
    _orbit_bounds.clear()
    if _native is not None and hasattr(_native, 'cad_detach'):
        try:
            report_diagnostics()
        except Exception:
            pass
        try:
            _native.cad_detach()
        except Exception:
            pass
    while _bindings:
        event, handler = _bindings.pop()
        try:
            event.remove(handler)
        except Exception:
            pass
    if _resume_event_registered:
        try:
            adsk.core.Application.get().unregisterCustomEvent(RESUME_EVENT_ID)
        except Exception:
            pass
        _resume_event_registered = False
    while _controls:
        try:
            _controls.pop().deleteMe()
        except Exception:
            pass
    while _definitions:
        try:
            _definitions.pop().deleteMe()
        except Exception:
            pass
    _execute = _native = None
