# Autodesk Fusion (Fusion 360)

Trackpad CAD runs in the **Design** workspace on Windows 11 x64 with a Windows Precision Touchpad. The Python add-in uses Fusion's bundled Python runtime.

## Install and enable

1. Extract a Windows x64 package or [build one from source](../README.md#build-from-source). Use the staged `TrackpadCAD` folder, which contains `TrackpadCAD.py`, `TrackpadCAD.manifest`, `profile.json`, the Python helper modules, and `fusion-navigation-recovery.dll`.
2. Close Fusion. Open `%APPDATA%\Autodesk\Autodesk Fusion 360\API\AddIns` in File Explorer, creating the `AddIns` folder if needed. Copy the entire `TrackpadCAD` folder there. The manifest should be directly inside `AddIns\TrackpadCAD`. [Autodesk's add-in installation guide](https://help.autodesk.com/view/fusion360/ENU/?caas=caas%2Fsfdcarticles%2Fsfdcarticles%2FHow-to-install-an-ADD-IN-and-Script-in-Fusion-360.html)
3. Start Fusion and open a Design document. Trackpad CAD starts with Fusion and enables navigation when the Design viewport is ready. With the pointer over the middle of the canvas, try a diagonal two-finger drag, a Shift + two-finger drag, and a pinch.

Choose **Utilities → Add-Ins → Toggle Trackpad CAD** to turn navigation off or back on. **Ctrl+Alt+F12** also turns it off for the current session. While enabled, navigation reconnects as needed when you switch Design tabs or finish a command such as Sketch Dimension. To change whether the add-in loads at launch, open **Scripts and Add-Ins** with **Shift+S** and change **Run on Startup** for **TrackpadCAD**. [Autodesk's add-in startup reference](https://help.autodesk.com/cloudhelp/ENU/Fusion-360-API/files/WritingDebugging_UM.htm)

## Settings

Open **Utilities → Add-Ins → Trackpad CAD Settings**. **OK** saves your changes to the installed `profile.json`. **Reset defaults** restores the dialog values, which you can then save with **OK**.

- **Navigation** sets pan, orbit, and zoom sensitivity and independent direction controls for each pan and orbit axis and for pinch. Orbit can be Free or constrained to Fusion's modeling up axis, Y up, or Z up. Pinch can zoom toward the cursor or view center.
- **Orbit center** defaults to **Automatic (near view center)**. Center the detail you want to inspect, then start an orbit. The add-in keeps a nearby visible surface point fixed on screen for the duration of the gesture. If no surface is found, it uses the camera target. Other options are **View center**, **Model center**, and **Selected point**. Select a face, edge, or vertex before orbiting in Selected point mode. With no eligible pick, it falls back to the model bounds center and then the view center.
- **Pan response** and **Zoom response** each offer Linear, Natural, Capped Power, Smoothstep, and Motivity. Nonlinear curves use a midpoint speed, growth rate, and sensitivity limit. Pan speed is approximate travel in cm/s. Zoom speed is the logarithmic rate of change in finger spacing. Motivity is 1× at the midpoint with reciprocal slow and fast limits.

For advanced tuning, disable navigation before editing `profile.json`, then enable it to reload the file. The default `camera` backend uses Fusion's viewport API. The optional `native` backend simulates in-app mouse controls and uses Fusion's camera behavior preferences. Select the **Fusion** mouse setup in Fusion Preferences for the native backend. The Navigation tab controls the camera backend, and both backends use the response curves. Native `pan_pixels` and `orbit_pixels` are pixels per approximately 100 mm of travel. `wheel_detents` is detents per unit change in log finger separation. Set `smoothing_hz` to 0 to disable filtering. Pan, orbit, and zoom inertia are independently configurable and default off. [Autodesk's mouse navigation reference](https://help.autodesk.com/cloudhelp/ENU/Fusion-GetStarted/files/GUID-878489CD-3A23-4303-8450-C2F4F8E410B1.htm)

## Troubleshooting

| What you see | What to check |
| --- | --- |
| TrackpadCAD is missing from Scripts and Add-Ins | Check for an extra folder layer and restart Fusion after copying. |
| The add-in reports that it cannot load its DLL | Confirm `fusion-navigation-recovery.dll` is alongside the manifest and came from the same x64 package as the Python files. |
| Fusion still uses its regular gestures | Try the center of an open Design canvas. If an earlier installation had **Run on Startup** off, check that setting and start **TrackpadCAD** from **Scripts and Add-Ins**. Use **Toggle Trackpad CAD** to restore navigation after manually turning it off. |
| Gestures stop during a command or after resizing Fusion | Move the pointer over the central canvas. Gestures over feature palettes go to Fusion. If gestures still fail after the command ends, use **Toggle Trackpad CAD** to reconnect. |
| Enabling fails after a profile edit | Restore a valid backup or the packaged `profile.json` and enable again. |

Set `"diagnostics": true` in the installed `profile.json` and re-enable navigation to collect aggregate input and camera counters. With the pointer over the canvas, **Ctrl+Alt+F11** sends a synthetic pan, **Ctrl+Alt+F10** a pinch, and **Ctrl+Alt+F9** an orbit. Toggle off or stop the add-in to write `navigation-diagnostics.json` in the add-in folder. It contains aggregate counters and timings without contact positions.

The batch-to-refresh timing starts at the first contributing motion sample and ends when the camera callback returns. Raw HID timing starts when the bridge reads the report. Pointer timing uses the Windows event timestamp. Diagnostics report the 95th percentile of the latest 128 successful updates and the peak since attachment. The first-orbit counters track the first camera update of each orbit separately. Measuring when the frame reaches the display requires a separate presentation trace.

## Update or uninstall

Stop **TrackpadCAD** in **Scripts and Add-Ins** and close Fusion. Back up your `profile.json` before replacing the folder with a new package. To uninstall, delete the installed `TrackpadCAD` folder.

## What changed in Fusion

Fusion's layered canvas required hit-testing a central screen area and locating the native child window that receives the touchpad pointers. The bridge leaves an existing Raw Input registration in place and can take its motion from pointer frames. The Python adapter applies coalesced camera motion on Fusion's UI thread, detaches across document changes, and resumes when the new Design viewport is ready. Redraw pacing adapts to slow callbacks and recovers after startup and feature commits. Feature previews retain navigation over the canvas.

For Automatic orbit, the add-in tests rays near the middle of the view and accounts for assembly occurrence transforms. A synthetic orbit on a scratch design validated the stable surface pivot. Physical feel and pick performance on the full assembly remain unverified. [Development log and test results](development-log.md#fusion-response-settings-and-automatic-orbit-center)
