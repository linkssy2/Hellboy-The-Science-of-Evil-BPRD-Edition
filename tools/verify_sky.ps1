# Check D3D12 depth coverage, or only the host adjustment in any renderer's full capture.
param([Parameter(Mandatory, Position=0, ValueFromRemainingArguments=$true)][string[]]$Frame,
      [switch]$DrawOnly)
$ErrorActionPreference = 'Stop'

# Format 41 is little-endian R32_FLOAT. Inspect every pixel, including the border.
if (-not ('HellboySkyDepth' -as [type])) {
    Add-Type -TypeDefinition @'
using System;
using System.IO;
public static class HellboySkyDepth {
    public static int[] Compare(string before, string after) {
        byte[] a = File.ReadAllBytes(before), b = File.ReadAllBytes(after);
        if (a.Length != 1280 * 720 * 4 || b.Length != a.Length)
            throw new InvalidDataException("Expected two 1280x720 R32_FLOAT resolves");
        int sky = 0, holes = 0;
        for (int i = 0; i < a.Length; i += 4) {
            float x = BitConverter.ToSingle(a, i), y = BitConverter.ToSingle(b, i);
            if (!(x >= 0 && x <= 1 && y >= 0 && y <= 1))
                throw new InvalidDataException("Invalid depth at pixel " + (i / 4));
            if (x != 1) continue;
            sky++;
            if (y == 1) holes++;
            if (y == 0) throw new InvalidDataException("Unexpected near-plane sky depth");
        }
        return new int[] { sky, holes };
    }
}
'@
}

function Get-SkyDepthFile($folder, $resolve) {
    $index = [int]$resolve.Groups[1].Value
    $address = [Convert]::ToUInt32($resolve.Groups[2].Value, 16)
    Join-Path $folder ('{0}_raw_{1}_1280x720_41.raw' -f $index, $address)
}

foreach ($folder in $Frame) {
    $path = (Resolve-Path -LiteralPath $folder).Path
    $draws = [IO.File]::ReadAllText((Join-Path $path 'draws.txt'))
    $prefix = '(?m)^(\d+) draw prim 4 count 1152 into 1280x720 rt 0 ds 720 vs '
    if ($DrawOnly -or $draws.Contains('guest shaders vs ')) {
        $pattern = $prefix + '[0-9A-Fa-f]+ ps [0-9A-Fa-f]+\r?\n(?: .*\n)*?' +
            ' +colour control [0-9A-Fa-f]{7}[eE] alpha ref 1 .*\n(?: .*\n)*?' +
            ' +host alpha ref 0\.999999762\r?\n +guest shaders vs 2219be18cfc68008 ps 140732a6f838cb72\r?$'
        $sky = [regex]::Matches($draws, $pattern)
        if ([regex]::Matches($draws, '(?m)^ +host alpha ref ').Count -ne 1) {
            throw "$folder expected exactly one adjusted alpha reference"
        }
    } else {
        # Earlier D3D12 captures only recorded the compiled shader pair.
        $sky = [regex]::Matches($draws, $prefix + '3996ac0b7c66bf5c ps dc92d659018e8449\r?$')
    }
    if ($sky.Count -ne 1) { throw "$folder expected one Out of Gas sky draw, found $($sky.Count)" }
    $draw = [int]$sky[0].Groups[1].Value
    if ($DrawOnly) {
        Write-Output "$folder draw=$draw verified guest shader pair and host alpha adjustment only"
        continue
    }

    # Last G-buffer depth resolve includes both tiles. The next command after the sky resolves depth 720.
    $pre = [regex]::Matches($draws.Substring(0, $sky[0].Index), '(?m)^(\d+) resolve depth 0 to ([0-9A-Fa-f]{8}) format 22\r?$')
    $post = [regex]::Match($draws.Substring($sky[0].Index), '(?m)^(\d+) resolve depth 720 to ([0-9A-Fa-f]{8}) format 22\r?$')
    if (!$pre.Count -or !$post.Success -or [int]$post.Groups[1].Value -ne $draw + 1) {
        throw "$folder missing depth resolves around sky draw $draw"
    }
    $before = Get-SkyDepthFile $path $pre[-1]
    $after = Get-SkyDepthFile $path $post
    $pixels, $holes = [HellboySkyDepth]::Compare($before, $after)
    Write-Output "$folder draw=$draw pre=$([IO.Path]::GetFileName($before)) post=$([IO.Path]::GetFileName($after)) sky=$pixels unresolved=$holes"
    if (!$pixels) { throw "$folder has no sky pixels to check" }
    if ($holes) { throw "$folder left $holes sky pixels at clear depth" }
}
