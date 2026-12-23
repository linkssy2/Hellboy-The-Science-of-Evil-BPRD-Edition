param([switch]$Testing, [switch]$Portable)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$source = Join-Path $root 'launcher'
$stage = Join-Path $root 'out\launcher'
$framework = Join-Path $env:WINDIR 'Microsoft.NET\Framework64\v4.0.30319'
$compiler = Join-Path $framework 'csc.exe'
if (!(Test-Path -LiteralPath $compiler)) { throw 'Install the .NET Framework 4.8 Windows compiler.' }
[void][IO.Directory]::CreateDirectory($stage)

# A small two-color sword seal for the executable, taskbar and title bar.
Add-Type -AssemblyName System.Drawing
$icon = Join-Path $stage 'Hellboy.ico'
$png = Join-Path $stage 'Hellboy.png'
$bitmap = [Drawing.Bitmap]::new(128,128)
$graphics = [Drawing.Graphics]::FromImage($bitmap)
$ink = [Drawing.SolidBrush]::new([Drawing.Color]::FromArgb(28,7,5))
$gold = [Drawing.SolidBrush]::new([Drawing.Color]::FromArgb(255,219,155))
$red = [Drawing.SolidBrush]::new([Drawing.Color]::FromArgb(185,33,17))
try {
    $graphics.SmoothingMode = [Drawing.Drawing2D.SmoothingMode]::AntiAlias
    $graphics.FillEllipse($ink,0,0,128,128)
    $graphics.FillEllipse($gold,4,4,120,120)
    $graphics.FillEllipse($red,9,9,110,110)
    $graphics.FillEllipse($ink,17,17,94,94)
    $graphics.FillEllipse($red,22,22,84,84)
    $graphics.TranslateTransform(64,64)
    $graphics.RotateTransform(42)
    $points = foreach ($pair in @('0,-59','10,-33','8,14','29,11','32,23','5,21','5,40','-5,40','-5,21','-32,23','-29,11','-8,14','-10,-33')) {
        [Drawing.Point]::new([int]$pair.Split(',')[0],[int]$pair.Split(',')[1])
    }
    $graphics.FillPolygon($gold,[Drawing.Point[]]$points)
    $graphics.FillEllipse($gold,-10,36,20,20)
    $bitmap.Save($png,[Drawing.Imaging.ImageFormat]::Png)
} finally {
    $graphics.Dispose(); $bitmap.Dispose(); $ink.Dispose(); $gold.Dispose(); $red.Dispose()
}
$bytes = [IO.File]::ReadAllBytes($png)
$writer = [IO.BinaryWriter]::new([IO.File]::Create($icon))
try {
    $writer.Write([byte[]](0,0,1,0,1,0,128,128,0,0,1,0,32,0))
    $writer.Write([int]$bytes.Length); $writer.Write([int]22); $writer.Write($bytes)
} finally { $writer.Dispose() }

$options = @('/nologo','/platform:x64','/optimize+','/warnaserror+','/codepage:65001',
    "/win32manifest:$source\app.manifest","/win32icon:$icon","/resource:$png,HellboyLauncher.Icon",
    "/resource:$source\MainWindow.xaml,HellboyLauncher.MainWindow",
    "/resource:$source\Cathedral.png,HellboyLauncher.Cathedral",
    "/resource:$source\RightHand.cur,HellboyLauncher.RightHand",
    "/resource:$source\files.sha256,HellboyLauncher.Hashes")
foreach ($assembly in 'System','System.Core','System.Xaml','System.Web.Extensions','System.Windows.Forms','WPF\PresentationFramework','WPF\PresentationCore','WPF\WindowsBase') {
    $options += "/reference:$framework\$assembly.dll"
}
$files = @("$source\Launcher.cs","$source\Runtime.cs","$source\RecompLauncher.cs","$source\Setup.cs","$source\Controller.cs","$source\Title.cs")
$output = Join-Path $root 'Hellboy Launcher.exe'
if ($Portable) {
    $stage = Join-Path $stage 'portable'
    [void][IO.Directory]::CreateDirectory($stage)
    $output = Join-Path $stage 'Hellboy Launcher.exe'
    $options += '/define:LAUNCHER_PORTABLE'
}
if ($Testing) {
    $output = Join-Path $stage 'LauncherTests.exe'
    $options += @('/target:exe','/define:LAUNCHER_TESTING','/main:HellboyLauncher.LauncherTests')
    $files += "$root\tools\test_launcher.cs"
} else { $options += '/target:winexe' }
& $compiler @options "/out:$output" @files
if ($LASTEXITCODE) { throw "Launcher compilation failed with exit code $LASTEXITCODE." }
$output
if ($Portable -and !$Testing) {
    $play = Join-Path $stage 'Play Hellboy.exe'
    $playOptions = @('/nologo','/target:winexe','/platform:x64','/optimize+','/warnaserror+','/define:LAUNCHER_PORTABLE',
        '/codepage:65001','/reference:System.Windows.Forms.dll','/reference:System.Web.Extensions.dll',
        "/win32manifest:$source\app.manifest","/win32icon:$icon","/resource:$source\files.sha256,HellboyLauncher.Hashes")
    & $compiler @playOptions "/out:$play" "$source\Play.cs" "$source\Runtime.cs"
    if ($LASTEXITCODE) { throw "Direct-play compilation failed with exit code $LASTEXITCODE." }
    $play
}
