<#
  Builds the tray test harness (console exe) -> build\tray-harness\tray_harness.exe
  Reuses the MSVC environment cached by build.ps1 (run .\build.ps1 -Modules tray -Out build\tray once first).

    powershell -ExecutionPolicy Bypass -File src\tray\tools\build-harness.ps1 [-W4]
#>
param([switch]$W4, [string]$From = 'build\tray')
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$out = Join-Path $root 'build\tray-harness'
New-Item -ItemType Directory -Force $out | Out-Null

$envCache = Join-Path $root "$From\msvc-env.txt"
if (-not (Test-Path $envCache)) { throw "Missing $envCache - run .\build.ps1 -Out $From first." }
Get-Content $envCache | ForEach-Object {
    if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($Matches[1])" -Value $Matches[2] }
}

$src = Join-Path $root 'src'
$files = @(
    "$src\tray\tools\tray_harness.cpp",
    "$src\tray\tray_crash.cpp",
    "$src\tray\tray_autostart.cpp",
    "$src\core\util.cpp",
    "$src\core\config.cpp"
)
$warn = if ($W4) { '/W4' } else { '/W3' }
$cl = @('/nologo', '/std:c++20', '/utf-8', '/EHsc', $warn, '/permissive-', '/Zc:__cplusplus', '/Zi', '/FS', '/GS', '/O2', '/MT', '/DNDEBUG',
        '/DUNICODE', '/D_UNICODE', '/DNOMINMAX', '/D_WIN32_WINNT=0x0A00', '/DWINVER=0x0A00', '/D_CRT_SECURE_NO_WARNINGS', '/DGLIMPSE_WITH_TRAY',
        "/I$src", "/Fo$out\", "/Fd$out\vc.pdb", "/Fe$out\tray_harness.exe") + $files +
      @('/link', '/SUBSYSTEM:CONSOLE', 'user32.lib', 'gdi32.lib', 'shell32.lib', 'shlwapi.lib', 'ole32.lib', 'oleaut32.lib', 'uuid.lib',
        'advapi32.lib', 'comctl32.lib', 'windowscodecs.lib', 'propsys.lib', 'shcore.lib', 'dbghelp.lib', 'version.lib')
& cl.exe @cl
if ($LASTEXITCODE) { throw 'harness build failed' }
Write-Host "Built $out\tray_harness.exe"
