using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Net.Http;
using System.Runtime.InteropServices;
using System.Windows;
using System.Windows.Automation;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Interop;
using System.Windows.Media;
using System.Windows.Media.Animation;
using System.Windows.Media.Imaging;
using Microsoft.Win32;
using Path = System.IO.Path;

namespace GameLauncher;

public partial class MainWindow : Window
{
    private const double ColumnWidth = 290, ColumnGap = 38;
    private readonly GameConfig game;
    private readonly List<RadioButton> tabs = [];
    private readonly Dictionary<string, ImageBrush?> art = [];
    private string folder = "", status = "";
    private int page;
    private bool dirty, launching;
    private readonly Updater updater;
    private readonly CancellationTokenSource closing = new();
    private Updater.Release? update;

    public MainWindow()
    {
        var args = Environment.GetCommandLineArgs();
        // --root <folder>: run from a build folder against an installed game (used while developing)
        int at = Array.IndexOf(args, "--root");
        game = GameConfig.Load(at > 0 && at + 1 < args.Length ? Path.GetFullPath(args[at + 1]) : Path.GetDirectoryName(Environment.ProcessPath)!);
        updater = new Updater(game);
#if DEBUG
        // --releases <address>: looks for releases on a test server
        if (Array.IndexOf(args, "--releases") is > 0 and var server) updater = new Updater(game, args[server + 1], args[server + 1]);
#endif
        InitializeComponent();
        var screen = SystemParameters.WorkArea.Size;
#if DEBUG
        // --screen <width>x<height>: as if the screen had only this much room, in units of 1/96 inch
        if (Array.IndexOf(args, "--screen") is > 0 and var size) screen = Size.Parse(args[size + 1].Replace('x', ','));
#endif
        FitScreen(screen);
        Title = game.Name + " Launcher";
        SideTitle.Text = string.Join("\n", game.Logo);
        Header.Text = "PC LAUNCHER" + (game.Version.Length == 0 ? "" : "  \u00b7  VERSION " + game.Version);
        LoadingTitle.Text = "STARTING " + game.Name.ToUpperInvariant();
        SupportButton.Visibility = game.Support.Length == 0 ? Visibility.Collapsed : Visibility.Visible;
        SideLogo.Source = BitmapDecoder.Create(new Uri("pack://application:,,,/icon.ico"), BitmapCreateOptions.None, BitmapCacheOption.OnLoad).Frames.MaxBy(f => f.PixelWidth);
        folder = game.Files.Folder(game);
        ReadSettings();
        AddTab("PLAY", 0);
        for (int i = 0; i < game.Pages.Count; ++i) AddTab(game.Pages[i].Name.ToUpperInvariant(), i + 1);
        SizeChanged += (_, e) => { if (e.WidthChanged) Show(page, false); };
        SourceInitialized += (_, _) =>
        {
            var handle = new WindowInteropHelper(this).Handle;
            int dark = 1; DwmSetWindowAttribute(handle, 20, ref dark, sizeof(int));
            HwndSource.FromHwnd(handle)!.AddHook(KeepTaskbarVisible);
        };
        Loaded += async (_, _) =>
        {
            tabs[0].IsChecked = true;
#if DEBUG
            // --shots <folder>: saves a picture of every page and closes
            // --pick <setting> <option>: chooses it in its list on the page that has it, as a player would, and saves
            if (Array.IndexOf(args, "--pick") is > 0 and var pick)
            {
                var setting = game.AllSettings.Single(s => s.Id == args[pick + 1]);
                tabs[1 + game.Pages.FindIndex(p => p.Cards.Any(c => c.Settings.Contains(setting)))].IsChecked = true; await Task.Delay(400);
                static IEnumerable<DependencyObject> Below(DependencyObject o) => Enumerable.Range(0, VisualTreeHelper.GetChildrenCount(o)).Select(i => VisualTreeHelper.GetChild(o, i)).SelectMany(c => Below(c).Prepend(c));
                var list = Below(PageScroll).OfType<ComboBox>().Single(c => AutomationProperties.GetName(c) == setting.Label);
                if (Equals(list.SelectedItem, args[pick + 2]))
                {
                    list.IsDropDownOpen = true; await Task.Delay(300);
                    var item = (ComboBoxItem)list.ItemContainerGenerator.ContainerFromItem(list.SelectedItem);
                    item.RaiseEvent(new MouseButtonEventArgs(Mouse.PrimaryDevice, 0, MouseButton.Left) { RoutedEvent = Mouse.PreviewMouseUpEvent });
                }
                else list.SelectedItem = args[pick + 2];
                await Task.Delay(400); TrySave();
            }
            int shots = Array.IndexOf(args, "--shots");
            if (shots > 0)
            {
                for (int i = 0; i < tabs.Count; ++i)
                {
                    tabs[i].IsChecked = true; await Task.Delay(700);
                    Picture(Path.Combine(args[shots + 1], $"page{i}.png"));
                }
                TrySave();   // nothing was changed, so the settings must read back the same
                Close(); return;
            }
#endif
            if (args.Contains("--play")) await Launch();
            else await CheckForUpdate();
#if DEBUG
            // --auto-update <folder>: presses the update button and leaves pictures and the final message there
            if (Array.IndexOf(args, "--auto-update") is > 0 and var auto)
            {
                await Task.Delay(900); Picture(Path.Combine(args[auto + 1], $"before-{game.Version}.png"));
                if (update != null) { UpdateClick(this, new()); await Task.Delay(400); if (launching) Picture(Path.Combine(args[auto + 1], "updating.png")); while (launching) await Task.Delay(100); }
                await Task.Delay(300); Picture(Path.Combine(args[auto + 1], $"after-{game.Version}.png"));
                File.WriteAllText(Path.Combine(args[auto + 1], "result.txt"), game.Version + " | " + status);
                Close();
            }
#endif
        };
        Closed += (_, _) => closing.Cancel();
        Closing += (_, e) =>
        {
            if (!dirty || launching) return;
            var answer = MessageBox.Show(this, "Save the changed settings?", Title, MessageBoxButton.YesNoCancel, MessageBoxImage.Question);
            if (answer == MessageBoxResult.Cancel) e.Cancel = true;
            else if (answer == MessageBoxResult.Yes) e.Cancel = !TrySave();
        };
    }

    // ---- settings ----------------------------------------------------------------------------

    private SettingsFile OpenSettings() => new(game.InRoot(game.Settings), game.InRoot(game.Defaults));
    private void ReadSettings() { var file = OpenSettings(); foreach (var s in game.AllSettings) s.Read(file); }

    private bool TrySave()
    {
        try
        {
            var file = OpenSettings();
            foreach (var s in game.AllSettings) s.Write(file);
            file.Save();
            dirty = false; Say("Saved.");
            return true;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        { Say("The settings could not be saved: " + ex.Message, true); return false; }
    }

    private void Changed() { dirty = true; Say("Unsaved changes"); }
    private void Changed(Setting setting)
    {
        Changed();
        if (game.Decides(setting)) Dispatcher.BeginInvoke(() => Show(page, false));   // after the list has closed
    }

    [DllImport("user32.dll", CharSet = CharSet.Unicode)] private static extern bool EnumDisplaySettingsW(string? device, int mode, [In, Out] byte[] settings);
    // Lines of the main screen, whatever its scaling: dmPelsHeight of a DEVMODEW.
    private static int ScreenLines()
    {
        var mode = new byte[220]; BitConverter.GetBytes((short)220).CopyTo(mode, 68);
        return EnumDisplaySettingsW(null, -1, mode) ? BitConverter.ToInt32(mode, 176) : 1080;
    }
    private static string UpscalingName(int drawn, int screen, bool brief)
    {
        double part = (double)drawn / screen;
        string name = part > 0.95 ? "Native" : part > 0.6 ? "Quality" : "Performance";
        return brief ? name : $"{name} (draws {(drawn == 2160 ? "4K" : drawn + "p")})";
    }
    private void SaveClick(object sender, RoutedEventArgs e) => TrySave();
    private void ResetClick(object sender, RoutedEventArgs e)
    {
        var settings = page == 0 ? QuickSettings() : game.Pages[page - 1].Cards.SelectMany(c => c.Settings);
        foreach (var s in settings) s.Reset();
        Show(page, false); dirty = true; Say("Defaults restored on this page. Unsaved changes.");
    }
    private IEnumerable<Setting> QuickSettings() => game.Quick.Select(id => game.AllSettings.Single(s => s.Id == id));

    // ---- pages -------------------------------------------------------------------------------

    private void AddTab(string name, int index)
    {
        var tab = new RadioButton { Content = name, Tag = (index + 1).ToString("00"), GroupName = "pages", Style = (Style)FindResource("Nav") };
        tab.Checked += (_, _) => Show(index, true);
        AutomationProperties.SetName(tab, name);
        tabs.Add(tab); Navigation.Children.Add(tab);
    }

    private TextBlock Label(string text, double size = 14, string color = "Text", bool heading = false) => new()
    { Text = text, FontSize = size, Foreground = (Brush)FindResource(color), FontFamily = (FontFamily)FindResource(heading ? "Heading" : "Body"), TextWrapping = TextWrapping.Wrap };

    private void Show(int index, bool animate)
    {
        page = index;
        FooterPlay.Visibility = index == 0 ? Visibility.Collapsed : Visibility.Visible;
        var content = index == 0 ? Home() : SettingsPage(game.Pages[index - 1]);
        PageScroll.Content = content;
        if (!animate) return;
        PageScroll.ScrollToTop();
        ShowArt(Art, index == 0 ? "play" : game.Pages[index - 1].Background);
        var slide = new TranslateTransform(); content.RenderTransform = slide;
        var time = TimeSpan.FromMilliseconds(260); var ease = new CubicEase { EasingMode = EasingMode.EaseOut };
        slide.BeginAnimation(TranslateTransform.YProperty, new DoubleAnimation(28, 0, time) { EasingFunction = ease });
        content.BeginAnimation(OpacityProperty, new DoubleAnimation(0, 1, time));
    }

    // Black and white pictures of the game behind a dark layer.
    private void ShowArt(Panel holder, string name)
    {
        if (!art.TryGetValue(name, out var brush))
        {
            var file = game.InRoot($@"launcher\art\{name}.jpg");
            if (File.Exists(file))
            {
                var bitmap = new BitmapImage(); bitmap.BeginInit(); bitmap.CacheOption = BitmapCacheOption.OnLoad; bitmap.UriSource = new Uri(file); bitmap.EndInit();
                brush = new ImageBrush(new FormatConvertedBitmap(bitmap, PixelFormats.Gray8, null, 0)) { Stretch = Stretch.UniformToFill, Opacity = .16 };
                brush.Freeze();
            }
            art[name] = brush;
        }
        var layer = new Border { Background = brush };
        holder.Children.Add(layer);
        var fade = new DoubleAnimation(0, 1, TimeSpan.FromMilliseconds(260));
        fade.Completed += (_, _) => { while (holder.Children.Count > 1 && holder.Children[0] != layer) holder.Children.RemoveAt(0); };
        layer.BeginAnimation(OpacityProperty, fade);
    }

    private FrameworkElement Section(string title, UIElement body)
    {
        var stack = new StackPanel();
        stack.Children.Add(new Border { BorderBrush = (Brush)FindResource("Accent"), BorderThickness = new(3, 0, 0, 0), Height = 38, Padding = new(17, 0, 0, 0), Margin = new(0, 0, 0, 12), Child = Centered(Label(title, 15, heading: true)) });
        stack.Children.Add(new Border { Padding = new(20, 0, 0, 0), Child = body });
        return stack;
    }
    private static TextBlock Centered(TextBlock text) { text.VerticalAlignment = VerticalAlignment.Center; return text; }

    private FrameworkElement SettingsPage(Page shown)
    {
        var stack = new StackPanel { Margin = new(36, 26, 36, 24) };
        var title = Label(shown.Name.ToUpperInvariant(), 32, heading: true); title.HorizontalAlignment = HorizontalAlignment.Center;
        var hint = Label(shown.Hint, 15, "Muted"); hint.HorizontalAlignment = HorizontalAlignment.Center; hint.Margin = new(0, 8, 0, 32);
        stack.Children.Add(title); stack.Children.Add(hint);
        int columns = Math.Clamp((int)((ActualWidth - 228 - 72 + ColumnGap) / (ColumnWidth + ColumnGap)), 1, 3);
        columns = Math.Min(columns, shown.Cards.Count);
        var row = new StackPanel { Orientation = Orientation.Horizontal, HorizontalAlignment = HorizontalAlignment.Center };
        var heights = new double[columns];
        var stacks = Enumerable.Range(0, columns).Select(i => new StackPanel { Width = ColumnWidth, Margin = new(i == 0 ? 0 : ColumnGap, 0, 0, 0) }).ToArray();
        foreach (var card in shown.Cards)
        {
            int column = Array.IndexOf(heights, heights.Min());
            var body = new StackPanel();
            foreach (var setting in card.Settings.Where(game.Shown)) body.Children.Add(Row(setting));
            if (body.Children.Count == 0) continue;
            if (card.Note.Length != 0) { var note = Label(card.Note, 12, "Muted"); note.Margin = new(0, 6, 0, 0); body.Children.Add(note); }
            var section = Section(card.Title.ToUpperInvariant(), body); section.Margin = new(0, 0, 0, 26);
            stacks[column].Children.Add(section);
            section.Measure(new Size(ColumnWidth, double.PositiveInfinity)); heights[column] += section.DesiredSize.Height;
        }
        foreach (var s in stacks) row.Children.Add(s);
        stack.Children.Add(row);
        return stack;
    }

    private FrameworkElement Row(Setting setting, bool quick = false)
    {
        var row = new Border { Background = Brushes.Transparent, BorderBrush = (Brush)FindResource("Line"), BorderThickness = new(0, 0, 0, quick ? 0 : 1), Padding = new(0, 8, 0, 12) };
        var hint = setting.Hint;
        ToolTipService.SetInitialShowDelay(row, 700);
        row.MouseEnter += (_, _) => { Status.Text = hint; Status.Foreground = (Brush)FindResource("Muted"); };
        row.MouseLeave += (_, _) => Status.Text = status;
        bool locked = game.Locked(setting);
        var upscaled = setting.Upscaled is { } u && game.Holds(u.When) ? u : null;
        if (upscaled != null) hint = upscaled.Hint;
        if (locked) hint = $"Not available: {setting.Needs} is not next to this launcher. It is NVIDIA's own file and not included. Copy yours here and start the launcher again.";
        if (locked) row.Opacity = 0.6;
        row.ToolTip = hint.Length == 0 ? null : hint;
        var label = Label(upscaled?.Label ?? setting.Label + (locked ? $"\nneeds {setting.Needs}" : ""), color: locked ? "Muted" : "Text");
        if (setting.Kind == "toggle")
        {
            var line = new DockPanel { MinHeight = 26 };
            var check = new CheckBox { IsChecked = setting.Selected == 1 && !locked, IsEnabled = !locked, ToolTip = null };
            check.Click += (_, _) => { setting.Selected = check.IsChecked == true ? 1 : 0; Changed(setting); };
            DockPanel.SetDock(check, Dock.Right); AutomationProperties.SetName(check, setting.Label);
            line.Children.Add(check); line.Children.Add(Centered(label)); row.Child = line;
            return row;
        }
        var stack = new StackPanel(); row.Child = stack;
        if (setting.Kind == "slider")
        {
            var line = new DockPanel(); var value = Label("");
            void ShowValue() => value.Text = setting.Value.ToString("0.##") + setting.Unit;
            ShowValue(); DockPanel.SetDock(value, Dock.Right); line.Children.Add(value); line.Children.Add(label); stack.Children.Add(line);
            var slider = new Slider { Minimum = setting.Minimum, Maximum = setting.Maximum, TickFrequency = setting.Step, IsSnapToTickEnabled = true, SmallChange = setting.Step, LargeChange = setting.Step * 5, Value = setting.Value, Margin = new(0, 6, 0, 0) };
            slider.ValueChanged += (_, _) => { setting.Value = Math.Round(slider.Value / setting.Step) * setting.Step; ShowValue(); Changed(); };
            AutomationProperties.SetName(slider, setting.Label); stack.Children.Add(slider);
            return row;
        }
        if (setting.Kind == "keys") { row.Child = null; var line = new DockPanel { Height = 26 }; line.Children.Add(KeyField(setting)); line.Children.Add(Centered(label)); row.Child = line; return row; }
        stack.Children.Add(label);
        // With an upscaler, what it can start from: never more than the screen has.
        int screen = upscaled == null ? 0 : ScreenLines();
        var listed = Enumerable.Range(0, setting.Options.Count).Where(i => upscaled == null || i == setting.Selected || setting.Options[i].Height <= screen).ToList();
        var options = listed.Select(i => upscaled == null ? setting.Options[i].Text : UpscalingName(setting.Options[i].Height, screen, quick)).ToList();
        if (upscaled != null) { listed.Reverse(); options.Reverse(); }
        bool custom = setting.Selected < 0;
        if (custom) options.Insert(0, "Custom (set in the settings file)");
        var combo = new ComboBox { ItemsSource = options, SelectedIndex = custom ? 0 : locked ? 0 : listed.IndexOf(setting.Selected), IsEnabled = !locked, Margin = new(0, 8, 0, 0) };
        void Pick()
        {
            int at = combo.SelectedIndex - (custom ? 1 : 0), before = setting.Selected;
            setting.Selected = at < 0 ? -1 : listed[at]; Changed(setting);
            StartFromLess(setting, before);
            if (setting.Selected < 0 || setting.Options[setting.Selected].Also is not { Count: > 0 } also) return;
            foreach (var (id, option) in also) game.AllSettings.Single(s => s.Id == id).Selected = option;
            Dispatcher.BeginInvoke(() => Show(page, false));   // after the list has closed
        }
        combo.SelectionChanged += (_, _) => Pick();
        // Clicking the option that is already chosen sets the ones that belong to it again.
        combo.PreviewMouseLeftButtonUp += (_, e) => { if (e.OriginalSource is DependencyObject o && ItemsControl.ContainerFromElement(combo, o) is ComboBoxItem { IsSelected: true }) Pick(); };
        AutomationProperties.SetName(combo, setting.Label); stack.Children.Add(combo);
        return row;
    }

    // Switching an upscaler on while the game draws as much as the screen has: there would be nothing to upscale.
    private void StartFromLess(Setting changed, int before)
    {
        foreach (var size in game.AllSettings.Where(s => s.Upscaled != null && s.Upscaled.When.StartsWith(changed.Id + "=")))
        {
            int now = changed.Selected; changed.Selected = before; bool was = game.Holds(size.Upscaled!.When); changed.Selected = now;
            if (was || !game.Holds(size.Upscaled.When) || size.Selected < 0 || size.Options[size.Selected].Height < ScreenLines()) continue;
            int less = size.Options.FindLastIndex(o => o.Height < ScreenLines());
            if (less >= 0) size.Selected = less;
        }
    }

    // ---- keys --------------------------------------------------------------------------------

    private static readonly Dictionary<Key, string> KeyNames = new()
    {
        [Key.D1] = "One", [Key.D2] = "Two", [Key.D3] = "Three", [Key.D4] = "Four", [Key.D5] = "Five", [Key.D6] = "Six", [Key.D7] = "Seven", [Key.D8] = "Eight", [Key.D9] = "Nine", [Key.D0] = "Zero",
        [Key.Space] = "SpaceBar", [Key.LeftShift] = "LeftShift", [Key.RightShift] = "RightShift", [Key.LeftCtrl] = "LeftControl", [Key.RightCtrl] = "RightControl", [Key.LeftAlt] = "LeftAlt", [Key.RightAlt] = "RightAlt",
        [Key.Tab] = "Tab", [Key.Enter] = "Enter", [Key.Back] = "BackSpace", [Key.CapsLock] = "CapsLock", [Key.Up] = "Up", [Key.Down] = "Down", [Key.Left] = "Left", [Key.Right] = "Right",
        [Key.Insert] = "Insert", [Key.Home] = "Home", [Key.End] = "End", [Key.PageUp] = "PageUp", [Key.PageDown] = "PageDown", [Key.OemQuestion] = "Slash", [Key.Oem5] = "Backslash", [Key.OemComma] = "Comma", [Key.OemPeriod] = "Period",
        [Key.Oem1] = "Semicolon", [Key.OemQuotes] = "Quote", [Key.OemOpenBrackets] = "LeftBracket", [Key.Oem6] = "RightBracket", [Key.OemPlus] = "Equals", [Key.OemMinus] = "Underscore",
        [Key.NumPad0] = "NumPadZero", [Key.NumPad1] = "NumPadOne", [Key.NumPad2] = "NumPadTwo", [Key.NumPad3] = "NumPadThree", [Key.NumPad4] = "NumPadFour", [Key.NumPad5] = "NumPadFive", [Key.NumPad6] = "NumPadSix", [Key.NumPad7] = "NumPadSeven", [Key.NumPad8] = "NumPadEight", [Key.NumPad9] = "NumPadNine",
        [Key.Multiply] = "Multiply", [Key.Add] = "Add", [Key.Subtract] = "Subtract", [Key.Decimal] = "Decimal", [Key.Divide] = "Divide",
    };
    private static readonly Dictionary<string, string> Friendly = new()
    {
        ["SpaceBar"] = "Space", ["LeftControl"] = "Left Ctrl", ["RightControl"] = "Right Ctrl", ["LeftShift"] = "Left Shift", ["RightShift"] = "Right Shift", ["LeftAlt"] = "Left Alt", ["RightAlt"] = "Right Alt",
        ["LeftMouseButton"] = "Left click", ["RightMouseButton"] = "Right click", ["MiddleMouseButton"] = "Middle click", ["ThumbMouseButton"] = "Mouse 4", ["ThumbMouseButton2"] = "Mouse 5", ["MouseScrollUp"] = "Wheel up", ["MouseScrollDown"] = "Wheel down",
        ["One"] = "1", ["Two"] = "2", ["Three"] = "3", ["Four"] = "4", ["Five"] = "5", ["Six"] = "6", ["Seven"] = "7", ["Eight"] = "8", ["Nine"] = "9", ["Zero"] = "0", ["Slash"] = "/", ["Backslash"] = "\\", ["Comma"] = ",", ["Period"] = ".",
        ["Semicolon"] = ";", ["Quote"] = "'", ["LeftBracket"] = "[", ["RightBracket"] = "]", ["Equals"] = "=", ["Underscore"] = "-",
    };
    private static string? NameOf(Key key) => KeyNames.TryGetValue(key, out var name) ? name : key is >= Key.A and <= Key.Z or >= Key.F1 and <= Key.F12 ? key.ToString() : null;
    private Action<string?>? captureDone;   // running key capture; null text cancels

    private FrameworkElement KeyField(Setting setting)
    {
        var button = new Button { Height = 26, MinWidth = 120, MaxWidth = 170, Padding = new(8, 0, 8, 0), FontSize = 12 };
        void ShowKeys() => button.Content = Trimmed(Label(setting.Keys.Count == 0 ? "(none)" : string.Join(", ", setting.Keys.Select(k => Friendly.GetValueOrDefault(k, k))), 12));
        void Capture(bool add)
        {
            captureDone?.Invoke(null);
            button.Content = add ? "Key to add..." : "Press a key...";
            Mouse.Capture(this, CaptureMode.SubTree); Keyboard.Focus(button);
            captureDone = name =>
            {
                captureDone = null; Mouse.Capture(null);
                if (name != null)
                {
                    // A key does one thing: whatever had it loses it.
                    foreach (var other in game.AllSettings.Where(s => s.Kind == "keys" && s != setting)) other.Keys.Remove(name);
                    if (!add) setting.Keys.Clear();
                    if (name.Length != 0 && !setting.Keys.Contains(name)) setting.Keys.Add(name);
                    Changed(); Show(page, false);
                }
                else ShowKeys();
            };
        }
        ShowKeys();
        button.Click += (_, _) => Capture(false);
        button.MouseRightButtonUp += (_, e) => { if (captureDone == null) Capture(true); e.Handled = true; };
        DockPanel.SetDock(button, Dock.Right); AutomationProperties.SetName(button, setting.Label);
        return button;
    }

    protected override void OnPreviewKeyDown(KeyEventArgs e)
    {
        if (captureDone is { } done)
        {
            var key = e.Key == Key.System ? e.SystemKey : e.Key;
            if (key == Key.Escape) done(null);
            else if (key == Key.Delete) done("");
            else if (NameOf(key) is { } name) done(name);
            e.Handled = true;
        }
        base.OnPreviewKeyDown(e);
    }
    protected override void OnPreviewMouseDown(MouseButtonEventArgs e)
    {
        if (captureDone is { } done)
        {
            done(e.ChangedButton switch { MouseButton.Left => "LeftMouseButton", MouseButton.Right => "RightMouseButton", MouseButton.Middle => "MiddleMouseButton", MouseButton.XButton1 => "ThumbMouseButton", _ => "ThumbMouseButton2" });
            e.Handled = true;
        }
        base.OnPreviewMouseDown(e);
    }
    protected override void OnPreviewMouseWheel(MouseWheelEventArgs e)
    {
        if (captureDone is { } done) { done(e.Delta > 0 ? "MouseScrollUp" : "MouseScrollDown"); e.Handled = true; }
        base.OnPreviewMouseWheel(e);
    }

    private FrameworkElement Home()
    {
        string problem = game.Files.Problem(folder);
        var stack = new StackPanel { Margin = new(36, 26, 36, 24), HorizontalAlignment = HorizontalAlignment.Center };
        foreach (var line in game.Logo) { var logo = Label(line, 62, heading: true); logo.Foreground = new SolidColorBrush(Color.FromRgb(0x50, 0x50, 0x54)); logo.TextWrapping = TextWrapping.NoWrap; logo.Margin = new(0, -10, 0, 0); stack.Children.Add(logo); }
        var tagline = Label(game.Tagline.ToUpperInvariant(), 21, heading: true); tagline.Margin = new(0, 8, 0, 36); stack.Children.Add(tagline);

        var status = new StackPanel();
        void Fact(string name, string value, string color = "Text")
        {
            var grid = new Grid { Height = 35 }; grid.ColumnDefinitions.Add(new() { Width = new(105) }); grid.ColumnDefinitions.Add(new());
            var text = Centered(Label(value, 14, color)); text.TextTrimming = TextTrimming.CharacterEllipsis; text.TextWrapping = TextWrapping.NoWrap; text.ToolTip = value; Grid.SetColumn(text, 1);
            grid.Children.Add(Centered(Label(name, 14, "Muted"))); grid.Children.Add(text);
            status.Children.Add(new Border { BorderBrush = (Brush)FindResource("Line"), BorderThickness = new(0, 0, 0, 1), Child = grid });
        }
        Fact("Game files", problem.Length == 0 ? "Found" : "Needs attention", problem.Length == 0 ? "Good" : "Warn");
        Fact("Renderer", game.Renderer);
        Fact("Graphics card", GraphicsCard());
        var play = new Button { Content = "PLAY", Style = (Style)FindResource("Play"), Height = 46, FontSize = 22, Margin = new(0, 24, 0, 0), IsEnabled = problem.Length == 0 };
        play.Click += PlayClick; AutomationProperties.SetName(play, "Play");
        FooterPlay.IsEnabled = play.IsEnabled;
        status.Children.Add(play);

        var files = new StackPanel();
        files.Children.Add(Label(game.Files.Label, 14, "Muted"));
        var path = new DockPanel { Margin = new(0, 8, 0, 0) };
        if (game.Files.PathFile.Length != 0)
        {
            var browse = new Button { Content = "Browse", Height = 38, Margin = new(8, 0, 0, 0) }; browse.Click += BrowseClick;
            DockPanel.SetDock(browse, Dock.Right); path.Children.Add(browse);
        }
        path.Children.Add(new Border { Height = 38, Background = (Brush)FindResource("Field"), BorderBrush = (Brush)FindResource(problem.Length == 0 ? "Good" : "Warn"), BorderThickness = new(3, 0, 0, 0), Padding = new(10, 0, 10, 0), ToolTip = folder.Length == 0 ? null : folder, Child = Trimmed(Centered(Label(folder.Length == 0 ? "(not chosen)" : folder, 13))) });
        files.Children.Add(path);
        var help = Label(problem.Length == 0 ? "" : problem + "\n" + game.Files.Help, 12, "Warn"); help.Margin = new(0, 10, 0, 0); files.Children.Add(help);

        var columns = new StackPanel { Orientation = Orientation.Horizontal };
        columns.Children.Add(new Border { Width = 360, Child = Section("GAME STATUS", status) });
        columns.Children.Add(new Border { Width = 360, Margin = new(ColumnGap, 0, 0, 0), Child = Section("GAME FILES", files) });
        stack.Children.Add(columns);

        var quickTitle = Label("QUICK SETTINGS", 16, heading: true); quickTitle.HorizontalAlignment = HorizontalAlignment.Center; quickTitle.Margin = new(0, 40, 0, 6); stack.Children.Add(quickTitle);
        var quick = new System.Windows.Controls.Primitives.UniformGrid { Columns = Math.Max(1, game.Quick.Length), Width = 760 };
        foreach (var setting in QuickSettings().Where(game.Shown)) quick.Children.Add(new Border { Margin = new(6, 0, 6, 0), Child = Row(setting, true) });
        stack.Children.Add(quick);
        return stack;
    }
    private static TextBlock Trimmed(TextBlock text) { text.TextWrapping = TextWrapping.NoWrap; text.TextTrimming = TextTrimming.CharacterEllipsis; return text; }

    private void BrowseClick(object sender, RoutedEventArgs e)
    {
        var dialog = new OpenFolderDialog { Title = game.Files.Label };
        if (folder.Length != 0 && Directory.Exists(folder)) dialog.InitialDirectory = folder;
        if (dialog.ShowDialog(this) != true) return;
        folder = dialog.FolderName;
        if (game.Files.Problem(folder).Length == 0)
            try { File.WriteAllText(game.InRoot(game.Files.PathFile), folder + Environment.NewLine); Say("Game folder saved."); }
            catch (Exception ex) when (ex is IOException or UnauthorizedAccessException) { Say("The folder could not be remembered: " + ex.Message, true); }
        Show(0, false);
    }

    private void Say(string text, bool problem = false)
    { status = text; Status.Text = text; Status.Foreground = (Brush)FindResource(problem ? "Warn" : "Muted"); }

    // ---- start -------------------------------------------------------------------------------

    private async void PlayClick(object sender, RoutedEventArgs e) => await Launch();

    private async Task Launch()
    {
        if (launching) return;
        var problem = game.Files.Problem(folder);
        if (problem.Length != 0) { tabs[0].IsChecked = true; Say(problem, true); return; }
        if (!TrySave()) return;
        launching = true;
        ShowArt(LoadingArt, "play"); Loading.Visibility = Visibility.Visible;
        LoadingText.Text = "The first start prepares the game files and can take a few minutes.";
        try
        {
            var start = new ProcessStartInfo(game.InRoot(game.Start)) { WorkingDirectory = game.Root, UseShellExecute = false };
            foreach (var argument in game.Arguments) start.ArgumentList.Add(argument);
            using var process = Process.Start(start) ?? throw new IOException("The game could not be started.");
            // The program may hand over to another one, so its window is looked for by name.
            while (!GameWindowOpen())
            {
                if (process.HasExited && !AnyRunning())
                {
                    await Task.Delay(1500);
                    if (!AnyRunning()) throw new IOException(process.ExitCode == 0 ? "The game closed again. See the logs folder." : $"The game closed while starting (code 0x{process.ExitCode:x}). See the logs folder.");
                }
                await Task.Delay(300);
            }
            await Task.Delay(400);
            Close();
        }
        catch (Exception ex) when (ex is IOException or Win32Exception or InvalidOperationException)
        {
            launching = false; Loading.Visibility = Visibility.Collapsed; Say(ex.Message, true);
        }
    }

    private bool AnyRunning() => game.Processes.Any(name => { var found = Process.GetProcessesByName(name); foreach (var p in found) p.Dispose(); return found.Length != 0; });
    private bool GameWindowOpen()
    {
        bool open = false;
        foreach (var name in game.Processes)
            foreach (var p in Process.GetProcessesByName(name)) using (p) try { open |= p.MainWindowHandle != IntPtr.Zero; } catch (InvalidOperationException) { }
        return open;
    }

#if DEBUG
    private void Picture(string path)
    {
        var picture = new RenderTargetBitmap((int)ActualWidth, (int)ActualHeight, 96, 96, PixelFormats.Pbgra32); picture.Render(this);
        var encoder = new PngBitmapEncoder(); encoder.Frames.Add(BitmapFrame.Create(picture));
        using var file = File.Create(path); encoder.Save(file);
    }
#endif

    // ---- links and window --------------------------------------------------------------------

    private async Task CheckForUpdate()
    {
        await Task.Run(updater.CleanUp);
        if (game.AllSettings.FirstOrDefault(s => s.Id == "updates") is { Selected: 0 }) return;
        if (await updater.Check() is not { } release || launching) return;
        update = release;
        UpdateButton.Content = "UPDATE TO " + release.Version; UpdateButton.Visibility = Visibility.Visible;
        Say($"Version {release.Version} is available. Click here to read what is new.");
        Status.Cursor = Cursors.Hand;
        Status.MouseLeftButtonUp += (_, _) => Open($"https://github.com/{game.Repository}/releases/latest");
    }

    private async void UpdateClick(object sender, RoutedEventArgs e)
    {
        if (launching || update == null) return;
        if (AnyRunning()) { Say("Close the game first.", true); return; }
        if (dirty && !TrySave()) return;
        launching = true;
        var title = LoadingTitle.Text;
        LoadingTitle.Text = "UPDATING TO " + update.Version; LoadingText.Text = "Downloading..."; LoadingBar.IsIndeterminate = false; LoadingBar.Value = 0;
        ShowArt(LoadingArt, "play"); Loading.Visibility = Visibility.Visible;
        try
        {
            var progress = new Progress<double>(p => { LoadingBar.Value = p; LoadingText.Text = p < 100 ? $"Downloading... {p:0} %" : "Installing..."; });
            await updater.Install(update, ((IProgress<double>)progress).Report, closing.Token);
            var start = new ProcessStartInfo(game.InRoot("Launcher.exe")) { WorkingDirectory = game.Root, UseShellExecute = false };
            foreach (var argument in Environment.GetCommandLineArgs().Skip(1)) start.ArgumentList.Add(argument);
            using var _ = Process.Start(start);
            Close();
        }
        catch (OperationCanceledException) { }  // the window was closed
        catch (Exception ex) when (ex is HttpRequestException or IOException or InvalidDataException or UnauthorizedAccessException or Win32Exception)
        {
            launching = false; Loading.Visibility = Visibility.Collapsed; LoadingTitle.Text = title; LoadingBar.IsIndeterminate = true;
            Say("The update did not work: " + ex.Message, true);
        }
    }

    private void Open(string url)
    {
        try { Process.Start(new ProcessStartInfo(url) { UseShellExecute = true }); }
        catch (Exception ex) when (ex is Win32Exception or InvalidOperationException) { Say("Your browser could not be opened: " + url, true); }
    }
    private void SupportClick(object sender, RoutedEventArgs e) => Open(game.Support);
    private void MinimizeClick(object sender, RoutedEventArgs e) => SystemCommands.MinimizeWindow(this);
    private void MaximizeClick(object sender, RoutedEventArgs e) { if (WindowState == WindowState.Maximized) SystemCommands.RestoreWindow(this); else SystemCommands.MaximizeWindow(this); }
    private void CloseClick(object sender, RoutedEventArgs e) => Close();

    private static string GraphicsCard()
    {
        var device = new DisplayDevice { Size = Marshal.SizeOf<DisplayDevice>() };
        for (uint i = 0; EnumDisplayDevices(null, i, ref device, 0); ++i) if ((device.State & 4) != 0) return device.Text;  // the primary display's card
        return "Unknown";
    }

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    private struct DisplayDevice
    {
        public int Size;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 32)] public string Name;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)] public string Text;
        public int State;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)] public string Id;
        [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 128)] public string Key;
    }
    [StructLayout(LayoutKind.Sequential)] private struct Area { public int Left, Top, Right, Bottom; }
    [StructLayout(LayoutKind.Sequential)] private struct Monitor { public int Size; public Area Whole, Work; public int Flags; }
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] private static extern bool EnumDisplayDevices(string? name, uint index, ref DisplayDevice device, uint flags);
    [DllImport("user32.dll")] private static extern IntPtr MonitorFromWindow(IntPtr window, uint flags);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] private static extern bool GetMonitorInfo(IntPtr monitor, ref Monitor info);
    [DllImport("dwmapi.dll")] private static extern int DwmSetWindowAttribute(IntPtr window, int attribute, ref int value, int size);

    // A television at 300% or a small handheld has less room than the window wants, and Play is at the bottom.
    private void FitScreen(Size screen)
    {
        double fit = Math.Min(screen.Width / MinWidth, screen.Height / MinHeight);
        if (fit < 1)
        {
            Frame.LayoutTransform = new ScaleTransform(fit, fit);
            MinWidth *= fit; MinHeight *= fit;
        }
        Width = Math.Min(Width, screen.Width); Height = Math.Min(Height, screen.Height);
    }

    // A window without a system frame covers the taskbar when it is maximized, unless it is told the work area.
    private IntPtr KeepTaskbarVisible(IntPtr window, int message, IntPtr wParam, IntPtr lParam, ref bool handled)
    {
        const int GetMinMaxInfo = 0x24;
        if (message != GetMinMaxInfo) return IntPtr.Zero;
        var info = new Monitor { Size = Marshal.SizeOf<Monitor>() };
        if (!GetMonitorInfo(MonitorFromWindow(window, 2), ref info)) return IntPtr.Zero;
        var dpi = VisualTreeHelper.GetDpi(this);
        int[] points = [0, 0, info.Work.Right - info.Work.Left, info.Work.Bottom - info.Work.Top, info.Work.Left - info.Whole.Left, info.Work.Top - info.Whole.Top, (int)(MinWidth * dpi.DpiScaleX), (int)(MinHeight * dpi.DpiScaleY)];
        Marshal.Copy(points, 0, lParam, points.Length); handled = true;
        return IntPtr.Zero;
    }
}
