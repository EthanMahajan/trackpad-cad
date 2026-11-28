"""Fusion's UI and viewport adapter for the optional native navigation DLL."""

import ctypes
import json
import math
from pathlib import Path
from time import perf_counter_ns
import traceback
from ctypes import wintypes

import adsk.core

from .camera_math import Vec, Y_UP, Z_UP, transform, zoom_anchor_on_target_plane


COMMAND_ID = 'TrackpadCADNavigationToggle'
SETTINGS_ID = 'TrackpadCADNavigationSettings'
RESUME_EVENT_ID = 'TrackpadCADResumeNavigation'
DESIGN_WORKSPACE_ID = 'FusionSolidEnvironment'
HERE = Path(__file__).resolve().parent
PROFILE_FILE = HERE / 'profile.json'
SENSITIVITY_FIELDS = (
    ('camera_pan_gain', 'Pan speed (%)', 1.05),
    ('camera_orbit_radians', 'Orbit speed (%)', 3.4),
    ('camera_zoom_gain', 'Zoom speed (%)', 1.15),
)
ORBIT_STYLES = {'Constrained': 'constrained', 'Free': 'free'}
ZOOM_TARGETS = {'Mouse pointer': 'cursor', 'View center': 'center'}
_bindings = []
_native = None
_controls = []
_definitions = []
_execute = None
_camera_options = None
_model_up = Z_UP
_diagnostics = False
_resume_requested = False
_resume_event_registered = False
_attach_us = 0
_readback_changes = 0
_viewport_refreshes = 0
_scene_update_peak_us = 0
_cursor_zoom_updates = 0
_cursor_zoom_peak_drift = 0.0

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


def read_settings():
    return json.loads(PROFILE_FILE.read_text(encoding='utf-8'))


def camera_options(data):
    gains = tuple(float(data[key]) for key, _, _ in SENSITIVITY_FIELDS)
    if any(not math.isfinite(gain) or gain == 0 or abs(gain) > 20 for gain in gains):
        raise ValueError('Camera gains must be finite, nonzero and within ±20')
    directions = []
    for key in ('invert_pan_x', 'invert_pan_y', 'invert_orbit_x', 'invert_orbit_y'):
        inverted = data.get(key, False)
        if not isinstance(inverted, bool):
            raise ValueError(f'{key} must be true or false')
        directions.append(-1 if inverted else 1)
    style = data.get('orbit_style', 'constrained')
    if style not in ORBIT_STYLES.values():
        raise ValueError('orbit_style must be constrained or free')
    zoom_target = data.get('zoom_target', 'cursor')
    if zoom_target not in ZOOM_TARGETS.values():
        raise ValueError('zoom_target must be cursor or center')
    return gains, directions, style, zoom_target


def read_profile():
    data = read_settings()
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


def report_diagnostics():
    if not _diagnostics or _native is None:
        return
    counts = Counters()
    _native.cad_counters(ctypes.byref(counts))
    values = {key: getattr(counts, key) for key, _ in Counters._fields_}
    values['active'] = bool(_native.cad_active())
    values['attach_microseconds'] = _attach_us
    values['camera_readback_changes'] = _readback_changes
    values['viewport_refreshes'] = _viewport_refreshes
    values['scene_update_peak_microseconds'] = _scene_update_peak_us
    values['cursor_zoom_updates'] = _cursor_zoom_updates
    values['cursor_zoom_peak_drift_pixels'] = _cursor_zoom_peak_drift
    try:
        path = HERE / 'navigation-diagnostics.json'
        temporary = path.with_suffix('.tmp')
        temporary.write_text(json.dumps(values, indent=2), encoding='utf-8')
        temporary.replace(path)
    except OSError:
        pass


def xyz(point):
    return Vec(point.x, point.y, point.z)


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
    global _scene_update_peak_us
    app = adsk.core.Application.get()
    try:
        viewport = app.activeViewport
        if not viewport:
            return False
        camera = viewport.camera
        target_point = camera.target
        eye, target, up = xyz(camera.eye), xyz(target_point), xyz(camera.upVector)
        old_eye, old_target = eye, target
        ortho, width, height = camera.getExtents()
        if not ortho:
            view_height = viewport.height
            if not view_height:
                return False
            height = 2 * math.hypot(*(eye - target)) * math.tan(camera.perspectiveAngle / 2)
            width = height * viewport.width / view_height
        if not (0 < width < 1e12 and 0 < height < 1e12):
            return False
        old_extents = (width, height)
        (pan_gain, orbit_gain, zoom_gain), (pan_x, pan_y, orbit_x, orbit_y), style, zoom_target = _camera_options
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
            pan = (dx * pan_gain * pan_x, dy * pan_gain * pan_y)
            # Bound catch-up motion after a slow render, even at high sensitivity.
            pan_length = math.hypot(*pan)
            if pan_length > .075:
                pan = (pan[0] * .075 / pan_length, pan[1] * .075 / pan_length)
        orbit = (dx * orbit_gain * orbit_x, dy * orbit_gain * orbit_y) if drag == 2 else (0, 0)
        eye, target, up, width, height = transform(
            eye, target, up, width, height, (0, 0), pan, orbit, log_zoom * zoom_gain, ortho,
            orbit_up=_model_up if style == 'constrained' else None, cursor_offset=cursor_offset)
        camera.isSmoothTransition = False
        if eye != old_eye:
            camera.eye = adsk.core.Point3D.create(*eye)
        if target != old_target:
            camera.target = adsk.core.Point3D.create(*target)
        if drag == 2:
            camera.upVector = adsk.core.Vector3D.create(*up)
        if ortho and log_zoom and not camera.setExtents(width, height):
            return False
        scene_started = perf_counter_ns() if _diagnostics else None
        viewport.camera = camera
        # A Win32 paint can update hover highlights without redrawing Fusion's
        # scene. Refresh explicitly after each coalesced camera update.
        if not viewport.refresh():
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
        return True
    except Exception:
        app.log('Trackpad CAD camera update failed.\n' + traceback.format_exc())
        return False


def bind(event, handler):
    if not event.add(handler):
        raise RuntimeError('Fusion rejected the event handler')
    _bindings.append((event, handler))


def attach_view(app):
    global _camera_options, _diagnostics, _model_up, _attach_us
    global _readback_changes, _viewport_refreshes, _cursor_zoom_updates, _cursor_zoom_peak_drift
    global _scene_update_peak_us
    started = perf_counter_ns()
    workspace = app.userInterface.activeWorkspace
    viewport = app.activeViewport
    if (not workspace or workspace.id != DESIGN_WORKSPACE_ID or not viewport or
            viewport.width < 200 or viewport.height < 200):
        raise RuntimeError('Open a Design viewport before enabling Trackpad CAD.')
    profile, backend, _camera_options, _diagnostics = read_profile()
    orientation = app.preferences.generalPreferences.defaultModelingOrientation
    _model_up = Y_UP if orientation == adsk.core.DefaultModelingOrientations.YUpModelingOrientation else Z_UP
    _readback_changes = _viewport_refreshes = _cursor_zoom_updates = 0
    _scene_update_peak_us = 0
    _cursor_zoom_peak_drift = 0.0
    update = update_camera if backend == 'camera' else CameraUpdate()
    result = _native.cad_attach(ctypes.byref(profile), update)
    if result:
        raise RuntimeError(f'Could not attach to the Fusion viewport. Windows error {result}.')
    app.log(f'Trackpad CAD enabled ({backend}) in the central Fusion viewport. Ctrl+Alt+F12 disables it.')
    _attach_us = (perf_counter_ns() - started) // 1000
    report_diagnostics()


def toggle():
    global _resume_requested
    app = adsk.core.Application.get()
    _resume_requested = False
    if _native.cad_active():
        report_diagnostics()
        _native.cad_detach()
        app.log('Trackpad CAD disabled.')
    else:
        attach_view(app)


class ToggleExecuted(adsk.core.CommandEventHandler):
    def notify(self, args):
        try:
            toggle()
        except Exception as error:
            adsk.core.Application.get().userInterface.messageBox(str(error), 'Trackpad CAD')


class ToggleCreated(adsk.core.CommandCreatedEventHandler):
    def notify(self, args):
        args.command.execute.add(_execute)


class SettingsExecuted(adsk.core.CommandEventHandler):
    def __init__(self, initial_values):
        super().__init__()
        self.initial_values = initial_values

    def notify(self, args):
        global _camera_options
        try:
            inputs = args.command.commandInputs
            data = read_settings()
            data['orbit_style'] = ORBIT_STYLES[inputs.itemById('orbit_style').selectedItem.name]
            data['zoom_target'] = ZOOM_TARGETS[inputs.itemById('zoom_target').selectedItem.name]
            for key, _, default in SENSITIVITY_FIELDS:
                percent = inputs.itemById(key).value
                if percent != self.initial_values[key]:
                    data[key] = math.copysign(min(20, default * percent / 100), float(data[key]))
            new_options = camera_options(data)
            temporary = PROFILE_FILE.with_suffix('.tmp')
            temporary.write_text(json.dumps(data, indent=2) + '\n', encoding='utf-8')
            temporary.replace(PROFILE_FILE)
            _camera_options = new_options
        except Exception as error:
            adsk.core.Application.get().userInterface.messageBox(str(error), 'Trackpad CAD Settings')


class SettingsCreated(adsk.core.CommandCreatedEventHandler):
    def notify(self, args):
        try:
            data = read_settings()
            gains, _, style, zoom_target = camera_options(data)
            inputs = args.command.commandInputs
            for key, label, choices, current in (
                ('orbit_style', 'Orbit style', ORBIT_STYLES, style),
                ('zoom_target', 'Zoom target', ZOOM_TARGETS, zoom_target),
            ):
                dropdown = inputs.addDropDownCommandInput(
                    key, label, adsk.core.DropDownStyles.TextListDropDownStyle)
                for title, value in choices.items():
                    dropdown.listItems.add(title, value == current)
            initial_values = {}
            for (key, label, default), gain in zip(SENSITIVITY_FIELDS, gains):
                percent = (abs(gain) / default) * 100
                input_field = inputs.addFloatSpinnerCommandInput(
                    key, label, '', min(percent, 1), max(percent, 20 / default * 100), 5, percent)
                input_field.tooltip = '100% is the default. Lower values slow down this gesture.'
                initial_values[key] = input_field.value
            self.execute = SettingsExecuted(initial_values)
            args.command.execute.add(self.execute)
        except Exception as error:
            adsk.core.Application.get().userInterface.messageBox(str(error), 'Trackpad CAD Settings')


class DocumentDeactivating(adsk.core.DocumentEventHandler):
    def notify(self, args):
        global _resume_requested
        if _native is not None and _native.cad_active():
            _resume_requested = True
            report_diagnostics()
            _native.cad_detach()


def request_resume():
    if _resume_requested:
        adsk.core.Application.get().fireCustomEvent(RESUME_EVENT_ID)


class DocumentActivated(adsk.core.DocumentEventHandler):
    def notify(self, args):
        request_resume()


class WorkspaceActivated(adsk.core.WorkspaceEventHandler):
    def notify(self, args):
        request_resume()


class CommandBoundary(adsk.core.ApplicationCommandEventHandler):
    def notify(self, args):
        if _native is not None:
            _native.cad_command_boundary()


class ResumeNavigation(adsk.core.CustomEventHandler):
    def notify(self, args):
        global _resume_requested
        if not _resume_requested or _native is None:
            return
        app = adsk.core.Application.get()
        workspace = app.userInterface.activeWorkspace
        if not workspace or workspace.id != DESIGN_WORKSPACE_ID:
            return
        try:
            if not _native.cad_active():
                attach_view(app)
            _resume_requested = False
        except Exception as error:
            app.log(f'Trackpad CAD could not resume on this tab. {error}')


def add_control(ui, panel, command_id, name, description, created, *, promote=False):
    definition = ui.commandDefinitions.addButtonDefinition(command_id, name, description)
    _definitions.append(definition)
    bind(definition.commandCreated, created)
    control = panel.controls.addCommand(definition)
    _controls.append(control)
    if promote:
        control.isPromoted = True


def run(context):
    global _native, _execute, _resume_event_registered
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
        _native.cad_command_boundary.argtypes = []
        _native.cad_command_boundary.restype = None
        _native.cad_counters.argtypes = [ctypes.POINTER(Counters)]
        _native.cad_counters.restype = None
        workspace = ui.workspaces.itemById(DESIGN_WORKSPACE_ID)
        panel = workspace.toolbarPanels.itemById('SolidScriptsAddinsPanel') if workspace else None
        if panel is None:
            raise RuntimeError('Fusion’s Design Utilities panel is unavailable.')
        _execute = ToggleExecuted()
        add_control(ui, panel, COMMAND_ID, 'Toggle Trackpad CAD',
                    'Enable navigation in the central Design viewport.', ToggleCreated(), promote=True)
        add_control(ui, panel, SETTINGS_ID, 'Trackpad CAD Settings',
                    'Set the orbit style, zoom target, and gesture sensitivity.', SettingsCreated())
        resume_event = app.registerCustomEvent(RESUME_EVENT_ID)
        if resume_event is None:
            raise RuntimeError('Fusion could not register the navigation resume event.')
        _resume_event_registered = True
        bind(resume_event, ResumeNavigation())
        bind(app.documentDeactivating, DocumentDeactivating())
        bind(app.documentActivated, DocumentActivated())
        bind(ui.workspaceActivated, WorkspaceActivated())
        bind(ui.commandStarting, CommandBoundary())
        bind(ui.commandTerminated, CommandBoundary())
    except Exception:
        stop(context)
        ui.messageBox(traceback.format_exc(), 'Trackpad CAD')


def stop(context):
    global _native, _execute, _resume_requested, _resume_event_registered
    _resume_requested = False
    if _native is not None and hasattr(_native, 'cad_detach'):
        report_diagnostics()
        _native.cad_detach()
    while _bindings:
        event, handler = _bindings.pop()
        event.remove(handler)
    if _resume_event_registered:
        adsk.core.Application.get().unregisterCustomEvent(RESUME_EVENT_ID)
        _resume_event_registered = False
    while _controls:
        _controls.pop().deleteMe()
    while _definitions:
        _definitions.pop().deleteMe()
    _execute = _native = None
