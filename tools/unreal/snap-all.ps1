# Pluto - capture every Unreal test file (testdata\unreal) with --snap, print the info panel rows and the timings.
#   .\tools\unreal\snap-all.ps1 [-Exe build\w3\Pluto.exe] [-Out <folder for PNGs>] [-Filter T_*]
param([string]$Exe = "$PSScriptRoot\..\..\build\w3\Pluto.exe", [string]$Out = "$env:TEMP\pluto-unreal-snaps", [string]$Filter = '*')
$ErrorActionPreference = 'Stop'
$data = Join-Path $PSScriptRoot '..\..\testdata\unreal'
New-Item -ItemType Directory -Force $Out | Out-Null
$env:PLUTO_TEST_DUMP_INFO = '1'
$files = Get-ChildItem $data -Recurse -File -Include *.uasset, *.umap | Where-Object { $_.Name -like "$Filter.*" -and $_.FullName -notmatch '\\fuzz\\' }
foreach ($f in $files) {
    $tag = ($f.Directory.Name + '_' + $f.BaseName)
    $png = Join-Path $Out "$tag.png"
    $txt = Join-Path $Out "$tag.txt"
    Remove-Item $txt -ErrorAction SilentlyContinue
    $p = Start-Process $Exe -ArgumentList "--snap `"$($f.FullName)`" `"$png`" --wait 400 --out `"$txt`" --log" -PassThru
    if (-not $p.WaitForExit(30000)) { Stop-Process -Id $p.Id -Force; Write-Host "TIMEOUT $tag"; continue }
    # The info panel rows (PLUTO_TEST_DUMP_INFO) and the module's log lines are in this run's test log.
    $log = Get-ChildItem "$env:TEMP\pluto-test-logs\test-$($p.Id).log" -ErrorAction SilentlyContinue
    $lines = if ($log) { Get-Content $log.FullName | ForEach-Object { if ($_ -match '\] [IE] (.*)$') { $Matches[1] } elseif ($_ -like 'info *') { $_ } } } else { @() }
    $lines | Where-Object { $_ -like 'info *' } | Set-Content (Join-Path $Out "$tag.info.txt")
    $ready = $lines | Where-Object { $_ -like 'ready in*' } | Select-Object -First 1
    $why = ($lines | Where-Object { $_ -like 'unreal:*' }) -join ' / '
    Write-Host ("{0,-24} exit {1} {2} | {3}" -f $tag, $p.ExitCode, $ready, ($why.Replace($f.FullName, '')))
}
