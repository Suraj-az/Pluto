<#
  Builds and runs the menu motion test (src\ui\tools\menu_motion_test.cpp): records every frame while the popup menu opens and
  checks for flashes and jumps. Needs an unlocked desktop; a small window shows for a few seconds. Keep this file ASCII-only.

    powershell -ExecutionPolicy Bypass -File src\ui\tools\test-menu-motion.ps1 [-Out build\menu-motion] [-Theme dark|light] [-Menus 4]
#>
param([string]$Out = 'build\menu-motion', [string]$Theme = 'dark', [int]$Menus = 4)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$src = Join-Path $root 'src'
if (-not [IO.Path]::IsPathRooted($Out)) { $Out = Join-Path $root $Out }
New-Item -ItemType Directory -Force $Out | Out-Null
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'MSVC (VC.Tools.x86.x64) not found.' }
$vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
$exe = Join-Path $Out 'menu_motion_test.exe'
$bat = Join-Path $Out 'build.cmd'
$libs = 'user32.lib gdi32.lib shell32.lib shlwapi.lib ole32.lib oleaut32.lib uuid.lib advapi32.lib comctl32.lib windowscodecs.lib dxgi.lib ' +
        'd2d1.lib d3d11.lib dcomp.lib dxguid.lib dwrite.lib dwmapi.lib version.lib'
$files = ('ui\tools\menu_motion_test.cpp', 'ui\popup_menu.cpp', 'ui\ui.cpp', 'ui\ui_tree.cpp', 'core\util.cpp' | ForEach-Object { "`"$src\$_`"" }) -join ' '
@(
    '@echo off',
    "call `"$vcvars`" >nul 2>nul || exit /b 1",
    ("cl /nologo /std:c++20 /utf-8 /EHsc /W3 /O2 /Gy /MP /permissive- /Zc:__cplusplus /DUNICODE /D_UNICODE /DNOMINMAX /D_WIN32_WINNT=0x0A00 " +
     "/DWINVER=0x0A00 /D_CRT_SECURE_NO_WARNINGS /DPLUTO_SETUP /I`"$src`" /Fo`"$Out\\`" /Fe`"$exe`" $files /link /SUBSYSTEM:CONSOLE /OPT:REF $libs")
) | Set-Content -Encoding ASCII $bat
& cmd.exe /c "`"$bat`""
if ($LASTEXITCODE) { throw 'compile failed (menu_motion_test)' }
$p = Start-Process $exe -ArgumentList "`"$Out\frames`" $Theme $Menus" -NoNewWindow -PassThru
$null = $p.Handle
if (-not $p.WaitForExit(120000)) { & taskkill.exe /T /F /PID $p.Id | Out-Null; throw 'timed out' }
exit $p.ExitCode
