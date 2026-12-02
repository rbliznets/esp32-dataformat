[CmdletBinding()]
param(
    [string]$VcVars64 = '',
    [string]$NlohmannInclude = ''
)

$ErrorActionPreference = 'Stop'
$component = (Resolve-Path (Join-Path $PSScriptRoot '../../..')).Path
if (-not $NlohmannInclude) {
    $NlohmannInclude = Join-Path $component '../../managed_components/johboh__nlohmann-json/single_include'
}
$NlohmannInclude = (Resolve-Path $NlohmannInclude).Path

if ($VcVars64) {
    $VcVars64 = (Resolve-Path $VcVars64).Path
} elseif (-not (Get-Command cl.exe -ErrorAction SilentlyContinue)) {
    $vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio/Installer/vswhere.exe'
    if (Test-Path -LiteralPath $vswhere) {
        $VcVars64 = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -find 'VC\Auxiliary\Build\vcvars64.bat' | Select-Object -First 1
    }
    if (-not $VcVars64) {
        throw 'MSVC not found. Run in a developer shell or pass -VcVars64 <path-to-vcvars64.bat>.'
    }
}

$build = Join-Path $PSScriptRoot '../build/ota-storage'
$stubs = Join-Path $build 'stubs'
New-Item -ItemType Directory -Force -Path (Join-Path $stubs 'freertos') | Out-Null
foreach ($header in @('dirent.h', 'esp_littlefs.h', 'esp_log.h', 'esp_partition.h', 'esp_rom_crc.h', 'esp_system.h', 'esp_task_wdt.h', 'nvs.h', 'nvs_flash.h', 'freertos/FreeRTOS.h', 'freertos/semphr.h')) {
    Set-Content -LiteralPath (Join-Path $stubs $header) -Value '#include "storage_stubs.h"' -Encoding Ascii
}

$initialize = if ($VcVars64) { "call `"$VcVars64`"`r`nif errorlevel 1 exit /b %errorlevel%" } else { '' }
$batch = @"
@echo off
$initialize
cl.exe /nologo /std:c++20 /EHsc /wd4477 /I"$stubs" /I"$PSScriptRoot" /I"$PSScriptRoot/../stubs" /I"$component/include" /I"$NlohmannInclude" "$component/CNvsSystem.cpp" "$component/CLittlefsSystem.cpp" "$component/CStorageTrial.cpp" "$PSScriptRoot/storage_probes.cpp" /Fe:storage_probes.exe
exit /b %errorlevel%
"@
$batchPath = Join-Path $build 'compile-host.cmd'
Set-Content -LiteralPath $batchPath -Value $batch -Encoding Ascii
Push-Location $build
try {
    & $env:ComSpec /d /c "`"$batchPath`""
    if ($LASTEXITCODE -ne 0) { throw "MSVC failed (exit $LASTEXITCODE)." }
    & (Join-Path $build 'storage_probes.exe')
    if ($LASTEXITCODE -ne 0) { throw "OTA storage probe tests failed (exit $LASTEXITCODE)." }
} finally {
    Pop-Location
}
