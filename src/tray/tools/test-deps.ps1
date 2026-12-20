<#
  Tests offline Settings and keeps the old dependency engine regression fixtures for recovery checks.
    - a sandbox copy of an install folder (Pluto.exe + the four files from a build, ffmpeg / ffprobe packed with WOF LZX like
      the setup does),
    - a mock source (PLUTO_DEPS_MOCK): release lists like GitHub's / gyan.dev's and archives (.7z / .tgz / .zip, made with
      Windows' tar.exe) that hold marked copies of the real files (a few bytes appended: they still load), plus a "bad" set
      whose DLLs don't load,
  Runs the legacy engine tests, the Settings self-test and test-support.ps1 for local health, diagnostics and package checks.

    powershell -ExecutionPolicy Bypass -File src\tray\tools\test-deps.ps1 [-Build build\w5] [-Work <dir>]
  Never touches the installed Pluto, the registry or the network.
#>
param([string]$Build = 'build\w5', [string]$Work = "$env:TEMP\pluto-deps-test", [switch]$NoHarnessBuild)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$bin = Join-Path $root $Build
$tar = Join-Path $env:SystemRoot 'System32\tar.exe'
if (Test-Path $Work) { Remove-Item -Recurse -Force $Work }
$inst = Join-Path $Work 'sandbox\Programs\Pluto'
$mock = Join-Path $Work 'mock'
$shots = Join-Path $Work 'shots'
New-Item -ItemType Directory -Force $inst, "$mock\new", "$mock\old", "$mock\bad", $shots | Out-Null

$files = 'Pluto.exe', 'libmpv-2.dll', 'pdfium.dll', 'ffmpeg.exe', 'ffprobe.exe'
foreach ($f in $files) { Copy-Item (Join-Path $bin $f) $inst }
& compact.exe /c /exe:lzx (Join-Path $inst 'ffmpeg.exe') (Join-Path $inst 'ffprobe.exe') | Out-Null
foreach ($f in $files[1..4]) {
    Copy-Item (Join-Path $bin $f) "$mock\old"
    Copy-Item (Join-Path $bin $f) "$mock\new"
    $fs = [IO.File]::Open("$mock\new\$f", 'Append')
    $mark = [Text.Encoding]::ASCII.GetBytes("PLUTO-MOCK-UPDATE $f")
    $fs.Write($mark, 0, $mark.Length); $fs.Close()
}

function Stage($name) { $d = Join-Path $Work "stage\$name"; New-Item -ItemType Directory -Force $d | Out-Null; $d }
function Sha($p) { (Get-FileHash -Algorithm SHA256 $p).Hash.ToLower() }
function Asset($name, $path) { @{ name = $name; size = (Get-Item $path).Length; digest = 'sha256:' + (Sha $path); browser_download_url = $name } }

function MakeSet($dir, $mpvDll, $pdfDll) {
    $s = Stage "mpv-$(Split-Path $dir -Leaf)"
    New-Item -ItemType Directory -Force "$s\include\mpv" | Out-Null
    Copy-Item $mpvDll "$s\libmpv-2.dll"; Set-Content "$s\include\mpv\client.h" '// mock'
    $a7 = "$dir\mpv-dev-x86_64-29990101-git-ffffffffff.7z"
    & $tar --format 7zip --options 7zip:compression=store -cf $a7 -C $s libmpv-2.dll include
    if ($LASTEXITCODE) { throw 'tar 7z failed' }
    $v3 = "$dir\mpv-dev-x86_64-v3-29990101-git-ffffffffff.7z"; Set-Content $v3 'not this one'
    $mpvJson = @{ tag_name = '29990101'; html_url = 'https://github.com/shinchiro/mpv-winbuild-cmake/releases/tag/29990101'
                  assets = @((Asset 'mpv-x86_64-v3-29990101-git-ffffffffff.7z' $v3), (Asset 'mpv-dev-x86_64-v3-29990101-git-ffffffffff.7z' $v3),
                             (Asset 'mpv-dev-x86_64-29990101-git-ffffffffff.7z' $a7), (Asset 'mpv-dev-aarch64-29990101-git-ffffffffff.7z' $v3)) }
    $mpvJson | ConvertTo-Json -Depth 5 | Set-Content -Encoding UTF8 "$dir\mpv.json"

    $s = Stage "pdf-$(Split-Path $dir -Leaf)"
    New-Item -ItemType Directory -Force "$s\bin" | Out-Null
    Copy-Item $pdfDll "$s\bin\pdfium.dll"; Set-Content "$s\LICENSE" 'mock'
    $tgz = "$dir\pdfium-win-x64.tgz"
    & $tar -czf $tgz -C $s bin LICENSE
    if ($LASTEXITCODE) { throw 'tar tgz failed' }
    $pdfJson = @{ tag_name = 'chromium/9999'; html_url = 'https://github.com/bblanchon/pdfium-binaries/releases/tag/chromium%2F9999'
                  assets = @((Asset 'pdfium-win-arm64.tgz' $tgz), (Asset 'pdfium-win-x64.tgz' $tgz)) }
    $pdfJson | ConvertTo-Json -Depth 5 | Set-Content -Encoding UTF8 "$dir\pdfium.json"
    [IO.File]::WriteAllText("$dir\release-version", "99.0`n")
}

MakeSet $mock "$mock\new\libmpv-2.dll" "$mock\new\pdfium.dll"
$s = Stage 'ff'
$fb = "$s\ffmpeg-99.0-essentials_build\bin"
New-Item -ItemType Directory -Force $fb | Out-Null
Copy-Item "$mock\new\ffmpeg.exe", "$mock\new\ffprobe.exe" $fb
Set-Content "$s\ffmpeg-99.0-essentials_build\README.txt" 'mock'
& $tar --format zip --options zip:compression=store -cf "$mock\ffmpeg-release-essentials.zip" -C $s 'ffmpeg-99.0-essentials_build'
if ($LASTEXITCODE) { throw 'tar zip failed' }
[IO.File]::WriteAllText("$mock\ffmpeg-release-essentials.zip.sha256", (Sha "$mock\ffmpeg-release-essentials.zip"))

Set-Content "$mock\bad\libmpv-2.dll" 'this is not a DLL'
Set-Content "$mock\bad\pdfium.dll" 'this is not a DLL either'
MakeSet "$mock\bad" "$mock\bad\libmpv-2.dll" "$mock\bad\pdfium.dll"
Write-Host "mock source: $mock"; Get-ChildItem $mock -File | ForEach-Object { '  {0,-48} {1,12:n0}' -f $_.Name, $_.Length }
Write-Host "sandbox install: $inst"

if (-not $NoHarnessBuild) {
    & powershell -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'build-appwin-harness.ps1') -From $Build | Out-Host
    if ($LASTEXITCODE) { throw 'Dependency harness build failed' }
}
$h = Join-Path $root 'build\appwin-harness\appwin_harness.exe'
function RunHarness($argList, $timeoutMs) {
    $out = Join-Path $Work ("harness-" + $argList[0] + ".txt")
    $p = Start-Process -FilePath $h -ArgumentList $argList -NoNewWindow -PassThru -RedirectStandardOutput $out
    $null = $p.Handle   # keeps the handle so ExitCode is there after WaitForExit
    if (-not $p.WaitForExit($timeoutMs)) { Stop-Process -Id $p.Id -Force; Write-Host "TIMEOUT: $($argList[0])"; return 99 }
    Get-Content $out | Out-Host
    return $p.ExitCode
}
& (Join-Path $PSScriptRoot 'test-support.ps1') -Harness $h
$r1 = RunHarness @('deps', "`"$mock`"", "`"$inst`"", "`"$shots`"") 600000
$r2 = RunHarness @('selftest') 300000
Write-Host "deps: exit $r1   selftest: exit $r2   screenshots: $shots"
exit ([int]($r1 -ne 0) + [int]($r2 -ne 0))
