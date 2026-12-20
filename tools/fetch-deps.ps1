<#
  Downloads the third-party binaries that build.ps1 and the installer expect in third_party\:

    ffmpeg   ffmpeg.exe, ffprobe.exe                  FFmpeg 9.1 "essentials" by Gyan Doshi
    mpv      libmpv-2.dll (the headers are in git)    mpv-winbuild-cmake 20261111 (git bcde6b93cc)
    pdfium   bin\pdfium.dll (the headers are in git)  pdfium-binaries chromium/8165

    powershell -ExecutionPolicy Bypass -File tools\fetch-deps.ps1 [-Force]

  The versions are pinned: an archive with another SHA-256 is refused, and the programs inside are compared with
  installer\release-inputs.json. A library that is already there is skipped; -Force gets it again. Archives stay in
  third_party\_dl (git-ignored). Extraction uses 7-Zip if it is installed and Windows' own tar.exe otherwise; the tar.exe of
  older Windows versions can't read .7z. Windows PowerShell 5.1; keep this file ASCII-only.
#>
param([switch]$Force)
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'   # Invoke-WebRequest is very slow with the progress bar
[Net.ServicePointManager]::SecurityProtocol = [Net.ServicePointManager]::SecurityProtocol -bor [Net.SecurityProtocolType]::Tls12

$root = Split-Path $PSScriptRoot -Parent
$tp = Join-Path $root 'third_party'
$tar = Join-Path $env:SystemRoot 'System32\tar.exe'
if (-not (Test-Path $tar)) { throw "tar.exe not found ($tar); Windows 10 1803 or later is required" }
$7z = @(Get-Command '7z.exe', (Join-Path $env:ProgramFiles '7-Zip\7z.exe') -CommandType Application -ErrorAction SilentlyContinue)[0]
$pins = Get-Content (Join-Path $root 'installer\release-inputs.json') -Raw | ConvertFrom-Json

# Files: path in the archive -> path in third_party
$deps = @(
    @{
        Name   = 'ffmpeg'
        Url    = 'https://github.com/GyanD/codexffmpeg/releases/download/9.1/ffmpeg-9.1-essentials_build.7z'
        Sha256 = '835b9a733445ba7a56a37a26cf7bde84e2f3ce7da2a8ec984276bb2abb1b922c'
        Files  = [ordered]@{
            'ffmpeg-9.1-essentials_build/bin/ffmpeg.exe'  = 'ffmpeg\ffmpeg.exe'
            'ffmpeg-9.1-essentials_build/bin/ffprobe.exe' = 'ffmpeg\ffprobe.exe'
        }
    },
    @{
        Name   = 'mpv'
        Url    = 'https://github.com/shinchiro/mpv-winbuild-cmake/releases/download/20261111/mpv-dev-x86_64-20261111-git-bcde6b93cc.7z'
        Sha256 = '273c079b11ea5575822f972756f4c9a71149a5c10130353abeb8586738938452'
        Files  = [ordered]@{ 'libmpv-2.dll' = 'mpv\libmpv-2.dll' }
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

    $archive = Join-Path $tp ('_dl\' + ($d.Url -split '/')[-1])
    New-Item -ItemType Directory -Force (Split-Path $archive -Parent) | Out-Null
    if ($Force -or -not (Test-Path $archive)) {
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
    if ($7z -and $archive -like '*.7z') {
        & $7z.Source x $archive "-o$tmp" -y @($d.Files.Keys | ForEach-Object { $_ -replace '/', '\' }) | Out-Null
        if ($LASTEXITCODE) { throw "$($d.Name): 7-Zip failed with exit code $LASTEXITCODE" }
    } else {
        & $tar -xf $archive -C $tmp @($d.Files.Keys)
        if ($LASTEXITCODE) { throw "$($d.Name): tar failed with exit code $LASTEXITCODE. Install 7-Zip and run this again." }
    }
    foreach ($f in $d.Files.Keys) {
        $from = Join-Path $tmp $f
        if (-not (Test-Pin $from)) { throw "$($d.Name): $f isn't the file named in installer\release-inputs.json" }
        $to = Join-Path $tp $d.Files[$f]
        New-Item -ItemType Directory -Force (Split-Path $to -Parent) | Out-Null
        Move-Item -Force $from $to
    }
    Remove-Item -Recurse -Force $tmp
    Write-Host "$($d.Name): ok"
}
