<#
  "Pluto.exe --job <action> <files>" on copies of testdata (results are written next to the inputs, so never on testdata
  itself). Each run has a hard timeout; PLUTO_JOB_TEST=1 closes the progress window when the work is done, PLUTO_JOB_SANDBOX keeps
  font installs out of the real fonts folder / registry. Outputs are checked with ffprobe; PNGs are listed for a look.

    .\src\menu\tools\test-jobs.ps1 -Build build\w9 [-Only video.mp4,audio.key] [-Out <dir>]
#>
param(
    [string]$Build = 'build\Release',
    [string]$TestData = '',
    [string]$Out = '',
    [string[]]$Only = @()
)
$ErrorActionPreference = 'Stop'
$root = Resolve-Path (Join-Path $PSScriptRoot '..\..\..')
if (-not [IO.Path]::IsPathRooted($Build)) { $Build = Join-Path $root $Build }
if (-not $TestData) { $TestData = Join-Path $root 'testdata' }
if (-not (Test-Path $TestData)) { throw 'No test data: run tools\make-testdata.ps1 first, or pass -TestData' }
if (-not $Out) { $Out = Join-Path $env:TEMP 'pluto-job-test' }
$exe = Join-Path $Build 'Pluto.exe'
$probe = Join-Path $Build 'ffprobe.exe'
if (Test-Path $Out) { Remove-Item -Recurse -Force $Out }
$in = Join-Path $Out 'in'
New-Item -ItemType Directory -Force $in | Out-Null
foreach ($f in 'video\h264.mp4', 'video\vp9.webm', 'video\h264_portrait.mp4', 'audio\tone.mp3', 'audio\tone.wav', 'misc\font.ttf',
               'misc\archive.zip', 'misc\archive.tar.gz', 'model\textured.glb',
               'docs\sample.pdf', 'docs\landscape.pdf', 'image\photo.jpg', 'image\image.png', 'image\alpha.png') { Copy-Item (Join-Path $TestData $f) $in }
# Two stored files, one of them in a folder, with a Japanese and a Russian name: tar.exe can't unpack those.
[IO.File]::WriteAllBytes((Join-Path $in 'names.7z'), [Convert]::FromBase64String('N3q8ryccAARDgQUsBgAAAAAAAABQAAAAAAAAAJkuXdpvbmV0d28BBAYAAQkGAAcLAQABAQAMBgAIDQIJAwoB8YZsemaKyhEAAAUCEScAK287dS8AAE4uAHQAeAB0AAAAGgQ9BDgEMwQwBC4AdAB4AHQAAAAAAA=='))
$shell = New-Object -ComObject WScript.Shell
foreach ($l in @('notepad.lnk', "$env:SystemRoot\System32\notepad.exe"), @('missing-target.lnk', (Join-Path $in 'not here.exe'))) {
    $s = $shell.CreateShortcut((Join-Path $in $l[0])); $s.TargetPath = $l[1]; $s.Save()
}
# A JPEG with GPS and camera data (made here, like tools\test-image-pdf.ps1 does) for "Remove location and camera data".
Add-Type -AssemblyName PresentationCore, WindowsBase
$srcBmp = [Windows.Media.Imaging.BitmapDecoder]::Create([Uri](Join-Path $in 'image.png'), 'None', 'OnLoad').Frames[0]
$md = New-Object Windows.Media.Imaging.BitmapMetadata('jpg')
$md.SetQuery('/app1/ifd/{ushort=271}', 'TestCam'); $md.SetQuery('/app1/ifd/{ushort=272}', 'X100'); $md.SetQuery('/app1/ifd/{ushort=274}', [uint16]1)
$md.SetQuery('/app1/ifd/gps/{ushort=1}', 'N'); $md.SetQuery('/app1/ifd/gps/{ushort=2}', [uint64[]]((48 + (1 -shl 32)), (51 + (1 -shl 32)), (2400 + (100 -shl 32))))
$enc = New-Object Windows.Media.Imaging.JpegBitmapEncoder; $enc.QualityLevel = 90
$enc.Frames.Add([Windows.Media.Imaging.BitmapFrame]::Create($srcBmp, $null, $md, $null))
$fs = [IO.File]::Create((Join-Path $in 'gps.jpg')); $enc.Save($fs); $fs.Close()
# A transparent picture that isn't packed: compressing it is worth it (alpha.png is as small as it gets).
& (Join-Path (Split-Path $probe) 'ffmpeg.exe') -v error -i (Join-Path $in 'alpha.png') -compression_level 0 -pred none (Join-Path $in 'clear.png')
$inputs = Get-ChildItem $in -File | ForEach-Object { "$($_.Name)|$((Get-FileHash $_.FullName -Algorithm SHA256).Hash)" }
$env:PLUTO_JOB_TEST = '1'
$env:PLUTO_JOB_SANDBOX = Join-Path $Out 'sandbox'
$report = Join-Path $Out 'jobs.txt'
'' | Set-Content $report -Encoding utf8
# Antivirus or the indexer can hold the report for a moment after a write: try again instead of failing the run.
function Add-Report {
    process {
        for ($i = 0; ; ++$i) {
            try { [IO.File]::AppendAllText($report, "$_`r`n", (New-Object Text.UTF8Encoding $false)); return }
            catch [IO.IOException] { if ($i -ge 50) { throw }; Start-Sleep -Milliseconds 40 }
        }
    }
}

function Probe([string]$file) {
    $j = & $probe -v error -show_entries 'format=duration,format_name:stream=codec_type,codec_name,width,height,channels' -of json $file | ConvertFrom-Json
    $s = ($j.streams | ForEach-Object { if ($_.codec_type -eq 'video') { "v:$($_.codec_name) $($_.width)x$($_.height)" } elseif ($_.codec_type -eq 'audio') { "a:$($_.codec_name) $($_.channels)ch" } }) -join ', '
    return ('{0:n2} s [{1}] {2}' -f [double]$j.format.duration, $j.format.format_name, $s)
}

$fails = 0
function Check([bool]$ok, [string]$what) {
    $line = $(if ($ok) { "PASS $what" } else { "FAIL $what" }); if (-not $ok) { $script:fails++ }
    "   $line" | Add-Report
}
function Meta([string]$f) {
    $d = [Windows.Media.Imaging.BitmapDecoder]::Create([Uri]$f, 'None', 'OnLoad'); $fr = $d.Frames[0]; $m = $fr.Metadata
    $q = { param($n) try { $m.GetQuery($n) } catch { $null } }
    [pscustomobject]@{ W = $fr.PixelWidth; H = $fr.PixelHeight; Gps = [bool](& $q '/app1/ifd/gps/{ushort=2}'); Make = (& $q '/app1/ifd/{ushort=271}')
        Orient = (& $q '/app1/ifd/{ushort=274}'); Codec = $d.CodecInfo.FriendlyName }
}
function PdfText([string]$f) { [Text.Encoding]::GetEncoding(28591).GetString([IO.File]::ReadAllBytes($f)) }
function Pages([string]$f) { ([regex]::Matches((PdfText $f), '/Type\s*/Page[^s]')).Count }
$script:outs = @()
function Run-Job([string]$action, [string[]]$files, [int]$timeout = 180, [string]$snap = '', [switch]$Refused) {
    $script:outs = @()
    if ($Only.Count -and $Only -notcontains $action) { return }
    $res = Join-Path $Out "$action.txt"
    if ($snap) { $env:PLUTO_JOB_SNAP = Join-Path $Out $snap } else { Remove-Item env:PLUTO_JOB_SNAP -ErrorAction SilentlyContinue }
    $argList = @('--job', $action) + ($files | ForEach-Object { "`"$(Join-Path $in $_)`"" }) + @('--out', "`"$res`"")
    $t0 = Get-Date
    $p = Start-Process $exe -ArgumentList ($argList -join ' ') -PassThru
    if (-not $p.WaitForExit($timeout * 1000)) { Stop-Process -Id $p.Id -Force; Check $false "$action took over $timeout s"; return }
    $secs = ((Get-Date) - $t0).TotalSeconds
    "== $action ($($files -join ', ')) exit $($p.ExitCode), $([math]::Round($secs,1)) s" | Add-Report
    if (($p.ExitCode -ne 0) -ne $Refused) { Check $false "$action ended with $($p.ExitCode)" }
    if (Test-Path $res) {
        foreach ($line in Get-Content $res -Encoding utf8) {
            "   $line" | Add-Report
            if ($line -match '^output: (.+)$') {
                $o = $Matches[1]
                $script:outs += $o
                if ((Test-Path $o -PathType Leaf) -and $o -match '\.(mp4|mov|webm|gif|mp3|wav|m4a|flac|ogg)$') { "      probe: $(Probe $o)" | Add-Report }
                elseif (Test-Path $o -PathType Container) { "      folder: $((Get-ChildItem -Recurse $o | Measure-Object).Count) items" | Add-Report }
                elseif (Test-Path $o) { "      size: $((Get-Item $o).Length) bytes" | Add-Report }
                else { Check $false "$o is missing" }
            }
        }
    } else { "   (no result file)" | Add-Report }
}

Run-Job 'video.mp4' @('vp9.webm') -snap 'snap-video-mp4.png'
Run-Job 'video.mov' @('h264.mp4')
Run-Job 'video.webm' @('h264.mp4')
Run-Job 'video.gif' @('h264.mp4')
Run-Job 'video.mp3' @('h264.mp4')
Run-Job 'video.wav' @('h264.mp4')
Run-Job 'video.high' @('h264.mp4')
Run-Job 'video.balanced' @('h264.mp4')
Run-Job 'video.small' @('h264.mp4', 'h264_portrait.mp4')
Run-Job 'video.frame' @('h264.mp4')
Run-Job 'video.mute' @('h264.mp4')
Run-Job 'video.reel' @('h264.mp4')
Run-Job 'video.loudness' @('h264.mp4')
Run-Job 'audio.mp3' @('tone.wav')
Run-Job 'audio.m4a' @('tone.wav')
Run-Job 'audio.wav' @('tone.mp3')
Run-Job 'audio.flac' @('tone.mp3')
Run-Job 'audio.opus' @('tone.wav')
Run-Job 'audio.loudness' @('tone.mp3')
Run-Job 'audio.wave' @('tone.mp3') -snap 'snap-wave.png'
Run-Job 'audio.key' @('tone.mp3', 'tone.wav') -snap 'snap-key.png'
Run-Job 'model.snapshot' @('textured.glb')
Run-Job 'font.install' @('font.ttf') -snap 'snap-font.png'
Run-Job 'archive.folder' @('archive.zip')
Run-Job 'archive.here' @('archive.tar.gz')
Run-Job 'archive.here' @('archive.zip')
Run-Job 'archive.folder' @('names.7z')
Check (@($script:outs | Where-Object { Test-Path $_ -PathType Container } | Get-ChildItem -Recurse -File | Where-Object { ($_.Name -replace '[ -~]') -and $_.Length -eq 3 }).Count -eq 2) 'names outside the code page unpack'
Run-Job 'shortcut.target' @('notepad.lnk')
Run-Job 'shortcut.target' @('missing-target.lnk') -Refused
Run-Job 'audio.mp3' @('photo.jpg') -snap 'snap-error.png' -Refused

# ---- images and PDF (the edit_quick functions). photo.jpg / image.png are 2400 x 1600.
function One([string]$ext) { $o = @($script:outs | Where-Object { $_ -like "*.$ext" }); if ($o.Count) { $o[0] } else { '' } }
Run-Job 'image.jpg' @('image.png');   $o = One 'jpg';  Check ($o -and (Meta $o).Codec -match 'JPEG') "PNG -> JPG ($o)"
Run-Job 'image.png' @('photo.jpg');   $o = One 'png';  Check ($o -and (Meta $o).Codec -match 'PNG') "JPG -> PNG"
Run-Job 'image.webp' @('photo.jpg') -snap 'snap-image.png'
$o = One 'webp'; Check ($o -and ((Get-Content $o -Encoding Byte -TotalCount 12)[8..11] -join ',') -eq '87,69,66,80') "JPG -> WebP (RIFF WEBP)"
Run-Job 'image.avif' @('photo.jpg');  $o = One 'avif'; Check ($o -and (Probe $o) -match 'av1') "JPG -> AVIF ($(if ($o) { Probe $o }))"
Run-Job 'image.pdf' @('photo.jpg');   $o = One 'pdf';  Check ($o -and (Pages $o) -eq 1) "JPG -> 1-page PDF"
Run-Job 'image.half' @('photo.jpg');  $o = One 'jpg';  $m = Meta $o; Check ($m.W -eq 1200 -and $m.H -eq 800) "resize 50% -> $($m.W)x$($m.H)"
$first = $o; $firstHash = (Get-FileHash $first).Hash
Run-Job 'image.half' @('photo.jpg');  $o = One 'jpg';  Check ($o -ne $first -and $o -match '\(resized 2\)' -and (Get-FileHash $first).Hash -eq $firstHash) "second run -> new name, first kept ($o)"
Run-Job 'image.1080' @('photo.jpg');  $m = Meta (One 'jpg'); Check ($m.W -eq 1080 -and $m.H -eq 720) "resize 1080 px -> $($m.W)x$($m.H)"
Run-Job 'image.2048' @('photo.jpg');  $m = Meta (One 'jpg'); Check ($m.W -eq 2048) "resize 2048 px -> $($m.W)x$($m.H)"
Run-Job 'image.compress' @('photo.jpg', 'image.png', 'clear.png', 'alpha.png')
Check ($script:outs.Count -eq 3) "compress 4 pictures, one is small already -> $($script:outs.Count) files"
Check ((Get-Content $report -Raw) -match 'info: alpha\.png\tAlready small') "the small one is named, without a larger copy"
foreach ($c in $script:outs) { "      $([IO.Path]::GetFileName($c)): $((Get-Item $c).Length) bytes" | Add-Report }
$cj = @($script:outs | Where-Object { $_ -match '^.*\\photo \(compressed\)' })[0]; if ($cj) { Check ((Get-Item $cj).Length -lt (Get-Item "$in\photo.jpg").Length) "compressed JPEG is smaller" }
$ca = @($script:outs | Where-Object { $_ -match 'clear \(compressed\)' })[0]; Check ($ca -like '*.png' -and (Get-Item $ca).Length -lt (Get-Item "$in\clear.png").Length) "transparent PNG stays PNG and is smaller ($ca)"
Run-Job 'image.strip' @('gps.jpg');   $m = Meta (One 'jpg'); Check (-not $m.Gps -and -not $m.Make) "location + camera removed (gps $($m.Gps), make '$($m.Make)')"
Check ((Meta "$in\gps.jpg").Gps) "the original still has its GPS (never overwritten)"
Run-Job 'image.left' @('gps.jpg');    $o = One 'jpg'; Check ((Meta $o).Orient -eq 8 -and (Get-Item $o).Length -eq (Get-Item "$in\gps.jpg").Length) "JPEG rotated left losslessly (orientation $((Meta $o).Orient))"
Run-Job 'image.right' @('image.png'); $m = Meta (One 'png'); Check ($m.W -eq 1600 -and $m.H -eq 2400) "PNG rotated right -> $($m.W)x$($m.H)"
Run-Job 'image.combine' @('photo.jpg', 'image.png', 'alpha.png'); $o = One 'pdf'; Check ($o -and (Pages $o) -eq 3) "3 pictures -> 3-page PDF ($o)"
$sp = Pages "$in\sample.pdf"; $lp = Pages "$in\landscape.pdf"
"   sample.pdf: $sp pages, landscape.pdf: $lp pages" | Add-Report
Run-Job 'pdf.merge' @('sample.pdf', 'landscape.pdf'); $o = One 'pdf'; Check ($o -and (Pages $o) -eq $sp + $lp) "merge -> $(if ($o) { Pages $o }) pages"
Run-Job 'pdf.split' @('sample.pdf');  Check ($script:outs.Count -eq $sp -and @($script:outs | Where-Object { (Pages $_) -ne 1 }).Count -eq 0) "split -> $($script:outs.Count) one-page PDFs"
Run-Job 'pdf.left' @('sample.pdf');   $o = One 'pdf'; Check ($o -and ([regex]::Matches((PdfText $o), '/Rotate 270')).Count -eq $sp) "rotate left -> /Rotate 270 on every page"
Run-Job 'pdf.right' @('sample.pdf');  $o = One 'pdf'; Check ($o -and ([regex]::Matches((PdfText $o), '/Rotate 90')).Count -eq $sp) "rotate right -> /Rotate 90 on every page"
Check ((PdfText "$in\sample.pdf") -match 'sample\.html') "the original keeps its title"
Run-Job 'pdf.strip' @('sample.pdf');  $o = One 'pdf'; $t = PdfText $o; Check ($o -and $t -notmatch '/Info' -and $t -notmatch 'sample\.html' -and (Pages $o) -eq $sp) "metadata removed, pages kept"
Run-Job 'pdf.png' @('landscape.pdf'); Check ($script:outs.Count -eq $lp -and @($script:outs | Where-Object { $_ -notlike '*.png' }).Count -eq 0) "pages as PNG -> $($script:outs.Count) files"
if ($script:outs.Count) { Copy-Item $script:outs[0] (Join-Path $Out 'look-pdf-page.png') }   # to look at

# Nothing given as input was changed.
$now = Get-ChildItem $in -File | Where-Object { $inputs -match "^$([regex]::Escape($_.Name))\|" } | ForEach-Object { "$($_.Name)|$((Get-FileHash $_.FullName -Algorithm SHA256).Hash)" }
Check (@(Compare-Object $inputs $now).Count -eq 0) "every input file unchanged ($($inputs.Count))"
"$fails failure(s)" | Add-Report
Remove-Item env:PLUTO_JOB_TEST, env:PLUTO_JOB_SANDBOX, env:PLUTO_JOB_SNAP -ErrorAction SilentlyContinue
Write-Host "report: $report ($fails failure(s))"
exit $fails
