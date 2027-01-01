# Run after the Release build in an x64 Developer PowerShell.
param([string]$StarIni, [string]$StarPS)
$ErrorActionPreference = 'Stop'
if ($StarIni -or $StarPS) {
    $StarIni = (Resolve-Path -LiteralPath $StarIni).Path
    $StarPS = (Resolve-Path -LiteralPath $StarPS).Path
}
Push-Location (Join-Path $PSScriptRoot '../..')
try {
    $ref = 'third_party/3Dmigoto'
    $objs = (Get-ChildItem -Path build_addon/Release/addon/*.obj).FullName
    & cl.exe /nologo /std:c++20 /MT /EHa /permissive /O2 /DNOMINMAX /DUNICODE /D_UNICODE /D_HAS_STD_BYTE=0 /DMIGOTO_DX=11 `
        /DPCRE2_CODE_UNIT_WIDTH=8 /DPCRE2_STATIC /DCRC32C_STATIC /FIport_compat.h `
        /Ireshade_addon/sdk/include /Ireshade_addon/sdk/deps/imgui /Ireshade_addon/migoto /Ibuild_addon/3dm_src /I"$ref" /I"$ref/HLSLDecompiler" /I"$ref/D3D_Shaders" `
        /Ithird_party/DirectXTK/Inc /Ithird_party/DirectXTex/DirectXTex /I"$ref/ThirdPartyLibs/CRC32C" /Ibuild_addon/pcre2 `
        /Fobuild_addon\ /Febuild_addon/compat.exe qaqr/tests/compat.cpp qaqr/tests/regex_mask.cpp qaqr/tests/regex_queue.cpp qaqr/tests/cb_region.cpp qaqr/tests/outline_scale.cpp qaqr/tests/look_file.cpp $objs build_addon/Release/migoto_engine.lib `
        user32.lib gdi32.lib ole32.lib advapi32.lib d3d12.lib d3d11.lib d3dcompiler.lib dxgi.lib xinput.lib dbghelp.lib `
        shlwapi.lib psapi.lib shell32.lib uuid.lib
    if ($LASTEXITCODE) { throw 'Could not build the compatibility test' }
    if ($StarIni) { & ./build_addon/compat.exe $StarIni $StarPS } else { & ./build_addon/compat.exe }
    if ($LASTEXITCODE) { throw "Compatibility test failed ($LASTEXITCODE)" }
    & ./build_addon/compat.exe regions
    if ($LASTEXITCODE) { throw "Constant buffer region test failed ($LASTEXITCODE)" }
    & cl.exe /nologo /std:c++20 /EHsc /O2 /DNOMINMAX /Ireshade_addon/sdk/include /Ireshade_addon/sdk/deps/imgui `
        /Ibuild_addon/3dm_src /Fobuild_addon/pairs.obj /Febuild_addon/pairs.exe qaqr/tests/pairs.cpp
    if ($LASTEXITCODE) { throw 'Could not build the shader pair test' }
    & ./build_addon/pairs.exe
    if ($LASTEXITCODE) { throw "Shader pair test failed ($LASTEXITCODE)" }
    & cl.exe /nologo /std:c++20 /EHsc /O2 /MT /DNOMINMAX /Ireshade_addon /I"$ref/DirectX11" /Fobuild_addon\ /Febuild_addon/near_fade.exe qaqr/tests/near_fade.cpp `
        reshade_addon/rabbitfx/dxil_text.cpp reshade_addon/rabbitfx/rfx_dxil.cpp reshade_addon/rabbitfx/fade_dxil.cpp d3d12.lib dxgi.lib
    if ($LASTEXITCODE) { throw 'Could not build the near fade test' }
    & ./build_addon/near_fade.exe
    if ($LASTEXITCODE) { throw "Near fade test failed ($LASTEXITCODE)" }
} finally {
    Pop-Location
}
