# Run after the Release build in an x64 Developer PowerShell.
$ErrorActionPreference = 'Stop'
Push-Location (Join-Path $PSScriptRoot '../..')
try {
    $deps = 'third_party/3Dmigoto/vcpkg-installed/x64-windows-static'
    $ref = 'third_party/3Dmigoto'
    $objs = (Get-ChildItem -Path build_addon/Release/addon/*.obj).FullName
    & cl.exe /nologo /std:c++20 /MT /EHa /permissive /O2 /DNOMINMAX /DUNICODE /D_UNICODE /D_HAS_STD_BYTE=0 /DMIGOTO_DX=11 `
        /DPCRE2_CODE_UNIT_WIDTH=8 /DPCRE2_STATIC /DCRC32C_STATIC /FIport_compat.h `
        /Ireshade_addon/migoto /Ibuild_addon/3dm_src /I"$ref" /I"$ref/HLSLDecompiler" /I"$ref/D3D_Shaders" `
        /I"$deps/include/directxtk" /I"$ref/ThirdPartyLibs/CRC32C" /I"$deps/include" /I"$ref/ThirdPartyLibs/WindowsSDK/um" `
        /Fobuild_addon/compat.obj /Febuild_addon/compat.exe qaqr/tests/compat.cpp $objs build_addon/Release/migoto_engine.lib `
        user32.lib gdi32.lib ole32.lib advapi32.lib d3d12.lib d3d11.lib d3dcompiler.lib dxgi.lib xinput.lib dbghelp.lib `
        shlwapi.lib psapi.lib shell32.lib uuid.lib "$deps/lib/pcre2-8.lib" "$deps/lib/DirectXTK.lib" "$deps/lib/DirectXTex.lib"
    if ($LASTEXITCODE) { throw 'Could not build the compatibility test' }
    & ./build_addon/compat.exe
    if ($LASTEXITCODE) { throw "Compatibility test failed ($LASTEXITCODE)" }
} finally {
    Pop-Location
}
