# Times the add-on under a real ReShade with frame_bench.cpp (WARP, no game). Run after the Release build:
#   pwsh qaqr/tests/frame_bench.ps1 -Addon a.addon64,b.addon64 -Rounds 5
# Several add-ons are run in turn, round after round, so that a slower or faster minute hits all of them; "none" is
# ReShade without the add-on. "a.addon64+modules" has the settings of the modules that are off without them (camera and
# stage), "a.addon64+nofade" has characters whole near the camera, "a.addon64+bare" those that turn the others off (match
# counts, sounds, videos). The table gives each figure's median over the rounds and its spread (max - min).
param(
    [string[]]$Addon = @(),
    [int]$Rounds = 5,
    [string]$ReShade = $env:RESHADE64_DLL,
    [string]$WwmiPackage = $env:WWMI_PACKAGE,
    [string]$Stage,
    [string]$Ini = '',            # extra lines for wwmi_dx12.ini, separated by ';'
    [string[]]$BenchArgs = @(),
    [string]$Library,             # a folder of more scripts, as Mods of a large library: times loading them, and again with F10
    [string]$Image,               # the last picture of the first round, <name>-<add-on number>.bmp
    [string]$Sample,              # one sampling profile per add-on instead of the rounds
    [string]$Memory,              # ... or what each holds at the end, <name>-<add-on number>.txt
    [switch]$KeepCache,
    [string]$Json
)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '../..')).Path
if (-not $Addon) { $Addon = @('none', "$root/build_addon/wwmi_dx12.addon64") }
$Addon = @($Addon | ForEach-Object { $_ -split ',' })
$BenchArgs = @($BenchArgs | ForEach-Object { $_ -split ' ' } | Where-Object { $_ })
if (-not $Stage) { $Stage = "$root/build_addon/bench" }
if (-not $ReShade -or -not (Test-Path $ReShade)) { throw 'Set RESHADE64_DLL (or -ReShade) to a ReShade64.dll with full add-on support' }
if (-not $WwmiPackage -or -not (Test-Path "$WwmiPackage/Core/WWMI")) { throw 'Set WWMI_PACKAGE (or -WwmiPackage) to the WWMI folder of WWMI-Package' }
$bin = "$Stage/Client/Binaries/Win64"
$exe = "$root/build_addon/frame_bench.exe"
$source = "$root/qaqr/tests/frame_bench.cpp"
if (-not (Test-Path $exe) -or (Get-Item $exe).LastWriteTimeUtc -lt (Get-Item $source).LastWriteTimeUtc) {
    $vs = & "${env:ProgramFiles(x86)}/Microsoft Visual Studio/Installer/vswhere.exe" -latest -products * -property installationPath
    $cmd = "`"$vs/VC/Auxiliary/Build/vcvars64.bat`" >nul && cl /nologo /std:c++20 /EHa /O2 /W3 /wd4577 /DUNICODE /D_UNICODE /DNOMINMAX /Fo`"$root/build_addon/frame_bench.obj`" /Fe`"$exe`" `"$source`" d3d12.lib dxgi.lib user32.lib dbghelp.lib psapi.lib"
    cmd /c $cmd
    if ($LASTEXITCODE) { throw 'Could not build frame_bench' }
}
New-Item -ItemType Directory -Force $bin, "$Stage/Client/Saved/Config/WindowsNoEditor", "$bin/wwmi_dx12/dxc" | Out-Null
if (-not (Test-Path "$Stage/WWMI/d3dx.ini")) { Copy-Item -Recurse -Force $WwmiPackage "$Stage/WWMI" }
# The library is loaded from a folder of its own, beside the Mods that the bench writes.
$config = [IO.File]::ReadAllText("$Stage/WWMI/d3dx.ini") -replace '(?m)^include_recursive = BenchLibrary\r?\n', ''
if ($Library) {
    robocopy $Library "$Stage/WWMI/BenchLibrary" /MIR /NFL /NDL /NJH /NJS /NP | Out-Null
    if ($LASTEXITCODE -ge 8) { throw 'Could not copy the library' }
    $config = $config -replace '(?m)^(include_recursive = Mods)(\r?\n)', '$1$2include_recursive = BenchLibrary$2'
    if ($config -notmatch 'BenchLibrary') { throw 'The d3dx.ini of the package does not include Mods' }
    $BenchArgs += '--keys', '60:0x79,160:0x79'
}
# The engine beeps at every load that warns of something, and would without the line too.
$config = ($config -replace '(?m)^[ \t]*show_warnings[ \t]*=.*\n', '') -replace '(?m)^(\[Logging\][ \t]*)(\r?)$', "`$1`$2`nshow_warnings = 0`$2"
if ($config -notmatch '(?m)^show_warnings = 0') { throw 'The d3dx.ini of the package has no [Logging]' }
[IO.File]::WriteAllText("$Stage/WWMI/d3dx.ini", $config)
# WWMI writes its version on the screen for half a minute after the start. The bench stands for the hours after that.
$gui = "$Stage/WWMI/Core/WWMI/GUI.ini"
if (Test-Path $gui) { [IO.File]::WriteAllText($gui, ([IO.File]::ReadAllText($gui) -replace 'if time > 30\b', 'if time > 0')) }
Copy-Item -Force $exe "$bin/frame_bench.exe"
Copy-Item -Force $ReShade "$bin/dxgi.dll"
Copy-Item -Force "$root/shaders_cso/*.cso" "$bin/wwmi_dx12/"
if (-not (Test-Path "$bin/wwmi_dx12/dxc/dxcompiler.dll")) { Copy-Item "$root/third_party/dxc/bin/x64/dxcompiler.dll" "$bin/wwmi_dx12/dxc/" }
"[GENERAL]`r`n[OVERLAY]`r`nTutorialProgress=4`r`nShowClock=0`r`nShowFPS=0`r`n[INPUT]`r`n" | Set-Content "$bin/ReShade.ini"
$env:RESHADE_DISABLE_INPUT_HOOK = '1'

$settings = @{
    modules = @{ camera = "[camera]`ntoggle=f7`n"; stage = "[stage]`nplay=f6`n" }
    nofade  = @{ camera = "[camera]`nno_fade=on`n" }
    bare    = @{ match = "remap = 0`nwatch = 0`n"; media = "[Audio]`nenabled = 0`n[Video]`nenabled = 0`n" }
}
function Invoke-Bench([string]$which, [string[]]$more) {
    $which, $with = $which -split '\+(?=modules$|nofade$|bare$)'
    Remove-Item -Force -ErrorAction SilentlyContinue "$Stage/WWMI/mira-*.ini"
    if ($with) { foreach ($m in $settings[$with].GetEnumerator()) { [IO.File]::WriteAllText("$Stage/WWMI/mira-$($m.Key).ini", $m.Value) } }
    Remove-Item -Force -ErrorAction SilentlyContinue "$bin/wwmi_dx12.addon64", "$bin/wwmi_dx12_addon.log", "$bin/ReShade.log"
    if (-not $KeepCache) { Remove-Item -Recurse -Force -ErrorAction SilentlyContinue "$bin/wwmi_dx12/cache", "$Stage/WWMI/d3dx_user.ini" }
    if ($which -ne 'none') { Copy-Item -Force $which "$bin/wwmi_dx12.addon64" }
    $lines = @('[wwmi-dx12]', 'wwmi_dir=..\..\..\WWMI') + ($Ini -split ';' | Where-Object { $_ })
    [IO.File]::WriteAllText("$bin/wwmi_dx12.ini", ($lines -join "`r`n") + "`r`n", [Text.Encoding]::Unicode)
    $a = @('--data', "$bin/wwmi_dx12", '--wwmi', "$Stage/WWMI") + $BenchArgs + $more
    $out = & "$bin/frame_bench.exe" @a
    if ($LASTEXITCODE) { throw "frame_bench failed ($LASTEXITCODE) with $which" }
    $out | Select-Object -Last 1 | ConvertFrom-Json
}

if ($Sample -or $Memory) {
    for ($i = 0; $i -lt $Addon.Count; ++$i) {
        if ($Addon[$i] -eq 'none' -and $Sample) { continue }
        $more = @('--map', [IO.Path]::ChangeExtension(($Addon[$i] -split '\+')[0], 'map'))
        $more += if ($Sample) { '--sample', "$Sample-$i" } else { '--memory', "$Memory-$i.txt" }
        $r = Invoke-Bench $Addon[$i] $more
        Write-Output "$($Addon[$i]): $($r | ConvertTo-Json -Compress)"
    }
    return
}
$all = @{}
for ($round = 0; $round -lt $Rounds; ++$round) {
    for ($k = 0; $k -lt $Addon.Count; ++$k) {
        $i = ($k + $round) % $Addon.Count
        $more = if ($Image -and $round -eq 0) { @('--image', "$Image-$i.bmp") } else { @() }
        if (-not $all[$i]) { $all[$i] = @() }
        $all[$i] += Invoke-Bench $Addon[$i] $more
    }
}
$names = $all[0][0].PSObject.Properties.Name | Where-Object { $_ -match '_ns$|_ms$|_mb$' }
$table = foreach ($name in $names) {
    $row = [ordered]@{ figure = $name }
    for ($i = 0; $i -lt $Addon.Count; ++$i) {
        $v = @($all[$i] | ForEach-Object { [double]$_.$name } | Sort-Object)
        $row["#$i"] = '{0:n1} +-{1:n1}' -f $v[[int][Math]::Floor($v.Count / 2)], (($v[-1] - $v[0]) / 2)
    }
    [pscustomobject]$row
}
($table | Format-Table -AutoSize | Out-String -Width 250).Trim()
for ($i = 0; $i -lt $Addon.Count; ++$i) { Write-Output "#$i = $($Addon[$i]); pictures: $(($all[$i].image | Sort-Object -Unique) -join ' ')" }
if ($Json) { $all.GetEnumerator() | ForEach-Object { @{ addon = $Addon[$_.Key]; runs = $_.Value } } | ConvertTo-Json -Depth 6 | Set-Content $Json }
