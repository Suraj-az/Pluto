<#
  Tests the tray module's non-UI code with the harness (build it first with build-harness.ps1):
    - selftest: crash-loop guard, shortcut sync in a temp folder, settings file/config writes
    - each crash kind: a minidump appears, the "relaunched" process starts and finds the
      single-instance mutex free
    - crash loop: 3 quick crashes -> only 2 relaunches; dump folder keeps the newest 5

    powershell -ExecutionPolicy Bypass -File src\tray\tools\test-tray.ps1
#>
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$h = Join-Path $root 'build\tray-harness\tray_harness.exe'
if (-not (Test-Path $h)) { throw "build the harness first: $PSScriptRoot\build-harness.ps1" }
$work = Join-Path $root 'build\tray-harness\crashtest'
$fail = 0
function Check([bool]$ok, [string]$what) {
    Write-Host ('{0}  {1}' -f $(if ($ok) { 'PASS' } else { 'FAIL' }), $what)
    if (-not $ok) { $script:fail++ }
}
function Reset-Dir { if (Test-Path $work) { Remove-Item -Recurse -Force $work }; New-Item -ItemType Directory $work | Out-Null }
function Wait-Marker([int]$lines, [int]$ms = 5000) {
    $f = Join-Path $work 'relaunched.txt'
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.ElapsedMilliseconds -lt $ms) {
        if ((Test-Path $f) -and @(Get-Content $f).Count -ge $lines) { break }
        Start-Sleep -Milliseconds 100
    }
    if (Test-Path $f) { @(Get-Content $f) } else { @() }
}
function Invoke-Crash([string]$kind) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $p = Start-Process $h -ArgumentList "crash $kind `"$work`"" -NoNewWindow -Wait -PassThru
    '{0:X8}' -f $p.ExitCode
    $script:lastMs = $sw.ElapsedMilliseconds
}

& $h selftest
Check ($LASTEXITCODE -eq 0) 'harness selftest'

foreach ($kind in 'av', 'thread', 'stack', 'abort', 'purecall', 'invalidparam') {
    Reset-Dir
    $code = Invoke-Crash $kind
    $dumps = @(Get-ChildItem $work -Filter 'pluto-*.dmp')
    $marker = @(Wait-Marker 1)
    $kb = if ($dumps.Count) { [math]::Round($dumps[0].Length / 1KB) } else { 0 }
    Check ($dumps.Count -eq 1 -and $kb -gt 4) "$kind : exit 0x$code in $($script:lastMs) ms, dump $($dumps.Name) ($kb KB)"
    # a readable report beside the dump (same name), UTF-16 with the error, the module and the dump's name
    $reports = @(Get-ChildItem $work -Filter 'pluto-*.txt')
    $text = if ($reports.Count) { [IO.File]::ReadAllText($reports[0].FullName, [Text.Encoding]::Unicode) } else { '' }
    $same = $dumps.Count -and $reports.Count -and ($reports[0].BaseName -eq $dumps[0].BaseName)
    Check ($same -and $text -match 'crash report' -and $text -match 'Error: 0x[0-9A-F]{8} ' -and $text -match 'Where: ' -and
           $text -match [regex]::Escape("Dump: $($dumps[0].Name)")) "$kind : report $($reports.Name): $((($text -split "`r`n") | Select-Object -Index 3))"
    Check ($marker.Count -eq 1 -and $marker[0] -like 'mutex-free*') "$kind : relaunched, single-instance mutex was free ($($marker -join ','))"
}

# control: without closing the mutex handles the relaunched copy usually finds the mutex taken
# (racy by nature, so informational only)
Reset-Dir
Invoke-Crash 'nofix-av' | Out-Null
Write-Host "info  control run without the mutex fix: relaunched copy saw '$(@(Wait-Marker 1) -join ',')'"

# crash loop: 3 crashes within 60 s -> the 3rd must not relaunch
Reset-Dir
1..3 | ForEach-Object { Invoke-Crash 'av' | Out-Null; Start-Sleep -Milliseconds 1100 }
$marker = @(Wait-Marker 3 2500)
Check ($marker.Count -eq 2) "crash loop: 3 crashes -> $($marker.Count) relaunches (expected 2)"

# dump retention: newest 5 kept (one-second spacing gives distinct names)
1..4 | ForEach-Object { Invoke-Crash 'av' | Out-Null; Start-Sleep -Milliseconds 1100 }
$dumps = @(Get-ChildItem $work -Filter 'pluto-*.dmp' | Sort-Object Name)
$reports = @(Get-ChildItem $work -Filter 'pluto-*.txt')
Check ($dumps.Count -eq 5 -and $reports.Count -eq 5) "retention: $($dumps.Count) dumps, $($reports.Count) reports after 7 crashes (expected 5 each)"

if ($fail) { Write-Host "$fail check(s) FAILED"; exit 1 } else { Write-Host 'ALL TRAY TESTS PASSED' }
