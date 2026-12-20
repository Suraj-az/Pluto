<#
  Builds and runs the confetti burst test (src\setup\tools\setup_confetti_test.cpp). It runs on a private desktop:
  nothing shows on the screen, no key is pressed, and Setup itself is never started.

    powershell -ExecutionPolicy Bypass -File src\setup\tools\test-confetti.ps1 [-Out build\confetti-test] [-Pictures <folder>] [-BuildOnly]

  Windows PowerShell 5.1 compatible; keep this file ASCII-only.
#>
param([string]$Out = 'build\confetti-test', [string]$Pictures = '', [switch]$BuildOnly)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$src = Join-Path $root 'src'
if (-not [IO.Path]::IsPathRooted($Out)) { $Out = Join-Path $root $Out }
New-Item -ItemType Directory -Force $Out | Out-Null
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'MSVC (VC.Tools.x86.x64) not found.' }
$vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
$exe = Join-Path $Out 'setup_confetti_test.exe'
$bat = Join-Path $Out 'build.cmd'
$libs = 'user32.lib gdi32.lib shell32.lib shlwapi.lib ole32.lib oleaut32.lib uuid.lib advapi32.lib d2d1.lib d3d11.lib dcomp.lib dxguid.lib ' +
        'dwrite.lib windowscodecs.lib dwmapi.lib psapi.lib'
@(
    '@echo off',
    "call `"$vcvars`" >nul 2>nul || exit /b 1",
    ("cl /nologo /std:c++20 /utf-8 /EHsc /W3 /O2 /MT /permissive- /Zc:__cplusplus /DUNICODE /D_UNICODE /DNOMINMAX /D_WIN32_WINNT=0x0A00 " +
     "/DWINVER=0x0A00 /D_CRT_SECURE_NO_WARNINGS /DPLUTO_SETUP /I`"$src`" /Fo`"$Out\\`" /Fe`"$exe`" " +
     "`"$src\setup\tools\setup_confetti_test.cpp`" `"$src\ui\ui.cpp`" `"$src\core\util.cpp`" /link /SUBSYSTEM:CONSOLE $libs")
) | Set-Content -Encoding ASCII $bat
& cmd.exe /c "`"$bat`""
if ($LASTEXITCODE) { throw 'compile failed (setup_confetti_test)' }
if ($BuildOnly) { Write-Host "Built $exe"; exit 0 }
if ($Pictures -and -not [IO.Path]::IsPathRooted($Pictures)) { $Pictures = Join-Path $root $Pictures }
if ($Pictures) { & $exe $Pictures } else { & $exe }
exit $LASTEXITCODE
