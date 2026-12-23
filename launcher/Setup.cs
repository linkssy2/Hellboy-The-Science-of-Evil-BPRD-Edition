using Microsoft.Win32;
using System;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Text;
using System.Threading.Tasks;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Interop;

namespace HellboyLauncher
{
    internal sealed partial class Launcher
    {
        static readonly string[] roles = { "game", "army", "gas" };
        static readonly string[] fields = { "Disc", "Army", "Gas" };
        readonly string[] sources = new string[3], verified = new string[3];
        string stamp, cancelFile;
        bool closePending, dlcTab;
        string ScanAction { get { return dlcTab ? "detect-dlc" : "detect-game"; } }
        static string Installed(int index) { return Path.Combine(Runtime.AssetsDir, Runtime.Packs[index-1]); }
        bool Fresh { get { return !File.Exists(Path.Combine(Runtime.AssetsDir, ".hellboy-ready.json")); } }
        sealed class Owner : System.Windows.Forms.IWin32Window { public IntPtr Handle { get; set; } }

        void BindSetup()
        {
            Click("DiscTab", () => ShowPage("GameFiles"));
            Click("DlcTab", () => ShowPage("GameFiles",true));
            Click("Assets", () => {
                Directory.CreateDirectory(Runtime.AssetsDir);
                Runtime.OpenFolder(Runtime.AssetsDir);
            });
            Click("Iso", () => Pick(0));
            Click("Folder", () => {
                using (var dialog = new System.Windows.Forms.FolderBrowserDialog {
                    Description = "Choose the extracted Hellboy folder containing default.xex.", ShowNewFolderButton = false })
                {
                    var owner = new Owner { Handle = new WindowInteropHelper(Window).Handle };
                    if (dialog.ShowDialog(owner) != System.Windows.Forms.DialogResult.OK) return;
                    sources[0] = dialog.SelectedPath;
                    RunSetup(ScanAction);
                }
            });
            for (int i = 1; i <= 2; ++i)
            {
                int n = i;
                Click(fields[i]+"Pick", () => Pick(n));
                Click(fields[i]+"Action", () => {
                    if (verified[n] == null) return;
                    if (String.Equals(verified[n],Installed(n),StringComparison.OrdinalIgnoreCase))
                        RunSetup("verify-dlc", n);
                    else if (!File.Exists(Installed(n))) RunSetup("install-dlc", n);
                    else if (MessageBox.Show(Window,"Back up the current package and repair this DLC from the selected file?",
                        "Repair DLC", MessageBoxButton.YesNo, MessageBoxImage.Question, MessageBoxResult.No) == MessageBoxResult.Yes)
                        RunSetup("repair-dlc", n);
                });
            }
            Click("Reset", () => { Array.Clear(sources,0,3); RunSetup(ScanAction); });
            Click("Scan", () => RunSetup(ScanAction));
            Click("Verify", () => RunSetup("verify"));
            Click("Shaders", () => RunSetup("shaders"));
            Click("Prepare", () => RunSetup("prepare"));
            Click("Repair", () => {
                if (MessageBox.Show(Window, "Back up mismatched game files and replace them from the verified sources? Saves and settings are kept.",
                    "Repair Hellboy", MessageBoxButton.YesNo, MessageBoxImage.Question, MessageBoxResult.No) == MessageBoxResult.Yes)
                    RunSetup("repair");
            });
            Click("Cancel", () => CancelSetup(false));
        }

        void Pick(int index)
        {
            var dialog = new OpenFileDialog {
                Title = index == 0 ? "Choose the Hellboy disc" : index == 1 ? "Choose Disposable Army" : "Choose Out of Gas",
                Filter = index == 0 ? "Xbox 360 disc (*.iso)|*.iso|All files|*.*" : "DLC archive (*.zip)|*.zip|All files|*.*"
            };
            if (dialog.ShowDialog(Window) != true) return;
            sources[index] = dialog.FileName;
            RunSetup(ScanAction);
        }

        void ShowSource(int i, string source, string status)
        {
            var label = Label(fields[i]);
            label.Text = status;
            label.ToolTip = String.IsNullOrEmpty(source) || source == "skip" ? status : source + "\n" + status;
        }

        void EnterFiles()
        {
            stamp = null;
            Array.Clear(verified,0,3);
            Array.Clear(sources,0,3);
            Button("DiscTab").IsDefault = !dlcTab;
            Button("DlcTab").IsDefault = dlcTab;
            Find<StackPanel>("BaseSource").Visibility = dlcTab ? Visibility.Collapsed : Visibility.Visible;
            Find<StackPanel>("DlcSources").Visibility = dlcTab ? Visibility.Visible : Visibility.Collapsed;
            ShowSource(0, Runtime.AssetsDir, Runtime.Present(Runtime.AssetsDir,"default.xex") ? "Installed disc" : "Auto-detect ISO or folder");
            for (int i = 1; i <= 2; ++i)
                ShowSource(i,Installed(i),File.Exists(Installed(i)) ? "Installed" : "Optional DLC not installed");
            Message(0, dlcTab ? "Each pack installs separately. The base game works without DLC." :
                issue ?? "Select Refresh to find another disc, or Verify files to check installed content.");
            FileStatus();
            if ((dlcTab || issue != null) && !running) RunSetup(ScanAction);
        }

        void FileStatus()
        {
            if (page != "GameFiles") return;
            bool ready = verified[0] != null, canEdit = !busy && !running;
            bool disc = Runtime.Present(Runtime.AssetsDir,"default.xex");
            if (!busy)
            {
                Label("InstallStatus").Text = running ? "Close Hellboy before changing files" :
                    dlcTab ? "Optional prototype chapters" :
                    ready ? "Ready to install" : issue == null ? "Hellboy is installed" : "Check your game files";
                Label("Hint").Text = dlcTab ? "Put either ZIP or raw LIVE package in the assets folder, or choose a file below." :
                    ready ? "Install prepares the game and shaders. Add optional chapters later in DLC." :
                    "Place your ISO in the assets folder, or choose an ISO or extracted disc below.";
                if (ready && !running)
                {
                    Label("State").Text = "Ready to install";
                    Label("StateInfo").Text = "Game disc verified";
                }
            }
            foreach (string name in new[] {"DiscTab","DlcTab","Iso","Folder","ArmyPick","GasPick","ArmyAction","GasAction","Reset","Scan","Verify","Shaders","Prepare","Repair"})
                Button(name).IsEnabled = canEdit;
            Button("Back").IsEnabled = !busy;
            Button("Cancel").Visibility = busy ? Visibility.Visible : Visibility.Collapsed;
            Button("Assets").Visibility = dlcTab && !busy ? Visibility.Visible : Visibility.Collapsed;
            Button("Verify").Visibility = Button("Shaders").Visibility = !dlcTab && disc && !busy ? Visibility.Visible : Visibility.Collapsed;
            Button("Repair").Visibility = !dlcTab && !busy && ready && disc ? Visibility.Visible : Visibility.Collapsed;
            Button("Prepare").Visibility = !dlcTab && !busy && (ready || (!Fresh && stamp == null && issue == null)) ? Visibility.Visible : Visibility.Collapsed;
            Button("Prepare").Content = ready ? "Install" : "Prepare game";
            for (int i = 1; i <= 2; ++i)
            {
                var button = Button(fields[i]+"Action");
                button.Visibility = verified[i] != null && !busy ? Visibility.Visible : Visibility.Collapsed;
                button.Content = String.Equals(verified[i],Installed(i),StringComparison.OrdinalIgnoreCase) ? "Verify" :
                    File.Exists(Installed(i)) ? "Repair" : "Install";
                System.Windows.Automation.AutomationProperties.SetName(button, button.Content + (i == 1 ? " Disposable Army" : " Out of Gas"));
            }
        }

        // Invalidate a detected choice if files are replaced, removed or added
        // before confirmation. The backend re-hashes sources before publication.
        string SourceStamp()
        {
            var paths = new System.Collections.Generic.SortedSet<string>(StringComparer.OrdinalIgnoreCase);
            foreach (string dir in new[] {Runtime.Root, Runtime.AssetsDir}.Concat(sources))
            {
                if (dir == null || dir == "skip") continue;
                if (File.Exists(dir)) paths.Add(dir);
                else if (Directory.Exists(dir))
                {
                    foreach (string f in Directory.EnumerateFiles(dir)) paths.Add(f);
                    foreach (string d in Directory.EnumerateDirectories(dir))
                        if (File.Exists(Path.Combine(d,"default.xex")))
                            foreach (string f in Directory.EnumerateFiles(d)) paths.Add(f);
                }
            }
            foreach (var file in Runtime.Packs) paths.Add(Path.Combine(Runtime.AssetsDir, file));
            var result = new StringBuilder();
            foreach (string path in paths)
            {
                var file = new FileInfo(path);
                if (file.Exists) result.Append('|').Append(path).Append('|').Append(file.Length).Append('|').Append(file.LastWriteTimeUtc.Ticks);
            }
            return result.ToString();
        }

        void CheckSources()
        {
            if (page == "GameFiles" && !busy && !running && stamp != null && stamp != SourceStamp())
                RunSetup(ScanAction);
        }

        void Message(int percent, string text)
        {
            Find<ProgressBar>("Progress").Value = percent;
            Label("ProgressText").Text = text;
            Label("ProgressText").ToolTip = text;
        }

        void CancelSetup(bool close)
        {
            if (!busy) return;
            closePending |= close;
            if (!Button("Cancel").IsEnabled) return;
            Guard(() => {
                File.WriteAllText(cancelFile,"cancel");
                Button("Cancel").IsEnabled = false;
                Label("InstallStatus").Text = "Cancelling after the current step…";
            });
        }

        async Task RunBackend(string args, bool detect)
        {
            var start = Runtime.PythonCommand("setup_backend.py",args);
            var output = new StringBuilder();
            int rolesSeen = dlcTab ? 1 : 0, end = dlcTab ? 3 : 1;
            using (var process = Process.Start(start))
            {
                var errors = process.StandardError.ReadToEndAsync();
                string line;
                while ((line = await process.StandardOutput.ReadLineAsync()) != null)
                {
                    var parts = line.Split(new[]{' '},3);
                    int n;
                    if (parts.Length == 3 && parts[0] == "PROGRESS" && Int32.TryParse(parts[1],out n))
                        Message(n,parts[2] + "   " + n + "%");
                    else if (detect && rolesSeen < end && line.StartsWith(roles[rolesSeen] + "\t",StringComparison.Ordinal))
                    {
                        string[] row = line.Split('\t');
                        if (row.Length != 3) throw new InvalidDataException("Invalid setup result.");
                        verified[rolesSeen] = row[1].Length == 0 ? null : row[1];
                        string status = row[2];
                        if (rolesSeen > 0 && verified[rolesSeen] != null)
                            status = String.Equals(row[1],Installed(rolesSeen),StringComparison.OrdinalIgnoreCase) ?
                                "Installed and verified" : "Verified    /    " + Path.GetFileName(row[1]);
                        ShowSource(rolesSeen,row[1],status);
                        ++rolesSeen;
                    }
                    else output.AppendLine(line);
                }
                output.Append(await errors);
                process.WaitForExit();
                if (process.ExitCode == 2) throw new OperationCanceledException();
                if (process.ExitCode != 0 || (detect && rolesSeen != end))
                    throw new InvalidOperationException(output.Length == 0 ? "Setup failed. Check the selected files and retry." : output.ToString().Trim());
            }
        }

        async void RunSetup(string action, int pack = 0)
        {
            if (busy || running) return;
            bool retry = false, detect = action == ScanAction;
            try
            {
                if (Runtime.IsRunning()) { Refresh(); return; }
                if (!detect && stamp != null && stamp != SourceStamp())
                {
                    action = ScanAction;
                    detect = true;
                    pack = 0;
                }
                Directory.CreateDirectory(Cache);
                cancelFile = Path.Combine(Cache,Guid.NewGuid().ToString("N") + ".cancel");
                string args = action + " --cancel-file " + RecompLauncher.Quote(cancelFile);
                if (detect)
                {
                    for (int i = dlcTab ? 1 : 0; i < (dlcTab ? 3 : 1); ++i)
                    {
                        if (sources[i] != null) args += " --" + roles[i] + " " + RecompLauncher.Quote(sources[i]);
                        ShowSource(i,sources[i],"Checking…");
                    }
                }
                else if (pack != 0)
                    args += " --" + roles[pack] + " " + RecompLauncher.Quote(action == "verify-dlc" ? "installed" : verified[pack]);
                else if ((action == "prepare" || action == "repair") && verified[0] != null)
                    args += " --game " + RecompLauncher.Quote(verified[0]);
                if (pack == 0) Array.Clear(verified,0,3);
                stamp = detect ? SourceStamp() : null;
                busy = true;
                Button("Cancel").IsEnabled = true;
                Status();
                Button("Cancel").Focus();
                Label("InstallStatus").Text = detect ? "Verifying sources…" : action.StartsWith("verify",StringComparison.Ordinal) ?
                    "Verifying installed files…" : dlcTab ? "Preparing DLC…" : action == "shaders" ? "Preparing shaders…" : "Preparing Hellboy…";
                Message(0, "Checking files…");
                await RunBackend(args,detect);
                if (detect)
                {
                    retry = stamp != SourceStamp();
                    if (retry) Array.Clear(verified,0,3);
                    if (dlcTab)
                        Message(100, "Each pack installs separately. Find installed chapters in Single Player → Downloads.");
                    else
                        Message(verified[0] != null ? 100 : 0, verified[0] != null ?
                            "Select Install to continue." : Label("Disc").Text);
                }
                else if (pack != 0)
                {
                    sources[pack] = null;
                    verified[pack] = Installed(pack);
                    ShowSource(pack,Installed(pack),"Installed and verified");
                    stamp = SourceStamp();
                    Message(100, (pack == 1 ? "Disposable Army" : "Out of Gas") +
                        (action == "verify-dlc" ? " verified." : " installed. Open Single Player → Downloads to play."));
                }
                else
                {
                    verificationIssue = null;
                    Message(100, action == "verify" ? "All base game files verified." : "Setup complete. Go back to play Hellboy.");
                    ShowSource(0,Runtime.AssetsDir,"Installed and verified");
                }
            }
            catch (Exception e)
            {
                if (pack == 0) Array.Clear(verified,0,3);
                else verified[pack] = null;
                stamp = null;
                bool cancelled = e is OperationCanceledException;
                string message = cancelled ? "Cancelled. Select Refresh to retry." : e.GetBaseException().Message;
                if (pack != 0) ShowSource(pack,sources[pack],"Refresh to check this pack again");
                if (!cancelled && action == "verify") verificationIssue = message;
                Message(0,message);
            }
            finally
            {
                if (cancelFile != null && File.Exists(cancelFile)) Guard(() => File.Delete(cancelFile));
                cancelFile = null;
                busy = false;
                Refresh();
                if (closePending) Window.Close();
                else if (retry) RunSetup(ScanAction);
                else
                {
                    string focus = dlcTab ? (verified[1] != null ? "ArmyAction" : verified[2] != null ? "GasAction" : "Assets") :
                        verified[0] != null ? "Prepare" : detect ? "Scan" : "Back";
                    Button(focus).Focus();
                }
            }
        }
    }
}
