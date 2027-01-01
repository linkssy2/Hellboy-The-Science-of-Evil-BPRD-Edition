using System;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Threading;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Controls.Primitives;
using System.Windows.Input;
using System.Windows.Markup;
using System.Windows.Media;
using System.Windows.Media.Animation;
using System.Windows.Threading;

[assembly: AssemblyTitle("Hellboy: The Science of Evil — B.P.R.D. Edition")]

namespace HellboyLauncher
{
    internal sealed partial class Launcher
    {
        internal readonly Window Window;
        internal T Find<T>(string id) where T : class { return (T)Window.FindName(id); }
        Button Button(string id) { return Find<Button>(id); }
        CheckBox Toggle(string id) { return Find<CheckBox>(id); }
        TextBlock Label(string id) { return Find<TextBlock>(id); }
        static readonly string Cache = Runtime.CacheDir;
        static readonly string Prefs = Path.Combine(Cache, "preferences.ini");
        readonly DispatcherTimer watch = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(950) };
        readonly DispatcherTimer input = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(16) };
        readonly Button[] choices;
        Button selected;
        Process child;
        bool running, restore, moving, busy, closed;
        string issue, verificationIssue, page = "Home", log;
        string returnTo = "Play";
        Point lastPointer;
        bool keyboard;
        static readonly string[] shortcuts = { "ViewLog", "Saves", "Logs", "Open" };

        [STAThread]
        static int Main(string[] args)
        {
            // Older installations may still have the 0.1 manager manifest cached.
            if (args.Length != 0)
            {
                try
                {
                    var start = new ProcessStartInfo(Path.Combine(Runtime.Root, "Play Hellboy.exe"),
                        String.Join(" ", args.Select(Runtime.Quote))) { WorkingDirectory = Runtime.Root, UseShellExecute = false };
                    using (var helper = Process.Start(start))
                    {
                        helper.WaitForExit();
                        return helper.ExitCode;
                    }
                }
                catch (Exception error) { Console.Error.WriteLine(error.Message); return 1; }
            }
            bool first;
            string instance = Runtime.Instance;
            using (var gate = new Mutex(true, instance + "Launcher", out first))
            using (var activate = new EventWaitHandle(false, EventResetMode.AutoReset, instance + "Raise"))
            {
                if (!first) { activate.Set(); return 0; }
                try
                {
                    var app = new Application();
                    var ui = new Launcher();
                    ui.watch.Tick += delegate {
                        if (!activate.WaitOne(0)) return;
                        ui.Window.WindowState = WindowState.Normal;
                        ui.Window.Activate();
                    };
                    return app.Run(ui.Window);
                }
                catch (Exception error)
                {
                    MessageBox.Show(error.GetBaseException().Message, "Hellboy: The Science of Evil — B.P.R.D. Edition", MessageBoxButton.OK, MessageBoxImage.Error);
                    return 1;
                }
            }
        }

        internal Launcher()
        {
            var assembly = Assembly.GetExecutingAssembly();
            using (var stream = assembly.GetManifestResourceStream("HellboyLauncher.MainWindow"))
                Window = (Window)XamlReader.Load(stream);
            LoadPointer();
            LoadTitle();
            var area = SystemParameters.WorkArea;
            double scale = Math.Min(1, Math.Min(area.Width / Window.Width, area.Height / Window.Height));
            Window.Width *= scale;
            Window.Height *= scale;

            choices = new[] { Button("Play"), Button("Files"), Button("Dlc"), Button("Settings") };
            foreach (var button in choices)
            {
                var target = button;
                button.GotKeyboardFocus += delegate { Select(target); };
            }
            Click("Min", () => Window.WindowState = WindowState.Minimized);
            Click("Quit", Window.Close);
            Find<Grid>("DragArea").MouseLeftButtonDown += delegate {
                if (Mouse.LeftButton == MouseButtonState.Pressed) Window.DragMove();
            };
            Click("Play", Play);
            Click("Files", () => ShowPage("GameFiles"));
            Click("Dlc", () => ShowPage("GameFiles",true));
            Click("Settings", () => ShowPage("Preferences"));
            Click("Back", () => ShowPage("Home"));
            Click("Open", () => Runtime.OpenFolder(Runtime.Root));
            Click("Logs", () => Runtime.OpenFolder(Runtime.LogsDir));
            Click("Saves", () => Runtime.OpenFolder(Runtime.SavesDir));
            Click("ViewLog", () => {
                if (!File.Exists(log)) throw new FileNotFoundException("No log was written for this session.");
                using (Process.Start(new ProcessStartInfo("notepad.exe", "\"" + log + "\"") { UseShellExecute = false })) { }
            });
            string previous = Path.Combine(Runtime.LogsDir, "hellboy.log");
            if (File.Exists(previous)) ShowLog(previous);
            BindSetup();
            if (File.Exists(Path.Combine(Runtime.PayloadDir,"release.json")))
            {
                bool managed = Environment.GetEnvironmentVariable("RECOMPLAUNCHER") == "1";
                Button("CheckUpdate").Visibility = Visibility.Visible;
                Button("CheckUpdate").IsEnabled = !managed;
                if (managed) Label("ReleaseInfo").Text = "RecompLauncher manages updates.";
                else Click("CheckUpdate", CheckUpdates);
            }
            LoadPreferences();
            foreach (string name in new[] { "Minimize", "Reduce", "Skip" })
                Toggle(name).Click += delegate { Motion(); Guard(SavePreferences); };
            Window.PreviewKeyDown += delegate(object sender, KeyEventArgs e) {
                if (Keyboard.Modifiers != ModifierKeys.None) return;
                if (e.IsRepeat && (!keyboard || e.Key == Key.Return)) { e.Handled = true; return; }
                keyboard = true;
                lastPointer = Mouse.GetPosition(Window);
                PadCursor(false);
                e.Handled = Navigate(e.Key);
            };
            Window.PreviewMouseMove += delegate(object sender, MouseEventArgs e) {
                Pointer(e.GetPosition(Window), false);
            };
            Window.PreviewMouseDown += delegate { Pointer(Mouse.GetPosition(Window), true); };
            Window.PreviewMouseWheel += delegate { Pointer(Mouse.GetPosition(Window), true); };
            Window.MouseRightButtonUp += delegate { if (!Window.ForceCursor) Navigate(Key.Escape); };
            input.Tick += delegate {
                Key key = Controller.Poll(Window.IsActive && Window.IsEnabled && Window.WindowState != WindowState.Minimized);
                Gamepad(key, Controller.Connected, Controller.Activity);
            };
            watch.Tick += delegate {
                Guard(CheckGame);
                Guard(CheckSources);
            };
            Window.Activated += delegate { lastPointer = Mouse.GetPosition(Window); Guard(Refresh); Motion(); };
            Window.Deactivated += delegate { Controller.Poll(false); PadCursor(false); keyboard = false; Motion(); };
            Window.StateChanged += delegate { Motion(); };
            Window.ContentRendered += delegate { if (page == "Home") selected.Focus(); };
            Window.Loaded += delegate {
                SystemParameters.StaticPropertyChanged += SystemChanged;
                watch.Start(); input.Start(); Motion();
            };
            Window.Closing += delegate(object sender, System.ComponentModel.CancelEventArgs e) {
                if (busy) { e.Cancel = true; if (!installingUpdate) CancelSetup(true); }
            };
            Window.Closed += delegate {
                closed = true;
                watch.Stop(); input.Stop();
                SystemParameters.StaticPropertyChanged -= SystemChanged;
                if (child != null) child.Dispose();
            };
            Refresh();
            Select(running ? Button("Files") : Button("Play"));
        }

        void LoadPointer()
        {
            Cursor hand;
            try
            {
                using (var stream = File.OpenRead(Path.Combine(Runtime.PayloadDir, "RightHand.cur")))
                    hand = new Cursor(stream, true);
            }
            catch (Exception error)
            {
                Trace.TraceWarning("Using system cursors. {0}", error.Message);
                return;
            }
            // Buttons have already handled this event. Keep forced hiding and special cursors intact.
            Window.AddHandler(Mouse.QueryCursorEvent, new QueryCursorEventHandler(delegate(object sender, QueryCursorEventArgs e) {
                if (Window.ForceCursor || SystemParameters.HighContrast || Mouse.OverrideCursor != null) return;
                if (e.Cursor != null && e.Cursor != Cursors.Arrow && e.Cursor != Cursors.Hand) return;
                e.Cursor = hand;
                e.Handled = true;
            }), true);
            Window.Closed += delegate { hand.Dispose(); };
        }

        void PadCursor(bool hide)
        {
            if (Window.ForceCursor == hide) return;
            // Scope cursor suppression to this window, including controls with hand cursors.
            Window.Cursor = hide ? Cursors.None : null;
            Window.ForceCursor = hide;
            Mouse.UpdateCursor();
        }

        internal void Pointer(Point position, bool pressed)
        {
            // Layout and page switches can put a button under a stationary mouse.
            if (!Window.IsActive || (!pressed && position == lastPointer)) return;
            lastPointer = position;
            keyboard = false;
            PadCursor(false);
            if (page != "Home" || Window.IsMouseCaptureWithin) return;
            foreach (var target in choices)
                if (target.IsEnabled && target.IsMouseOver && !target.IsFocused) target.Focus();
        }

        internal void Gamepad(Key key, bool connected, bool activity = false)
        {
            if (!connected) { PadCursor(false); return; }
            if (key == Key.None && !activity) return;
            keyboard = false;
            lastPointer = Mouse.GetPosition(Window);
            if (Window.IsMouseCaptureWithin) Mouse.Capture(null);
            PadCursor(true);
            if (key != Key.None) Navigate(key);
        }

        void SystemChanged(object sender, System.ComponentModel.PropertyChangedEventArgs e)
        {
            if (e.PropertyName == "HighContrast" && Window.IsMouseOver) Mouse.UpdateCursor();
            if (e.PropertyName == "HighContrast" || e.PropertyName == "ClientAreaAnimation") Motion();
        }

        void Click(string name, Action action) { Button(name).Click += delegate { Guard(action); }; }

        void Guard(Action action)
        {
            try { action(); }
            catch (Exception error)
            {
                MessageBox.Show(Window, error.GetBaseException().Message, Window.Title, MessageBoxButton.OK, MessageBoxImage.Warning);
            }
        }

        bool installingUpdate;
        string updateTag;

        async Task<string> RunUpdateHelper(string script, string arguments)
        {
            using (var process = Process.Start(Runtime.PythonCommand(script, arguments)))
            {
                var errors = process.StandardError.ReadToEndAsync();
                string result = null, line;
                while ((line = await process.StandardOutput.ReadLineAsync()) != null)
                {
                    var parts = line.Split(new[] { ' ' }, 3);
                    int percent;
                    if (parts.Length == 3 && parts[0] == "PROGRESS" &&
                        Int32.TryParse(parts[1], out percent) && percent >= 0 && percent <= 100)
                    {
                        Label("ReleaseInfo").Text = percent + "%   /   " + parts[2];
                    }
                    else if (line.Length > 0) result = result == null ? line : result + "\n" + line;
                }
                string error = (await errors).Trim();
                await Task.Run(() => process.WaitForExit());
                if (process.ExitCode != 0)
                    throw new InvalidOperationException(error.Length > 0 ? error :
                        installingUpdate ? "Installation failed. Check for updates again." : result ?? "Unable to check for updates.");
                return result ?? "";
            }
        }

        async void CheckUpdates()
        {
            var button = Button("CheckUpdate");
            if (!button.IsEnabled || busy) return;
            var info = Label("ReleaseInfo");
            info.Foreground = (Brush)Window.Resources["Muted"];
            bool restart = false;
            button.IsEnabled = false;
            try
            {
                if (running || Runtime.IsRunning())
                    throw new InvalidOperationException("Close Hellboy before updating.");
                if (updateTag == null)
                {
                    info.Text = "Checking for updates…";
                    string result = await RunUpdateHelper("check_updates.py", "");
                    if (closed) return;
                    if (!result.StartsWith("update|", StringComparison.Ordinal))
                    {
                        info.Text = result.Length > 0 ? result : "Unable to check for updates.";
                        return;
                    }
                    string[] fields = result.Substring(7).Split('|');
                    string tag = fields[0];
                    if (!System.Text.RegularExpressions.Regex.IsMatch(tag,
                        @"\Av?(?:0|[1-9][0-9]{0,5})(?:\.(?:0|[1-9][0-9]{0,5})){1,2}\z"))
                        throw new InvalidDataException("Invalid update version. Check again.");
                    updateTag = tag;
                    info.Text = (fields.Length > 1 ? fields[1] + " " : "") + "An update is available. Installing it will restart the launcher.";
                    return;
                }

                // Only a second click on the versioned install button authorizes replacement.
                string version = updateTag;
                updateTag = null;
                busy = installingUpdate = true;
                Window.IsEnabled = false;
                button.Content = "Installing " + version;
                info.Text = "Checking installed files…";
                string reply;
                using (var current = Process.GetCurrentProcess())
                    reply = await RunUpdateHelper("install_update.py", "--install " + version + " --wait-pid " + current.Id);
                if (reply != "restart") throw new InvalidDataException("The updater did not confirm the restart. Check again.");
                restart = true;
            }
            catch (Exception error)
            {
                info.Foreground = Brushes.Orange;
                info.Text = error.GetBaseException().Message;
            }
            finally
            {
                if (installingUpdate)
                {
                    busy = installingUpdate = false;
                    Window.IsEnabled = true;
                    if (!restart) Guard(Refresh);
                }
                button.Content = updateTag == null ? "Check for updates" : "Install " + updateTag + " and restart";
                button.IsEnabled = true;
                if (!closed && !restart && page == "Preferences" && Window.IsActive) button.Focus();
            }
            if (restart) Window.Close();
        }

        void LoadPreferences()
        {
            Toggle("Minimize").IsChecked = true;
            if (!File.Exists(Prefs)) return;
            try
            {
                string[] rows = File.ReadAllLines(Prefs);
                Toggle("Minimize").IsChecked = !rows.Contains("minimize_on_play=0");
                Toggle("Reduce").IsChecked = rows.Contains("reduce_motion=1");
                Toggle("Skip").IsChecked = rows.Contains("skip_intro=1");
            }
            catch (IOException) { }
            catch (UnauthorizedAccessException) { }
        }

        void SavePreferences()
        {
            Directory.CreateDirectory(Cache);
            File.WriteAllLines(Prefs, new[] {
                "minimize_on_play=" + (Toggle("Minimize").IsChecked == true ? "1" : "0"),
                "reduce_motion=" + (Toggle("Reduce").IsChecked == true ? "1" : "0"),
                "skip_intro=" + (Toggle("Skip").IsChecked == true ? "1" : "0")
            });
        }

        void Select(Button button)
        {
            if (selected == button) return;
            selected = button;
            foreach (var item in choices)
            {
                item.IsDefault = item == button;
                item.ApplyTemplate();
                var face = item.Template.FindName("Face", item) as Grid;
                if (face == null) continue;
                face.BeginAnimation(FrameworkElement.MarginProperty, null);
                if (!moving || item != button) continue;
                face.BeginAnimation(FrameworkElement.MarginProperty,
                    new ThicknessAnimation(new Thickness(22,4,22,4), new Thickness(0,3,0,3), TimeSpan.FromMilliseconds(145)) {
                        EasingFunction = new QuadraticEase { EasingMode = EasingMode.EaseOut },
                        FillBehavior = FillBehavior.Stop
                    });
            }
        }

        internal void ShowPage(string next, bool dlc = false)
        {
            if (busy) return;
            if (page == "Home" && next != "Home") returnTo = selected.Name;
            page = next;
            bool home = page == "Home";
            Find<Canvas>("Home").Visibility = home ? Visibility.Visible : Visibility.Collapsed;
            Find<Grid>("Detail").Visibility = home ? Visibility.Collapsed : Visibility.Visible;
            foreach (var id in new[] { "GameFiles", "Preferences" })
                Find<FrameworkElement>(id).Visibility = id == page ? Visibility.Visible : Visibility.Collapsed;
            Label("Heading").Visibility = page == "GameFiles" ? Visibility.Collapsed : Visibility.Visible;
            Find<StackPanel>("Tabs").Visibility = page == "GameFiles" ? Visibility.Visible : Visibility.Collapsed;
            Find<Border>("Panel").Height = page == "GameFiles" ? (dlc ? 500 : 415) : 594;
            if (page == "GameFiles")
            {
                dlcTab = dlc;
                Refresh();
                EnterFiles();
            }
            if (home) Status();
            Motion();
            var target = Find<Control>(home ? returnTo : page == "GameFiles" ? (busy ? "Cancel" : dlc ? "Assets" : "Verify") : "Reduce");
            if (home && !target.IsEnabled) target = Button("Files");
            if (page == "GameFiles" && !target.IsEnabled && Button("Prepare").IsEnabled) target = Button("Prepare");
            if (!target.IsEnabled || !target.IsVisible) target = Button("Back");
            target.Focus();
        }

        bool Navigate(Key key)
        {
            if (key == Key.Escape || key == Key.Back)
            {
                if (busy && !installingUpdate) CancelSetup(false);
                else if (page != "Home") ShowPage("Home");
                return true;
            }
            Control current = Keyboard.FocusedElement as Control;
            if (key == Key.Return)
            {
                var toggle = current as CheckBox;
                if (toggle != null && toggle.IsEnabled && toggle.IsVisible)
                {
                    toggle.IsChecked = toggle.IsChecked != true;
                    toggle.RaiseEvent(new RoutedEventArgs(ButtonBase.ClickEvent));
                    return true;
                }
                var button = current as Button;
                if (button != null && button.IsEnabled && button.IsVisible)
                    button.RaiseEvent(new RoutedEventArgs(ButtonBase.ClickEvent));
                return true;
            }
            if (key != Key.Up && key != Key.Left && key != Key.Down && key != Key.Right) return false;
            string[] items = page == "Home" ? new[] { "Play", "Files", "Dlc", "Settings" } :
                page == "GameFiles" ? new[] { "DiscTab", "DlcTab", "Iso", "Folder", "ArmyPick", "ArmyAction", "GasPick", "GasAction", "Reset", "Scan", "Assets", "Verify", "Shaders", "Repair", "Prepare", "Cancel", "Back" } :
                new[] { "Reduce", "Minimize", "Skip", "Diagnostics", "CheckUpdate", "Back" };
            var targets = items.Concat(shortcuts).Select(id => Find<Control>(id)).Where(b => b.IsEnabled && b.IsVisible).ToList();
            if (targets.Count == 0) return true;
            int i = targets.IndexOf(current);
            int delta = key == Key.Left || key == Key.Up ? -1 : 1;
            targets[i < 0 ? 0 : (i + delta + targets.Count) % targets.Count].Focus();
            return true;
        }

        void Refresh()
        {
            CheckGame();
            if (!busy && !running) issue = Runtime.Readiness() ?? verificationIssue;
            Status();
        }

        void CheckGame()
        {
            bool bringBack = false;
            int exit = 0;
            if (child != null && child.HasExited)
            {
                exit = child.ExitCode;
                child.Dispose();
                child = null;
                bringBack = restore && Window.WindowState == WindowState.Minimized;
                restore = false;
                issue = Runtime.Readiness() ?? verificationIssue;
            }
            bool now = child != null || Runtime.IsRunning();
            if (now != running)
            {
                running = now;
                Status();
                // Restoring can synchronously activate the window and re-enter Refresh.
                if (bringBack) Window.WindowState = WindowState.Normal;
                Motion();
                if (now && page == "Home") Select(Button("Files"));
                if (!now)
                {
                    if (page == "Home") Button("Play").Focus();
                    else if (page == "GameFiles" && !busy) EnterFiles();
                }
            }
            if (exit != 0)
            {
                ShowLog(Path.Combine(Runtime.LogsDir, "hellboy.log"));
                MessageBox.Show(Window, "Hellboy exited with code " + exit + ". Check the game log for details.", Window.Title);
            }
        }

        void ShowLog(string path)
        {
            log = path;
            Button("ViewLog").Visibility = Visibility.Visible;
        }

        static string ContentStatus()
        {
            bool army = Runtime.InstalledPack(0);
            bool gas = Runtime.InstalledPack(1);
            if (army && gas) return "Disposable Army   +   Out of Gas";
            return army ? "Disposable Army" : gas ? "Out of Gas" : "Base game";
        }

        void Status()
        {
            Button("Play").Content = running ? "PLAYING" : issue != null ? "INSTALL" : "PLAY";
            Button("Play").IsEnabled = !running && !busy;
            Label("State").Text = busy ? "Working" : running ? "Playing" : issue != null ? "Setup required" : "Ready to play";
            Label("StateInfo").Text = issue != null ? "Check game files" : ContentStatus();
            Find<System.Windows.Shapes.Ellipse>("Light").Fill =
                busy || issue != null ? Brushes.Orange : running ? Brushes.DeepSkyBlue : Brushes.LightGreen;
            FileStatus();
        }

        void Play()
        {
            CheckGame();
            if (issue != null) Refresh();
            if (issue != null) {
                ShowPage("GameFiles");
                return;
            }
            if (busy || running) return;
            bool details = Toggle("Diagnostics").IsChecked == true;
            child = Runtime.Launch(Toggle("Skip").IsChecked == true, details);
            if (details)
            {
                Toggle("Diagnostics").IsChecked = false;
                ShowLog(Path.Combine(Runtime.LogsDir, "hellboy.log"));
            }
            restore = Toggle("Minimize").IsChecked == true;
            if (restore) Window.WindowState = WindowState.Minimized;
            CheckGame();
        }
    }
}
