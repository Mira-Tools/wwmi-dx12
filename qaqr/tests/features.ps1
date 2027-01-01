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
    // How far apart they are: the mean over the channels of the pixels that either has something in.
    public static double Apart(string a, string b) {
        byte[] p = System.IO.File.ReadAllBytes(a), q = System.IO.File.ReadAllBytes(b);
        long sum = 0, n = 0;
        for (int i = System.BitConverter.ToInt32(p, 10); i + 3 < p.Length; i += 4) {
            if (p[i] + p[i + 1] + p[i + 2] + q[i] + q[i + 1] + q[i + 2] == 0) continue;
            for (int c = 0; c < 3; ++c) { sum += System.Math.Abs(p[i + c] - q[i + c]); ++n; }
        }
        return n == 0 ? 0 : (double)sum / n;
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
    [pscustomobject]@{ hash = $r.image; hashes = $r.hashes; answers = $r.answers; back = "$pictures/$name-back.bmp"; image = "$pictures/$name-0.bmp"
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
if (Wanted 'packs') {
    # Two mods for each character, one of them off from the start. A tool puts it in the place of the other while the
    # characters move: every picture has to be the one or the other's, and the scripts are loaded once. Then there is no
    # other mod, and the game's own characters are in between.
    function Compare-Pictures([string]$what, $run, $before, $between) {
        $turns = @()
        $wrong = @()
        $now = 'before'
        for ($f = 100; $f -lt 360; ++$f) {
            $is = if ($run.hashes[$f] -eq $before.hashes[$f]) { 'before' } elseif ($run.hashes[$f] -eq $between.hashes[$f]) { 'between' } else { $null }
            if (-not $is) { $wrong += $f } elseif ($is -ne $now) { $turns += $f; $now = $is }
        }
        Check "$what look different" ($before.hashes[300] -ne $between.hashes[300])
        Check "they change twice, in frames $($turns -join ' and ')" ($turns.Count -eq 2 -and $turns[0] -gt 150 -and $turns[1] -gt 250)
        Check "and no picture is another one$(if ($wrong) { ": frames $($wrong -join ', ')" })" (-not $wrong)
        Check 'the scripts were loaded once' ([regex]::Matches($run.log, 'PACKS: \d+ Mod folder').Count -ge 2 -and
            [regex]::Matches($run.log, 'RELOAD: parse').Count -eq 1)
    }
    foreach ($threads in 1, 3) {
        $with = "--hashes --warm 200 --frames 160 --char-threads $threads"
        $one = Run 'packs-one' $Addon '' "$with --outfits Other"
        $two = Run 'packs-two' $Addon '' "$with --outfits Bench"
        $alone = Run 'packs-alone' $Addon '' $with
        $none = Run 'packs-none' 'none' '' $with
        Check 'one that is off is as if it was not installed' ($one.hash -eq $alone.hash)
        $both = Run 'packs-switched' $Addon '' "$with --outfits Other --switch 150 --switch 250"
        Compare-Pictures "two outfits ($threads thread(s))" $both $one $two
        $gone = Run 'packs-gone' $Addon '' "$with --outfits Other --alone --switch 150 --switch 250"
        Compare-Pictures "one and the game's own ($threads thread(s))" $gone $one $none
    }
}
if (Wanted 'perf') {
    # A tool has the costs measured for a while. The bench draws 400 times, 90 times for characters, and dispatches 40
    # times a frame, and every character's draw is two of its mod's or more.
    $plain = Run 'plain' $Addon '' '--warm 300 --frames 300'
    $asked = Run 'asked' $Addon '' '--warm 300 --frames 300 --ask 150:perf --ask 590:perf'
    $p = $asked.answers[1]
    $s = $p.stages
    Check "the draws of a frame are counted ($($s.draws.calls)), and the dispatches ($($s.dispatches.calls))" (
        $s.draws.calls -ge 490 -and $s.dispatches.calls -ge 40 -and [Math]::Abs($s.present.calls - 1) -lt 0.1)
    Check "they take time: $($s.draws.ms), $($s.dispatches.ms), $($s.uploads.ms), $($s.resources.ms), $($s.present.ms) ms" (
        $s.draws.ms -gt 0 -and $s.uploads.ms -gt 0 -and $s.resources.ms -gt 0 -and $s.present.ms -gt 0 -and
        [Math]::Abs($p.mods.ms - $s.draws.ms - $s.dispatches.ms - $s.uploads.ms - $s.resources.ms - $s.present.ms) -lt 0.01)
    $bench = @($p.packs | Where-Object path -Like 'Mods\Bench*')
    Check "each of the three mods has its part ($(($bench | ForEach-Object ms) -join ', ') ms of $($p.mods.draws) draws)" (
        $bench.Count -eq 3 -and -not ($bench | Where-Object { $_.ms -le 0 -or $_.draws -lt 50 }))
    Check "and the card's memory is told ($($p.memory.mods) of $($p.memory.usage) MB)" ($p.memory.mods -gt 1 -and $p.memory.usage -gt $p.memory.mods)
    Check 'the picture is as without it' ($asked.hash -eq $plain.hash)
}
if (Wanted 'mips') {
    # Far from the camera a texel of these textures is a thirtieth of a pixel: with one level in the file the picture
    # shows one of a thousand, and with the levels made here what a file with averaged ones shows.
    $less = '--characters 1 --modded 1 --warm 300 --draws 40 --dispatches 8'
    $one = "$less --mod-texture 1024"
    $on = 'tex_mips=1;tex_mips_us=100000'
    $off = Run 'mips-off' $Addon '' "$one --mod-levels one"
    $made = Run 'mips-on' $Addon $on "$one --mod-levels one"
    $file = Run 'mips-file' $Addon '' "$one --mod-levels averaged"
    $before = [Picture]::Apart($off.image, $file.image)
    $after = [Picture]::Apart($made.image, $file.image)
    Check 'with tex_mips, textures of one level get the others' ($made.log -match 'TEXREPL .*: [1-9]\d* got their smaller levels')
    Check 'without it, nothing is made ready for that' ($off.log -notmatch 'TEXMIPS')
    Check ('far away they show their averages: {0:n2} from those, {1:n2} without' -f $after, $before) ($before -gt 4 -and $after -lt $before / 4)
    $near = "$less --mod-texture 256 --mod-levels one --zoom 24"
    $sharp = Run 'mips-near-off' $Addon '' $near
    $same = Run 'mips-near-on' $Addon $on $near
    Check 'up close not a pixel changes' ($same.log -match 'got their smaller levels' -and $same.hash -eq $sharp.hash)
}
if (Wanted 'fade') {
    foreach ($mods in '--modded 0 --morphs', '--modded 2 --skin-mod') { # without a mod, known by the stream of shape keys
        $with = "--warm 300 $mods"
        $plain = Run 'plain' $Addon '' $with
        $near = Run 'near' $Addon '' "$with --fade"
        $whole = Run 'whole' "$Addon+nofade" '' "$with --fade"
        $n = [Picture]::Differ($plain.image, $near.image, 24, 0, 0, 256, 256)
        Check "characters dissolve near the camera ($n pixels, $mods)" ($n -gt 2000)
        Check 'with no_fade they are whole' ($whole.hash -eq $plain.hash -and $whole.log -match 'NEARFADE: [12] pixel')
        Check 'and without it no shader is looked at' ($near.log -notmatch 'NEARFADE|RFXDECENSOR')
    }
}
if ($failed) { throw "$($failed.Count) check(s) failed" }
Write-Output 'The options passed.'
