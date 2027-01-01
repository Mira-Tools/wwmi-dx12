# Checks the add-on's options on the pictures frame_bench.cpp draws (WARP, no game). Run after the Release build:
#   pwsh qaqr/tests/features.ps1 [-Addon build_addon/wwmi_dx12.addon64] [-Only keys,hud,...] [-Keep <folder>]
# ReShade and the WWMI folder are found as frame_bench.ps1 finds them.
param([string]$Addon, [string[]]$Only = @(), [string]$Keep, [string]$Stage)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
if (-not $Addon) { $Addon = "$root/build_addon/wwmi_dx12.addon64" }
if (-not $Stage) { $Stage = "$root/build_addon/bench" }
$Only = @($Only | ForEach-Object { $_ -split ',' })
$pictures = if ($Keep) { $Keep } else { "$root/build_addon/features" }
New-Item -ItemType Directory -Force $pictures | Out-Null
Add-Type -TypeDefinition @'
public static class Picture {
    // The pixels of two 32-bit .bmp files that differ by more than `by` in a channel, in [x0,x1) x [y0,y1).
    public static int Differ(string a, string b, int by, int x0, int y0, int x1, int y1) {
        byte[] p = System.IO.File.ReadAllBytes(a), q = System.IO.File.ReadAllBytes(b);
        int at = System.BitConverter.ToInt32(p, 10), w = System.BitConverter.ToInt32(p, 18), n = 0;
        for (int y = y0; y < y1; ++y) for (int x = x0; x < x1; ++x) {
            int i = at + (y * w + x) * 4;
            for (int c = 0; c < 3; ++c) if (System.Math.Abs(p[i + c] - q[i + c]) > by) { ++n; break; }
        }
        return n;
    }
}
'@
$failed = @()
function Run([string]$name, [string]$which, [string]$ini, [string]$with) {
    $common = "--warm 90 --frames 12 --idle-mods 2 --draws 400 --dispatches 40 --churn 4 --back-image $pictures/$name-back.bmp"
    $json = "$pictures/$name.json"
    & "$PSScriptRoot/frame_bench.ps1" -Addon $which -Rounds 1 -Stage $Stage -Ini "debug=1;$ini" -BenchArgs "$common $with" `
        -Image "$pictures/$name" -Json $json | Out-Null
    $r = (Get-Content $json -Raw | ConvertFrom-Json).runs[0]
    $log = "$Stage/Client/Binaries/Win64/wwmi_dx12_addon.log"
    [pscustomobject]@{ hash = $r.image; back = "$pictures/$name-back.bmp"; image = "$pictures/$name-0.bmp"
        log = if (Test-Path $log) { Get-Content $log -Raw } else { '' } }
}
function Check([string]$what, [bool]$ok) {
    Write-Output "$(if ($ok) { 'ok    ' } else { 'FAILED' }) $what"
    if (-not $ok) { $script:failed += $what }
}
function Wanted([string]$name) { -not $Only -or $Only -contains $name }

# 102 frames; a key is held for four frames from the one named.
$F6 = 117; $F8 = 119; $F9 = 120; $F12 = 123; $Ctrl = 17
if (Wanted 'keys') {
    $mods = '--modded 2 --skin-mod'
    $plain = Run 'plain' $Addon '' $mods
    $guide = Run 'guide' $Addon '' "$mods --keys 60:$F12"
    $closed = Run 'closed' $Addon '' "$mods --keys 60:$F12,75:$F12"
    $dev = Run 'dev' $Addon '' "$mods --keys 60:$Ctrl+$F12"
    $n = [Picture]::Differ($plain.back, $guide.back, 24, 0, 0, 640, 360)
    Check "F12 shows the user guide ($n pixels)" ($n -gt 3000)
    # Above it, a line in ReShade's banner comes and goes by the clock.
    Check 'F12 again hides it' ([Picture]::Differ($plain.back, $closed.back, 24, 180, 70, 640, 300) -eq 0)
    $m = [Picture]::Differ($guide.back, $dev.back, 24, 0, 0, 640, 360)
    Check "Ctrl+F12 shows the other guide ($m pixels from the first)" ($m -gt 1500)
    Check 'the characters are as without it' ($plain.hash -eq $guide.hash)
    $none = Run 'none' 'none' '' $mods
    $held = Run 'held' $Addon '' "$mods --keys 98:$F9"
    $after = Run 'after' $Addon '' "$mods --keys 80:$F9"
    Check 'F9 shows the game without mods while held' ($held.hash -eq $none.hash -and $plain.hash -ne $none.hash)
    Check 'and the mods again after' ($after.hash -eq $plain.hash)
    $off = Run 'off' $Addon '' "$mods --keys 80:$F6"
    Check 'F6 turns the mods off' ($off.hash -eq $none.hash)
}
if (Wanted 'hud') {
    $plain = Run 'plain' $Addon '' ''
    $hidden = Run 'hidden' $Addon 'hud_key=F8' "--keys 80:$F8"
    $back = Run 'back' $Addon 'hud_key=F8' "--keys 70:$F8,85:27"
    # The bench's interface element: x 16..160, y 288..342 of 640 x 360.
    Check 'the key hides the interface' ([Picture]::Differ($plain.back, $hidden.back, 24, 20, 292, 156, 338) -eq 136 * 46)
    Check 'Escape brings it back' ([Picture]::Differ($plain.back, $back.back, 24, 20, 292, 156, 338) -eq 0)
    Check 'the characters are as without it' ($plain.hash -eq $hidden.hash)
}
if (Wanted 'rt') {
    $none = Run 'none' 'none' '' '--modded 0 --skin-mod'
    $skin = Run 'skin' $Addon '' '--modded 0 --skin-mod'
    $both = Run 'both' $Addon '' '--modded 2 --skin-mod'
    $stopped = Run 'rt-stopped' $Addon '' '--modded 2 --skin-mod --rt-at 30'
    $kept = Run 'rt-kept' $Addon 'rt_textures=1' '--modded 2 --skin-mod --rt-at 30'
    Check 'a mod of textures alone changes the picture' ($skin.hash -ne $none.hash -and $both.hash -ne $skin.hash)
    Check 'ray tracing stops every mod' ($stopped.hash -eq $none.hash -and $stopped.log -match 'RT BLOCK')
    Check 'with rt_textures, mods without a mesh go on and the others are off' ($kept.hash -eq $skin.hash -and
        $kept.log -match 'RT TEXTURES')
}
if (Wanted 'buffers') {
    # 160 MB of buffers a mod: of the two characters that leave for what is 20 seconds and more to the add-on, one
    # mod's go, and come back with the character.
    $plain = Run 'stay' $Addon '' '--mod-kb 163840'
    $left = Run 'left' $Addon '' '--mod-kb 163840 --hide-from 45 --clock-rate 400'
    $back = Run 'back' $Addon '' '--mod-kb 163840 --hide-from 45 --show-from 75 --clock-rate 400'
    $go = [regex]::Matches($back.log, 'MODBUF: let go of (\d+) units')
    $in = [regex]::Matches($back.log, 'MODBUF: unit #\d+ in')
    Check "a mod's buffers go after its character ($($go.Count) time(s))" ($go.Count -ge 1 -and $left.log -match 'MODBUF: let go of')
    Check "and come back with it ($($in.Count) loads for 3 mods)" ($in.Count -ge 4)
    Check 'the picture is as if they had stayed' ($back.hash -eq $plain.hash)
}
if (Wanted 'textures') {
    $full = Run 'full' $Addon '' '--mod-texture 1024'
    $small = Run 'small' $Addon 'tex_max_size=512' '--mod-texture 1024'
    $lowered = { param($log) ([regex]::Matches($log, '(\d+) of them asked for below') | Measure-Object { [int]$_.Groups[1].Value } -Sum).Sum }
    Check "without a limit mod textures load as stored" ((& $lowered $full.log) -eq 0 -and $full.log -match 'TEXDEFER')
    Check "a limit loads them from a smaller mip ($(& $lowered $small.log) textures)" ((& $lowered $small.log) -ge 48)
    Check 'at this size on the screen they look the same' ($full.hash -eq $small.hash)
    $once = Run 'once' $Addon '' '--mod-texture 1024 --twins'
    $each = Run 'each' $Addon 'tex_share=0' '--mod-texture 1024 --twins'
    $shared = { param($log) ([regex]::Matches($log, 'shared (\d+) loaded before') | Measure-Object { [int]$_.Groups[1].Value } -Sum).Sum }
    Check "textures with the same file are loaded once ($(& $shared $once.log) shared)" ((& $shared $once.log) -ge 24 -and (& $shared $each.log) -eq 0)
    Check 'and look as if each had its own' ($once.hash -eq $each.hash -and $once.hash -ne $full.hash)
}
if ($failed) { throw "$($failed.Count) check(s) failed" }
Write-Output 'The options passed.'
