# The free camera's hold on the keys and the mouse, through a real ReShade. Run after the Release build in an x64
# Developer PowerShell. ReShade is found as frame_bench.ps1 finds it. No window shows, and no key is pressed.
param([string]$ReShade = $env:RESHADE64_DLL)
$ErrorActionPreference = 'Stop'
if (-not $ReShade -or -not (Test-Path $ReShade)) { throw 'Set RESHADE64_DLL (or -ReShade) to a ReShade64.dll with full add-on support' }
Push-Location (Join-Path $PSScriptRoot '../..')
try {
    $out = 'build_addon/input-test'
    New-Item -ItemType Directory -Force $out | Out-Null
    $objs = (Get-ChildItem -Path build_addon/Release/addon/*.obj).FullName
    & cl.exe /nologo /std:c++20 /utf-8 /MT /EHa /permissive /O2 /DNOMINMAX /DIMGUI_DISABLE_INCLUDE_IMCONFIG_H `
        /D_HAS_STD_BYTE=0 /Ireshade_addon /Ireshade_addon/sdk/include /Ireshade_addon/core /Ireshade_addon/sdk/deps/imgui /Ibuild_addon/3dm_src `
        "/Fo$out/" "/Fe$out/input.exe" qaqr/tests/mira_input.cpp $objs build_addon/Release/migoto_engine.lib `
        user32.lib gdi32.lib ole32.lib advapi32.lib d3d12.lib d3d11.lib d3dcompiler.lib dxgi.lib xinput.lib dbghelp.lib `
        shlwapi.lib psapi.lib shell32.lib uuid.lib
    if ($LASTEXITCODE) { throw 'Could not build the test' }
    Copy-Item -Force $ReShade "$out/dxgi.dll"
    "[GENERAL]`r`n[OVERLAY]`r`nTutorialProgress=4`r`n[INPUT]`r`n" | Set-Content "$out/ReShade.ini"
    "[camera]`r`ntoggle=f7`r`nforward=w`r`n" | Set-Content "$out/mira-camera.ini"
    Remove-Item Env:RESHADE_DISABLE_INPUT_HOOK -ErrorAction SilentlyContinue # frame_bench.ps1 sets it
    Push-Location $out
    try { & ./input.exe } finally { Pop-Location }
    if ($LASTEXITCODE) { throw "The input test failed ($LASTEXITCODE)" }
} finally {
    Pop-Location
}
