using System;
using System.Diagnostics;
using System.IO;
using System.Reflection;
using System.Runtime.InteropServices;
using SolidWorks.Interop.sldworks;
using SolidWorks.Interop.swpublished;

[assembly: AssemblyVersion("0.1.0.0")]
[assembly: AssemblyFileVersion("0.1.3.0")]

namespace TrackpadCAD
{
    [ComVisible(true)]
    [Guid("A405924E-C5A8-49BC-B31D-E405A59E1E09")]
    [InterfaceType(ComInterfaceType.InterfaceIsIDispatch)]
    public interface ITrackpadCommands
    {
        [DispId(1)]
        void ShowSettings();
    }

    [ComVisible(true)]
    [Guid("B144E3E1-8D6D-4AD5-8E22-E08989171609")]
    [ClassInterface(ClassInterfaceType.None)]
    [ComDefaultInterface(typeof(ITrackpadCommands))]
    public sealed class TrackpadAddIn : ISwAddin, ITrackpadCommands
    {
        private ISldWorks app;
        private DSldWorksEvents_Event events;
        private IModelView view;
        private IntPtr viewport;
        private Native.CameraUpdate camera;
        private long nextViewCheck;
        private bool refreshing;
        private bool applying;
        private bool suspended;
        private bool diagnostics;
        private long lastReportedUpdates;
        private long peakRedrawTicks;
        private string pendingPickReport;
        private static IntPtr nativeModule;
        private const int SettingsGroupId = 100;
        private ICommandManager commands;
        private NavigationSettings settings = NavigationSettings.Defaults;
        private bool settingsOpen;
        private readonly SolidWorksOrbit orbit = new SolidWorksOrbit();
        private IMathUtility math;
        private ulong orbitGesture;

        private static readonly string DiagnosticsDirectory = Path.Combine(
            System.Environment.GetFolderPath(System.Environment.SpecialFolder.LocalApplicationData), "TrackpadCAD");

        public bool ConnectToSW(object application, int cookie)
        {
            try
            {
                diagnostics = File.Exists(Path.Combine(DiagnosticsDirectory, "solidworks-diagnostics.enabled"));
                if (nativeModule == IntPtr.Zero)
                {
                    string directory = Path.GetDirectoryName(typeof(TrackpadAddIn).Assembly.Location);
                    nativeModule = Native.LoadLibraryEx(Path.Combine(directory, Native.Library), IntPtr.Zero, 0x1100);
                    if (nativeModule == IntPtr.Zero)
                        throw new System.ComponentModel.Win32Exception();
                }
                app = (ISldWorks)application;
                math = app.IGetMathUtility();
                events = (DSldWorksEvents_Event)application;
                settings = NavigationSettings.Load();
                camera = ApplyCamera;
                suspended = false;
                nextViewCheck = 0;
                Native.cad_reset_viewport_suspend();
                events.ActiveDocChangeNotify += ActiveDocumentChanged;
                events.OnIdleNotify += Idle;
                InstallSettingsMenu(cookie);
                Report("connected");
                return true;
            }
            catch (Exception ex)
            {
                Report("connection failed: " + ex.GetType().Name + " (" + ex.HResult + ")");
                Trace.TraceError("TrackpadCAD SOLIDWORKS connection failed: {0}", ex);
                DisconnectFromSW();
                return false;
            }
        }

        public bool DisconnectFromSW()
        {
            var source = events;
            events = null;
            try
            {
                if (source != null)
                {
                    source.OnIdleNotify -= Idle;
                    source.ActiveDocChangeNotify -= ActiveDocumentChanged;
                }
                return true;
            }
            catch (COMException ex)
            {
                Trace.TraceError("TrackpadCAD SOLIDWORKS event cleanup failed: {0}", ex);
                return false;
            }
            finally
            {
                RemoveSettingsMenu();
                if (nativeModule != IntPtr.Zero)
                    DetachViewport();
                app = null;
                math = null;
                // Keep the native module loaded for the lifetime of the host.
                // The CLR caches its P/Invoke entry points across add-in reloads.
                GC.KeepAlive(camera);
                camera = null;
            }
        }

        private void InstallSettingsMenu(int cookie)
        {
            try
            {
                if (!app.SetAddinCallbackInfo2(0, this, cookie))
                    throw new InvalidOperationException("SOLIDWORKS declined the settings callback.");

                commands = app.GetCommandManager(cookie);
                int error = 0;
                var group = commands.CreateCommandGroup2(SettingsGroupId, "TrackpadCAD",
                    "Trackpad navigation", "", -1, false, ref error);
                if (group == null)
                    throw new InvalidOperationException("Cannot create the TrackpadCAD menu (error " + error + ").");

                const int menuOnly = 1; // swCommandItemType_e.swMenuItem
                if (group.AddCommandItem2("Settings...", -1, "Configure trackpad navigation",
                    "TrackpadCAD Settings", -1, "ShowSettings", "", 1, menuOnly) < 0)
                    throw new InvalidOperationException("Cannot add the TrackpadCAD Settings command.");

                group.HasMenu = true;
                group.HasToolbar = false;
                if (!group.Activate())
                    throw new InvalidOperationException("Cannot activate the TrackpadCAD menu.");

                Report("settings menu ready");
            }
            catch (Exception ex)
            {
                Report("settings menu failed: " + ex.Message);
                Trace.TraceError("TrackpadCAD SOLIDWORKS settings menu failed: {0}", ex);
                RemoveSettingsMenu();
            }
        }

        private void RemoveSettingsMenu()
        {
            var manager = commands;
            commands = null;
            if (manager == null)
                return;

            try
            {
                manager.RemoveCommandGroup2(SettingsGroupId, true);
            }
            catch (COMException ex)
            {
                Trace.TraceWarning("TrackpadCAD SOLIDWORKS settings menu cleanup failed: {0}", ex);
            }
        }

        public void ShowSettings()
        {
            if (app == null || settingsOpen)
                return;

            settingsOpen = true;
            try
            {
                var owner = new DialogOwner(new IntPtr(app.IFrameObject().GetHWndx64()));
                using (var dialog = new SettingsDialog(settings, updated =>
                {
                    updated.Save();
                    settings = updated;
                    orbit.Reset();
                    ConfigureSpeedCurves();
                }))
                {
                    dialog.ShowDialog(owner);
                }
            }
            catch (Exception ex)
            {
                Report("settings dialog failed: " + ex.Message);
                Trace.TraceError("TrackpadCAD SOLIDWORKS settings dialog failed: {0}", ex);
            }
            finally
            {
                settingsOpen = false;
            }
        }

        private int ActiveDocumentChanged()
        {
            nextViewCheck = 0;
            if (viewport != IntPtr.Zero)
            {
                // Rebase immediately. Reattach only once the active view is ready.
                DetachViewport();
            }
            return 0;
        }

        private int Idle()
        {
            long now = Stopwatch.GetTimestamp();
            if (app == null || suspended || refreshing || applying || now < nextViewCheck)
                return 0;

            // An active model window can change even when the document stays the same.
            nextViewCheck = now + Stopwatch.Frequency / 2;
            refreshing = true;
            try
            {
                RefreshViewport();
                ReportMotion();
            }
            catch (InvalidComObjectException)
            {
                DetachViewport();
                Report("viewport COM object invalidated");
            }
            catch (COMException ex)
            {
                DetachViewport();
                Report("viewport unavailable, HRESULT " + ex.ErrorCode);
            }
            finally
            {
                refreshing = false;
            }
            return 0;
        }

        private void RefreshViewport()
        {
            var document = app.IActiveDoc2;
            int type = document == null ? 0 : document.GetType();
            // swDocPART and swDocASSEMBLY. Drawings keep their normal navigation.
            var active = type == 1 || type == 2 ? document.IActiveView : null;
            var handle = active == null ? IntPtr.Zero : new IntPtr(active.GetViewHWndx64());
            if (handle == viewport && (handle == IntPtr.Zero || Native.cad_active() != 0))
                return;

            DetachViewport();
            if (handle == IntPtr.Zero)
                return;

            uint result = Native.cad_attach_viewport(handle, 0, diagnostics ? 1 : 0, camera);
            if (result == 0)
            {
                viewport = handle;
                view = active;
                if (type == 2)
                    orbit.TrackAssembly(document as DAssemblyDocEvents_Event);
                lastReportedUpdates = 0;
                peakRedrawTicks = 0;
                Report("viewport attached");
                ConfigureSpeedCurves();
            }
            else if (result == 1223) // ERROR_CANCELLED from the emergency shortcut
            {
                suspended = true;
                Report("disabled by emergency shortcut");
            }
            else
            {
                nextViewCheck = Stopwatch.GetTimestamp() + 2 * Stopwatch.Frequency;
                Report("viewport attach failed, Win32 error " + result);
            }
        }

        private void DetachViewport()
        {
            ReportMotion();
            Native.cad_detach();
            view = null;
            viewport = IntPtr.Zero;
            orbit.Reset();
            orbit.TrackAssembly(null);
            orbitGesture = 0;
        }

        private void ConfigureSpeedCurves()
        {
            if (viewport == IntPtr.Zero || Native.cad_active() == 0)
                return;
            var pan = settings.PanCurve;
            var zoom = settings.ZoomCurve;
            if (Native.cad_set_viewport_curves(ref pan, ref zoom) == 0)
                Report("speed curve configuration rejected");
        }

        private int ApplyCamera(int drag, double x, double y, double logZoom, IntPtr canvas, int anchorX, int anchorY)
        {
            if (app == null || view == null || canvas != viewport || applying || settingsOpen)
                return 0;
            applying = true;
            try
            {
                var document = app.IActiveDoc2;
                var active = document == null ? null : document.IActiveView;
                if (active == null || active.GetViewHWndx64() != canvas.ToInt64())
                {
                    nextViewCheck = 0;
                    return 0;
                }
                if (drag == 2 && (x != 0 || y != 0))
                {
                    var gesture = Native.cad_viewport_gesture_id();
                    bool newOrbit = orbitGesture != gesture;
                    if (newOrbit)
                        orbit.Reset();
                    orbitGesture = gesture;
                    double gain = 3.0 * settings.OrbitPercent / 100;
                    orbit.Apply(document, active, math, settings, SolidWorksCamera.Limit(x * gain * settings.Sign(Direction.OrbitX), 0.35),
                        SolidWorksCamera.Limit(y * gain * settings.Sign(Direction.OrbitY), 0.35));
                    if (diagnostics && newOrbit && settings.Center == OrbitCenter.Automatic)
                        pendingPickReport = string.Format(" orbitSurfaceHit={0} orbitPickUs={1:F0}",
                            orbit.AutomaticHit.HasValue, orbit.PickTicks * 1e6 / Stopwatch.Frequency);
                }
                SolidWorksCamera.ApplyPanAndZoom(active, drag, x, y, logZoom, settings, canvas, anchorX, anchorY);
                long redrawStarted = diagnostics ? Stopwatch.GetTimestamp() : 0;
                active.GraphicsRedraw(null);
                if (diagnostics)
                    peakRedrawTicks = Math.Max(peakRedrawTicks, Stopwatch.GetTimestamp() - redrawStarted);
                return 1;
            }
            catch (InvalidComObjectException)
            {
                nextViewCheck = 0;
                return 0;
            }
            catch (COMException ex)
            {
                Trace.TraceWarning("TrackpadCAD SOLIDWORKS camera update failed, HRESULT {0}", ex.ErrorCode);
                return 0;
            }
            finally
            {
                applying = false;
            }
        }

        private void ReportMotion()
        {
            if (!diagnostics || viewport == IntPtr.Zero)
                return;
            Native.NavigationStats stats;
            Native.cad_navigation_stats(out stats);
            long updates = stats.Updates + stats.Failures + stats.PointerFrames + stats.RawFrames;
            if (updates == lastReportedUpdates)
                return;
            lastReportedUpdates = updates;
            ulong p95, peak, firstOrbitP95, firstOrbitPeak;
            Native.cad_batch_latency(0, out p95, out peak);
            Native.cad_batch_latency(1, out firstOrbitP95, out firstOrbitPeak);
            Report(string.Format("raw={0} pointer={1} claimed={2} camera={3} failed={4} " +
                "pan={5} orbit={6} zoom={7} peakCameraUs={8} staleInput={9} staleMotion={10} peakRedrawUs={11:F0} " +
                "batchToRedrawP95Us={12} batchToRedrawPeakUs={13} firstOrbitToRedrawP95Us={14} firstOrbitToRedrawPeakUs={15}",
                stats.RawFrames, stats.PointerFrames, stats.Claimed, stats.Updates, stats.Failures,
                stats.Pan, stats.Orbit, stats.Zoom, stats.PeakCameraUs, stats.StaleInput, stats.StaleMotion,
                peakRedrawTicks * 1e6 / Stopwatch.Frequency, p95, peak, firstOrbitP95, firstOrbitPeak) + pendingPickReport);
            pendingPickReport = null;
        }

        private void Report(string message)
        {
            if (!diagnostics)
                return;
            try
            {
                File.AppendAllText(Path.Combine(DiagnosticsDirectory, "solidworks-navigation.log"),
                    DateTime.UtcNow.ToString("o") + " " + message + System.Environment.NewLine);
            }
            catch (IOException) { }
            catch (UnauthorizedAccessException) { }
        }
    }

    internal static class SolidWorksCamera
    {
        internal static void ApplyPanAndZoom(IModelView view, int drag, double x, double y, double logZoom,
                                             NavigationSettings settings, IntPtr canvas, int anchorX, int anchorY)
        {
            // Semantic distances are normalized to approximately 100 mm of finger travel.
            if (drag == 1 && (x != 0 || y != 0))
            {
                double gain = 1.5 * settings.PanPercent / 100;
                view.TranslateBy(Limit(x * gain * settings.Sign(Direction.PanX), 0.25),
                    Limit(-y * gain * settings.Sign(Direction.PanY), 0.25));
            }
            if (logZoom != 0)
            {
                double factor = Math.Exp(Limit(logZoom * settings.ZoomPercent / 100 * settings.Sign(Direction.Zoom), 0.35));
                var cursor = new Native.ClientPoint { X = anchorX, Y = anchorY };
                if (settings.ZoomAt == ZoomTarget.Cursor && !view.HasPerspective() &&
                    Native.ScreenToClient(canvas, ref cursor))
                    ZoomAboutCursor(view, factor, cursor.X, cursor.Y);
                else
                    view.ZoomByFactor(factor);
            }
        }

        internal static void ZoomAboutCursor(IModelView view, double factor, double clientX, double clientY)
        {
            var before = (double[])view.Transform.ArrayData;
            view.ZoomByFactor(factor);
            var after = (double[])view.Transform.ArrayData;
            if (!(before[12] > 0) || !(after[12] > 0))
                return;

            // Scale the original cursor anchor about the model origin, then remove its pixel drift.
            double ratio = after[12] / before[12];
            double viewUnitsPerPixel = view.Scale2 / after[12];
            double dx = clientX - (after[9] + (clientX - before[9]) * ratio);
            double dy = clientY - (after[10] + (clientY - before[10]) * ratio);
            view.TranslateBy(dx * viewUnitsPerPixel, -dy * viewUnitsPerPixel);
        }

        internal static double Limit(double value, double magnitude)
        {
            return Math.Max(-magnitude, Math.Min(value, magnitude));
        }
    }

    internal static class Native
    {
        internal const string Library = "trackpad-navigation.dll";

        [StructLayout(LayoutKind.Sequential)]
        internal struct ClientPoint { internal int X, Y; }

        [DllImport("user32.dll")]
        [return: MarshalAs(UnmanagedType.Bool)]
        internal static extern bool ScreenToClient(IntPtr hwnd, ref ClientPoint point);

        [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
        internal delegate int CameraUpdate(int drag, double x, double y, double logZoom,
                                           IntPtr canvas, int anchorX, int anchorY);

        [StructLayout(LayoutKind.Sequential)]
        internal struct NavigationStats
        {
            internal long RawFrames, PointerFrames, Claimed, Updates, Failures, Pan, Orbit, Zoom;
            internal long PeakCameraUs, StaleInput, StaleMotion;
        }

        [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
        internal static extern IntPtr LoadLibraryEx(string fileName, IntPtr file, uint flags);

        [DllImport(Library, CallingConvention = CallingConvention.Cdecl)]
        internal static extern uint cad_attach_viewport(IntPtr viewport, uint inertiaMask, int diagnostics,
                                                        CameraUpdate callback);

        [DllImport(Library, CallingConvention = CallingConvention.Cdecl)]
        internal static extern void cad_reset_viewport_suspend();

        [DllImport(Library, CallingConvention = CallingConvention.Cdecl)]
        internal static extern void cad_detach();

        [DllImport(Library, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int cad_active();

        [DllImport(Library, CallingConvention = CallingConvention.Cdecl)]
        internal static extern ulong cad_viewport_gesture_id();

        [DllImport(Library, CallingConvention = CallingConvention.Cdecl)]
        internal static extern int cad_set_viewport_curves(ref SpeedCurve pan, ref SpeedCurve zoom);

        [DllImport(Library, CallingConvention = CallingConvention.Cdecl)]
        internal static extern void cad_navigation_stats(out NavigationStats stats);

        [DllImport(Library, CallingConvention = CallingConvention.Cdecl)]
        internal static extern void cad_batch_latency(int firstOrbit, out ulong p95, out ulong peak);
    }
}
