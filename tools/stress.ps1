<#
  Load generator for Pluto stress tests (simulates Premiere / After Effects working hard).
    .\tools\stress.ps1 -Seconds 90 -Cpu -Gpu -Mem
  -Cpu   ffmpeg x265 encode using every core + one busy loop per logical CPU (normal priority, like an NLE)
  -Gpu   gpuburn.exe: expensive pixel shader at 4K, saturating the 3D engine
  -Mem   allocates and touches RAM until only -MemLeaveMB MB stay free (forces Windows to trim other apps)
  Everything stops after -Seconds (or Ctrl+C / closing the window).
  ASCII only (Windows PowerShell 5.1).
#>
param([int]$Seconds = 60, [switch]$Cpu, [switch]$Gpu, [switch]$Mem, [int]$MemLeaveMB = 1200)
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
$procs = @()
$jobs = @()

if ($Gpu) {
    $burn = Join-Path $root 'build\tools\gpuburn.exe'
    if (-not (Test-Path $burn)) {
        $envCache = Get-ChildItem (Join-Path $root 'build') -Recurse -Filter msvc-env.txt | Select-Object -First 1
        if (-not $envCache) { throw 'Run build.ps1 once first (needs build\*\msvc-env.txt).' }
        Get-Content $envCache.FullName | ForEach-Object { if ($_ -match '^([^=]+)=(.*)$') { Set-Item "env:$($Matches[1])" $Matches[2] } }
        New-Item -ItemType Directory -Force (Split-Path $burn) | Out-Null
        & cl.exe /nologo /O2 /EHsc /std:c++17 "/Fe$burn" "/Fo$(Split-Path $burn)\\" (Join-Path $PSScriptRoot 'stress\gpuburn.cpp') | Out-Null
        if (-not (Test-Path $burn)) { throw 'gpuburn build failed' }
    }
    $procs += Start-Process $burn -ArgumentList "$Seconds 600" -WindowStyle Hidden -PassThru
}

if ($Cpu) {
    $src = Join-Path $root 'testdata\video\prores_422hq_4k.mov'
    $out = Join-Path $env:TEMP 'pluto-stress-out.mkv'
    $procs += Start-Process ffmpeg -ArgumentList "-hide_banner -loglevel error -y -stream_loop -1 -i `"$src`" -t $Seconds -c:v libx265 -preset medium -x265-params log-level=none -an `"$out`"" -WindowStyle Hidden -PassThru
    $n = [Environment]::ProcessorCount
    for ($i = 0; $i -lt $n; $i++) {
        $jobs += Start-Job -ScriptBlock { param($s) $end = (Get-Date).AddSeconds($s); $x = 0; while ((Get-Date) -lt $end) { for ($k = 0; $k -lt 100000; $k++) { $x = ($x * 31 + $k) % 1000003 } } } -ArgumentList $Seconds
    }
}

$hog = $null
if ($Mem) {
    $freeMB = [int]((Get-CimInstance Win32_OperatingSystem).FreePhysicalMemory / 1KB)
    $takeMB = [Math]::Max(0, $freeMB - $MemLeaveMB)
    Write-Host "memory: $freeMB MB free, allocating $takeMB MB"
    $hog = New-Object System.Collections.Generic.List[byte[]]
    for ($i = 0; $i -lt $takeMB / 64; $i++) {
        $b = New-Object byte[] (64MB)
        for ($j = 0; $j -lt $b.Length; $j += 4096) { $b[$j] = 1 }   # touch every page
        $hog.Add($b)
    }
}

Write-Host "stress running for $Seconds s (cpu=$Cpu gpu=$Gpu mem=$Mem)"
$end = (Get-Date).AddSeconds($Seconds)
try {
    while ((Get-Date) -lt $end) {
        if ($hog) { foreach ($b in $hog) { $b[0] = [byte](($b[0] + 1) % 256) } }   # keep the hog's pages hot
        Start-Sleep -Milliseconds 500
    }
} finally {
    $procs | ForEach-Object { try { Stop-Process -Id $_.Id -Force -ErrorAction SilentlyContinue } catch {} }
    $jobs | Stop-Job -ErrorAction SilentlyContinue; $jobs | Remove-Job -Force -ErrorAction SilentlyContinue
    $hog = $null; [GC]::Collect()
    Remove-Item (Join-Path $env:TEMP 'pluto-stress-out.mkv') -ErrorAction SilentlyContinue
    Write-Host 'stress stopped'
}
