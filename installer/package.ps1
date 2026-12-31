<#
  Builds Pluto (Release, all modules) and creates the one release file:
    dist\PlutoSetup-<version>.exe   installer / updater / uninstaller (installer\build-setup.ps1)

  PlutoSetup is the only way to install Pluto (no zip, no script installs any more). It installs a new copy,
  updates an older one, repairs / uninstalls the same version and migrates a Glimpse install (the name before 1.3).
  Its payload: Pluto.exe, libmpv-2.dll, pdfium.dll, ffmpeg.exe, ffprobe.exe, PlutoThumbs64.dll, PlutoHook64.dll, PlutoHook32.dll,
  PlutoHook32.exe, THIRD-PARTY.txt, licenses\* (PDFium, FFmpeg, media libraries, Draco and Rust packages).

    powershell -ExecutionPolicy Bypass -File installer\package.ps1 [-SkipBuild] [-BuildDir build\Release] [-VersionedSetup] [-NoUpdates]
                                                                [-Signer <certificate thumbprint>]

  -SkipBuild  package an existing build instead of running build.ps1
  -VersionedSetup  keep previous installer symbols and inventories in their own directory
  -BuildDir   folder with Pluto.exe (default build\Release); the DLLs / tools are taken from there,
              or from third_party\ if the build folder doesn't have them
  -NoUpdates  allow a setup whose Pluto can't update itself (no key in src\core\update_key.h) - for trying things out

  -Signer     refuse to pack unless Pluto's own files carry a valid Windows signature of this certificate

  A release also needs pluto-update.txt: tools\sign-update.ps1 makes it from the finished setup.

  Windows PowerShell 5.1 compatible; keep this file ASCII-only.
#>
param([switch]$SkipBuild, [string]$BuildDir = '', [switch]$NoUpdates, [switch]$VersionedSetup, [string]$Signer = '')
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$here = $PSScriptRoot
$vh = Get-Content (Join-Path $root 'src\core\version.h') -Raw
if ($vh -notmatch '#define\s+GLIMPSE_VERSION_STR\s+"([^"]+)"') { throw 'GLIMPSE_VERSION_STR not found in src\core\version.h' }
$Version = $Matches[1]

$rel = if ($BuildDir) { if ([IO.Path]::IsPathRooted($BuildDir)) { $BuildDir } else { Join-Path $root $BuildDir } } else { Join-Path $root 'build\Release' }
if (-not $SkipBuild) {
    & (Join-Path $root 'build.ps1') -Config Release -Out $rel
    if (-not $?) { throw 'build failed' }
}

# Nothing that ships may name the PC it was built on (a PDB path, for example).
function Assert-NoUserFolder([string]$file) {
    $bytes = [IO.File]::ReadAllBytes($file)
    foreach ($e in [Text.Encoding]::GetEncoding(28591), [Text.Encoding]::Unicode) {
        if ($e.GetString($bytes).IndexOf($env:USERPROFILE, [StringComparison]::OrdinalIgnoreCase) -ge 0) { throw "$file contains the path of your user folder." }
    }
}
foreach ($f in 'Pluto.exe', 'PlutoHook32.exe', 'PlutoHook32.dll', 'PlutoHook64.dll', 'PlutoThumbs64.dll') { Assert-NoUserFolder (Join-Path $rel $f) }

# A published version without the key could never update itself; one built for the update test trusts its environment.
$code = [Text.Encoding]::Unicode.GetString([IO.File]::ReadAllBytes((Join-Path $rel 'Pluto.exe')))
if (-not $NoUpdates) {
    if ($code.Contains('PLUTO_UPDATE_BASE')) { throw 'This is an update test build (build.ps1 -UpdateTest). Build it again without the switch.' }
    if ((Get-Content (Join-Path $root 'src\core\update_key.h') -Raw) -notmatch 'kUpdateKey\[\] = "([0-9a-f]{128})";' -or
        -not [Text.Encoding]::ASCII.GetString([IO.File]::ReadAllBytes((Join-Path $rel 'Pluto.exe'))).Contains($Matches[1])) {
        throw 'Pluto.exe has no update key. Run tools\new-update-key.ps1 once, build again, or pass -NoUpdates to try things out.'
    }
}

$dist = Join-Path $root 'dist'
New-Item -ItemType Directory -Force $dist | Out-Null
$setupOut = Join-Path $root 'build\setup'
if ($VersionedSetup) {
    if ($Version -notmatch '^\d+\.\d+\.\d+$') { throw 'Expected a numeric version' }
    $setupOut += "-$Version"
}
& (Join-Path $here 'build-setup.ps1') -BuildDir $rel -Out $setupOut -ExpectedSignerThumbprint $Signer
if (-not $?) { throw 'build-setup failed' }
Assert-NoUserFolder (Join-Path $setupOut 'PlutoSetup.exe')
$setupExe = Join-Path $dist "PlutoSetup-$Version.exe"
Copy-Item -LiteralPath (Join-Path $setupOut 'PlutoSetup.exe') -Destination $setupExe -Force
# Old release formats of this version would be confusing next to the setup.
Remove-Item -Force -ErrorAction SilentlyContinue (Join-Path $dist "Pluto-$Version.zip")
Remove-Item -Recurse -Force -ErrorAction SilentlyContinue (Join-Path $dist "Pluto-$Version")
Write-Host ("Packaged {0} ({1:n1} MB)" -f $setupExe, ((Get-Item $setupExe).Length / 1MB))
Get-ChildItem (Join-Path $setupOut 'payload') -Recurse -File | ForEach-Object {
    '  {0,-40} {1,10:n0} KB' -f $_.FullName.Substring((Join-Path $setupOut 'payload').Length + 1), [math]::Ceiling($_.Length / 1KB)
}
