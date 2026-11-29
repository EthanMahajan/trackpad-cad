# Trackpad CAD

Trackpad CAD adds two-finger viewport navigation to Autodesk Fusion (Fusion 360) and SOLIDWORKS on Windows 11 x64 with a Windows Precision Touchpad. Both experimental add-ins use the same gesture engine and run inside the CAD application.

> **Documentation disclaimer.** OpenAI Codex wrote this README and the installation guides. Some information may be incorrect or may vary with your CAD version. Verify the instructions against your setup.

| Gesture | Viewport action |
| --- | --- |
| Drag with two fingers | Pan horizontally and vertically |
| Hold Shift and drag with two fingers | Orbit |
| Pinch or spread two fingers | Zoom |

## Install an add-in

Use an extracted Windows x64 package if one is available on the repository's GitHub **Releases** page. Otherwise, [build and stage a package](#build-from-source). GitHub's automatically generated source archives require the build step to produce the native DLLs.

| CAD application | Install from the package | Supported workspace |
| --- | --- | --- |
| Autodesk Fusion | Copy `TrackpadCAD` into your Fusion AddIns folder and start Fusion. Navigation turns on automatically in Design. [Fusion installation guide](docs/fusion.md) | Design workspace |
| SOLIDWORKS | Run the PowerShell installer in `SolidWorks` as an administrator and enable the add-in in SOLIDWORKS. [SOLIDWORKS installation guide](docs/solidworks.md) | Parts and assemblies. Tested on SOLIDWORKS 2026 SP5.2. |

For a first test, open a small model and try each gesture with the pointer over the graphics area. Both add-ins offer sensitivity, axis inversion, orbit center, and pan and pinch response settings. See the guides for shortcuts, known limits, and removal instructions.

## Build from source

Use Windows x64, CMake 3.24 or newer, and a C++20 toolchain with the Windows SDK. The commands below use Visual Studio 2022 with the **Desktop development with C++** workload. Run them from the repository root. Python 3 is optional and enables the Fusion camera-math tests.

### Fusion package

```powershell
cmake -S . -B build/fusion-x64 -G "Visual Studio 17 2022" -A x64
cmake --build build/fusion-x64 --config Release
ctest --test-dir build/fusion-x64 -C Release --output-on-failure
cmake --install build/fusion-x64 --config Release --prefix build/package-fusion
```

Install the `build/package-fusion/TrackpadCAD` folder using the [Fusion guide](docs/fusion.md). Building this package does not require SOLIDWORKS.

### Package for both add-ins

Use a machine with SOLIDWORKS installed. The SOLIDWORKS build uses the 64-bit .NET Framework 4 C# compiler and the installed SOLIDWORKS interop assemblies. If the assemblies are outside the default SOLIDWORKS installation directory, add `"-DSOLIDWORKS_API_DIR=C:/path/to/interop"` to the configure command. The directory must contain `SolidWorks.Interop.sldworks.dll` and `SolidWorks.Interop.swpublished.dll`.

```powershell
cmake -S . -B build/solidworks-x64 -G "Visual Studio 17 2022" -A x64 -DTRACKPADCAD_BUILD_SOLIDWORKS=ON
cmake --build build/solidworks-x64 --config Release
ctest --test-dir build/solidworks-x64 -C Release --output-on-failure
cmake --install build/solidworks-x64 --config Release --prefix build/package-both
```

The package contains both `TrackpadCAD` and `SolidWorks`. The SOLIDWORKS interop DLLs come from the user's CAD installation.

## How navigation works

The Windows bridge prefers raw HID contact reports and uses Windows touchpad pointer messages to consume duplicate gestures inside the eligible viewport. If it cannot acquire its own Raw Input registration, it can use the pointer stream for movement. The shared C++20 engine turns contact motion into pan, orbit, and logarithmic zoom and coalesces camera work for the CAD application's UI thread. Shift switches to orbit and drops pending motion from the previous mode. There is no driver installation.

Fusion loads the bridge from Python and normally updates the viewport camera directly. SOLIDWORKS loads it through a 64-bit COM add-in and updates the active model view. The [development log](docs/development-log.md) records hardware checks, camera tests, performance measurements, and design decisions for both integrations.

## Input diagnostic and replay

Run the staged `trackpad-probe.exe` with the pointer inside its test area.

| Key | Action |
| --- | --- |
| F1 | Use normal Windows gesture delivery and count resulting wheel messages. |
| F2 | Register the probe window for touchpad pointer messages and forward them to Windows. |
| F3 | Register the probe window and consume its touchpad pointer messages. |
| F4 | Test whether a low-level mouse hook can see and block physical wheel messages sent to the active probe window. |
| F5 | Send a synthetic swipe with the pointer over the active probe window. |
| R | Save a snapshot if a summary file was specified, then reset counts. |
| Esc | Close the probe. |

`--inventory --summary PATH` writes device and API information and exits. `--summary PATH` writes counts and timing locally, and **R** appends phase results to `PATH.history.txt`. For a physical test, compare **F1** and **F3** with a diagonal two-finger swipe and a pinch in both directions. Return to **F1**, enable **F4**, and repeat. Then scroll in another application and check the probe's background frame count.

Contact recording is off by default. `--record PATH` enables local CSV recording of contact IDs, positions, down and confidence flags, timing, and Shift state on contact frames. It can include frames delivered while another app is in the foreground. Close the probe to flush the file. The probe records no ordinary keystrokes and transmits no data.

Run the staged `gesture-replay.exe` from your package directory.

```powershell
.\gesture-replay.exe 'C:\path\to\motions.csv' --unfiltered --simultaneous --commands
.\gesture-replay.exe --synthetic --accelerated --simultaneous --inertia
```

Replay reports accumulated pan, orbit, and zoom travel and CPU time per frame. `--commands` writes semantic commands as CSV. Omit `--unfiltered` to compare adaptive smoothing. `--linear`, `--accelerated`, and `--power` select the response curve.

## Backend development

An input adapter emits `cad::Frame` with stable IDs, a monotonic timestamp, contact confidence, and Shift state. Use a common physical scale for both axes. Rebase on device changes and call `GestureEngine::cancel` when leaving a viewport, opening a modal, losing input, or stopping an integration. Call `advance` only when inertia is eligible. Bound pending motion and discard stale deltas after focus changes.

A `NavigationBackend` reports native, emulated, or unavailable capabilities and maps semantic translation and log zoom into camera controls. Test physical gesture consumption independently of synthetic input. Check ordinary clicks and scrolling, focus changes, and release cleanup in the host application.

## Preparing a GitHub release

To distribute installable binaries, attach a Windows x64 ZIP of the staged package contents to a GitHub release. Include the README and guides, and keep the `TrackpadCAD` and `SolidWorks` folders intact. On a separate Windows installation, verify installation, all three gestures, and removal in each supported CAD application before labeling the package as tested there.

## License

Trackpad CAD is available under the [MIT License](LICENSE).
