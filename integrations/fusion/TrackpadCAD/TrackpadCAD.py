"""Fusion's UI and viewport adapter for the optional native navigation DLL."""

import ctypes
import json
import math
from pathlib import Path
import traceback
from ctypes import wintypes

import adsk.core

from .camera_math import Vec, transform


COMMAND_ID = 'TrackpadCADNavigationToggle'
HERE = Path(__file__).resolve().parent
_bindings = []
_native = None
_control = None
_definition = None
_execute = None
_camera_options = None
_diagnostics = False
_readback_changes = 0
_refresh_count = 0

CameraUpdate = ctypes.CFUNCTYPE(wintypes.BOOL, ctypes.c_int, ctypes.c_double, ctypes.c_double,
                               ctypes.c_double, wintypes.LONG, wintypes.LONG)


class Counters(ctypes.Structure):
    _fields_ = [(key, ctypes.c_uint64) for key in (
        'pointer_messages', 'accepted_frames', 'claimed_gestures', 'camera_updates', 'camera_failures',
        'down_messages', 'out_of_bounds', 'other_window', 'modal_or_mouse', 'synthetic_frames',
        'synthetic_error', 'camera_peak_microseconds', 'queued_pointers', 'frame_query_failures',
        'frame_query_error', 'interrupted_streams', 'raw_available', 'raw_frames', 'raw_gestures',
        'pan_updates', 'orbit_updates', 'zoom_updates', 'shift_frames', 'camera_queue_peak_microseconds',
        'camera_total_microseconds')]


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


def read_profile():
    data = json.loads((HERE / 'profile.json').read_text(encoding='utf-8'))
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
    gains = tuple(float(data[key]) for key in
                  ('camera_pan_gain', 'camera_orbit_radians', 'camera_zoom_gain'))
    if any(not math.isfinite(gain) or gain == 0 or abs(gain) > 20 for gain in gains):
        raise ValueError('Camera gains must be finite, nonzero and within ±20')
    directions = []
    for key in ('invert_pan_x', 'invert_pan_y', 'invert_orbit_x', 'invert_orbit_y'):
        inverted = data.get(key, False)
        if not isinstance(inverted, bool):
            raise ValueError(f'{key} must be true or false')
        directions.append(-1 if inverted else 1)
    return profile, backend, (*gains, *directions), data.get('diagnostics') is True


def report_diagnostics():
    if not _diagnostics or _native is None:
        return
    counts = Counters()
    _native.cad_counters(ctypes.byref(counts))
    values = {key: getattr(counts, key) for key, _ in Counters._fields_}
    values['active'] = bool(_native.cad_active())
    values['camera_readback_changes'] = _readback_changes
    values['viewport_refreshes'] = _refresh_count
    try:
        path = HERE / 'navigation-diagnostics.json'
        temporary = path.with_suffix('.tmp')
        temporary.write_text(json.dumps(values, indent=2), encoding='utf-8')
        temporary.replace(path)
    except OSError:
        pass


def xyz(point):
    return Vec(point.x, point.y, point.z)


@CameraUpdate
def update_camera(drag, dx, dy, log_zoom, x, y):
    global _readback_changes, _refresh_count
    app = adsk.core.Application.get()
    try:
        viewport = app.activeViewport
        if not viewport or not viewport.width or not viewport.height:
            return False
        camera = viewport.camera
        eye, target, up = xyz(camera.eye), xyz(camera.target), xyz(camera.upVector)
        old_eye, old_target = eye, target
        ortho, width, height = camera.getExtents()
        if not ortho:
            height = 2 * math.hypot(*(eye - target)) * math.tan(camera.perspectiveAngle / 2)
            width = height * viewport.width / viewport.height
        if not (0 < width < 1e12 and 0 < height < 1e12):
            return False
        old_extents = (width, height)
        pan_gain, orbit_gain, zoom_gain, pan_x, pan_y, orbit_x, orbit_y = _camera_options
        if drag == 2:
            log_zoom = 0
        anchor = viewport.screenToView(adsk.core.Point2D.create(x, y)) if log_zoom else None
        offset = (anchor.x / viewport.width - .5, anchor.y / viewport.height - .5) if anchor else (0, 0)
        pan = (dx * pan_gain * pan_x, dy * pan_gain * pan_y) if drag == 1 else (0, 0)
        orbit = (dx * orbit_gain * orbit_x, dy * orbit_gain * orbit_y) if drag == 2 else (0, 0)
        eye, target, up, width, height = transform(
            eye, target, up, width, height, offset, pan, orbit, log_zoom * zoom_gain, ortho)
        camera.isSmoothTransition = False
        camera.isFitView = False
        camera.eye = adsk.core.Point3D.create(*eye)
        camera.target = adsk.core.Point3D.create(*target)
        camera.upVector = adsk.core.Vector3D.create(*up)
        if ortho and log_zoom and not camera.setExtents(width, height):
            return False
        viewport.camera = camera
        refreshed = viewport.refresh()
        if _diagnostics:
            _refresh_count += int(refreshed)
            current = viewport.camera
            if (xyz(current.eye) != old_eye or xyz(current.target) != old_target or
                    (ortho and log_zoom and current.getExtents()[1:] != old_extents)):
                _readback_changes += 1
        return refreshed
    except Exception:
        app.log('Trackpad CAD camera update failed.\n' + traceback.format_exc())
        return False


def bind(event, handler):
    if not event.add(handler):
        raise RuntimeError('Fusion rejected the event handler')
    _bindings.append((event, handler))


def toggle():
    global _camera_options, _diagnostics, _readback_changes, _refresh_count
    app = adsk.core.Application.get()
    report_diagnostics()
    if _native.cad_active():
        _native.cad_detach()
        app.log('Trackpad CAD disabled.')
        return
    viewport = app.activeViewport
    if viewport is None or viewport.width < 200 or viewport.height < 200:
        raise RuntimeError('Open a Design viewport before enabling Trackpad CAD.')
    profile, backend, _camera_options, _diagnostics = read_profile()
    _readback_changes = _refresh_count = 0
    update = update_camera if backend == 'camera' else CameraUpdate()
    result = _native.cad_attach(ctypes.byref(profile), update)
    if result:
        raise RuntimeError(f'Could not attach to the Fusion viewport. Windows error {result}.')
    report_diagnostics()
    app.log(f'Trackpad CAD enabled ({backend}) in the central Fusion viewport. Ctrl+Alt+F12 disables it.')


class ToggleExecuted(adsk.core.CommandEventHandler):
    def notify(self, args):
        try:
            toggle()
        except Exception as error:
            adsk.core.Application.get().userInterface.messageBox(str(error), 'Trackpad CAD')


class ToggleCreated(adsk.core.CommandCreatedEventHandler):
    def notify(self, args):
        args.command.execute.add(_execute)


class DocumentChanged(adsk.core.DocumentEventHandler):
    def notify(self, args):
        if _native is not None:
            _native.cad_detach()


def run(context):
    global _native, _definition, _control, _execute
    app = adsk.core.Application.get()
    ui = app.userInterface
    try:
        _native = ctypes.CDLL(str(HERE / 'fusion-navigation-motion.dll'))
        _native.cad_attach.argtypes = [ctypes.POINTER(Profile), CameraUpdate]
        _native.cad_attach.restype = wintypes.DWORD
        _native.cad_detach.argtypes = []
        _native.cad_detach.restype = None
        _native.cad_active.argtypes = []
        _native.cad_active.restype = wintypes.BOOL
        _native.cad_counters.argtypes = [ctypes.POINTER(Counters)]
        _native.cad_counters.restype = None
        workspace = ui.workspaces.itemById('FusionSolidEnvironment')
        panel = workspace.toolbarPanels.itemById('SolidScriptsAddinsPanel') if workspace else None
        if panel is None:
            raise RuntimeError('Fusion’s Design Utilities panel is unavailable.')
        _definition = ui.commandDefinitions.addButtonDefinition(
            COMMAND_ID, 'Toggle Trackpad CAD', 'Enable navigation in the central Design viewport.')
        _execute = ToggleExecuted()
        bind(_definition.commandCreated, ToggleCreated())
        bind(app.documentDeactivating, DocumentChanged())
        _control = panel.controls.addCommand(_definition)
        _control.isPromoted = True
    except Exception:
        stop(context)
        ui.messageBox(traceback.format_exc(), 'Trackpad CAD')


def stop(context):
    global _native, _definition, _control, _execute
    if _native is not None and hasattr(_native, 'cad_detach'):
        report_diagnostics()
        _native.cad_detach()
    while _bindings:
        event, handler = _bindings.pop()
        event.remove(handler)
    if _control is not None:
        _control.deleteMe()
    if _definition is not None:
        _definition.deleteMe()
    _control = _definition = _execute = _native = None
