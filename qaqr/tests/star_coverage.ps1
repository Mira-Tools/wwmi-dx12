# Run in an x64 Developer PowerShell. The dump is optional and stays outside the source tree.
param([string]$Dump, [string]$ExpectedSites)
$ErrorActionPreference = 'Stop'
if ($Dump) { $Dump = (Resolve-Path -LiteralPath $Dump).Path }
if ($ExpectedSites) {
    if (!$Dump) { throw '-ExpectedSites needs a dump folder' }
    $ExpectedSites = (Resolve-Path -LiteralPath $ExpectedSites).Path
}
Push-Location (Join-Path $PSScriptRoot '../..')
try {
    New-Item -ItemType Directory -Path ./build_addon -Force | Out-Null
    $src = 'reshade_addon/rabbitfx'
    & cl.exe /nologo /std:c++20 /MT /EHsc /O2 /DNOMINMAX /Fobuild_addon\ /Febuild_addon/star_check.exe `
        qaqr/tests/star_check.cpp qaqr/tests/star_render.cpp "$src/dxil_text.cpp" "$src/regex_dxil.cpp" "$src/star_coverage.cpp" d3d12.lib dxgi.lib
    if ($LASTEXITCODE) { throw 'Could not build the star coverage test' }
    if ($Dump) { & ./build_addon/star_check.exe $Dump } else { & ./build_addon/star_check.exe }
    if ($LASTEXITCODE) { throw "Star coverage test failed ($LASTEXITCODE)" }
    if ($ExpectedSites) {
        # Compare only after the transformer has finished. The oracle never enters its process.
        $expected = @{}
        foreach ($row in Import-Csv -LiteralPath $ExpectedSites) {
            $expected[$row.dx12_cache_name + '.ps.cso'] += 1
        }
        $actual = Import-Csv -LiteralPath ./build_addon/star-results.csv
        foreach ($row in $actual) {
            if ([int]$row.gates -ne [int]$expected[$row.file]) { throw "Unexpected gate count for $($row.file)" }
            $expected.Remove($row.file)
        }
        if ($expected.Count) { throw "Missing samples: $($expected.Keys -join ', ')" }
        Write-Output "Per-shader site counts matched for $($actual.Count) files."
    }
} finally {
    Pop-Location
}
