<#
  The Explorer menu without Explorer. Builds menu_test.exe, loads PlutoMenu64.dll from a build folder (no registration) and
  prints the "Pluto" submenu for sample selections, a few dry-run invocations (the Pluto.exe command line, nothing is started)
  and an icon sheet. Nothing touches the registry or the real Explorer.

    .\src\menu\tools\test-menu.ps1 -Build build\w9 [-TestData ..\..\testdata] [-Out <dir>]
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
if (-not $Out) { $Out = Join-Path $Build 'menu-test' }
New-Item -ItemType Directory -Force $Out | Out-Null

Get-Content (Join-Path $Build 'msvc-env.txt') | ForEach-Object { if ($_ -match '^([^=]+)=(.*)$') { Set-Item "env:$($Matches[1])" $Matches[2] } }
$obj = Join-Path $Build 'obj\menu'
New-Item -ItemType Directory -Force $obj | Out-Null
$exe = Join-Path $Build 'menu_test.exe'
& cl.exe /nologo /std:c++20 /utf-8 /EHsc /W3 /O1 /MT /DUNICODE /D_UNICODE /DNOMINMAX "/I$root\src" "/Fo$obj\" "/Fe$exe" "$root\src\menu\tools\menu_test.cpp" | Out-Null
if ($LASTEXITCODE) { throw 'menu_test.exe failed to build' }
$dll = Join-Path $Build 'PlutoMenu64.dll'

$t = $TestData
$cases = [ordered]@{
    'one video'          = @("$t\video\h264.mp4")
    'several videos'     = @("$t\video\h264.mp4", "$t\video\vp9.webm", "$t\video\prores_422hq_1080p.mov")
    'audio'              = @("$t\audio\tone.mp3")
    'image'              = @("$t\image\photo.jpg")
    'several images'     = @("$t\image\photo.jpg", "$t\image\image.png", "$t\image\image.webp")
    'pdf'                = @("$t\docs\sample.pdf")
    'several pdfs'       = @("$t\docs\sample.pdf", "$t\docs\landscape.pdf")
    'folder'             = @("$t\video")
    'folder background'  = @('--bg', "$t\video")
    'drive'              = @('C:\')
    'mixed'              = @("$t\video\h264.mp4", "$t\image\photo.jpg", "$t\docs\sample.pdf")
    'video + folder'     = @("$t\video\h264.mp4", "$t\audio")
    '3d'                 = @("$t\model\textured.glb")
    'font'               = @("$t\misc\font.ttf")
    'web font'           = @("$t\misc\font.woff")
    'archive'            = @("$t\misc\archive.zip")
    'shortcut'           = @("$t\misc\notepad.lnk")
    'text'               = @("$t\docs\notes.md")
    'unknown'            = @("$t\misc\unknown.bin")
}
$log = Join-Path $Out 'menu-dump.txt'
'' | Set-Content $log -Encoding utf8
function Run-Case([string]$name, [string[]]$a) {
    # A trailing backslash would escape the closing quote ("C:\"): double it.
    $args2 = @("`"$dll`"") + ($a | ForEach-Object { if ($_ -like '--*') { $_ } elseif ($_.EndsWith('\')) { "`"$_\`"" } else { "`"$_`"" } })
    $o = Join-Path $Out 'case.txt'
    $p = Start-Process $exe -ArgumentList ($args2 -join ' ') -NoNewWindow -PassThru -RedirectStandardOutput $o
    [void]$p.Handle
    if (-not $p.WaitForExit(30000)) { Stop-Process -Id $p.Id -Force; "== $name : TIMEOUT" | Add-Content $log; throw "Menu test timed out: $name" }
    "== $name" | Add-Content $log -Encoding utf8
    Get-Content $o -Encoding utf8 | Add-Content $log -Encoding utf8
    if ($p.ExitCode -ne 0) { throw "Menu test failed: $name ($($p.ExitCode))" }
}
foreach ($k in $cases.Keys) { Run-Case $k $cases[$k] }
Run-Case 'overlapping selections and replacement root' @('--interleave', "$t\docs\sample.pdf", "$t\video\h264.mp4")
# Dry-run invocations: the command line each entry would start.
Run-Case 'invoke: convert one video to MP4' @('--invoke', 'Convert to/MP4', "$t\video\h264.mp4")
Run-Case 'invoke: merge videos' @('--invoke', 'Merge into one video', "$t\video\h264.mp4", "$t\video\vp9.webm")
Run-Case 'invoke: background batch rename' @('--invoke', 'Batch rename', '--bg', "$t\video")
Run-Case 'invoke: copy path' @('--invoke', 'Copy path', "$t\image\photo.jpg")
Run-Case 'icons' @('--icons', (Join-Path $Out 'icons.png'), "$t\video\h264.mp4", "$t\video\vp9.webm")
Write-Host "menu dump: $log"
