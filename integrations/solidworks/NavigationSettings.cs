using System;
using System.Drawing;
using System.Globalization;
using System.IO;
using System.Security;
using System.Windows.Forms;
using Microsoft.Win32;

namespace TrackpadCAD
{
    internal sealed class NavigationSettings
    {
        private const string RegistryPath = @"Software\TrackpadCAD\SolidWorks";
        private const string ValueName = "NavigationV1";
        internal const int MinimumPercent = 25;
        internal const int MaximumPercent = 400;
        internal static readonly NavigationSettings Defaults = new NavigationSettings(100, 100, 100, false);

        internal readonly int PanPercent;
        internal readonly int OrbitPercent;
        internal readonly int ZoomPercent;
        internal readonly bool ReverseOrbit;

        internal NavigationSettings(int pan, int orbit, int zoom, bool reverseOrbit)
        {
            PanPercent = pan;
            OrbitPercent = orbit;
            ZoomPercent = zoom;
            ReverseOrbit = reverseOrbit;
        }

        internal static NavigationSettings Load()
        {
            try
            {
                using (var key = Registry.CurrentUser.OpenSubKey(RegistryPath))
                    return Parse(key == null ? null : key.GetValue(ValueName) as string);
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
            if (values.Length != 4 || !ParsePercent(values[0], out pan) ||
                !ParsePercent(values[1], out orbit) || !ParsePercent(values[2], out zoom) ||
                (values[3] != "0" && values[3] != "1"))
                return Defaults;

            return new NavigationSettings(pan, orbit, zoom, values[3] == "1");
        }

        private static bool ParsePercent(string value, out int percent)
        {
            return int.TryParse(value, NumberStyles.None, CultureInfo.InvariantCulture, out percent) &&
                percent >= MinimumPercent && percent <= MaximumPercent;
        }

        internal void Save()
        {
            // One registry value keeps all controls together across saves.
            string saved = string.Format(CultureInfo.InvariantCulture, "{0},{1},{2},{3}",
                PanPercent, OrbitPercent, ZoomPercent, ReverseOrbit ? 1 : 0);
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
            AddSensitivity(layout, 0, "&Pan sensitivity (%)", pan);
            AddSensitivity(layout, 1, "&Orbit sensitivity (%)", orbit);
            AddSensitivity(layout, 2, "&Zoom sensitivity (%)", zoom);
            layout.Controls.Add(reverse, 0, 3);
            layout.SetColumnSpan(reverse, 2);

            var reset = new Button { Text = "&Reset Defaults", AutoSize = true };
            reset.Click += (sender, args) => Populate(NavigationSettings.Defaults);
            var ok = new Button { Text = "OK", AutoSize = true };
            ok.Click += (sender, args) =>
            {
                try
                {
                    save(new NavigationSettings((int)pan.Value, (int)orbit.Value, (int)zoom.Value, reverse.Checked));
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
            layout.Controls.Add(buttons, 0, 4);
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

        private static void AddSensitivity(TableLayoutPanel layout, int row, string caption, NumericUpDown input)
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
        }
    }

    internal sealed class DialogOwner : IWin32Window
    {
        internal DialogOwner(IntPtr handle) { Handle = handle; }
        public IntPtr Handle { get; private set; }
    }
}
