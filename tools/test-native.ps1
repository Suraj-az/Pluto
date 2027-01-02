# Console regressions against the same release objects as test-all.
param([Parameter(Mandatory)][string]$Build, [Parameter(Mandatory)][string]$Out,
      [Parameter(Mandatory)][string]$TestData, [Parameter(Mandatory)][string]$Python)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
Set-Location $root
. "$PSScriptRoot\msvc-env.ps1"
Initialize-PlutoMsvc
New-Item -ItemType Directory -Path $Out | Out-Null
$Out = (Resolve-Path $Out).Path
$Build = (Resolve-Path $Build).Path
$flags = '/nologo','/std:c++20','/utf-8','/EHsc','/W3','/permissive-','/Zc:__cplusplus','/MT','/O2',
    '/DUNICODE','/D_UNICODE','/DNOMINMAX','/D_WIN32_WINNT=0x0A00','/DWINVER=0x0A00','/D_CRT_SECURE_NO_WARNINGS',"/I$root\src"
function Build-Check([string]$Source) {
    $name = [IO.Path]::GetFileNameWithoutExtension($Source)
    & cl.exe @flags "/Fo$Out\$name.obj" "/Fe$Out\$name.exe" "src\$Source" /link user32.lib ole32.lib shell32.lib advapi32.lib shlwapi.lib uuid.lib gdi32.lib
    if ($LASTEXITCODE) { throw "Building $name failed" }
}
Build-Check 'setup\tools\setup_paths_test.cpp'
Build-Check 'shell\tools\clipboard_test.cpp'

Build-Check 'thumbs\tools\thumb_reg_test.cpp'
Build-Check 'thumbs\tools\thumb_fallback_test.cpp'
Build-Check 'thumbs\tools\thumb_test.cpp'
& "$root\src\tray\tools\build-appwin-harness.ps1" -From (Resolve-Path $Build -Relative) -Source 'src\edit\tools\edit_save_test.cpp'
Copy-Item "$root\build\appwin-harness\edit_save_test.exe" $Out
# The transfer test includes file_drag.cpp with a local clipboard double.
& "$root\src\tray\tools\build-appwin-harness.ps1" -From (Resolve-Path $Build -Relative) -Source 'src\core\tools\file_drag_test.cpp'
Copy-Item "$root\build\appwin-harness\file_drag_test.exe" $Out
& $Python "$PSScriptRoot\test-native.py" $Out $Build $TestData
if ($LASTEXITCODE) { throw 'Native checks failed' }
