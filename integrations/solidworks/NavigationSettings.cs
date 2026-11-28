using System;
using System.Drawing;
using System.Globalization;
using System.IO;
using System.Security;
using System.Windows.Forms;
using Microsoft.Win32;

namespace TrackpadCAD
{
    internal enum OrbitStyle { ConstrainedY, ConstrainedZ, Free }
    internal enum OrbitCenter { View, Model, Selection }

    internal sealed class NavigationSettings
    {
        private const string RegistryPath = @"Software\TrackpadCAD\SolidWorks";
        private const string ValueName = "NavigationV2";
        internal const int MinimumPercent = 25;
        internal const int MaximumPercent = 400;
        internal static readonly NavigationSettings Defaults = new NavigationSettings(100, 100, 100, false,
            OrbitStyle.ConstrainedY, OrbitCenter.View);

        internal readonly int PanPercent;
        internal readonly int OrbitPercent;
        internal readonly int ZoomPercent;
        internal readonly bool ReverseOrbit;
        internal readonly OrbitStyle Style;
        internal readonly OrbitCenter Center;

        internal NavigationSettings(int pan, int orbit, int zoom, bool reverseOrbit, OrbitStyle style, OrbitCenter center)
        {
            PanPercent = pan;
            OrbitPercent = orbit;
            ZoomPercent = zoom;
            ReverseOrbit = reverseOrbit;
            Style = style;
            Center = center;
        }

        internal static NavigationSettings Load()
        {
            try
            {
                using (var key = Registry.CurrentUser.OpenSubKey(RegistryPath))
                    return key == null ? Defaults : Parse(
                        (key.GetValue(ValueName) ?? key.GetValue("NavigationV1")) as string);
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
            int pan, orbit, zoom;
            if ((values.Length != 4 && values.Length != 6) || !ParsePercent(values[0], out pan) ||
                !ParsePercent(values[1], out orbit) || !ParsePercent(values[2], out zoom) ||
                (values[3] != "0" && values[3] != "1"))
                return Defaults;

            // Keep settings from earlier builds, including their free orbit behavior.
            if (values.Length == 4)
                return new NavigationSettings(pan, orbit, zoom, values[3] == "1", OrbitStyle.Free, OrbitCenter.View);

            int style, center;
            if (!int.TryParse(values[4], NumberStyles.None, CultureInfo.InvariantCulture, out style) ||
                !Enum.IsDefined(typeof(OrbitStyle), style) ||
                !int.TryParse(values[5], NumberStyles.None, CultureInfo.InvariantCulture, out center) ||
                !Enum.IsDefined(typeof(OrbitCenter), center))
                return Defaults;

            return new NavigationSettings(pan, orbit, zoom, values[3] == "1", (OrbitStyle)style, (OrbitCenter)center);
        }

        private static bool ParsePercent(string value, out int percent)
        {
            return int.TryParse(value, NumberStyles.None, CultureInfo.InvariantCulture, out percent) &&
                percent >= MinimumPercent && percent <= MaximumPercent;
        }

        internal void Save()
        {
            // One registry value keeps all controls together across saves.
            string saved = string.Format(CultureInfo.InvariantCulture, "{0},{1},{2},{3},{4},{5}",
                PanPercent, OrbitPercent, ZoomPercent, ReverseOrbit ? 1 : 0, (int)Style, (int)Center);
            using (var key = Registry.CurrentUser.CreateSubKey(RegistryPath))
                key.SetValue(ValueName, saved, RegistryValueKind.String);
        }
    }

    internal sealed class SettingsDialog : Form
    {
        private readonly NumericUpDown pan = Sensitivity("Pan sensitivity");
        private readonly NumericUpDown orbit = Sensitivity("Orbit sensitivity");
        private readonly NumericUpDown zoom = Sensitivity("Zoom sensitivity");
        private readonly CheckBox reverse = new CheckBox { Text = "Reverse orbit direction", AutoSize = true };
        private readonly ComboBox style = Choices("Orbit behavior", "Constrained (Y up)", "Constrained (Z up)", "Free");
        private readonly ComboBox center = Choices("Orbit center", "View center", "Model center", "Selected point");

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

            var layout = new TableLayoutPanel
            {
                AutoSize = true, AutoSizeMode = AutoSizeMode.GrowAndShrink,
                ColumnCount = 2, Padding = new Padding(16), Dock = DockStyle.Fill
            };
            layout.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
            layout.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
            Controls.Add(layout);
            AddSetting(layout, 0, "&Pan sensitivity (%)", pan);
            AddSetting(layout, 1, "&Orbit sensitivity (%)", orbit);
            AddSetting(layout, 2, "&Zoom sensitivity (%)", zoom);
            AddSetting(layout, 3, "Orbit &behavior", style);
            AddSetting(layout, 4, "Orbit &center", center);
            layout.Controls.Add(reverse, 0, 5);
            layout.SetColumnSpan(reverse, 2);

            var reset = new Button { Text = "&Reset Defaults", AutoSize = true };
            reset.Click += (sender, args) => Populate(NavigationSettings.Defaults);
            var ok = new Button { Text = "OK", AutoSize = true };
            ok.Click += (sender, args) =>
            {
                try
                {
                    save(new NavigationSettings((int)pan.Value, (int)orbit.Value, (int)zoom.Value, reverse.Checked,
                        (OrbitStyle)style.SelectedIndex, (OrbitCenter)center.SelectedIndex));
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
            layout.Controls.Add(buttons, 0, 6);
            layout.SetColumnSpan(buttons, 2);
            AcceptButton = ok;
            CancelButton = cancel;
            Populate(settings);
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
            var choices = new ComboBox { AccessibleName = name, DropDownStyle = ComboBoxStyle.DropDownList, Width = 160 };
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
            reverse.Checked = settings.ReverseOrbit;
            style.SelectedIndex = (int)settings.Style;
            center.SelectedIndex = (int)settings.Center;
        }
    }

    internal sealed class DialogOwner : IWin32Window
    {
        internal DialogOwner(IntPtr handle) { Handle = handle; }
        public IntPtr Handle { get; private set; }
    }
}
