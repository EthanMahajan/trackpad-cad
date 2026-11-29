using System;
using System.Drawing;
using System.Globalization;
using System.IO;
using System.Runtime.InteropServices;
using System.Security;
using System.Windows.Forms;
using Microsoft.Win32;

namespace TrackpadCAD
{
    internal enum OrbitStyle { ConstrainedY, ConstrainedZ, Free }
    internal enum OrbitCenter { View, Model, Selection, Automatic }
    internal enum ZoomTarget { View, Cursor }
    [Flags]
    internal enum Direction { None = 0, PanX = 1, PanY = 2, OrbitX = 4, OrbitY = 8, Zoom = 16 }
    internal enum CurveStyle { Linear = 0, Natural = 3, CappedPower, Smoothstep, Motivity }

    [StructLayout(LayoutKind.Sequential)]
    internal struct SpeedCurve
    {
        internal readonly CurveStyle Style;
        internal readonly double Midpoint, Growth, Limit;

        internal SpeedCurve(CurveStyle style, double midpoint, double growth, double limit)
        {
            Style = style;
            Midpoint = midpoint;
            Growth = growth;
            Limit = limit;
        }

        internal string Serialize()
        {
            return string.Format(CultureInfo.InvariantCulture, "{0},{1},{2},{3}",
                (int)Style, Midpoint, Growth, Limit);
        }

        internal static bool TryParse(string[] values, int offset, out SpeedCurve curve)
        {
            curve = default(SpeedCurve);
            int style;
            double midpoint, growth, limit;
            if (!int.TryParse(values[offset], NumberStyles.None, CultureInfo.InvariantCulture, out style) ||
                !Enum.IsDefined(typeof(CurveStyle), style) ||
                !TryNumber(values[offset + 1], 0.05, 30, out midpoint) ||
                !TryNumber(values[offset + 2], 0.1, 5, out growth) ||
                !TryNumber(values[offset + 3], 1, 5, out limit))
                return false;
            curve = new SpeedCurve((CurveStyle)style, midpoint, growth, limit);
            return true;
        }

        private static bool TryNumber(string text, double minimum, double maximum, out double value)
        {
            return double.TryParse(text, NumberStyles.AllowDecimalPoint, CultureInfo.InvariantCulture, out value) &&
                value >= minimum && value <= maximum;
        }
    }

    internal sealed class NavigationSettings
    {
        private const string RegistryPath = @"Software\TrackpadCAD\SolidWorks";
        private const string ValueName = "NavigationV3";
        internal const int MinimumPercent = 25;
        internal const int MaximumPercent = 400;
        internal static readonly NavigationSettings Defaults = new NavigationSettings(100, 100, 100, false,
            OrbitStyle.ConstrainedY, OrbitCenter.Automatic);

        internal readonly int PanPercent;
        internal readonly int OrbitPercent;
        internal readonly int ZoomPercent;
        internal readonly Direction Reversed;
        internal readonly OrbitStyle Style;
        internal readonly OrbitCenter Center;
        internal readonly ZoomTarget ZoomAt;
        internal readonly SpeedCurve PanCurve, ZoomCurve;

        internal NavigationSettings(int pan, int orbit, int zoom, bool reverseOrbit, OrbitStyle style, OrbitCenter center)
            : this(pan, orbit, zoom, reverseOrbit ? Direction.OrbitX | Direction.OrbitY : Direction.None,
                style, center, ZoomTarget.View, new SpeedCurve(CurveStyle.Linear, 0.75, 1, 1.5),
                new SpeedCurve(CurveStyle.Linear, 1, 1, 1.5))
        {
        }

        internal NavigationSettings(int pan, int orbit, int zoom, Direction reversed, OrbitStyle style, OrbitCenter center,
                                    ZoomTarget zoomAt, SpeedCurve panCurve, SpeedCurve zoomCurve)
        {
            PanPercent = pan;
            OrbitPercent = orbit;
            ZoomPercent = zoom;
            Reversed = reversed;
            Style = style;
            Center = center;
            ZoomAt = zoomAt;
            PanCurve = panCurve;
            ZoomCurve = zoomCurve;
        }

        internal double Sign(Direction axis) { return (Reversed & axis) != 0 ? -1 : 1; }

        internal static NavigationSettings Load()
        {
            try
            {
                using (var key = Registry.CurrentUser.OpenSubKey(RegistryPath))
                    return key == null ? Defaults : Parse(
                        (key.GetValue(ValueName) ?? key.GetValue("NavigationV2") ?? key.GetValue("NavigationV1")) as string);
            }
            catch (IOException) { return Defaults; }
            catch (UnauthorizedAccessException) { return Defaults; }
            catch (SecurityException) { return Defaults; }
        }

        internal static NavigationSettings Parse(string saved)
        {
            if (saved == null)
                return Defaults;

            var values = saved.Split(',');
            int pan, orbit, zoom, reversed;
            if ((values.Length != 4 && values.Length != 6 && values.Length != 15) || !ParsePercent(values[0], out pan) ||
                !ParsePercent(values[1], out orbit) || !ParsePercent(values[2], out zoom) ||
                !int.TryParse(values[3], NumberStyles.None, CultureInfo.InvariantCulture, out reversed) ||
                reversed > (values.Length < 15 ? 1 : 31))
                return Defaults;

            // Keep settings from earlier builds, including their free orbit behavior.
            if (values.Length == 4)
                return new NavigationSettings(pan, orbit, zoom, reversed != 0, OrbitStyle.Free, OrbitCenter.View);

            int style, center;
            if (!int.TryParse(values[4], NumberStyles.None, CultureInfo.InvariantCulture, out style) ||
                !Enum.IsDefined(typeof(OrbitStyle), style) ||
                !int.TryParse(values[5], NumberStyles.None, CultureInfo.InvariantCulture, out center) ||
                !Enum.IsDefined(typeof(OrbitCenter), center))
                return Defaults;

            if (values.Length == 6)
                return new NavigationSettings(pan, orbit, zoom, reversed != 0, (OrbitStyle)style, (OrbitCenter)center);

            int target;
            SpeedCurve panCurve, zoomCurve;
            if (!int.TryParse(values[6], NumberStyles.None, CultureInfo.InvariantCulture, out target) ||
                !Enum.IsDefined(typeof(ZoomTarget), target) ||
                !SpeedCurve.TryParse(values, 7, out panCurve) || !SpeedCurve.TryParse(values, 11, out zoomCurve))
                return Defaults;
            return new NavigationSettings(pan, orbit, zoom, (Direction)reversed, (OrbitStyle)style, (OrbitCenter)center,
                (ZoomTarget)target, panCurve, zoomCurve);
        }

        private static bool ParsePercent(string value, out int percent)
        {
            return int.TryParse(value, NumberStyles.None, CultureInfo.InvariantCulture, out percent) &&
                percent >= MinimumPercent && percent <= MaximumPercent;
        }

        internal void Save()
        {
            // One registry value keeps all controls together across saves.
            string saved = string.Format(CultureInfo.InvariantCulture, "{0},{1},{2},{3},{4},{5},{6},{7},{8}",
                PanPercent, OrbitPercent, ZoomPercent, (int)Reversed, (int)Style, (int)Center, (int)ZoomAt,
                PanCurve.Serialize(), ZoomCurve.Serialize());
            using (var key = Registry.CurrentUser.CreateSubKey(RegistryPath))
                key.SetValue(ValueName, saved, RegistryValueKind.String);
        }
    }

    internal sealed class SettingsDialog : Form
    {
        private readonly NumericUpDown pan = Sensitivity("Pan sensitivity");
        private readonly NumericUpDown orbit = Sensitivity("Orbit sensitivity");
        private readonly NumericUpDown zoom = Sensitivity("Zoom sensitivity");
        private readonly CheckBox panX = Invert("Invert pan X");
        private readonly CheckBox panY = Invert("Invert pan Y");
        private readonly CheckBox orbitX = Invert("Invert orbit X");
        private readonly CheckBox orbitY = Invert("Invert orbit Y");
        private readonly CheckBox zoomDirection = Invert("Invert pinch zoom");
        private readonly ComboBox style = Choices("Orbit behavior", "Constrained (Y up)", "Constrained (Z up)", "Free");
        private readonly ComboBox center = Choices("Orbit center", "View center", "Model center", "Selected point",
            "Automatic (near view center)");
        private readonly ComboBox zoomAt = Choices("Zoom target", "View center", "Cursor");
        private readonly ResponseControls panCurve = new ResponseControls(true);
        private readonly ResponseControls zoomCurve = new ResponseControls(false);

        internal SettingsDialog(NavigationSettings settings, Action<NavigationSettings> save)
        {
            Text = "TrackpadCAD Settings";
            AutoScaleMode = AutoScaleMode.Font;
            AutoSize = true;
            AutoSizeMode = AutoSizeMode.GrowAndShrink;
            FormBorderStyle = FormBorderStyle.FixedDialog;
            StartPosition = FormStartPosition.CenterParent;
            ShowInTaskbar = false;
            MinimizeBox = false;
            MaximizeBox = false;

            var outer = new TableLayoutPanel
            {
                AutoSize = true, AutoSizeMode = AutoSizeMode.GrowAndShrink,
                ColumnCount = 1, Padding = new Padding(12), Dock = DockStyle.Fill
            };
            Controls.Add(outer);
            var tabs = new TabControl { Width = 540, Height = 420 };
            outer.Controls.Add(tabs, 0, 0);
            var navigation = new TabPage("Navigation") { AutoScroll = true };
            tabs.TabPages.Add(navigation);
            tabs.TabPages.Add(panCurve.CreateTab("Pan response"));
            tabs.TabPages.Add(zoomCurve.CreateTab("Zoom response"));
            var layout = PageLayout();
            navigation.Controls.Add(layout);
            AddSetting(layout, 0, "&Pan sensitivity (%)", pan);
            AddSetting(layout, 1, "&Orbit sensitivity (%)", orbit);
            AddSetting(layout, 2, "&Zoom sensitivity (%)", zoom);
            AddSetting(layout, 3, "Orbit &behavior", style);
            AddSetting(layout, 4, "Orbit &center", center);
            AddSetting(layout, 5, "Zoom &target", zoomAt);
            layout.Controls.Add(panX, 0, 6);
            layout.Controls.Add(panY, 1, 6);
            layout.Controls.Add(orbitX, 0, 7);
            layout.Controls.Add(orbitY, 1, 7);
            layout.Controls.Add(zoomDirection, 0, 8);

            var reset = new Button { Text = "&Reset Defaults", AutoSize = true };
            reset.Click += (sender, args) => Populate(NavigationSettings.Defaults);
            var ok = new Button { Text = "OK", AutoSize = true };
            ok.Click += (sender, args) =>
            {
                try
                {
                    Direction reversed = Checked(panX, Direction.PanX) | Checked(panY, Direction.PanY) |
                        Checked(orbitX, Direction.OrbitX) | Checked(orbitY, Direction.OrbitY) |
                        Checked(zoomDirection, Direction.Zoom);
                    save(new NavigationSettings((int)pan.Value, (int)orbit.Value, (int)zoom.Value, reversed,
                        (OrbitStyle)style.SelectedIndex, (OrbitCenter)center.SelectedIndex, (ZoomTarget)zoomAt.SelectedIndex,
                        panCurve.Value, zoomCurve.Value));
                    DialogResult = DialogResult.OK;
                }
                catch (Exception ex)
                {
                    if (!(ex is IOException || ex is UnauthorizedAccessException || ex is SecurityException))
                        throw;
                    MessageBox.Show(this, "Could not save TrackpadCAD settings. " + ex.Message,
                        Text, MessageBoxButtons.OK, MessageBoxIcon.Error);
                }
            };
            var cancel = new Button { Text = "Cancel", AutoSize = true, DialogResult = DialogResult.Cancel };
            var buttons = new FlowLayoutPanel
            {
                AutoSize = true, WrapContents = false, Anchor = AnchorStyles.Right, Margin = new Padding(0, 12, 0, 0)
            };
            buttons.Controls.AddRange(new Control[] { reset, ok, cancel });
            outer.Controls.Add(buttons, 0, 1);
            AcceptButton = ok;
            CancelButton = cancel;
            Populate(settings);
        }

        private static CheckBox Invert(string name) { return new CheckBox { Text = name, AutoSize = true }; }

        private static Direction Checked(CheckBox control, Direction axis)
        {
            return control.Checked ? axis : Direction.None;
        }

        private static TableLayoutPanel PageLayout()
        {
            var page = new TableLayoutPanel
            {
                ColumnCount = 2, AutoSize = true, AutoSizeMode = AutoSizeMode.GrowAndShrink,
                Padding = new Padding(12), Dock = DockStyle.Top
            };
            page.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
            page.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
            return page;
        }

        private static NumericUpDown Sensitivity(string name)
        {
            return new NumericUpDown
            {
                AccessibleName = name, Minimum = NavigationSettings.MinimumPercent,
                Maximum = NavigationSettings.MaximumPercent, Increment = 5, Width = 72,
                TextAlign = HorizontalAlignment.Right, Anchor = AnchorStyles.Right
            };
        }

        private static ComboBox Choices(string name, params string[] options)
        {
            var choices = new ComboBox { AccessibleName = name, DropDownStyle = ComboBoxStyle.DropDownList, Width = 230 };
            choices.Items.AddRange(options);
            return choices;
        }

        private static void AddSetting(TableLayoutPanel layout, int row, string caption, Control input)
        {
            var label = new Label { Text = caption, AutoSize = true, Anchor = AnchorStyles.Left };
            layout.Controls.Add(label, 0, row);
            layout.Controls.Add(input, 1, row);
        }

        private void Populate(NavigationSettings settings)
        {
            pan.Value = settings.PanPercent;
            orbit.Value = settings.OrbitPercent;
            zoom.Value = settings.ZoomPercent;
            panX.Checked = settings.Sign(Direction.PanX) < 0;
            panY.Checked = settings.Sign(Direction.PanY) < 0;
            orbitX.Checked = settings.Sign(Direction.OrbitX) < 0;
            orbitY.Checked = settings.Sign(Direction.OrbitY) < 0;
            zoomDirection.Checked = settings.Sign(Direction.Zoom) < 0;
            style.SelectedIndex = (int)settings.Style;
            center.SelectedIndex = (int)settings.Center;
            zoomAt.SelectedIndex = (int)settings.ZoomAt;
            panCurve.Value = settings.PanCurve;
            zoomCurve.Value = settings.ZoomCurve;
        }

        private sealed class ResponseControls
        {
            private static readonly CurveStyle[] Styles = { CurveStyle.Linear, CurveStyle.Natural,
                CurveStyle.CappedPower, CurveStyle.Smoothstep, CurveStyle.Motivity };
            private readonly bool isPan;
            private readonly ComboBox curve = Choices("Speed curve", "Linear", "Natural", "Capped Power",
                "Smoothstep", "Motivity");
            private readonly NumericUpDown midpoint;
            private readonly NumericUpDown growth = DecimalInput("Growth rate", 0.1m, 5);
            private readonly NumericUpDown limit = DecimalInput("Sensitivity limit", 1, 5);

            internal ResponseControls(bool isPan)
            {
                this.isPan = isPan;
                midpoint = DecimalInput("Midpoint speed", isPan ? 0.5m : 0.05m, isPan ? 300 : 30);
            }

            internal SpeedCurve Value
            {
                get { return new SpeedCurve(Styles[curve.SelectedIndex], (double)midpoint.Value / (isPan ? 10 : 1),
                    (double)growth.Value, (double)limit.Value); }
                set
                {
                    curve.SelectedIndex = Array.IndexOf(Styles, value.Style);
                    midpoint.Value = (decimal)value.Midpoint * (isPan ? 10 : 1);
                    growth.Value = (decimal)value.Growth;
                    limit.Value = (decimal)value.Limit;
                }
            }

            internal TabPage CreateTab(string title)
            {
                var tab = new TabPage(title) { AutoScroll = true };
                var page = PageLayout();
                tab.Controls.Add(page);
                AddSetting(page, 0, "Speed &curve", curve);
                AddSetting(page, 1, isPan ? "&Midpoint speed (cm/s)" : "&Midpoint speed (log spacing/s)", midpoint);
                AddSetting(page, 2, "&Growth rate", growth);
                AddSetting(page, 3, "Sensitivity &limit (Motivity)", limit);
                var hint = new Label { AutoSize = true, MaximumSize = new Size(335, 0), Margin = new Padding(3, 12, 3, 0) };
                page.Controls.Add(hint, 0, 4);
                page.SetColumnSpan(hint, 2);
                curve.SelectedIndexChanged += (sender, args) =>
                {
                    bool nonlinear = curve.SelectedIndex > 0;
                    midpoint.Enabled = growth.Enabled = limit.Enabled = nonlinear;
                    hint.Text = curve.SelectedIndex == 4
                        ? "Motivity is 1x at the midpoint. A limit of 2 gives a range of 0.5x to 2x."
                        : nonlinear ? "Slow movements use less sensitivity. Fast movements use more."
                        : "Sensitivity stays constant at all movement speeds.";
                };
                return tab;
            }

            private static NumericUpDown DecimalInput(string name, decimal minimum, decimal maximum)
            {
                return new NumericUpDown
                {
                    AccessibleName = name, Minimum = minimum, Maximum = maximum, DecimalPlaces = 2,
                    Increment = 0.05m, Width = 92, TextAlign = HorizontalAlignment.Right
                };
            }
        }
    }

    internal sealed class DialogOwner : IWin32Window
    {
        internal DialogOwner(IntPtr handle) { Handle = handle; }
        public IntPtr Handle { get; private set; }
    }
}
