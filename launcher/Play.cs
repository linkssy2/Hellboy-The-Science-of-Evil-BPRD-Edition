using System;
using System.Diagnostics;
using System.IO;
using System.Threading;
using System.Windows.Forms;

namespace HellboyLauncher
{
    internal static class PlayShortcut
    {
        [STAThread]
        static int Main(string[] args)
        {
            try
            {
                Process child;
                bool first;
                // Share the setup gate, releasing it before starting the setup UI.
                using (var gate = new Mutex(true, Runtime.Instance + "Launcher", out first))
                {
                    if (args.Length != 0) return RecompLauncher.Run(args, first);
                    if (!first) throw new InvalidOperationException("Use Play in the open launcher or close it first.");
                    child = Runtime.Launch(Runtime.SkipIntro(), allowSetup: true);
                }
                if (child == null)
                {
                    var launcher = Path.Combine(Runtime.Root, "Hellboy Launcher.exe");
                    child = Process.Start(new ProcessStartInfo(launcher) {
                        WorkingDirectory = Runtime.Root, UseShellExecute = false
                    });
                }
                using (child)
                {
                    child.WaitForExit();
                    return child.ExitCode;
                }
            }
            catch (Exception error)
            {
                if (args.Length != 0) { Console.Error.WriteLine(error.Message); return 1; }
                MessageBox.Show(error.Message, "Play Hellboy", MessageBoxButtons.OK, MessageBoxIcon.Warning);
                return 1;
            }
        }
    }
}
