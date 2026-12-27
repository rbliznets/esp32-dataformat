[CmdletBinding()]
param(
    [string]$VcVars64 = '',
    [string]$JsonInclude = ''
)

$ErrorActionPreference = 'Stop'
$component = (Resolve-Path (Join-Path $PSScriptRoot '../../..')).Path
$build = Join-Path $PSScriptRoot '../build/ota-transfer'
if (-not $JsonInclude) {
    $JsonInclude = Join-Path $component '../../managed_components/johboh__nlohmann-json/single_include'
}
if (-not (Test-Path (Join-Path $JsonInclude 'nlohmann/json.hpp'))) {
    throw 'nlohmann/json.hpp not found. Pass -JsonInclude <include directory> or install the project dependency.'
}
$JsonInclude = (Resolve-Path $JsonInclude).Path

if ($VcVars64) {
    $VcVars64 = (Resolve-Path $VcVars64).Path
} elseif (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
    if (Test-Path $vswhere) {
        $install = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
        if ($install) { $VcVars64 = Join-Path $install 'VC/Auxiliary/Build/vcvars64.bat' }
    }
    if (-not $VcVars64 -or -not (Test-Path $VcVars64)) {
        throw 'MSVC not found. Run from a developer shell or pass -VcVars64 <path to vcvars64.bat>.'
    }
}

New-Item -ItemType Directory -Force -Path $build | Out-Null
$compileCommand = Join-Path $build 'compile.cmd'
$initialize = if ($VcVars64) { "call `"$VcVars64`"`r`nif errorlevel 1 exit /b %errorlevel%" } else { '' }
$batch = @"
@echo off
$initialize
cl.exe /nologo /std:c++20 /utf-8 /EHsc /W4 /Od /I"$PSScriptRoot/stubs" /I"$PSScriptRoot/../stubs" /I"$component/include" /I"$JsonInclude" "$component/CInflateStream.cpp" "$component/COTASystem.cpp" "$component/CBufferSystem.cpp" "$PSScriptRoot/ota_transfer_tests.cpp" /Fe:ota_transfer_tests.exe
exit /b %errorlevel%
"@
[System.IO.File]::WriteAllText($compileCommand, $batch.Replace("`r`n", "`n").Replace("`n", "`r`n"), [System.Text.Encoding]::ASCII)
Push-Location (Resolve-Path $build).Path
try {
    & $env:ComSpec /d /c "`"$compileCommand`""
    if ($LASTEXITCODE -ne 0) { throw "OTA transfer test compilation failed ($LASTEXITCODE)." }
    foreach ($scenario in @('stream', 'combined-end', 'buffer', 'file-buffer', 'trial-confirm', 'trial-timeout',
                            'trial-no-timer', 'trial-confirm-error', 'trial-lost-selection', 'ota-state-not-found',
                            'zip-zlib', 'zip-gzip', 'zip-errors', 'zip-buffer')) {
        & '.\ota_transfer_tests.exe' $scenario
        if ($LASTEXITCODE -ne 0) { throw "OTA transfer scenario $scenario failed ($LASTEXITCODE)." }
    }
} finally {
    Pop-Location
}
