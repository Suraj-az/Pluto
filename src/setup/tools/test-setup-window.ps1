<#
  Builds and runs the Setup window test (src\setup\tools\setup_interaction_test.cpp) on a private desktop: every page at 100 to 200 %
  and with a very long folder, the opening animation, focus order, keyboard, start fresh, failure, cancel, small screens, the
  changelog while Setup is busy, and the global shortcut. Setup's entry point and install actions never run.

    powershell -ExecutionPolicy Bypass -File src\setup\tools\test-setup-window.ps1 [-Out build\setup-window-test] [-Pictures <folder>]

  Windows PowerShell 5.1 compatible; keep this file ASCII-only.
#>
param([string]$Out = 'build\setup-window-test', [string]$Pictures = '')
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$src = Join-Path $root 'src'
if (-not [IO.Path]::IsPathRooted($Out)) { $Out = Join-Path $root $Out }
if (-not $Pictures) { $Pictures = Join-Path $Out 'pages' }
if (-not [IO.Path]::IsPathRooted($Pictures)) { $Pictures = Join-Path $root $Pictures }
New-Item -ItemType Directory -Force $Out, $Pictures | Out-Null
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'MSVC (VC.Tools.x86.x64) not found.' }
$vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
$exe = Join-Path $Out 'setup_window_test.exe'
$bat = Join-Path $Out 'build.cmd'
$libs = 'user32.lib gdi32.lib shell32.lib shlwapi.lib ole32.lib oleaut32.lib uuid.lib advapi32.lib comctl32.lib windowscodecs.lib cabinet.lib ' +
        'd2d1.lib d3d11.lib dcomp.lib dxguid.lib dwrite.lib dwmapi.lib version.lib'
$files = ('setup\tools\setup_interaction_test.cpp', 'setup\setup_changelog.cpp', 'setup\setup_engine.cpp', 'setup\setup_confetti.cpp', 'ui\ui.cpp', 'ui\ui_tree.cpp', 'core\util.cpp',
          'core\keymap.cpp' | ForEach-Object { "`"$src\$_`"" }) -join ' '
@(
    '@echo off',
    "call `"$vcvars`" >nul 2>nul || exit /b 1",
    ("cl /nologo /std:c++20 /utf-8 /EHsc /W3 /O1 /Gy /MP /permissive- /Zc:__cplusplus /DUNICODE /D_UNICODE /DNOMINMAX /D_WIN32_WINNT=0x0A00 " +
     "/DWINVER=0x0A00 /D_CRT_SECURE_NO_WARNINGS /DPLUTO_SETUP /I`"$src`" /Fo`"$Out\\`" /Fe`"$exe`" $files /link /SUBSYSTEM:CONSOLE /OPT:REF $libs")
) | Set-Content -Encoding ASCII $bat
& cmd.exe /c "`"$bat`""
if ($LASTEXITCODE) { throw 'compile failed (setup_interaction_test)' }
$p = Start-Process $exe -ArgumentList "`"$Pictures`"" -NoNewWindow -PassThru
$null = $p.Handle
if (-not $p.WaitForExit(300000)) { & taskkill.exe /T /F /PID $p.Id | Out-Null; throw 'timed out' }
exit $p.ExitCode
