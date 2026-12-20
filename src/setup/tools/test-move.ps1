<#
  Builds and runs the move / start fresh / interruption test (src\setup\tools\setup_move_test.cpp): the real install engine with a
  small pretend Pluto as its payload. Folders, shortcuts and launches are redirected (PLUTO_SETUP_SANDBOX) and the registry is a
  private file, so no installed Pluto and no real setting is touched. A folder of its own is made on a second fixed drive, where
  this account may write (the drive itself, else its Windows\Temp), and removed again.

    powershell -ExecutionPolicy Bypass -File src\setup\tools\test-move.ps1 [-Out build\move-test] [-Far <folder on another drive>] [-Python <exe>]

  Windows PowerShell 5.1 compatible; keep this file ASCII-only.
#>
param([string]$Out = 'build\move-test', [string]$Far = '', [string]$Python = '')
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$src = Join-Path $root 'src'
if (-not [IO.Path]::IsPathRooted($Out)) { $Out = Join-Path $root $Out }
foreach ($d in 'stub\old', 'stub\new\licenses\pdfium', 'obj') { New-Item -ItemType Directory -Force (Join-Path $Out $d) | Out-Null }
if (-not $Python) { $venv = Join-Path $root 'build\pyenv\Scripts\python.exe'; $Python = if (Test-Path $venv) { $venv } else { 'python' } }
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw 'MSVC (VC.Tools.x86.x64) not found.' }
$vcvars = Join-Path $vs 'VC\Auxiliary\Build\vcvars64.bat'
if ((Get-Content (Join-Path $src 'core\version.h') -Raw) -notmatch '#define\s+GLIMPSE_VERSION_STR\s+"([^"]+)"') { throw 'no version' }
$version = $Matches[1]

# The pretend Pluto: the right version information and window class, quits when setup asks it to.
$stub = Join-Path $Out 'stub'
@'
#include <windows.h>
#include <wchar.h>
#pragma comment(lib, "user32.lib")
static LRESULT CALLBACK P(HWND h, UINT m, WPARAM w, LPARAM l) { if (m == WM_COPYDATA) { PostQuitMessage(0); return 1; } return DefWindowProcW(h, m, w, l); }
int WINAPI wWinMain(HINSTANCE i, HINSTANCE, LPWSTR c, int) {
    if (!wcsstr(c, L"--wait")) return 0;
    WNDCLASSW k{}; k.lpfnWndProc = P; k.hInstance = i; k.lpszClassName = L"PlutoMsgWindow"; RegisterClassW(&k);
    CreateWindowW(k.lpszClassName, L"", 0, 0, 0, 0, 0, nullptr, nullptr, i, nullptr);
    SetTimer(nullptr, 1, 60000, nullptr);
    MSG m; while (GetMessageW(&m, nullptr, 0, 0) > 0) { if (m.message == WM_TIMER) return 1; DispatchMessageW(&m); }
    return 0;
}
'@ | Set-Content -Encoding ASCII "$stub\stub.cpp"
'extern "C" __declspec(dllexport) int Pretend() { return 1; }' | Set-Content -Encoding ASCII "$stub\dll.cpp"
function Write-Rc([string]$file, [string]$v) {
    $n = ($v -split '\.') + @('0', '0', '0', '0') | Select-Object -First 4
    @("#include <winres.h>", "VS_VERSION_INFO VERSIONINFO", " FILEVERSION $($n -join ',')", " FILETYPE VFT_APP", "BEGIN", " BLOCK `"StringFileInfo`"", " BEGIN",
      "  BLOCK `"040904b0`"", "  BEGIN", "   VALUE `"OriginalFilename`", `"Pluto.exe`"", "  END", " END", " BLOCK `"VarFileInfo`"", " BEGIN",
      "  VALUE `"Translation`", 0x409, 1200", " END", "END") | Set-Content -Encoding ASCII $file
}
Write-Rc "$stub\old.rc" '2.7.0'
Write-Rc "$stub\new.rc" $version
'licence' | Set-Content -Encoding ASCII "$stub\new\licenses\pdfium\LICENSE"
'PAYLOAD RCDATA "payload.plz"' | Set-Content -Encoding ASCII "$Out\payload.rc"

# The payload in setup's own format (see ParsePayload): one block, packed with Windows' LZMS.
@'
import ctypes, os, struct, sys, zlib
src, out = sys.argv[1], sys.argv[2]
files = sorted(os.path.relpath(os.path.join(d, f), src).replace('/', '\\') for d, _, fs in os.walk(src) for f in fs)
data = [open(os.path.join(src, f), 'rb').read() for f in files]
raw = b''.join(data)
cab = ctypes.WinDLL('cabinet', use_last_error=True)
h = ctypes.c_void_p()
assert cab.CreateCompressor(5, None, ctypes.byref(h))
buf, n = ctypes.create_string_buffer(len(raw) + 65536), ctypes.c_size_t()
cab.Compress.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t, ctypes.POINTER(ctypes.c_size_t)]
assert cab.Compress(h, raw, len(raw), buf, len(buf), ctypes.byref(n)), ctypes.get_last_error()
o = b'PLZ1' + struct.pack('<III', len(files), len(files), 1)
for f, d in zip(files, data):
    name = f.encode('utf-8')
    o += struct.pack('<H', len(name)) + name + struct.pack('<QI', len(d), zlib.crc32(d))
for i, d in enumerate(data): o += struct.pack('<IQI', i, 0, len(d))
o += struct.pack('<II', len(raw), n.value) + buf.raw[:n.value]
open(out, 'wb').write(o)
'@ | Set-Content -Encoding ASCII "$Out\pack.py"

$defs = '/nologo /std:c++20 /utf-8 /EHsc /W3 /O1 /MT /permissive- /Zc:__cplusplus /MP /DUNICODE /D_UNICODE /DNOMINMAX /D_WIN32_WINNT=0x0A00 /DWINVER=0x0A00 /D_CRT_SECURE_NO_WARNINGS /DPLUTO_SETUP'
$exe = Join-Path $Out 'setup_move_test.exe'
$bat = Join-Path $Out 'build.cmd'
@(
    '@echo off',
    "call `"$vcvars`" >nul 2>nul || exit /b 1",
    "cd /d `"$Out`"",
    "rc /nologo /fo stub\old.res stub\old.rc || exit /b 1",
    "rc /nologo /fo stub\new.res stub\new.rc || exit /b 1",
    "cl $defs /Foobj\ stub\stub.cpp stub\old.res /Fe:stub\old\Pluto.exe /link /SUBSYSTEM:WINDOWS || exit /b 1",
    "cl $defs /Foobj\ stub\stub.cpp stub\new.res /Fe:stub\new\Pluto.exe /link /SUBSYSTEM:WINDOWS || exit /b 1",
    "cl $defs /LD /Foobj\ stub\dll.cpp /Fe:stub\new\PlutoThumbs64.dll /link /IMPLIB:obj\dll.lib || exit /b 1",
    "`"$Python`" pack.py stub\new payload.plz || exit /b 1",
    "rc /nologo /fo payload.res payload.rc || exit /b 1",
    ("cl $defs /I`"$src`" /Foobj\ /Fe:`"$exe`" `"$src\setup\tools\setup_move_test.cpp`" `"$src\setup\setup_engine.cpp`" `"$src\core\util.cpp`" payload.res /link /SUBSYSTEM:CONSOLE " +
     "user32.lib gdi32.lib shell32.lib shlwapi.lib ole32.lib oleaut32.lib uuid.lib advapi32.lib cabinet.lib version.lib dwmapi.lib windowscodecs.lib || exit /b 1")
) | Set-Content -Encoding ASCII $bat
& cmd.exe /c "`"$bat`""
if ($LASTEXITCODE) { throw 'compile failed (setup_move_test)' }

$id = [Guid]::NewGuid().ToString('N').Substring(0, 8)
$work = Join-Path $Out "run-$id"
$bases = if ($Far) { @($Far) } else {
    [IO.DriveInfo]::GetDrives() | Where-Object { $_.DriveType -eq 'Fixed' -and $_.IsReady -and $_.AvailableFreeSpace -gt 1GB -and $_.Name.Substring(0, 2) -ne $work.Substring(0, 2) } |
        ForEach-Object { $_.Name; Join-Path $_.Name 'Windows\Temp' }
}
$far = ''; $closed = '-'
foreach ($b in $bases) {
    $try = Join-Path $b "pluto-move-test-$id"
    try { [IO.Directory]::CreateDirectory($try) | Out-Null; $far = $try; break }
    catch [UnauthorizedAccessException] { if ($closed -eq '-') { $closed = "$($b.TrimEnd('\'))\Pluto" } } catch {}
}
if (-not $far) { $far = Join-Path $Out "far-$id" }
Write-Host "other folder: $far"
try {
    $p = Start-Process $exe -ArgumentList "`"$work`" `"$far`" `"$stub`" `"$closed`"" -NoNewWindow -PassThru
    $null = $p.Handle
    if (-not $p.WaitForExit(300000)) { & taskkill.exe /T /F /PID $p.Id | Out-Null; throw 'timed out' }
    $code = $p.ExitCode
} finally {
    foreach ($d in $far, $work) { if ([IO.Directory]::Exists($d)) { try { [IO.Directory]::Delete($d, $true) } catch { Write-Host "left behind: $d ($($_.Exception.Message))" } } }
}
exit $code
