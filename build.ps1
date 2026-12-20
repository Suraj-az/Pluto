<#
  Pluto build script (MSVC, no CMake needed).

    .\build.ps1                         # Release, all modules -> build\Release\Pluto.exe
    .\build.ps1 -Config Debug
    .\build.ps1 -Modules image          # core + only the image module (others compiled out)
    .\build.ps1 -Modules media,docs -Out build\media
    .\build.ps1 -Clean
    .\build.ps1 -UpdateTest -Out build\update-test   # looks for updates where PLUTO_UPDATE_BASE says; never release it

  Modules: shell, media, image, docs, files, project, tray, model, edit, unreal. Each module is the folder src\<name>; every .cpp/.c/.rc
  in it is compiled and GLIMPSE_WITH_<NAME> is defined. core and app are always built.
  Separate -Out folders let several builds run at the same time.
#>
param(
    [ValidateSet('Release', 'Debug')] [string]$Config = 'Release',
    [string[]]$Modules = @('shell', 'media', 'image', 'docs', 'files', 'project', 'tray', 'model', 'edit', 'unreal'),
    [string]$Out = '',
    [switch]$UpdateTest,
    [switch]$Clean
)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
if (-not $Out) { $Out = Join-Path $root "build\$Config" }
elseif (-not [IO.Path]::IsPathRooted($Out)) { $Out = Join-Path $root $Out }
if ($Clean -and (Test-Path $Out)) { Remove-Item -Recurse -Force $Out }
New-Item -ItemType Directory -Force $Out | Out-Null

# ---- MSVC environment (cached per output folder for speed)
$envCache = Join-Path $Out 'msvc-env.txt'
if (-not (Test-Path $envCache) -or (Get-Item $envCache).LastWriteTime -lt (Get-Date).AddDays(-7)) {
    $vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
    $vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
    if (-not $vs) { throw 'MSVC (VC.Tools.x86.x64) not found. Install Visual Studio Build Tools with the C++ workload.' }
    $vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
    $env:PATH = "$(Split-Path $vswhere);$env:PATH"
    cmd /c "`"$vcvars`" >nul 2>nul && set" | Set-Content -Encoding UTF8 $envCache
    if (-not (Select-String -Path $envCache -Pattern '^VCToolsInstallDir=' -Quiet)) { Remove-Item $envCache; throw 'vcvars64.bat failed' }
}
Get-Content $envCache | ForEach-Object {
    if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($Matches[1])" -Value $Matches[2] }
}

$Modules = @($Modules | ForEach-Object { $_ -split ',' } | ForEach-Object { $_.Trim().ToLower() } | Where-Object { $_ })
$known = 'shell', 'media', 'image', 'docs', 'files', 'project', 'tray', 'model', 'edit', 'unreal'
foreach ($m in $Modules) { if ($known -notcontains $m) { throw "Unknown module '$m' (known: $($known -join ', '))" } }
# unreal reuses the image module's zoom view for texture sources
if ($Modules -contains 'unreal' -and $Modules -notcontains 'image') { $Modules += 'image' }

$src = Join-Path $root 'src'
$defs = @('/DUNICODE', '/D_UNICODE', '/DNOMINMAX', '/D_WIN32_WINNT=0x0A00', '/DWINVER=0x0A00', '/D_CRT_SECURE_NO_WARNINGS')
foreach ($m in $Modules) { $defs += "/DGLIMPSE_WITH_$($m.ToUpper())" }
if ($UpdateTest) { $defs += '/DPLUTO_UPDATE_TEST' }
$incs = @("/I`"$src`"", "/I`"$root\third_party\mpv\include`"", "/I`"$root\third_party\pdfium\include`"", "/I`"$root\third_party\model`"", "/I`"$root\third_party\draco\src`"")
$common = @('/nologo', '/c', '/std:c++20', '/utf-8', '/EHsc', '/W3', '/permissive-', '/Zc:__cplusplus', '/MP', '/Zi', '/FS', '/GS')
if ($Config -eq 'Release') { $common += @('/O2', '/Oi', '/Gy', '/Gw', '/MT', '/DNDEBUG') }
else { $common += @('/Od', '/MTd', '/RTC1', '/D_DEBUG') }

$dirs = @('core', 'ui', 'app') + $Modules
$objs = @()
$resList = @()
$sw = [Diagnostics.Stopwatch]::StartNew()
foreach ($d in $dirs) {
    $dir = Join-Path $src $d
    if (-not (Test-Path $dir)) { continue }
    $cpps = @(Get-ChildItem $dir -Filter *.cpp -File | ForEach-Object FullName)
    $objDir = Join-Path $Out "obj\$d"
    New-Item -ItemType Directory -Force $objDir | Out-Null
    if ($cpps.Count) {
        $clArgs = $common + $defs + $incs + @("/Fo$objDir\", "/Fd$objDir\vc.pdb") + $cpps
        # The AV editor's optimized C++ object exceeds the standard COFF section count.
        if ($d -eq 'edit') { $clArgs += '/bigobj' }
        & cl.exe @clArgs
        if ($LASTEXITCODE) { throw "compile failed in src\$d" }
        $objs += $cpps | ForEach-Object { Join-Path $objDir ([IO.Path]::GetFileNameWithoutExtension($_) + '.obj') }
    }
    # Plain C sources (single-file C libraries such as ufbx, wrapped by a module .c file).
    $cs = @(Get-ChildItem $dir -Filter *.c -File | ForEach-Object FullName)
    if ($cs.Count) {
        $cCommon = $common | Where-Object { $_ -notin '/std:c++20', '/permissive-', '/Zc:__cplusplus', '/EHsc' }
        $clArgs = $cCommon + @('/std:c17', '/TC') + $defs + $incs + @("/Fo$objDir\", "/Fd$objDir\vc.pdb") + $cs
        & cl.exe @clArgs
        if ($LASTEXITCODE) { throw "C compile failed in src\$d" }
        $objs += $cs | ForEach-Object { Join-Path $objDir ([IO.Path]::GetFileNameWithoutExtension($_) + '.obj') }
    }
    foreach ($rc in Get-ChildItem $dir -Filter *.rc -File) {
        $res = Join-Path $objDir ($rc.BaseName + '.res')
        & rc.exe /nologo /I"$dir" /I"$src" /fo"$res" $rc.FullName
        if ($LASTEXITCODE) { throw "rc failed: $($rc.Name)" }
        $resList += $res
    }
}

$exe = Join-Path $Out 'Pluto.exe'
$libs = 'user32.lib gdi32.lib shell32.lib shlwapi.lib ole32.lib oleaut32.lib uuid.lib advapi32.lib comctl32.lib ' +
        'd2d1.lib d3d11.lib dxgi.lib dwrite.lib windowscodecs.lib dwmapi.lib propsys.lib psapi.lib shcore.lib ' +
        'dbghelp.lib version.lib uxtheme.lib winmm.lib avrt.lib'
$linkArgs = @('/nologo', "/OUT:$exe", '/SUBSYSTEM:WINDOWS', '/DEBUG', "/PDB:$Out\Pluto.pdb", '/PDBALTPATH:Pluto.pdb', '/MANIFEST:NO', '/DYNAMICBASE', '/NXCOMPAT')
if ($Config -eq 'Release') { $linkArgs += @('/OPT:REF', '/OPT:ICF') }
$linkArgs += $objs + $resList + ($libs -split ' ')
& link.exe @linkArgs
if ($LASTEXITCODE) { throw 'link failed' }

# ---- Open / Save dialog support (module shell): a hook DLL per architecture + a 32-bit injector helper.
# They run inside other applications, so they are separate tiny binaries (static CRT, no Pluto code).
if ($Modules -contains 'shell') {
    $hk = Join-Path $src 'shellhook'
    $o64 = Join-Path $Out 'obj\shellhook\x64'
    $o86 = Join-Path $Out 'obj\shellhook\x86'
    New-Item -ItemType Directory -Force $o64, $o86 | Out-Null
    $hkFlags = @('/nologo', '/std:c++20', '/utf-8', '/EHsc', '/W3', '/O1', '/MT', '/GS', '/DNDEBUG') + $defs[0..5] + @("/I$src")
    & cl.exe @hkFlags "/Fo$o64\" "/Fd$o64\vc.pdb" /LD "/Fe$Out\PlutoHook64.dll" "$hk\pluto_hook.cpp" /link /DLL /NOIMPLIB /NOEXP | Out-Null
    if ($LASTEXITCODE) { throw 'PlutoHook64.dll failed' }
    # x86: run the cross compiler through its own vcvars in a child cmd (keeps this session's x64 environment).
    $vcvars32 = Join-Path $env:VCINSTALLDIR 'Auxiliary\Build\vcvarsamd64_x86.bat'
    $f = $hkFlags -join ' '
    $c1 = "cl.exe $f /Fo`"$o86\\`" /Fd`"$o86\vc.pdb`" /LD /Fe`"$Out\PlutoHook32.dll`" `"$hk\pluto_hook.cpp`" /link /DLL /NOIMPLIB /NOEXP"
    $c2 = "cl.exe $f /Fo`"$o86\\`" /Fd`"$o86\vc.pdb`" /Fe`"$Out\PlutoHook32.exe`" `"$hk\pluto_hook32.cpp`" /link /SUBSYSTEM:WINDOWS"
    cmd /c "`"$vcvars32`" >nul 2>nul && $c1 >nul && $c2 >nul"
    if ($LASTEXITCODE) { throw 'PlutoHook32 (x86) failed' }
    # Explorer thumbnail handler: the same idea, runs inside Explorer.
    & cl.exe @hkFlags "/Fo$o64\" "/Fd$o64\vc-thumbs.pdb" /LD "/Fe$Out\PlutoThumbs64.dll" "$src\thumbs\pluto_thumbs.cpp" /link /DLL /NOIMPLIB /NOEXP | Out-Null
    if ($LASTEXITCODE) { throw 'PlutoThumbs64.dll failed' }
    Remove-Item "$Out\PlutoThumbs*.exp", "$Out\PlutoThumbs*.lib", "$Out\PlutoHook*.exp", "$Out\PlutoHook*.lib" -ErrorAction SilentlyContinue
}

# ---- runtime DLLs next to the exe (loaded lazily by the modules that need them)
if ($Modules -contains 'media') { Copy-Item "$root\third_party\mpv\libmpv-2.dll" $Out -Force }
if ($Modules -contains 'docs')  { Copy-Item "$root\third_party\pdfium\bin\pdfium.dll" $Out -Force }
# Quick Edit (video/audio export) runs the bundled FFmpeg CLI; copied only when changed (about 105 MB each).
if ($Modules -contains 'edit') {
    foreach ($x in 'ffmpeg.exe', 'ffprobe.exe') {
        $srcX = "$root\third_party\ffmpeg\$x"; $dstX = Join-Path $Out $x
        if ((Test-Path $srcX) -and (-not (Test-Path $dstX) -or (Get-Item $srcX).LastWriteTime -ne (Get-Item $dstX).LastWriteTime)) { Copy-Item $srcX $Out -Force }
    }
}

$kb = [math]::Round((Get-Item $exe).Length / 1KB)
Write-Host ("Built {0} ({1} KB) [{2}; modules: {3}] in {4:n1}s" -f $exe, $kb, $Config, ($Modules -join ','), $sw.Elapsed.TotalSeconds)
