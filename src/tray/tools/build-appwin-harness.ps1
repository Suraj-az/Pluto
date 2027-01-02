<#
  Builds the Settings / Guide window harness -> build\appwin-harness\appwin_harness.exe
  Links the objects of a full build (run `.\build.ps1 -Out build\appui` first), minus app\main.obj.

    powershell -ExecutionPolicy Bypass -File src\tray\tools\build-appwin-harness.ps1
    build\appwin-harness\appwin_harness.exe selftest
    build\appwin-harness\appwin_harness.exe shoot build\appwin-harness\shots
#>
param([string]$From = 'build\appui', [switch]$ParserAsan,
      [string]$Source = 'src\tray\tools\appwin_harness.cpp')   # another console check on the same objects, e.g. src\edit\tools\sheet_check.cpp
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$from = Join-Path $root $From
$out = Join-Path $root 'build\appwin-harness'
if ($ParserAsan) { $out += '-asan' }
New-Item -ItemType Directory -Force $out | Out-Null

. (Join-Path $root 'tools\msvc-env.ps1')
Initialize-PlutoMsvc

$src = Join-Path $root 'src'
$tool = [IO.Path]::GetFileNameWithoutExtension($Source)
# app\main.obj has its own wWinMain; shellhook\ objects belong to the hook DLLs (x86 among them).
$objs = Get-ChildItem (Join-Path $from 'obj') -Recurse -Filter *.obj |
    Where-Object { $_.Directory.Name -ne 'app' -and $_.FullName -notmatch '\\obj\\(shellhook|menu)\\' } | ForEach-Object FullName
if ($tool -eq 'file_drag_test') { $objs = $objs | Where-Object { (Split-Path $_ -Leaf) -ne 'file_drag.obj' } }
$res = Join-Path $from 'obj\tray\tray.res'
$defs = @('/DUNICODE', '/D_UNICODE', '/DNOMINMAX', '/D_WIN32_WINNT=0x0A00', '/DWINVER=0x0A00', '/D_CRT_SECURE_NO_WARNINGS',
          '/DGLIMPSE_WITH_TRAY', '/DGLIMPSE_WITH_SHELL', '/DGLIMPSE_WITH_MEDIA', '/DGLIMPSE_WITH_IMAGE', '/DGLIMPSE_WITH_DOCS', '/DGLIMPSE_WITH_FILES', '/DGLIMPSE_WITH_MODEL', '/DGLIMPSE_WITH_EDIT', '/DGLIMPSE_WITH_PROJECT')
if ($ParserAsan) {
    # Match STL annotations in the other, uninstrumented app objects.
    $defs += @('/D_DISABLE_STRING_ANNOTATION', '/D_DISABLE_VECTOR_ANNOTATION')
    $readers = @('files\fil_zip', 'project\proj_ae', 'model\model_load_obj')
    foreach ($reader in $readers) {
        $name = Split-Path $reader -Leaf
        $objs = @($objs | Where-Object { [IO.Path]::GetFileName($_) -ne "$name.obj" })
        & cl.exe /nologo /c /fsanitize=address /std:c++20 /utf-8 /EHsc /Zi /O2 /MT /DNDEBUG @defs "/I$src" "/I$root\third_party\model" "/Fo$out\$name.obj" "/Fd$out\vc.pdb" "$src\$reader.cpp"
        if ($LASTEXITCODE) { throw "ASan compilation failed for $reader" }
        $objs += "$out\$name.obj"
    }
}
$cl = @('/nologo', '/std:c++20', '/utf-8', '/EHsc', '/W3', '/permissive-', '/Zc:__cplusplus', '/Zi', '/FS', '/GS', '/O2', '/MT', '/DNDEBUG') + $defs +
      @("/I$src", "/Fo$out\\", "/Fd$out\vc.pdb", "/Fe$out\$tool.exe", (Join-Path $root $Source)) + $objs + @($res) +
      @('/link', '/SUBSYSTEM:CONSOLE', '/MANIFEST:EMBED', "/MANIFESTINPUT:$src\app\pluto.manifest",
        'user32.lib', 'gdi32.lib', 'shell32.lib', 'shlwapi.lib', 'ole32.lib', 'oleaut32.lib', 'uuid.lib', 'advapi32.lib', 'comctl32.lib',
        'd2d1.lib', 'd3d11.lib', 'dxgi.lib', 'dwrite.lib', 'windowscodecs.lib', 'dwmapi.lib', 'propsys.lib', 'psapi.lib', 'shcore.lib',
        'dbghelp.lib', 'version.lib', 'uxtheme.lib', 'winmm.lib', 'avrt.lib')
$rust = Join-Path $root 'build\rust\x86_64-pc-windows-msvc\release\pluto_formats.lib'     # the SVG renderer; a build with -NoRust doesn't refer to it
if (Test-Path -LiteralPath $rust) { $cl += @($rust, 'ntdll.lib', 'userenv.lib', 'ws2_32.lib') }
if ($ParserAsan) { $cl = @('/fsanitize=address') + $cl }
& cl.exe @cl
if ($LASTEXITCODE) { throw 'harness build failed' }
if ($ParserAsan) {
    $runtime = Get-Command clang_rt.asan_dynamic-x86_64.dll -ErrorAction Stop
    Copy-Item -LiteralPath $runtime.Source -Destination $out -Force
}
Write-Host "Built $out\$tool.exe"
