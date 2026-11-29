# Trackpad CAD

Trackpad CAD is a Windows 11 Precision Touchpad diagnostic with Autodesk Fusion and experimental SOLIDWORKS navigation integrations. Both integrations use the same C++20 gesture engine and Windows input bridge. Fusion loads it through a Python add-in. SOLIDWORKS loads it through a 64-bit COM add-in.

## Build and test

On Windows x64 with CMake 3.24 or newer and a Visual Studio C++ toolchain with the Windows SDK:

```powershell
cmake -S . -B build -A x64
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

A single-configuration Ninja build puts binaries directly in `build`. A Visual Studio build puts them in `build\Release`. The initial Windows build used CMake 3.31, Ninja 1.13, and Zig 0.15.2's C++ compiler. See the [development log](docs/development-log.md) for versions, feasibility results, and architecture decisions.

## Input diagnostic

Run `trackpad-probe.exe` and keep the pointer inside its test area.

| Key | Action |
| --- | --- |
| F1 | Use normal Windows gesture delivery and count resulting wheel messages. |
| F2 | Register the probe window for touchpad pointer messages and forward those messages to Windows. |
| F3 | Register the probe window and consume its touchpad pointer messages. |
| F4 | Test whether the low-level mouse hook sees and can block physical wheel messages addressed to the active probe window. |
| F5 | Send a synthetic swipe into the active probe window. The pointer must be over that window. |
| R | Save a snapshot if a summary file was specified, then reset counts. |
| Esc | Close the probe. |

`--inventory --summary PATH` writes the available device and API information and exits. `--summary PATH` writes counts and timing to a local file. R appends phase results to `PATH.history.txt`. For a full physical pass, compare F1 and F3 with a two-finger diagonal swipe and pinch in both directions. Then return to F1, enable F4, and repeat. Finally, scroll a separate application and check the background frame count.

Contact recording is off by default. `--record PATH` explicitly enables local CSV recording with contact IDs, positions, down/confidence flags, scan and arrival times, and whether Shift is held on a contact frame. The recording can include frames captured while other apps are foreground. Close the probe to flush the recording. The diagnostic does not record ordinary keystrokes or transmit data.

```powershell
.\build\gesture-replay.exe .\captures\motions.csv --unfiltered --simultaneous --commands
.\build\gesture-replay.exe --synthetic --accelerated --simultaneous --inertia
```

Replay reports accumulated pan, orbit, and zoom travel and CPU time per frame. `--commands` writes semantic commands as CSV. Omit `--unfiltered` to compare adaptive smoothing on the same capture. `--linear`, `--accelerated`, and `--power` select the response curve.

## Fusion experiment

1. Assemble a local package with `cmake --install build --config Release --prefix build/package`. Copy its `TrackpadCAD` folder into `%APPDATA%\Autodesk\Autodesk Fusion 360\API\AddIns`.
2. In an open Design document, press **Shift+S**, find **TrackpadCAD**, and switch **Run** on. Leave **Run on Startup** unchecked while evaluating the prototype.
3. Close the manager and select **Utilities → Add-Ins → Toggle Trackpad CAD**. Put the pointer in the center of the design canvas. Try a diagonal two-finger swipe, hold Shift mid-swipe for orbit, and pinch to zoom. Use the **Fusion** mouse setup in Fusion preferences.
4. **Ctrl+Alt+F12** disables the bridge. The toolbar command also toggles it. While enabled, navigation follows the active Design tab. Re-enable after resizing the canvas window. To uninstall, stop the add-in and remove its folder after closing Fusion.

Open **Utilities → Add-Ins → Trackpad CAD Settings**. The **Navigation** tab adjusts pan, orbit, and zoom sensitivity, inverts each pan and orbit axis separately, and reverses pinch zoom. Choose **Free** orbit, an explicit Y-up or Z-up constraint, or a constraint that follows Fusion’s modeling orientation. Orbit centers include **Automatic (near view center)**, the camera target at the view center, the model bounds center, and the last picked face, edge, or vertex point. Selected point falls back to the model center, then the view center if the model has no bounds. Zoom can target the cursor or the view center. **OK** applies and saves the settings.

With **Automatic**, bring the assembly detail you’re inspecting near the middle of the canvas, then hold Shift and drag with two fingers. TrackpadCAD picks a visible CAD surface near the center at the start of the orbit and keeps that point in the same place on screen through the gesture. If there’s no surface hit nearby, it uses the camera target.

The **Pan response** and **Zoom response** tabs each offer Linear, Natural, Capped Power, Smoothstep, and Motivity. The nonlinear curves expose midpoint speed, growth rate, and sensitivity limit. Motivity has 1× sensitivity at the midpoint and reciprocal slow and fast limits. Shift exclusively orbits, and releasing Shift restores pan and pinch.

During a modeling preview such as Chamfer or Fillet, keep the pointer over the canvas to navigate while the feature palette stays open. Gestures over the palette go to Fusion.

For advanced settings, edit the installed `profile.json` while the bridge is disabled. Turning it back on reloads the file. The `native` backend uses Fusion mouse controls and Fusion's camera behavior preferences. The Navigation tab applies to the `camera` backend, and the response curves work with either backend. Native pan and orbit gains are pixels per approximately 100 mm of touchpad travel. Native zoom gain is detents per unit change in log finger separation. Set `smoothing_hz` to zero to disable filtering. Inertia is independently switchable and defaults off.

Set `diagnostics` to true to capture aggregate pointer, camera timing, readback, command transition, and cursor zoom drift counters. The add-in saves them to `navigation-diagnostics.json` inside the installed add-in folder when toggled or stopped. The file contains no contact positions. With the pointer over the canvas, **Ctrl+Alt+F11** sends one synthetic diagonal pan, **Ctrl+Alt+F10** sends one synthetic pinch, and **Ctrl+Alt+F9** sends one synthetic orbit.

| Target | State |
| --- | --- |
| Precision Touchpad on the Framework Laptop 13 Pro | Hardware-verified contact capture, background delivery, diagonal reconstruction and owned-window pointer consumption. |
| Autodesk Fusion, Windows 11 | Experimental Design canvas add-in. See the [development log](docs/development-log.md) for validation status and known limits. |
| SOLIDWORKS 2026 SP5.2 | Experimental direct-camera add-in for parts and assemblies. See below for the development package. |
| Onshape | Deferred. |
| FreeCAD, SolidCraft | Future integrations. |

The bridge targets the center of the Design canvas. It prefers raw physical contacts for movement and uses Windows pointer messages to consume duplicate native gestures. If Fusion already owns the Raw Input registration, the bridge leaves it in place and uses the pointer stream for movement. Camera changes are coalesced and refreshed at a pace that leaves Fusion time to process input. Native mouse messages stay inside Fusion. The native backend interleaves drag and wheel output and accumulates fractions between whole wheel detents. The application has no driver, system-wide input filter, or startup registration.

## SOLIDWORKS development package

Configure with `-DTRACKPADCAD_BUILD_SOLIDWORKS=ON` in an x64 Windows build. The build uses the installed .NET Framework 4 compiler and SOLIDWORKS API assemblies. Set `-DSOLIDWORKS_API_DIR=...` if SOLIDWORKS lives outside its default path. The package does not redistribute SOLIDWORKS interop DLLs.

```powershell
cmake -S . -B build -A x64 -DTRACKPADCAD_BUILD_SOLIDWORKS=ON
cmake --build build --config Release
cmake --install build --config Release --prefix build/package
```

Close SOLIDWORKS and run the staged `SolidWorks\Install-DevelopmentAddIn.ps1 -Action Install` from elevated, 64-bit Windows PowerShell. It registers the add-in and copies its files to `%ProgramFiles%\TrackpadCAD\SolidWorks`. Start SOLIDWORKS normally and enable **TrackpadCAD (Development)** in **Tools → Add-Ins** for the current session. Use `-Action Remove` with SOLIDWORKS closed to unregister and remove the development build.

On an open part or assembly, use two-finger drag to pan, Shift + two-finger drag to orbit, and pinch to zoom. Open **Tools → TrackpadCAD → Settings...** to adjust pan, orbit, and zoom sensitivity from 25% to 400%. The **Navigation** tab lets you invert pan X, pan Y, orbit X, orbit Y, and pinch zoom independently. **Zoom target** offers View center and Cursor. Perspective views use center zoom. **Reset Defaults** restores the default values in the dialog. **OK** saves the settings for your Windows user and applies them immediately.

Choose **Constrained (Y up)** or **Constrained (Z up)** to keep the model upright during orbit, or **Free** to rotate about the screen axes. **Automatic (near view center)** picks a visible surface near the middle of the graphics area and holds it in place throughout the orbit. Center the assembly detail you want to inspect, then hold Shift and drag with two fingers. If there is no hit nearby, Automatic uses the view center.

**View center**, **Model center** (the center of the model's bounds), and **Selected point** (click a face, edge, or vertex first) are also available. With no eligible selection, Selected point uses the model center. If model bounds are unavailable, both modes use the view center. Existing profiles retain their saved orbit style and center. Reset Defaults selects Constrained (Y up) and Automatic.

**Pan response** and **Zoom response** can each use Linear, Natural, Capped Power, Smoothstep, or Motivity. Nonlinear options reduce sensitivity below the midpoint speed and increase it above the midpoint. The growth rate controls how rapidly sensitivity changes, and a limit of 2 allows a range from 0.5× to 2×. Pan measures approximate finger travel in cm/s. Zoom measures the logarithmic rate of change in finger spacing. Motivity follows the log-symmetric Raw Accel sensitivity curve with its standard tanh smoothing. [Raw Accel Synchronous guide](https://github.com/RawAccelOfficial/rawaccel/blob/master/doc/Guide.md#synchronous)

**Ctrl+Alt+F8** disables TrackpadCAD for the session. Toggle the add-in off and back on in **Tools → Add-Ins** to re-enable it. Drawings use normal SOLIDWORKS navigation. Native automatic pivot remains open.

For diagnostics, create the empty file `%LOCALAPPDATA%\TrackpadCAD\solidworks-diagnostics.enabled` before loading the add-in. It enables aggregate counters in `solidworks-navigation.log` in the same folder and three synthetic trials. With the pointer over the viewport, **Ctrl+Alt+F7** pans, **Ctrl+Alt+F6** pinches, and **Ctrl+Alt+F5** orbits. Remove the marker and reload to stop logging.

## Backend development

An input adapter emits `cad::Frame` with stable IDs, a monotonic timestamp, contact confidence and Shift state. Use a common physical scale for both axes. Rebase on device changes and call `GestureEngine::cancel` when leaving a viewport, opening a modal, losing input, or stopping an integration. Call `advance` only while eligible for inertia. Keep latest motion bounded and avoid applying stale deltas after a focus change.

A backend implements `NavigationBackend`, reports native, emulated or unavailable capabilities, then maps semantic translation and log zoom into the app's camera controls. Pair interception with application-owned input handling and separately verify that native gesture delivery is suppressed. Test ordinary clicks, scroll, focus transitions and release cleanup against the target application before enabling it by default.
