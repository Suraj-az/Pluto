<#
  Builds PlutoSetup.exe: the installer / updater / uninstaller with the program files embedded.

    powershell -ExecutionPolicy Bypass -File installer\build-setup.ps1 [-BuildDir build\Release] [-Out build\setup] [-Config Release]

  -BuildDir  folder with the Pluto.exe to ship (default build\Release; build it first with .\build.ps1)
  -Out       output folder (default build\setup) -> <Out>\PlutoSetup.exe

  Payload (LZMS blocks, embedded as RCDATA "PAYLOAD"): Pluto.exe, libmpv-2.dll, pdfium.dll, THIRD-PARTY.txt,
  licenses\pdfium\*. The DLLs come from BuildDir, or from third_party\ if BuildDir doesn't have them.
  The setup exe itself compiles src\setup\*.cpp + src\ui\ui.cpp + src\core\util.cpp + src\files\fil_zip.cpp
  (it is not part of build.ps1's module loop).

  Windows PowerShell 5.1 compatible; keep this file ASCII-only.
#>
param([string]$BuildDir = '', [string]$Out = '', [ValidateSet('Release', 'Debug')] [string]$Config = 'Release',
      [switch]$VerifyStageOnly, [string]$ExpectedSignerThumbprint = '')
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$src = Join-Path $root 'src'
function Resolve-Rel([string]$p, [string]$def) {
    if (-not $p) { return (Join-Path $root $def) }
    if ([IO.Path]::IsPathRooted($p)) { return $p }
    return (Join-Path $root $p)
}
$rel = Resolve-Rel $BuildDir 'build\Release'
$Out = Resolve-Rel $Out 'build\setup'
New-Item -ItemType Directory -Force $Out | Out-Null
$sw = [Diagnostics.Stopwatch]::StartNew()

# ---- version (single source: src\core\version.h)
$vh = Get-Content (Join-Path $src 'core\version.h') -Raw
if ($vh -notmatch '#define\s+GLIMPSE_VERSION_STR\s+"([^"]+)"') { throw 'GLIMPSE_VERSION_STR not found in version.h' }
$Version = $Matches[1]

# ---- payload
$sources = [ordered]@{
    'Pluto.exe'  = @((Join-Path $rel 'Pluto.exe'))
    'libmpv-2.dll' = @((Join-Path $rel 'libmpv-2.dll'), (Join-Path $root 'third_party\mpv\libmpv-2.dll'))
    'pdfium.dll'   = @((Join-Path $rel 'pdfium.dll'), (Join-Path $root 'third_party\pdfium\bin\pdfium.dll'))
    'ffmpeg.exe'   = @((Join-Path $rel 'ffmpeg.exe'), (Join-Path $root 'third_party\ffmpeg\ffmpeg.exe'))
    'ffprobe.exe'  = @((Join-Path $rel 'ffprobe.exe'), (Join-Path $root 'third_party\ffmpeg\ffprobe.exe'))
    'PlutoHook64.dll' = @((Join-Path $rel 'PlutoHook64.dll'))
    'PlutoThumbs64.dll' = @((Join-Path $rel 'PlutoThumbs64.dll'))
    'PlutoHook32.dll' = @((Join-Path $rel 'PlutoHook32.dll'))
    'PlutoHook32.exe' = @((Join-Path $rel 'PlutoHook32.exe'))
    'THIRD-PARTY.txt' = @((Join-Path $root 'installer\THIRD-PARTY.txt'))
}
$stage = Join-Path $Out 'payload'
if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
New-Item -ItemType Directory -Force $stage | Out-Null
foreach ($f in $sources.Keys) {
    $pick = $sources[$f] | Where-Object { Test-Path $_ } | Select-Object -First 1
    if (-not $pick) { throw "missing $f (looked in: $($sources[$f] -join ', ')) - build first (.\build.ps1) / run tools\fetch-deps.ps1" }
    Copy-Item -LiteralPath $pick -Destination (Join-Path $stage $f)
}
$lic = Join-Path $stage 'licenses\pdfium'
New-Item -ItemType Directory -Force $lic | Out-Null
Copy-Item (Join-Path $root 'third_party\pdfium\LICENSE') $lic
Copy-Item (Join-Path $root 'third_party\pdfium\licenses\*') $lic
$licF = Join-Path $stage 'licenses\ffmpeg'
New-Item -ItemType Directory -Force $licF | Out-Null
Copy-Item (Join-Path $root 'third_party\ffmpeg\LICENSE') $licF

& (Join-Path $PSScriptRoot 'verify-stage.ps1') -Stage $stage -ExpectedSignerThumbprint $ExpectedSignerThumbprint -Inventory (Join-Path $Out 'payload-inventory.json')

$exeVer = (Get-Item (Join-Path $stage 'Pluto.exe')).VersionInfo.FileVersion
if ($exeVer -ne $Version) { throw "Pluto.exe in $rel is version '$exeVer' but version.h says '$Version' - rebuild with .\build.ps1" }

if ($VerifyStageOnly) { Write-Host "Verified payload inputs for $Version"; return }

# Solid payload ("PLZ1", read by src\setup\setup_engine.cpp): blocks of 64 MB packed with LZMS. The pieces of ffmpeg.exe
# and ffprobe.exe take turns, so each block holds the same parts of both. Packed blocks are cached by their content:
# the big files rarely change, so a normal build packs only the last block.
Add-Type -TypeDefinition (Get-Content (Join-Path $PSScriptRoot 'PayloadPacker.cs') -Raw)
$payload = Join-Path $Out 'payload.plz'
$report = [PlutoPayload]::Pack($stage, $payload, (Join-Path $Out 'payload-cache'))
Write-Host $report

# ---- MSVC environment (same cache format as build.ps1)
$envCache = Join-Path $Out 'msvc-env.txt'
if (-not (Test-Path $envCache) -or (Get-Item $envCache).LastWriteTime -lt (Get-Date).AddDays(-7)) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $vs) { throw 'MSVC (VC.Tools.x86.x64) not found. Install Visual Studio Build Tools with the C++ workload.' }
    $vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
    cmd /c "`"$vcvars`" >nul 2>nul && set" | Set-Content -Encoding UTF8 $envCache
    if (-not (Select-String -Path $envCache -Pattern '^VCToolsInstallDir=' -Quiet)) { Remove-Item $envCache; throw 'vcvars64.bat failed' }
}
Get-Content $envCache | ForEach-Object {
    if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($Matches[1])" -Value $Matches[2] }
}

# ---- compile + link
$objDir = Join-Path $Out 'obj'
New-Item -ItemType Directory -Force $objDir | Out-Null
$cpps = @(Get-ChildItem (Join-Path $src 'setup') -Filter *.cpp -File | ForEach-Object FullName) +
        @("$src\ui\ui.cpp", "$src\core\util.cpp")
$cl = @('/nologo', '/c', '/std:c++20', '/utf-8', '/EHsc', '/W3', '/permissive-', '/Zc:__cplusplus', '/MP', '/Zi', '/FS', '/GS',
        '/DUNICODE', '/D_UNICODE', '/DNOMINMAX', '/D_WIN32_WINNT=0x0A00', '/DWINVER=0x0A00', '/D_CRT_SECURE_NO_WARNINGS', '/DPLUTO_SETUP',
        "/I$src", "/Fo$objDir\", "/Fd$objDir\vc.pdb")
if ($Config -eq 'Release') { $cl += @('/O2', '/Oi', '/Gy', '/Gw', '/MT', '/DNDEBUG') } else { $cl += @('/Od', '/MTd', '/RTC1', '/D_DEBUG') }
& cl.exe @($cl + $cpps)
if ($LASTEXITCODE) { throw 'compile failed (setup)' }
$objs = $cpps | ForEach-Object { Join-Path $objDir ([IO.Path]::GetFileNameWithoutExtension($_) + '.obj') }

$res = Join-Path $objDir 'setup.res'
& rc.exe /nologo /I"$src\setup" /I"$src" /I"$Out" /fo"$res" (Join-Path $src 'setup\setup.rc')
if ($LASTEXITCODE) { throw 'rc failed (setup.rc)' }

$exe = Join-Path $Out 'PlutoSetup.exe'
$libs = 'user32.lib gdi32.lib shell32.lib shlwapi.lib ole32.lib oleaut32.lib uuid.lib advapi32.lib comctl32.lib ' +
        'cabinet.lib d2d1.lib d3d11.lib dcomp.lib dxguid.lib dwrite.lib windowscodecs.lib dwmapi.lib version.lib'
$link = @('/nologo', "/OUT:$exe", '/SUBSYSTEM:WINDOWS', '/DEBUG', "/PDB:$Out\PlutoSetup.pdb", '/PDBALTPATH:PlutoSetup.pdb', '/MANIFEST:NO', '/DYNAMICBASE', '/NXCOMPAT', '/LARGEADDRESSAWARE')
if ($Config -eq 'Release') { $link += @('/OPT:REF', '/OPT:ICF') }
& link.exe @($link + $objs + @($res) + ($libs -split ' '))
if ($LASTEXITCODE) { throw 'link failed (setup)' }

Write-Host ("Built {0} ({1:n1} MB, Pluto {2}) in {3:n1}s" -f $exe, ((Get-Item $exe).Length / 1MB), $Version, $sw.Elapsed.TotalSeconds)
