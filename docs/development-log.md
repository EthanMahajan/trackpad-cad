# Development log

## 2026-11-27 — Windows feasibility

The test machine is a Framework Laptop 13 Pro (Intel Core Ultra Series 3), Windows 11 x64 build 26200, with a PIXA3854 I²C HID touchpad. Fusion, SOLIDWORKS and SolidCraft were installed. The touchpad's digitizer collection exposed five contact slots, stable contact IDs, tip and confidence bits, paired axis ranges, and scan time. CMake 3.31.10, Ninja 1.13.0 and Zig 0.15.2 were installed into the ignored workspace `.tools` directory. Source uses only the C++ standard library, Windows system APIs and Fusion's supplied Python API.

| Physical pass | Raw frames | Motion evidence | Legacy wheel messages | Low-level hook |
| --- | ---: | --- | --- | --- |
| Legacy | 625 | 617 two-contact frames, 214 diagonal samples, 133 separation changes | 86 V, 113 H, 15 with Ctrl | 0 seen |
| Consume in probe-owned window | 664 | 643 two-contact frames, 249 diagonal samples, 157 separation changes | 0 | 0 seen |
| Legacy with hook block armed | 795 | 580 two-contact frames, 299 diagonal samples, 8 separation changes | 38 V, 0 H | 0 seen or blocked |
| Separate app focused | 174 background frames in the final phase | Raw Input continued while another app was foreground | Outside probe scope | Outside probe scope |

The consume phase queried 610 pointer frames. The HID scan cadence during the main tests was 141–143 Hz. The peak measured Raw Input read and decode time was 21–25 µs in the first two physical phases and 241 µs in the hook phase. An earlier background run had a 2.095 ms peak. These are elapsed software timings, including scheduling interruptions, and exclude hardware reporting, queue time before dispatch, command delivery, viewport rendering and display latency.

The synthetic swipe produced wheel messages visible to the hook in legacy and forwarding modes. Physical gestures produced wheel messages in the receiving window without reaching the low-level hook on this machine. Synthetic-only testing would have picked the wrong interception API.

### API decisions

- **Raw Input and HID.** A background window registered with `RIDEV_INPUTSINK` receives contact reports. The parser uses the HID preparsed descriptor instead of device-specific byte offsets. It assembles hybrid reports and preserves explicit lifts. `RIDEV_NOLEGACY` applies to mouse/keyboard registrations in the receiving application and offers no mechanism to suppress gesture output sent to Fusion. Direct HID reads offer no documented selective suppression path either. [Raw Input registration](https://learn.microsoft.com/en-us/windows/win32/api/winuser/ns-winuser-rawinputdevice), [Precision Touchpad HID collection](https://learn.microsoft.com/en-us/windows-hardware/design/component-guidelines/touchpad-windows-precision-touchpad-collection)
- **Touchpad pointer API.** Windows hit-tests touchpad gestures to a receiving window. Its owner can opt in and handle `WM_POINTER`. DefWindowProc can convert unhandled gestures to legacy wheel messages. Pointer frames begin after Windows recognizes a gesture, so the raw feed is better for detecting the earliest physical contact. The Windows APIs were present on this build and consumption was verified on the probe-owned window. [Registration](https://learn.microsoft.com/en-us/windows/win32/input-precisiontouchpad/registertouchpadcapable), [Pointer frame APIs](https://learn.microsoft.com/en-us/windows/win32/input-precisiontouchpad/getpointertouchpadinfo)
- **Direct Manipulation, Interaction Context and WinRT.** Direct Manipulation and InteractionTracker are receiving-app integrations. Interaction Context can interpret owned pointer streams. Windows' global gesture controller handles gestures with three or more fingers while the app is foreground. None supplies a documented background interception route for two fingers in arbitrary third-party windows. [Windows Precision Touchpad input](https://learn.microsoft.com/en-us/windows/win32/input-precisiontouchpad/precision-touchpad-portal)
- **SendInput and hooks.** SendInput places mouse and keyboard events into the system input stream and is constrained by UIPI. It offers no interception. The low-level mouse hook can suppress events it observes, but the physical wheel delivery bypassed it in the probe. Device-wide switches or a kernel filter would broaden the effect outside the target viewport and were excluded from the prototype. [SendInput](https://learn.microsoft.com/windows/win32/api/winuser/nf-winuser-sendinput), [Low-level mouse procedure](https://learn.microsoft.com/en-us/windows/win32/winmsg/lowlevelmouseproc)

### Prior art and licensing

| Project | Findings |
| --- | --- |
| [Precision Touchpad Toolkit](https://github.com/vanshtyagi001/precision-touchpad-toolkit) | MIT C++ prototype. Its small commit history and HID acquisition focus make it a reference for descriptor handling. It does not establish suppression in Fusion. |
| [RawInput.Touchpad](https://github.com/emoacht/RawInput.Touchpad) | MIT C# sample oriented to acquiring contact reports. Useful as an independent feasibility reference without a runtime dependency. |
| [Windows Touchpad](https://github.com/ichisadashioko/windows-touchpad) | GPL-3.0 handwriting prototype. Its Raw Input technique is documented. No implementation reused. |
| [GestureSign](https://github.com/TransposonY/GestureSign) | GPL-2.0 gesture utility with releases and a long project history. Its shortcut-oriented design differs from continuous CAD camera navigation. No code reused. |
| NativeTrackpad | A Windows project by that exact name could not be verified. |
| [3Dconnexion application integrations](https://3dconnexion.com/uk/supported-operating-systems-and-software/supported-software/) | CAD-specific viewport integration precedent for a separate hardware input path. |

The project source is original. MIT is the proposed permissive license. Before distributing an installer or release binary, check the terms and notices for the selected toolchain's runtime. [OSI MIT license](https://opensource.org/license/mit)

## 2026-11-27 — Gesture engine and Fusion prototype

The engine derives translation from the centroid and zoom from the log ratio of contact separation. Contact swaps, ambiguous contact counts, discontinuities, report gaps, or modifier changes establish a new baseline. Configurable arbitration includes simultaneous, dominant and adaptive with hysteresis. The filter smooths velocity with a speed-dependent exponential cutoff. Replay supports filtered and unfiltered runs, response curves and independent inertia controls in the engine. One Euro filtering and resampling remain comparison candidates. The current comparison measures replay processing and accumulated motion. It does not assess perceived lag or jitter.

In three 20,000-frame Release replays, the default adaptive configuration took approximately 0.06 µs per frame, bypassing smoothing took approximately 0.05 µs, and simultaneous mode with acceleration took approximately 0.06 µs. This benchmark includes classification, timer ticks and accumulation after loading the frames. It excludes file parsing, Windows dispatch and CAD. The default fixture primarily exercises translation and orbit in adaptive mode. The simultaneous run exercises zoom too.

A five-second hidden-probe sample reported 0 ms additional CPU time at Windows' accounting resolution, 8.54 MiB working set and 1.33 MiB private memory. This is a short process sample. It does not establish sustained idle or active CPU usage.

Fusion documents middle-button pan, Shift + middle-button orbit and wheel zoom. The initial in-process adapter used Fusion's viewport API, registered one native target window for two-finger pointers, and sent window-local mouse messages. The probe result ruled out relying on a standalone low-level wheel hook. Fusion's native Windows touchpad preference could also change its gesture path. The effect of turning it off was not tested. The add-in changes no Fusion preferences. [Fusion mouse setup](https://help.autodesk.com/cloudhelp/ENU/Fusion-GetStarted/files/GUID-878489CD-3A23-4303-8450-C2F4F8E410B1.htm), [Fusion preferences](https://help.autodesk.com/cloudhelp/ENU/Fusion-GetStarted/files/GS-PREFS-SETTINGS.htm)

Fusion's direct camera API returns a copy of the active viewport camera and supports modifying it on Fusion's UI thread. It can be used to test proportional zoom without wheel detents. The comparison still needs camera timing and motion measurements on a simple model and a large assembly. A camera integration would have to establish its own pivot and cursor anchor where the API does not expose the native behavior. [Viewport camera](https://help.autodesk.com/cloudhelp/ENU/Fusion-360-API/files/core_Viewport_camera.htm), [Camera](https://help.autodesk.com/cloudhelp/ENU/Fusion-360-API/files/core_Camera.htm), [Fusion thread and custom event workflow](https://help.autodesk.com/cloudhelp/ENU/Fusion-360-API/files/Threading_UM.htm)

The first add-in load exposed an incorrect toolbar panel identifier. The corrected build loaded and its toggle appeared under Utilities → Add-Ins. The code uses a conservative canvas region, cancels on document change, and detaches on window resize, DPI change and the emergency shortcut. It does not see the first finger before Windows sends pointer gestures, so inertia defaults off. A focused modal, rendering load, modeling interaction, and long-session cleanup still need application-level testing.

The native-controls trial felt equivalent to Fusion's baseline on the Framework. The user observed initial axis locking and restricted orbit, and could not clearly judge zoom. The trial had no in-Fusion pointer or camera counters, so it did not establish whether the bridge received or replaced Fusion's gestures.

The first instrumented camera build observed 1,080 pointer messages, claimed zero gestures and performed zero camera updates in the physical trial. The strict test for a single native child window was too narrow for Fusion's layered Qt canvas. Hit testing now uses the central rectangle of the foreground Fusion root window in Win32 coordinates to avoid mixing viewport API screen units with Win32 pixels. Inside the rectangle, the bridge locates the actual native delivery window. Ref-counted thread registration preserves the previous scope when the bridge detaches.

The next synthetic trial sent 25 frames with confidence flags and delivered 46 pointer messages to Fusion. The bridge claimed one gesture but read zero complete frames when it tried to consume messages from the queue observer. Installing the handler on the actual recipient window and querying during its window procedure fixed that path. The repeat decoded 22 pointer frames and applied 20 camera updates with zero failures. The visible origin moved roughly 70 pixels horizontally and 76 vertically. The peak measured camera callback was 2.337 ms with diagnostics enabled. This includes the Python/API call and occasional diagnostics file writes. It does not measure end-to-end latency or frame presentation.

Camera geometry tests cover diagonal pan, free orbit, and stable cursor anchoring on the target plane for both projection modes. The in-Fusion test above used synthetic two-finger translation on an unsaved Design tab. Subjective responsiveness, physical Shift transitions and pinch, interaction with modeling tools, and performance on large assemblies need separate measurement before a daily-use release.

### Subsequent backends

- SolidWorks uses Ctrl + middle drag for pan, middle drag for rotate and the wheel for zoom. Its ModelView API is available if native emulation proves insufficient. Identify and verify the actual graphics child window before enabling any interception. [SolidWorks mouse controls](https://help.solidworks.com/2027/english/SolidWorks/sldworks/r_Middle_Mouse_Button.htm), [SolidWorks API model](https://help.solidworks.com/2024/english/api/sldworksapi/SWObjectModel.pdf)
- Onshape's default conventions are middle drag for pan, right drag for orbit, and wheel for zoom. A process name or title is insufficient to distinguish a model canvas from browser chrome, feature trees or document lists. An origin-scoped extension with explicit viewport hit testing is a candidate if browser-native navigation and accessibility cannot provide adequate routing. [Onshape navigation](https://cad.onshape.com/help/Content/View/view_navigation_and_the_view_cube.htm)
- Tray operation, startup, settings UI, additional backend implementation, cross-app testing and public packaging remain later milestones.
