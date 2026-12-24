# Run only the supplied build on disposable copies. No Explorer or resident required.
param([Parameter(Mandatory=$true)][string]$Build, [Parameter(Mandatory=$true)][string]$Fixtures, [switch]$Measure,
      [switch]$Extended, [ValidateRange(1,40)][int]$Rounds = 5)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
. (Join-Path $PSScriptRoot 'msvc-env.ps1')
Initialize-PlutoMsvc
$dir = Join-Path $root ('build\route-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $dir | Out-Null
$test = Join-Path $dir 'routing.exe'
& cl.exe /nologo /utf-8 /std:c++20 /EHsc /W3 /DUNICODE /D_UNICODE /I "$root\src" "/Fo$dir\routing.obj" "/Fe$test" "$PSScriptRoot\preview_route_test.cpp" user32.lib psapi.lib
if ($LASTEXITCODE) { throw 'Could not build worker test' }
foreach ($name in 'Pluto.exe','pdfium.dll','libmpv-2.dll') {
    Copy-Item -LiteralPath (Join-Path $Build $name) -Destination $dir
}
$suffix = ''
function Find-Sample([string]$name) { (Get-ChildItem -LiteralPath $Fixtures -Recurse -File -Filter $name | Select-Object -First 1).FullName }
if ($Measure -or $Extended) {
    $suffix = if ($Extended) { " --extended $Rounds" } else { " --measure $Rounds" }
    $video = Join-Path $dir 'h264.mp4'
    Copy-Item -LiteralPath (Find-Sample 'h264.mp4') -Destination $video
    Set-Content -LiteralPath $video -Stream Zone.Identifier -Value '[ZoneTransfer]','ZoneId=3' -Encoding Ascii
}
foreach ($name in 'sample.pdf','alpha.png','cube_ascii.fbx') {
    Copy-Item -LiteralPath (Find-Sample $name) -Destination $dir
}
if ($Extended) {
    Copy-Item -LiteralPath (Find-Sample 'code_sample.cpp') -Destination $dir
    foreach ($name in 'alpha.png','cube_ascii.fbx','code_sample.cpp') {
        Set-Content -LiteralPath (Join-Path $dir $name) -Stream Zone.Identifier -Value '[ZoneTransfer]','ZoneId=3' -Encoding Ascii
    }
}
$pdf = Join-Path $dir 'sample.pdf'
$hash = (Get-FileHash -LiteralPath $pdf).Hash
$card = Join-Path $dir 'card.exe'
Copy-Item -LiteralPath $test -Destination $card
Set-Content -LiteralPath $card -Stream Zone.Identifier -Value '[ZoneTransfer]','ZoneId=3' -Encoding Ascii
Set-Content -LiteralPath $pdf -Stream Zone.Identifier -Value '[ZoneTransfer]','ZoneId=3' -Encoding Ascii
Set-Content -LiteralPath (Join-Path $dir 'pluto.ini') -Value '[Pluto]','log=0','on_top=0','onboarded=1' -Encoding Ascii
$timeout = if ($Extended) { 30000 + 12000 * $Rounds } elseif ($Measure) { 30000 + 6000 * $Rounds } else { 60000 }
foreach ($part in $(if ($suffix) { $suffix } else { '', ' --open' })) {
    $p = Start-Process $test -ArgumentList ('"' + $dir + '\Pluto.exe" "' + $dir + '"' + $part) -NoNewWindow -PassThru
    $null = $p.Handle
    if (!$p.WaitForExit($timeout)) {
        Stop-Process -InputObject $p
        throw 'Worker test timed out'
    }
    if ($p.ExitCode) { throw "Worker test failed ($($p.ExitCode))" }
}
if ((Get-FileHash -LiteralPath $pdf).Hash -ne $hash -or
    !(Get-Content -LiteralPath $pdf -Stream Zone.Identifier | Select-String -SimpleMatch 'ZoneId=3')) {
    throw 'Input file or download marker changed'
}
Write-Host 'PASS original bytes and download marker retained'
