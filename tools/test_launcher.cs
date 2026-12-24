using System;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Controls.Primitives;
using System.Windows.Input;
using System.Windows.Media;
using System.Windows.Media.Imaging;

namespace HellboyLauncher
{
    internal static class LauncherTests
    {
        static Launcher ui;
        static string evidence;
        static void Require(bool ok, string detail)
        {
            if (!ok) throw new Exception(detail);
            Console.WriteLine("PASS " + detail);
        }
        static T Find<T>(string id) where T : class { return ui.Find<T>(id); }
        static string Text(string id) { return Find<TextBlock>(id).Text; }
        static bool Visible(string id) { return Find<Control>(id).IsVisible && Find<Control>(id).IsEnabled; }
        static Cursor QueryPointer(UIElement element, Cursor fallback)
        {
            var query = new QueryCursorEventArgs(Mouse.PrimaryDevice, 0) { RoutedEvent = Mouse.QueryCursorEvent, Cursor = fallback };
            element.RaiseEvent(query);
            return query.Cursor;
        }
        static void CheckPadActivity()
        {
            var nav = new Controller.Navigation();
            Require(nav.Input(0x4000, 0, 0, 16000, 0, 45, 60) == Key.None && !nav.Activity, "held input ignored on connect");
            nav.Input(0, 0, 0);
            Require(nav.Input(0, 9000, -12000, 12000, 0, 30, 30) == Key.None && !nav.Activity, "stick and trigger dead zones");
            Require(nav.Input(0, 0, 0, -15000) == Key.None && nav.Activity, "right stick without navigation");
            ui.Gamepad(Key.None, true, nav.Activity);
            Require(ui.Window.ForceCursor && QueryPointer(Find<Button>("Play"), Cursors.Hand) == Cursors.None, "activity hides pointer");
            ui.Gamepad(Key.None, false);
            Require(!ui.Window.ForceCursor, "disconnect restores pointer");
            Require(nav.Input(0, 0, 0, -11900) == Key.None && !nav.Activity &&
                    nav.Input(0, 0, 0, -13000) == Key.None && !nav.Activity, "held stick stays quiet");
            Require(nav.Input(0, 0, 15000) == Key.None && nav.Activity &&
                    nav.Input(0, 0, 0, leftTrigger: 45) == Key.None && nav.Activity &&
                    nav.Input(0, 0, 0, rightTrigger: 45) == Key.None && nav.Activity &&
                    nav.Input(0x4000, 0, 0) == Key.None && nav.Activity, "light left tilt, triggers and X without navigation");
        }
        static void Press(string id)
        {
            if (!Visible(id)) throw new Exception("Unavailable " + id + " " + Text("ProgressText"));
            Find<Control>(id).RaiseEvent(new RoutedEventArgs(ButtonBase.ClickEvent));
        }
        static void Snap(string name)
        {
            ui.Window.UpdateLayout();
            var image = new RenderTargetBitmap(1280,760,96,96,PixelFormats.Pbgra32);
            image.Render((Grid)((Viewbox)ui.Window.Content).Child);
            var encoder = new PngBitmapEncoder();
            encoder.Frames.Add(BitmapFrame.Create(image));
            using (var f = File.Create(Path.Combine(evidence, name + ".png"))) encoder.Save(f);
        }
        static async Task Wait(Func<bool> done, int seconds)
        {
            var watch = Stopwatch.StartNew();
            string last = null;
            while (!done())
            {
                if (watch.Elapsed.TotalSeconds > seconds) throw new Exception("Timeout. " + Text("ProgressText"));
                if (Text("ProgressText") != last) Console.WriteLine(last=Text("ProgressText"));
                await Task.Delay(150);
            }
            Console.WriteLine(Text("ProgressText"));
        }
        static async Task Test(string mode)
        {
            await Task.Delay(460);
            Snap(mode + "-home");
            if (mode == "preview") {
                ui.ShowPage("Preferences"); Snap("settings");
                ui.ShowPage("GameFiles"); Snap("files");
                if (Visible("DlcTab"))
                {
                    Press("DlcTab");
                    await Wait(() => !Find<Button>("Cancel").IsVisible,120);
                    Snap("dlc");
                }
                return;
            }
            if (!File.Exists(Path.Combine(Runtime.Root, ".launcher-test-only")))
                throw new Exception("Use an isolated test installation.");
            if (mode == "play") {
                Require(Runtime.Readiness() == null, "ready");
                Require(Find<CheckBox>("Skip").IsChecked == true, "loaded skip intro");
                ui.ShowPage("Preferences");
                Find<CheckBox>("Diagnostics").IsChecked = true;
                ui.ShowPage("Home");
                Press("Play");
                Require(ui.Window.WindowState == WindowState.Minimized && Runtime.IsRunning(),"minimized and running");
                Require(Find<CheckBox>("Diagnostics").IsChecked == false && Visible("ViewLog"), "one-use diagnostics");
                try { Runtime.Launch(); throw new Exception("duplicate game"); }
                catch (InvalidOperationException) { Console.WriteLine("PASS blocked second game"); }
                await Wait(() => !Runtime.IsRunning() && ui.Window.WindowState == WindowState.Normal && Text("State") != "Playing",180);
                Require(Text("State") == "Ready to play","restored after exit " + Text("State") + " " + Runtime.Readiness());
                return;
            }
            if (mode == "install") {
                Require(!File.Exists(Path.Combine(Runtime.AssetsDir,"default.xex")), "initially empty");
                Press("Play");
                Require(!Visible("Prepare"), "no install during detection");
                Snap("checking");
                await Wait(() => !Find<Button>("Cancel").IsVisible,150);
                Snap("confirmed");
                Require(Visible("Prepare") && Text("InstallStatus") == "Ready to install", "confirmation after verification");
                Require(!File.Exists(Path.Combine(Runtime.AssetsDir,"default.xex")), "detection read only");
                Press("Prepare");
                await Wait(() => !Find<Button>("Cancel").IsVisible,300);
                Snap("installed");
                Require(Runtime.Readiness() == null, "setup ready " + Runtime.Readiness());
                Require(!Runtime.InstalledPack(0) && !Runtime.InstalledPack(1), "base install ignores both DLC archives");
                Press("Verify");
                await Wait(() => !Find<Button>("Cancel").IsVisible,150);
                Require(Text("ProgressText").Contains("All base game files verified"), "full verification");
                Press("DlcTab");
                await Wait(() => !Find<Button>("Cancel").IsVisible,30);
                Snap("dlc-ready");
                Require(Visible("ArmyAction") && Visible("GasAction"),"separate DLC choices");
                string marker = Path.Combine(Runtime.AssetsDir,".hellboy-ready.json");
                DateTime saved = File.GetLastWriteTimeUtc(marker);
                Press("GasAction");
                await Wait(() => !Find<Button>("Cancel").IsVisible,30);
                Require(!Runtime.InstalledPack(0) && Runtime.InstalledPack(1), "Out of Gas alone");
                Snap("dlc-one");
                Press("ArmyAction");
                await Wait(() => !Find<Button>("Cancel").IsVisible,30);
                Require(Runtime.InstalledPack(0) && Runtime.InstalledPack(1), "both installed");
                Require(saved == File.GetLastWriteTimeUtc(marker) && Runtime.Readiness() == null,"base receipt unmodified");
                Press("ArmyAction");
                await Wait(() => !Find<Button>("Cancel").IsVisible,30);
                Require(Text("ProgressText").Contains("Disposable Army verified"),"DLC verification");
                Press("DiscTab"); Press("Back"); Snap("after-dlc");
            }
            else if (mode == "navigate") {
                Require(Find<Image>("Cathedral").Source != null, "external Cathedral background loaded");
                CheckPadActivity();
                var pointer = QueryPointer(Find<Button>("Play"), Cursors.Hand);
                Require(SystemParameters.HighContrast ? pointer == Cursors.Hand :
                    pointer != Cursors.Hand && pointer != Cursors.Arrow && pointer != Cursors.None &&
                    pointer == QueryPointer(Find<Canvas>("Home"), Cursors.Arrow), "launcher pointer on controls and background");
                Require(QueryPointer(ui.Window, Cursors.SizeWE) == Cursors.SizeWE, "special cursors unchanged");
                var nav = new Controller.Navigation();
                Require(nav.Input(4096,0,0) == Key.None && nav.Input(0,0,0) == Key.None && nav.Input(0,0,-21000) == Key.Down &&
                    nav.Input(4096,0,0) == Key.Return && nav.Input(8192,0,0) == Key.Escape, "controller neutral, stick, A, B");
                ui.Window.Activate(); Find<Button>("Play").Focus();
                ui.Gamepad(Key.Down,true);
                Require(Find<Button>("Files").IsFocused && ui.Window.ForceCursor, "controller focus");
                Require(QueryPointer(Find<Button>("Files"), Cursors.Hand) == Cursors.None, "controller hides pointer");
                ui.Gamepad(Key.Return,true);
                await Wait(() => !Find<Button>("Cancel").IsVisible, 30);
                Require(Visible("Scan"), "open files");
                ui.Gamepad(Key.Escape,true); ui.Gamepad(Key.Down,true); ui.Gamepad(Key.Down,true); ui.Gamepad(Key.Return,true);
                Require(Visible("Reduce"), "back and open settings");
                var reduce = Find<CheckBox>("Reduce");
                bool? previous = reduce.IsChecked;
                ui.Gamepad(Key.Return,true);
                Require(reduce.IsChecked != previous && File.Exists(Path.Combine(Runtime.CacheDir,"preferences.ini")), "toggle persisted");
                ui.Gamepad(Key.Escape,true);
                Require(Find<Canvas>("Ash").Children.Cast<UIElement>().All(e => !e.HasAnimatedProperties),"static artwork");
                ui.Gamepad(Key.Return,true); ui.Gamepad(Key.Return,true);
                ui.Gamepad(Key.Escape,true);
                ui.Pointer(new Point(80,80),true);
                Require(!ui.Window.ForceCursor, "mouse returns");
                Require(QueryPointer(Find<Button>("Play"), Cursors.Hand) == pointer, "launcher pointer restored");
                await Task.Delay(1300);
                Console.WriteLine("Animated = " + Find<Canvas>("Ash").Children.Cast<UIElement>().First().HasAnimatedProperties);
                Snap("animated");
            }
            else throw new Exception("Invalid mode.");
        }

        [STAThread]
        static int Main(string[] args)
        {
            try
            {
                evidence = Path.GetFullPath(args[1]);
                var app = new Application();
                ui = new Launcher();
                ui.Window.ContentRendered += async delegate {
                    try { await Test(args[0]); app.Shutdown(0); }
                    catch (Exception e) { Console.Error.WriteLine(e); app.Shutdown(1); }
                };
                return app.Run(ui.Window);
            }
            catch (Exception e) { Console.Error.WriteLine(e); return 1; }
        }
    }
}
