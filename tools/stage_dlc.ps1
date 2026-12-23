# Stage the two original LIVE containers. XAM verifies and mounts their contents at boot.
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.IO.Compression.FileSystem
$root = Split-Path -Parent $PSScriptRoot
$destination = Join-Path $root 'assets/dlc-packages/4B4E07D3/00000002'
[void][IO.Directory]::CreateDirectory($destination)

function Install-HellboyPack($name, $id, $size, $sha256) {
    $target = Join-Path $destination $id
    if (Test-Path -LiteralPath $target) {
        if ((Get-FileHash -LiteralPath $target -Algorithm SHA256).Hash -ne $sha256) {
            throw "Refusing to overwrite a different package at $target"
        }
        Write-Output "Verified $name ($id)"
        return
    }

    $source = Join-Path $root "Hellboy The Science of Evil (DLC $name prototype).zip"
    $archive = [IO.Compression.ZipFile]::OpenRead($source)
    $part = Join-Path $destination ([IO.Path]::GetRandomFileName())
    try {
        $entry = $archive.GetEntry("0000000000000000/4B4E07D3/00000002/$id")
        if (!$entry -or $entry.Length -ne $size) { throw "Unexpected DLC package in $source" }
        [IO.Compression.ZipFileExtensions]::ExtractToFile($entry, $part)
        if ((Get-FileHash -LiteralPath $part -Algorithm SHA256).Hash -ne $sha256) {
            throw "DLC package SHA256 mismatch in $source"
        }
        [IO.File]::Move($part, $target)
        Write-Output "Staged $name ($id)"
    } finally {
        $archive.Dispose()
        [IO.File]::Delete($part)
    }
}

Install-HellboyPack 'Disposable Army' '47E06A75B669685527EA15C2232FFC0B8055520E4B' 105689088 `
    '80f0e372450d66776bdf330af6ed9fb84e8014b407103f272a7c9917b7dcacaf'
Install-HellboyPack 'Out of Gas' '921DAF282790ED7332E711A345D8809630CBAB704B' 75722752 `
    '7921f2c989905746e6ce486c47e6cf140e726921730f2df7f22c2e4b8d213581'
