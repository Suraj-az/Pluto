<#
  The in-app right-click menus through the scripted tests. Real menus are never shown in test mode: every menu's items are
  logged, `menu:<item>` picks one, `menusnap:<png>` draws one. Quick actions only report what they would start in test mode.

    .\src\menu\tools\test-inapp.ps1 -Build build\w9 [-Out <dir>]
#>
param(
    [string]$Build = 'build\Release',
    [string]$TestData = '',
    [string]$Out = ''
)
$ErrorActionPreference = 'Stop'
$root = Resolve-Path (Join-Path $PSScriptRoot '..\..\..')
if (-not [IO.Path]::IsPathRooted($Build)) { $Build = Join-Path $root $Build }
if (-not $TestData) { $TestData = Join-Path $root 'testdata' }
if (-not (Test-Path $TestData)) { throw 'No test data: run tools\make-testdata.ps1 first, or pass -TestData' }
if (-not $Out) { $Out = Join-Path $env:TEMP 'pluto-inapp-test' }
New-Item -ItemType Directory -Force $Out | Out-Null
$exe = Join-Path $Build 'Pluto.exe'
$t = $TestData
$report = Join-Path $Out 'inapp.txt'
'' | Set-Content $report -Encoding utf8

function Snap([string]$name, [string[]]$files, [string]$script, [switch]$grid, [hashtable]$envs = @{}) {
    $png = Join-Path $Out "$name.png"
    $res = Join-Path $Out "$name.txt"
    # --snap <first file> <png> [more files]: the PNG must come second, or a test file would be overwritten by the capture.
    $argList = "--snap `"$($files[0])`" `"$png`""
    if ($files.Count -gt 1) { $argList += ' ' + (($files | Select-Object -Skip 1 | ForEach-Object { "`"$_`"" }) -join ' ') }
    $argList += " --wait 600 --timeout 30000 --out `"$res`" --script `"$script`""
    if ($grid) { $argList += ' --grid' }
    foreach ($k in $envs.Keys) { Set-Item "env:$k" $envs[$k] }
    $p = Start-Process $exe -ArgumentList $argList -PassThru
    if (-not $p.WaitForExit(60000)) { Stop-Process -Id $p.Id -Force; throw "Preview timed out in $name" }
    foreach ($k in $envs.Keys) { Remove-Item "env:$k" -ErrorAction SilentlyContinue }
    "== $name (exit $($p.ExitCode))" | Add-Content $report -Encoding utf8
    $text = Get-Content -LiteralPath $res -Raw -Encoding utf8
    $expected = @{
        'video-menu' = 'quick action: video.mp4 (1 files)'
        'audio-menu' = 'quick action: audio.key (1 files)'
        'model-menu' = 'quick action: model.snapshot (1 files)'
        'grid-images' = 'quick action: slideshow (3 files)'
        'grid-videos' = 'quick action: merge (3 files)'
        'when-ready' = 'when_ready media.waveform, info panel open'
    }
    $marker = if ($expected.ContainsKey($name)) { $expected[$name] } else { 'menu: [' }
    if ($p.ExitCode -ne 0 -or !$text.Contains($marker)) { throw "Failed $name, expected $marker in $res" }
    if (Test-Path $res) { Get-Content $res -Encoding utf8 | ForEach-Object { "   $_" } | Add-Content $report -Encoding utf8 }
}

# Preview of a video: the right-click menu with Quick actions, Info, Waveform; pick Convert to > MP4 (reported only).
Snap 'video-menu' @("$t\video\h264.mp4") "menusnap:$Out\video-menu-drawn.png;rclick:50%,50%;rclick:50%,50%;menu:MP4;rclick:50%,50%;menu:Info;rclick:50%,50%;wait:300"
# Music, an image, a PDF, an archive, a font, a 3D model: which quick actions each one shows.
Snap 'audio-menu' @("$t\audio\tone.mp3") 'rclick:50%,50%;menu:Show key and BPM;rclick:50%,50%'
Snap 'image-menu' @("$t\image\photo.jpg") 'rclick:50%,50%'
Snap 'pdf-menu' @("$t\docs\sample.pdf") 'rclick:50%,50%'
Snap 'archive-menu' @("$t\misc\archive.zip") 'rclick:50%,50%'
Snap 'model-menu' @("$t\model\textured.glb") 'rclick:50%,50%;menu:Save a snapshot (PNG);rclick:50%,50%'
# Grid of several videos: the actions for all of them (Merge into one video).
Snap 'grid-videos' @("$t\video\h264.mp4", "$t\video\vp9.webm", "$t\video\h264_portrait.mp4") 'rclick:20%,30%;menu:Merge into one video;rclick:20%,30%' -grid
Snap 'grid-images' @("$t\image\photo.jpg", "$t\image\image.png", "$t\image\image.webp") 'rclick:20%,30%;menu:Make a slideshow;rclick:20%,30%' -grid
# What a quick action from Explorer asks the preview for once it shows the file (Show info; a previewer action by its key).
Snap 'when-ready' @("$t\audio\tone.mp3") 'when_ready:info;when_ready:media.waveform;wait:500'
# Editors (PLUTO_EDIT_TEST, on copies): right-click menus of the video editor (picture, clip), the image editor and the PDF editor.
$ed = Join-Path $Out 'edit-in'
New-Item -ItemType Directory -Force $ed | Out-Null
foreach ($f in 'video\h264.mp4', 'video\vp9.webm', 'image\photo.jpg', 'docs\sample.pdf') { Copy-Item (Join-Path $t $f) $ed }
function Edit([string]$name, [string]$file, [string]$steps) {
    $dir = Join-Path $Out $name
    New-Item -ItemType Directory -Force $dir | Out-Null
    $env:PLUTO_EDIT_TEST = "$file|$steps|$dir"; $env:PLUTO_EDIT_TEST_TIMEOUT = '60000'
    $first = $file.Split('*')[0]
    $p = Start-Process $exe -ArgumentList "--snap `"$first`" `"$dir\host.png`" --wait 120000 --timeout 120000" -PassThru
    if (-not $p.WaitForExit(90000)) { Stop-Process -Id $p.Id -Force; throw "Editor timed out in $name" }
    Remove-Item env:PLUTO_EDIT_TEST, env:PLUTO_EDIT_TEST_TIMEOUT
    $text = Get-Content "$dir\edit-test.txt" -Raw -Encoding utf8
    if ($p.ExitCode -ne 0 -or $text -notmatch 'done: 0 failure' -or $text -notmatch '\]\s+menu: ' -or $text -match '\]\s+FAIL') {
        throw "Editor did not complete menu checks in $dir"
    }
    "== $name" | Add-Content $report -Encoding utf8
    Get-Content "$dir\edit-test.txt" -Encoding utf8 -ErrorAction SilentlyContinue | Where-Object { $_ -match 'menu:|note:|multi=|FAIL|done:' } |
        ForEach-Object { "   $_" } | Add-Content $report -Encoding utf8
}
Edit 'edit-video' "$ed\h264.mp4*$ed\vp9.webm" "wait:3000;rclick:0.4,0.3;menu:Add a marker;rclick:0.4,0.3;wait:500;x:expect:markers 1"
Edit 'edit-image' "$ed\photo.jpg" "wait:1500;menusnap:$Out\edit-image-menu.png;rclick:0.5,0.5;menu:Rotate right;rclick:0.5,0.5;wait:500;snap:$Out\edit-image-rotated.png"
Edit 'edit-pdf' "$ed\sample.pdf" "wait:2000;menusnap:$Out\edit-pdf-menu.png;rclick:0.6,0.5;menu:Rotate right;rclick:0.6,0.5;wait:500;rclick:0.05,0.1;snap:$Out\edit-pdf-rotated.png"
Write-Host "report: $report"
