# Test offline repair and rollback using inert data only.
param([string]$Build = 'build\w5', [string]$Work = "$env:TEMP\pluto-deps-test", [switch]$NoHarnessBuild)
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$inst = Join-Path $Work ([guid]::NewGuid().ToString())
New-Item -ItemType Directory -Force $inst | Out-Null
[IO.File]::WriteAllText((Join-Path $inst 'ffmpeg.exe'), 'original')
[IO.File]::WriteAllText((Join-Path $inst 'ffprobe.exe'), 'paired')
[IO.File]::WriteAllText((Join-Path $inst 'partial.bin'), 'interrupted')

if (-not $NoHarnessBuild) {
    & powershell -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'build-appwin-harness.ps1') -From $Build | Out-Host
    if ($LASTEXITCODE) { throw 'Dependency harness build failed' }
}
$h = Join-Path $root 'build\appwin-harness\appwin_harness.exe'
function RunHarness($argList, $timeoutMs) {
    $out = Join-Path $Work ("harness-" + $argList[0] + ".txt")
    $p = Start-Process -FilePath $h -ArgumentList $argList -WindowStyle Hidden -PassThru -RedirectStandardOutput $out
    $null = $p.Handle   # keeps the handle so ExitCode is there after WaitForExit
    if (-not $p.WaitForExit($timeoutMs)) { Stop-Process -Id $p.Id -Force; Write-Host "TIMEOUT: $($argList[0])"; return 99 }
    Get-Content $out | Out-Host
    return $p.ExitCode
}
& (Join-Path $PSScriptRoot 'test-support.ps1') -Harness $h
$r1 = RunHarness @('deps', "`"$inst`"") 600000
$r2 = RunHarness @('selftest') 300000
Write-Host "deps: exit $r1   selftest: exit $r2"
exit ([int]($r1 -ne 0) + [int]($r2 -ne 0))
