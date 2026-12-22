<#
  Downloads the third-party binaries that build.ps1 and the installer expect in third_party\:

    media    ffmpeg.exe, ffprobe.exe, libmpv-2.dll    Pluto-media Windows x64
    pdfium   bin\pdfium.dll (the headers are in git)  pdfium-binaries chromium/8165

    powershell -ExecutionPolicy Bypass -File tools\fetch-deps.ps1 [-Force]

  The versions are pinned: an archive with another SHA-256 is refused, and the programs inside are compared with
  installer\release-inputs.json. A library that is already there is skipped; -Force gets it again. Archives stay in
  third_party\_dl (git-ignored). Extraction uses the Windows tar.exe for ZIP and tar.gz.
  Windows PowerShell 5.1. Keep this file ASCII-only.
#>
param([switch]$Force)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'   # Invoke-WebRequest is very slow with the progress bar
[Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12

$root = Split-Path $PSScriptRoot -Parent
$tp = Join-Path $root 'third_party'
$tar = Join-Path $env:SystemRoot 'System32\tar.exe'
if (-not (Test-Path $tar)) { throw "tar.exe not found ($tar); Windows 10 1803 or later is required" }
$media = Get-Content (Join-Path $root 'third_party\media\build.json') -Raw | ConvertFrom-Json
if ($media.commit -notmatch '^[0-9a-f]{40}$' -or $media.binarySha256 -notmatch '^[0-9a-f]{64}$') {
    throw 'Invalid Pluto-media build pin'
}
$pins = Get-Content (Join-Path $root 'installer\release-inputs.json') -Raw | ConvertFrom-Json

# Files: path in the archive -> path in third_party
$deps = @(
    @{
        Name   = 'media'
        Url    = "https://github.com/Suraj-az/Pluto-media/releases/download/media-$($media.commit.Substring(0,12))/pluto-x64.zip"
        Sha256 = $media.binarySha256
        Files  = [ordered]@{
            'ffmpeg.exe' = 'ffmpeg\ffmpeg.exe'
            'ffprobe.exe' = 'ffmpeg\ffprobe.exe'
            'libmpv-2.dll' = 'mpv\libmpv-2.dll'
        }
    },
    @{
        Name   = 'pdfium'
        Url    = 'https://github.com/bblanchon/pdfium-binaries/releases/download/chromium/8165/pdfium-win-x64.tgz'
        Sha256 = 'ca7338ae7779b8b1b82f4580305c4d762d214f8df1d54b47647fe3cc75989ded'
        Files  = [ordered]@{ 'bin/pdfium.dll' = 'pdfium\bin\pdfium.dll' }
    }
)

function Test-Pin([string]$file) {
    $pin = $pins | Where-Object { $_.path -eq (Split-Path $file -Leaf) }
    if (-not $pin) { throw "installer\release-inputs.json has no entry for $file" }
    return (Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash -eq $pin.sha256
}

foreach ($d in $deps) {
    $targets = @($d.Files.Values | ForEach-Object { Join-Path $tp $_ })
    if (-not $Force -and -not ($targets | Where-Object { -not (Test-Path $_) -or -not (Test-Pin $_) })) { Write-Host "$($d.Name): already here"; continue }

    $archive = Join-Path $tp ('_dl\' + $d.Sha256.Substring(0, 12) + '-' + ($d.Url -split '/')[-1])
    New-Item -ItemType Directory -Force (Split-Path $archive -Parent) | Out-Null
    if ($Force -or -not (Test-Path $archive) -or (Get-FileHash -LiteralPath $archive).Hash -ne $d.Sha256) {
        Write-Host "$($d.Name): downloading $($d.Url)"
        Invoke-WebRequest -Uri $d.Url -OutFile "$archive.part" -UseBasicParsing
        Move-Item -Force "$archive.part" $archive
    }
    if ((Get-FileHash -LiteralPath $archive -Algorithm SHA256).Hash -ne $d.Sha256) {
        Remove-Item -LiteralPath $archive
        throw "$($d.Name): the download isn't the pinned file (SHA-256 differs); it was deleted"
    }
    $tmp = Join-Path $tp "_dl\$($d.Name)-extract"
    if (Test-Path $tmp) { Remove-Item -Recurse -Force $tmp }
    New-Item -ItemType Directory -Force $tmp | Out-Null
    & $tar -xf $archive -C $tmp @($d.Files.Keys)
    if ($LASTEXITCODE) { throw "$($d.Name): tar failed with exit code $LASTEXITCODE" }
    # Verify every member before replacing the first binary.
    foreach ($f in $d.Files.Keys) {
        if (-not (Test-Pin (Join-Path $tmp $f))) { throw "$($d.Name): unexpected $f" }
    }
    foreach ($f in $d.Files.Keys) {
        $from = Join-Path $tmp $f
        $to = Join-Path $tp $d.Files[$f]
        New-Item -ItemType Directory -Force (Split-Path $to -Parent) | Out-Null
        Move-Item -Force $from $to
    }
    Remove-Item -Recurse -Force $tmp
    Write-Host "$($d.Name): ok"
}
