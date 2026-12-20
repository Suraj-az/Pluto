<#
  Regression checks (image / PDF / subtitle editing + the headless quick actions of src/edit/edit_quick.h).
    .\tools\test-image-pdf.ps1 [-Exe build\Release\Pluto.exe] [-Out $env:TEMP\pluto-image-pdf-test] [-TestData <testdata folder>]
  Makes its own inputs (a JPEG with GPS + camera EXIF, subtitles) in -Out, runs scripted editor sessions
  (PLUTO_EDIT_TEST, each with a hard timeout) and the "quick:" test steps, then checks the outputs: metadata (WIC),
  sizes, PDF pages / rotation / document info, subtitle text. Prints PASS / FAIL lines and exits with the failure count.
#>
param([string]$Exe = '', [string]$Out = "$env:TEMP\pluto-image-pdf-test", [string]$TestData = '')
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
if (-not $Exe) { $Exe = Join-Path $root 'build\Release\Pluto.exe' }
$Exe = (Resolve-Path $Exe).Path
$T = if ($TestData) { $TestData } else { Join-Path $root 'testdata' }   # made by tools\make-testdata.ps1
if (Test-Path $Out) { Remove-Item -Recurse -Force $Out }
New-Item -ItemType Directory -Force $Out, "$Out\in", "$Out\split", "$Out\png" | Out-Null
$fails = 0
function Check([bool]$ok, [string]$what) { if ($ok) { Write-Host "PASS $what" } else { Write-Host "FAIL $what" -ForegroundColor Red; $script:fails++ } }

# ---- inputs
Add-Type -AssemblyName PresentationCore, WindowsBase
$src = [Windows.Media.Imaging.BitmapDecoder]::Create([Uri]"$T\image\image.png", 'None', 'OnLoad').Frames[0]
foreach ($o in 1, 6) {
    $md = New-Object Windows.Media.Imaging.BitmapMetadata('jpg')
    $md.SetQuery('/app1/ifd/{ushort=271}', 'TestCam'); $md.SetQuery('/app1/ifd/{ushort=272}', 'X100')
    $md.SetQuery('/app1/ifd/{ushort=274}', [uint16]$o); $md.SetQuery('/app1/ifd/exif/{ushort=36867}', '2026:11:30 10:20:30')
    $md.SetQuery('/app1/ifd/gps/{ushort=1}', 'N'); $md.SetQuery('/app1/ifd/gps/{ushort=2}', [uint64[]]((48 + (1 -shl 32)), (51 + (1 -shl 32)), (2400 + (100 -shl 32))))
    $enc = New-Object Windows.Media.Imaging.JpegBitmapEncoder; $enc.QualityLevel = 90
    $enc.Frames.Add([Windows.Media.Imaging.BitmapFrame]::Create($src, $null, $md, $null))
    $fs = [IO.File]::Create("$Out\in\gps$o.jpg"); $enc.Save($fs); $fs.Close()
}
[IO.File]::WriteAllText("$Out\in\a.srt", "1`r`n00:00:01,000 --> 00:00:03,500`r`nHello <i>there</i> & friends`r`n`r`n2`r`n01:02:03,004 --> 01:02:05,000`r`nSecond`r`n")
[IO.File]::WriteAllText("$Out\in\b.vtt", "WEBVTT`n`nNOTE x`n`nid1`n00:01.000 --> 00:03.500 align:start`n<v Roger>Hi <b>you</b></v> &amp; me`n")

function Meta([string]$f) {
    $d = [Windows.Media.Imaging.BitmapDecoder]::Create([Uri]$f, 'None', 'OnLoad'); $fr = $d.Frames[0]; $m = $fr.Metadata
    $q = { param($n) try { $m.GetQuery($n) } catch { $null } }
    [pscustomobject]@{ W = $fr.PixelWidth; H = $fr.PixelHeight; Gps = [bool](& $q '/app1/ifd/gps/{ushort=2}'); Make = (& $q '/app1/ifd/{ushort=271}')
        Orient = (& $q '/app1/ifd/{ushort=274}'); Date = (& $q '/app1/ifd/exif/{ushort=36867}'); Author = $(try { $m.Author -join ';' } catch { '' }) }
}
function RunEdit([string]$file, [string]$steps, [string]$dir) {
    New-Item -ItemType Directory -Force $dir | Out-Null
    Set-Content -Path "$dir\steps.txt" -Value $steps -Encoding UTF8
    $env:PLUTO_EDIT_TEST = "$file|@$dir\steps.txt|$dir"; $env:PLUTO_EDIT_TEST_TIMEOUT = '240000'
    $p = Start-Process $Exe -ArgumentList "--snap `"$file`" `"$dir\host.png`" --wait 600000 --timeout 600000" -PassThru
    if (-not $p.WaitForExit(260000)) { Stop-Process -Id $p.Id -Force; Write-Host "TIMEOUT pid $($p.Id)" }
    Remove-Item env:PLUTO_EDIT_TEST
    $log = Get-Content "$dir\edit-test.txt" -Encoding UTF8 -ErrorAction SilentlyContinue
    $log | Where-Object { $_ -match 'FAIL' } | ForEach-Object { Write-Host "  $_" }
    Check ($p.ExitCode -eq 0) "editor session $([IO.Path]::GetFileName($file)) (exit $($p.ExitCode))"
    return $log
}

# ---- image editor: adjust, background, save options
$O = "$Out\img"
RunEdit "$Out\in\gps1.jpg" @"
x:expect:strip=1
tool:Adjust colours
x:adj:vibrance=60
x:adj:hue=20
x:adj:sharpen=40
x:adj:levels=1
x:adj:bw=1
x:adj:tint=50
x:adj:blur=10
saveas:$O\adjust.png
waitjob
tool:Background and padding
x:pad:aspect=9:16
x:pad:margin=5
x:pad:bg=none
x:pad:radius=10
saveas:$O\story.png
waitjob
x:pad:bg=blur
tool:Save options
x:save:author=Ada Lovelace
x:save:copyright=(c) 2026 Ada
saveas:$O\story.jpg
waitjob
x:save:fit=400
saveas:$O\fit.jpg
waitjob
x:save:fit=0
x:save:format=webp
x:save:q=70
wait:1500
x:estimate
saveas:$O\story.webp
waitjob
"@ $O | Out-Null
$m = Meta "$O\story.jpg"
Check ($m.W -eq 2640 -and $m.H -eq 4693) "background 9:16 + 5 % margin -> $($m.W)x$($m.H)"
Check (-not $m.Gps -and -not $m.Make -and $m.Date) "strip removes GPS / camera, keeps the date"
Check ($m.Author -eq 'Ada Lovelace') "author written ($($m.Author))"
Check ((Get-Item "$O\fit.jpg").Length -le 400KB) "fit in 400 KB -> $((Get-Item "$O\fit.jpg").Length) bytes"
$px = New-Object byte[] 4
$c = New-Object Windows.Media.Imaging.FormatConvertedBitmap([Windows.Media.Imaging.BitmapDecoder]::Create([Uri]"$O\story.png", 'None', 'OnLoad').Frames[0], [Windows.Media.PixelFormats]::Bgra32, $null, 0)
$c.CopyPixels((New-Object Windows.Int32Rect(3, 3, 1, 1)), $px, 4, 0)
Check ($px[3] -eq 0) "transparent padding in PNG"
Check (Test-Path "$O\story.webp") "WebP written"

# ---- quick actions (headless)
$Q = "$Out\quick"
New-Item -ItemType Directory -Force $Q | Out-Null
$log = RunEdit "$T\image\photo.jpg" @"
quick:ranges|1-3, 5, 8-|9
quick:!ranges|2-40|9
quick:image|$Out\in\gps1.jpg|$Q\conv.avif|format=avif,q=60
quick:image|$Out\in\gps1.jpg|$Q\long.jpg|long=1080,strip=1
quick:image|$T\image\huge_12000x8000.jpg|$Q\half.jpg|scale=0.5
quick:image|$Out\in\gps1.jpg|$Q\fit.webp|format=webp,fit=60
quick:image|$Out\in\gps1.jpg|$Q\rotR.jpg|rot=1
quick:image|$Out\in\gps6.jpg|$Q\rotL.jpg|rot=3
quick:image|$T\image\image.png|$Q\rotR.png|rot=1
quick:image|$T\image\image.exr|$Q\exr.jpg|format=jpg
quick:!image|$T\image\image.png|$Q\x.png|fit=50
quick:img2pdf|$Q\pics.pdf|a4=1|$Out\in\gps1.jpg|$Out\in\gps6.jpg|$T\image\alpha.png
quick:pdfmerge|$Q\merged.pdf|$T\docs\sample.pdf|$T\docs\landscape.pdf
quick:!pdfmerge|$Q\bad.pdf|$T\docs\sample.pdf|$T\docs\password.pdf
quick:pdfsplit|$T\docs\sample.pdf|$Out\split|ranges=1-2, 4, 5-
quick:pdfrotate|$T\docs\sample.pdf|$Q\rot.pdf|3
quick:pdfstrip|$T\docs\sample.pdf|$Q\nometa.pdf
quick:pdfpng|$T\docs\landscape.pdf|$Out\png|72
quick:subshift|$Out\in\a.srt|$Q\shift.srt|-0.5
quick:subconvert|$Out\in\a.srt|$Q\a.vtt
quick:subconvert|$Out\in\b.vtt|$Q\b.srt
"@ "$Q\log"
Check (($log | Select-String '^\[.*\]   (ok |PASS |ranges )').Count -eq 21 -and -not ($log | Select-String '^\[.*\]   FAIL')) "21 quick steps ok"
$m = Meta "$Q\long.jpg"; Check ($m.W -eq 1080 -and -not $m.Gps) "long side 1080 + strip ($($m.W)x$($m.H))"
$m = Meta "$Q\half.jpg"; Check ($m.W -eq 6000 -and $m.H -eq 4000) "huge picture at 50 % ($($m.W)x$($m.H))"
Check ((Get-Item "$Q\fit.webp").Length -le 60KB) "WebP fit in 60 KB"
Check ((Meta "$Q\rotR.jpg").Orient -eq 6 -and (Get-Item "$Q\rotR.jpg").Length -eq (Get-Item "$Out\in\gps1.jpg").Length) "lossless JPEG rotate (orientation 6, same size)"
Check ((Meta "$Q\rotL.jpg").Orient -eq 1) "orientation 6 turned left -> 1"
$m = Meta "$Q\rotR.png"; Check ($m.W -eq 1600 -and $m.H -eq 2400) "PNG rotated by re-encoding"
Check ((Get-ChildItem "$Out\split\*.pdf").Count -eq 3 -and (Get-ChildItem "$Out\png\*.png").Count -eq 1) "split 3 parts, 1 PNG page"
$pdf = [Text.Encoding]::GetEncoding(28591).GetString([IO.File]::ReadAllBytes("$Q\rot.pdf"))
Check (([regex]::Matches($pdf, '/Rotate 270')).Count -eq 6) "6 pages rotated left"
Check ($pdf -match '/Title \(sample\.html\)') "rebuilt PDF keeps its title"
$pdf = [Text.Encoding]::GetEncoding(28591).GetString([IO.File]::ReadAllBytes("$Q\nometa.pdf"))
Check ($pdf -notmatch '/Info' -and $pdf -notmatch 'sample\.html') "metadata removed"
$pdf = [Text.Encoding]::GetEncoding(28591).GetString([IO.File]::ReadAllBytes("$Q\pics.pdf"))
Check ($pdf -notmatch 'TestCam' -and ([regex]::Matches($pdf, '/Type/Page[^s]')).Count -eq 3) "pictures -> 3-page PDF without EXIF"
Check ((Get-Content "$Q\shift.srt" -Raw) -match '00:00:00,500 --> 00:00:03,000') "subtitles shifted"
Check ((Get-Content "$Q\a.vtt" -Raw) -match '^WEBVTT' -and (Get-Content "$Q\a.vtt" -Raw) -match '01:02:03\.004') "SRT -> VTT"
Check ((Get-Content "$Q\b.srt" -Raw) -match '00:00:01,000 --> 00:00:03,500\r\nHi <b>you</b> & me') "VTT -> SRT"

# ---- PDF editor + text editor
$P = "$Out\pdf"; Copy-Item "$T\docs\sample.pdf" "$Out\in\doc.pdf"
RunEdit "$Out\in\doc.pdf" @"
x:rotate_all_right
x:meta:title=Report
x:split:every=4
waitjob
saveas:$P\edited.pdf
waitjob
"@ $P | Out-Null
$pdf = [Text.Encoding]::GetEncoding(28591).GetString([IO.File]::ReadAllBytes("$P\edited.pdf"))
Check ($pdf -match '/Title \(Report\)' -and ([regex]::Matches($pdf, '/Rotate 90')).Count -eq 6) "PDF editor: title + rotate all"
Check ((Get-ChildItem "$Out\in\doc (pages*.pdf").Count -eq 2) "PDF editor: split every 4 pages -> 2 files"
$S = "$Out\subs"; Copy-Item "$Out\in\a.srt" "$Out\in\c.srt"
RunEdit "$Out\in\c.srt" @"
x:sub_shift=2
x:expect:text~00:00:03,000 --> 00:00:05,500
saveas:$S\c.vtt
waitjob
x:expect:text~WEBVTT
"@ $S | Out-Null
Check ((Get-Content "$S\c.vtt" -Raw) -match '00:00:03\.000 --> 00:00:05\.500') "text editor: shift + save as WebVTT"

Write-Host "$fails failure(s)"
exit $fails
