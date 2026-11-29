# SOLIDWORKS

TrackpadCAD is a 64-bit COM add-in for parts and assemblies on Windows 11 x64 with a Windows Precision Touchpad. It was tested with SOLIDWORKS 2026 SP5.2. Drawings use normal SOLIDWORKS navigation.

## Install and enable

1. Extract a Windows x64 package that contains `SolidWorks`, or [build one from source](../README.md#package-for-both-add-ins). That folder should contain `Install-DevelopmentAddIn.ps1`, `TrackpadCAD.SolidWorks.dll`, and `trackpad-navigation.dll`.
2. Close all SOLIDWORKS windows. Open **64-bit Windows PowerShell** as an administrator and change to the extracted or staged `SolidWorks` folder.
3. Run the following command. It copies the two DLLs into `%ProgramFiles%\TrackpadCAD\SolidWorks` and registers the COM add-in for the machine.

   ```powershell
   .\Install-DevelopmentAddIn.ps1 -Action Install
   ```

4. Start SOLIDWORKS normally. Open **Tools → Add-Ins** and check **TrackpadCAD (Development)** in the active add-ins column. Leave its startup checkbox clear for the first test.
5. Open a part or assembly. With the pointer over the graphics area, try a diagonal two-finger drag to pan, **Shift** + two-finger drag to orbit, and pinch to zoom.

Press **Ctrl+Alt+F8** to disable touchpad navigation for the session. To re-enable it, clear and re-check the add-in in **Tools → Add-Ins**.

## Settings

Open **Tools → TrackpadCAD → Settings...**. **OK** applies changes and saves them to the current user's registry under `HKCU\Software\TrackpadCAD\SolidWorks`. **Reset Defaults** restores the dialog values, which you can then save with **OK**.

- **Navigation** sets pan, orbit, and zoom gain from 25% to 400%. Pan X/Y, orbit X/Y, and pinch each have independent inversion. **Cursor** zoom anchors orthographic views at the pointer. Perspective views zoom about the view center.
- **Orbit style** offers **Free**, **Constrained (Y up)**, and **Constrained (Z up)**. The default is Y up.
- **Orbit center** defaults to **Automatic (near view center)**. Center the detail you want to inspect before orbiting. The add-in picks a visible surface near the middle and holds it in place for the gesture. If no surface is found, it uses the view center. Other options are **View center**, **Model center**, and **Selected point**. Select a face, edge, or vertex before orbiting in Selected point mode. Without an eligible selection, it uses the model bounds center, then the view center if bounds are unavailable.
- **Pan response** and **Zoom response** each offer Linear, Natural, Capped Power, Smoothstep, and Motivity. Nonlinear curves use a midpoint speed, growth rate, and sensitivity limit. Pan speed is approximate travel in cm/s. Zoom speed is the logarithmic rate of change in finger spacing. Motivity is 1× at the midpoint with reciprocal slow and fast limits.

## Troubleshooting

| What you see | What to check |
| --- | --- |
| The installer asks for a staged package | Run the script next to both compiled DLLs from the staged `SolidWorks` folder. |
| The installer rejects the shell or says SOLIDWORKS is running | Close SOLIDWORKS completely and use an administrator 64-bit Windows PowerShell window. |
| PowerShell says the downloaded script is unsigned | Under the `RemoteSigned` policy, review the installer, then run `Unblock-File -LiteralPath .\Install-DevelopmentAddIn.ps1` if you trust the download. [Microsoft's Unblock-File documentation](https://learn.microsoft.com/en-us/powershell/module/microsoft.powershell.utility/unblock-file?view=powershell-5.1) |
| TrackpadCAD is missing from Tools → Add-Ins | Check the installer output for registration errors. Complete registration while SOLIDWORKS is closed, then relaunch it. |
| The add-in is checked but gestures do nothing | Open a part or assembly and move the pointer onto the graphics area. The FeatureManager tree and drawings keep their normal input. Reload the add-in if the emergency shortcut was used. |

To enable diagnostics, create an empty file called `solidworks-diagnostics.enabled` in `%LOCALAPPDATA%\TrackpadCAD` before loading the add-in. The add-in writes aggregate counters to `solidworks-navigation.log` in that directory. With the pointer over the graphics area, **Ctrl+Alt+F7** sends a synthetic pan, **Ctrl+Alt+F6** a pinch, and **Ctrl+Alt+F5** an orbit. Delete the marker and reload the add-in to stop logging.

The batch-to-redraw timing starts at the first contributing motion sample and ends when the camera callback returns. Raw HID timing starts when the bridge reads the report. Pointer timing uses the Windows event timestamp. The log includes the 95th percentile of the latest 128 successful updates and the peak since attachment, with separate values for the first update of each orbit. Measuring when the frame reaches the display requires a separate presentation trace.

## Update or uninstall

Close SOLIDWORKS and run the install command from the new package to update the add-in. To uninstall, run the following command from a staged `SolidWorks` folder in administrator 64-bit Windows PowerShell with SOLIDWORKS closed. It unregisters the add-in and removes the installed DLLs. Preferences are stored separately for each Windows user.

```powershell
.\Install-DevelopmentAddIn.ps1 -Action Remove
```

## What changed in SOLIDWORKS

The COM add-in finds the active part or assembly's graphics window through `IModelView` and reattaches when the document or view window changes. It waits for an eligible touchpad pointer stream before applying raw motion, keeping the FeatureManager tree outside the graphics hit test. Camera changes run on the SOLIDWORKS UI thread through view translation, orientation, and scale. Both orbit axes were adjusted to match Fusion's direction, with independent inversion available in settings.

For Automatic orbit, the add-in intersects visible bodies, including transformed assembly components, and corrects for a pivot shift on the first orientation update. A physical touchpad test confirmed all three gestures on a scratch part. A separate synthetic test verified stable automatic orbit on a 65-component assembly in orthographic view. [Development log and test results](development-log.md#solidworks-2026-sp52-feasibility)
