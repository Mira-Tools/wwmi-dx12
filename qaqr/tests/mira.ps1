# The modules shared with the Direct3D 11 runtime, in the add-on and on the software adapter. Run after the Release
# build in an x64 Developer PowerShell. No window is opened. -Hardware measures the camera on the graphics card, whose
# upload heaps are as slow to read as in the game.
param([string[]]$Part = @('control', 'match', 'camera', 'stage', 'media'), [switch]$Hardware)
$ErrorActionPreference = 'Stop'
Push-Location (Join-Path $PSScriptRoot '../..')
try {
    $out = 'build_addon/mira-test'
    New-Item -ItemType Directory -Force $out | Out-Null
    $dxc = Join-Path $env:WindowsSdkVerBinPath 'x64/dxc.exe'
    foreach ($entry in 'vs', 'ps_base', 'ps_shadow', 'cs', 'vs_bones', 'ps_bones') {
        & $dxc -nologo -T "$($entry.Substring(0, 2))_6_0" -E $entry -Fo "$out/$entry.cso" qaqr/tests/mira_camera.hlsl
        if ($LASTEXITCODE) { throw "Could not compile the shader $entry" }
    }
    $objs = (Get-ChildItem -Path build_addon/Release/addon/*.obj).FullName
    & cl.exe /nologo /MP3 /std:c++20 /MT /EHa /permissive /O2 /DNOMINMAX /D_HAS_STD_BYTE=0 /DIMGUI_DISABLE_INCLUDE_IMCONFIG_H `
        /Ireshade_addon /Ireshade_addon/sdk/include /Ireshade_addon/core /Ireshade_addon/sdk/deps/imgui /Ibuild_addon/3dm_src `
        "/Fo$out/" "/Fe$out/mira.exe" qaqr/tests/mira.cpp qaqr/tests/mira_control.cpp qaqr/tests/mira_match.cpp qaqr/tests/mira_camera.cpp `
        qaqr/tests/mira_stage.cpp qaqr/tests/mira_media.cpp `
        $objs build_addon/Release/migoto_engine.lib user32.lib gdi32.lib ole32.lib advapi32.lib d3d12.lib d3d11.lib d3dcompiler.lib `
        dxgi.lib xinput.lib dbghelp.lib shlwapi.lib psapi.lib shell32.lib uuid.lib
    if ($LASTEXITCODE) { throw 'Could not build the test' }
    $failed = @()
    foreach ($name in $Part) {
        $more = if ($Hardware -and $name -in 'camera', 'media') { 'hardware' } else { @() }
        & "./$out/mira.exe" $name $more
        if ($LASTEXITCODE) { $failed += "$name ($LASTEXITCODE)" }
    }
    if ($failed) { throw "Failed: $($failed -join ', ')" }
} finally {
    Pop-Location
}
