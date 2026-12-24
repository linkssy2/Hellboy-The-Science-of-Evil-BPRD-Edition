using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Security.Cryptography;
using System.Text;
using System.Threading;

[assembly: AssemblyProduct("Hellboy: The Science of Evil — B.P.R.D. Edition")]
[assembly: AssemblyFileVersion("0.1.1.0")]
[assembly: AssemblyInformationalVersion("0.1.1")]

namespace HellboyLauncher
{
    internal static class Runtime
    {
#if LAUNCHER_TESTING
        internal static readonly string Root = Directory.GetCurrentDirectory();
#else
        internal static readonly string Root = Path.GetDirectoryName(typeof(Runtime).Assembly.Location);
#endif
        internal static readonly string AssetsDir = Path.Combine(Root, "assets");
#if LAUNCHER_PORTABLE
        internal static readonly string GameDir = Path.Combine(Root, "game");
        internal static readonly string PayloadDir = Path.Combine(Root, @"support\payload");
        internal static readonly string CacheDir = Path.Combine(Root, @"support\launcher");
#else
        internal static readonly string GameDir = Path.Combine(Root, @"out\build\release");
        internal static readonly string PayloadDir = Path.Combine(Root, "launcher");
        internal static readonly string CacheDir = Path.Combine(Root, @"out\launcher");
#endif
        internal static readonly string LogsDir = Path.Combine(GameDir, "logs");
        internal static readonly string SavesDir = Path.Combine(GameDir, @"hdd\hdd\Content\E000000000000001\4B4E07D3\00000001");
        static readonly string GameExe = Path.Combine(GameDir, "Hellboy.exe");

        static readonly string[] Binaries = {
            "Hellboy.exe", "Hellboy.dll", "dxcompiler.dll", "dxil.dll",
            "avcodec-62.dll", "avutil-60.dll", "swresample-6.dll"
        };

        internal static readonly string[] Packs = {
            @"dlc-packages\4B4E07D3\00000002\47E06A75B669685527EA15C2232FFC0B8055520E4B",
            @"dlc-packages\4B4E07D3\00000002\921DAF282790ED7332E711A345D8809630CBAB704B"
        };

        // Optional package health never gates base-game startup.
        static readonly long[] sizes = { 105689088, 75722752 };
        static readonly string[] digests = {
            "80f0e372450d66776bdf330af6ed9fb84e8014b407103f272a7c9917b7dcacaf",
            "7921f2c989905746e6ce486c47e6cf140e726921730f2df7f22c2e4b8d213581" };
        static readonly long[] checkedAt = new long[2];
        static readonly bool[] intact = new bool[2];

        internal static bool InstalledPack(int index)
        {
            try
            {
                var file = new FileInfo(Path.Combine(AssetsDir,Packs[index]));
                if (!file.Exists || file.Length != sizes[index]) return false;
                long stamp = file.LastWriteTimeUtc.Ticks;
                if (stamp != checkedAt[index])
                {
                    intact[index] = Hash(file.FullName) == digests[index];
                    checkedAt[index] = stamp;
                }
                return intact[index];
            }
            catch (IOException) { return false; }
            catch (UnauthorizedAccessException) { return false; }
        }

        internal static string Instance
        {
            get { return @"Local\XEXRecomp.Hellboy." + Root.ToUpperInvariant().Replace('\\', '|') + "."; }
        }

        internal static bool Present(string dir, string name)
        {
            var file = new FileInfo(Path.Combine(dir, name));
            return file.Exists && file.Length > 0;
        }

        internal static string Readiness()
        {
            try { return CheckFiles(); }
            catch (IOException ex) { return ex.Message; }
            catch (UnauthorizedAccessException ex) { return ex.Message; }
        }

        static string CheckFiles()
        {
            foreach (string name in Binaries)
            {
                if (Present(GameDir, name)) continue;
                if (name == "Hellboy.dll" && Present(PayloadDir, "portable.json"))
                    return "Select Install to build the game from your verified disc.";
                return "Missing " + name + ". Restore the Windows release or run build.cmd.";
            }

            // The SDK takes the first assets folder above the executable.
            for (var dir = new DirectoryInfo(GameDir); dir != null &&
                !String.Equals(dir.FullName, Root, StringComparison.OrdinalIgnoreCase); dir = dir.Parent)
            {
                string extra = Path.Combine(dir.FullName, "assets");
                if (Directory.Exists(extra)) return "Move the extra assets folder before playing. Found " + extra;
            }

            // Validate all lengths and the supported XEX on every launch. Full disc
            // and optional package hashes are checked during setup and Verify files.
            using (var rows = new StreamReader(typeof(Runtime).Assembly.GetManifestResourceStream("HellboyLauncher.Hashes")))
            {
                int matched = 0;
                string line;
                while ((line = rows.ReadLine()) != null)
                {
                    string[] fields = line.Split(new[] { ' ' }, 3);
                    var file = new FileInfo(Path.Combine(AssetsDir, fields[2]));
                    if (!file.Exists) return "Missing " + fields[2] + ". Select a disc to install.";
                    if (file.Length != Int64.Parse(fields[1])) return "Unexpected size for " + fields[2] + ". Check the disc and select Repair.";
                    if (fields[2] != "default.xex") continue;
                    if (Hash(file.FullName) != fields[0]) return "Unsupported default.xex. Use Hellboy disc 67B56283.";
                    matched++;
                }
                if (matched != 1) return "Incomplete disc manifest. Rebuild the launcher.";
            }
            var marker = Path.Combine(AssetsDir, ".hellboy-ready.json");
            if (!File.Exists(marker)) return "Verify the disc to finish installation.";
            try
            {
                var json = new System.Web.Script.Serialization.JavaScriptSerializer();
                var record = json.Deserialize<Dictionary<string,object>>(File.ReadAllText(marker));
                if (record == null || !Object.Equals(record["format"], 1) || !Object.Equals(record["revision"], 1) ||
                    (record["title"] as string) != "4B4E07D3" || (record["media"] as string) != "67B56283" ||
                    (record["exe"] as string) != Hash(GameExe) ||
                    (record["dll"] as string) != Hash(Path.Combine(GameDir, "Hellboy.dll")))
                    return "The game build changed. Prepare game files again.";
                string cache = Path.Combine(GameDir, "cache");
                const string retry = "Missing or outdated shaders. Select Build shaders to refresh the cache.";
                if (!Present(cache,"hellboy-shaders-v1.json")) return retry;
                var receipt = json.Deserialize<Receipt>(File.ReadAllText(Path.Combine(cache,"hellboy-shaders-v1.json")));
                if (receipt == null || receipt.runtime == null || receipt.files == null) return retry;
                foreach (string name in new[] { "Hellboy.exe", "dxcompiler.dll", "dxil.dll" })
                    if (!Matches(GameDir, name, receipt.runtime[name], false)) return retry;
                foreach (string name in new[] { "shaders.bin", "shaders_dxbc.bin", "shaders_spirv.bin", "pipelines.bin" })
                    if ((name != "pipelines.bin" || receipt.pipelines) && !Matches(cache, name, receipt.files[name], true)) return retry;
                return null;
            }
            catch (KeyNotFoundException) { }
            catch (ArgumentException) { }
            catch (InvalidOperationException) { }
            return "Setup information is incomplete. Select Build shaders to refresh it.";
        }

        sealed class Receipt
        {
            public Dictionary<string,object[]> runtime { get; set; }
            public Dictionary<string,object[]> files { get; set; }
            public bool pipelines { get; set; }
        }

        static bool Matches(string dir, string name, object[] signature, bool appendable)
        {
            long length;
            var file = new FileInfo(Path.Combine(dir, name));
            return file.Exists && signature != null && signature.Length == 2 &&
                Int64.TryParse(Convert.ToString(signature[0]), out length) && length > 8 &&
                (appendable ? file.Length >= length : file.Length == length) &&
                Hash(file.FullName, length) == signature[1] as string;
        }

        // A renderer can append new entries, so only verify the prepared prefix.
        static string Hash(string path, long length = -1)
        {
            using (var sha = new SHA256Cng())
            using (var file = File.OpenRead(path))
            {
                if (length < 0) length = file.Length;
                byte[] buffer = new byte[65536];
                while (length > 0)
                {
                    int count = file.Read(buffer, 0, (int)Math.Min(length,buffer.Length));
                    if (count == 0) throw new EndOfStreamException(path);
                    sha.TransformBlock(buffer,0,count,null,0);
                    length -= count;
                }
                sha.TransformFinalBlock(buffer,0,0);
                return BitConverter.ToString(sha.Hash).Replace("-", "").ToLowerInvariant();
            }
        }

        internal static bool IsRunning()
        {
            bool running = false;
            foreach (var process in Process.GetProcessesByName("Hellboy"))
            using (process)
            {
                try
                {
                    if (String.Equals(process.MainModule.FileName, GameExe, StringComparison.OrdinalIgnoreCase))
                        running = true;
                }
                catch (InvalidOperationException) { } // Game exited during enumeration.
                catch (Win32Exception ex)
                {
                    // An elevated or still-starting game may not expose its path yet.
                    if (ex.NativeErrorCode == 5 || ex.NativeErrorCode == 299) running = true;
                }
            }
            return running;
        }

        internal static ProcessStartInfo GameStart(bool skipIntro = false, bool diagnostics = false)
        {
            var start = new ProcessStartInfo(GameExe) { WorkingDirectory = GameDir, UseShellExecute = false };
            if (skipIntro) start.EnvironmentVariables["XEX_SKIP_INTRO"] = "1";
            else start.EnvironmentVariables.Remove("XEX_SKIP_INTRO");
            if (diagnostics) start.EnvironmentVariables["XEX_DIAGNOSTICS"] = "1";
            else start.EnvironmentVariables.Remove("XEX_DIAGNOSTICS");
            return start;
        }

        internal static bool SkipIntro()
        {
            string prefs = Path.Combine(CacheDir, "preferences.ini");
            return File.Exists(prefs) && File.ReadLines(prefs).Contains("skip_intro=1");
        }

        internal static Process Launch(bool skipIntro = false, bool diagnostics = false, bool allowSetup = false)
        {
            return WhileClosed(() => {
                string problem = Readiness();
                if (problem != null && allowSetup) return null;
                if (problem != null) throw new InvalidOperationException(problem);
                return Process.Start(GameStart(skipIntro, diagnostics));
            });
        }

        internal static T WhileClosed<T>(Func<T> action)
        {
            using (var gate = new Mutex(false, Instance + "Launch"))
            {
                bool acquired;
                try { acquired = gate.WaitOne(0); }
                catch (AbandonedMutexException) { acquired = true; }
                if (!acquired) throw new InvalidOperationException("Another launch is in progress.");
                try
                {
                    if (IsRunning()) throw new InvalidOperationException("Hellboy is already running.");
                    return action();
                }
                finally { gate.ReleaseMutex(); }
            }
        }

#if LAUNCHER_PORTABLE
        internal static string Python()
        {
            string dir = Path.Combine(PayloadDir, "python");
            foreach (string name in new[] { "python.exe", "python312.dll", "python312._pth" })
                if (!Present(dir, name))
                    throw new FileNotFoundException(@"Restore the bundled setup runtime in support\payload\python.");
            return Path.Combine(dir, "python.exe");
        }
#else
        static IEnumerable<string> PythonDirectories()
        {
            yield return Path.Combine(CacheDir, "python");
            string local = Environment.GetEnvironmentVariable("LOCALAPPDATA") ?? "";
            yield return Path.Combine(local, @"Programs\Python\Python312");
            foreach (string entry in (Environment.GetEnvironmentVariable("PATH") ?? "").Split(Path.PathSeparator))
                yield return entry.Trim().Trim('"');
            foreach (string version in new[] { "Python314", "Python313", "Python312", "Python311" })
            {
                yield return Path.Combine(local, @"Programs\Python", version);
                yield return Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles), version);
            }
        }

        internal static string Python()
        {
            foreach (string dir in PythonDirectories())
            {
                try
                {
                    if (!Path.IsPathRooted(dir)) continue;
                    string exe = Path.Combine(dir, "python.exe");
                    if (!File.Exists(exe)) continue;
                    var version = FileVersionInfo.GetVersionInfo(exe);
                    if (version.ProductMajorPart == 3 && version.ProductMinorPart >= 11) return exe;
                }
                catch (ArgumentException) { }
                catch (IOException) { }
                catch (UnauthorizedAccessException) { }
                catch (Win32Exception) { }
            }
            throw new FileNotFoundException("Install Python 3.11 or newer to prepare or verify game files.");
        }
#endif

        internal static string Quote(string arg)
        {
            if (arg.Contains("\"")) throw new ArgumentException("Invalid path.");
            return "\"" + arg + new string('\\', arg.Length - arg.TrimEnd('\\').Length) + "\"";
        }

        internal static ProcessStartInfo PythonCommand(string script, string arguments)
        {
            string path = Path.Combine(PayloadDir, script);
            if (!File.Exists(path)) throw new FileNotFoundException("Missing launcher component " + script);
            const string flags = "-I -B -X utf8 ";
            var start = new ProcessStartInfo(Python(), flags + "\"" + path + "\" " + arguments) {
                WorkingDirectory = Root, UseShellExecute = false, CreateNoWindow = true,
                RedirectStandardOutput = true, RedirectStandardError = true,
                StandardOutputEncoding = Encoding.UTF8, StandardErrorEncoding = Encoding.UTF8
            };
            start.EnvironmentVariables["PYTHONUTF8"] = "1";
            return start;
        }

        internal static void OpenFolder(string path)
        {
            if ((path == SavesDir || path == LogsDir) && Directory.Exists(GameDir))
                Directory.CreateDirectory(path);
            if (!Directory.Exists(path)) throw new DirectoryNotFoundException("Folder not found: " + path);
            using (Process.Start(new ProcessStartInfo(path) { UseShellExecute = true, Verb = "open" })) { }
        }
    }
}
