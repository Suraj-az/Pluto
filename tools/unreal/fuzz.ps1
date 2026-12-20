# Pluto - builds tools\unreal\unr_fuzz.exe (src/unreal reader + AddressSanitizer) and runs it on testdata\unreal.
#   .\tools\unreal\fuzz.ps1 [-Iterations 2000] [-Seed 1]
param([int]$Iterations = 2000, [int]$Seed = 1)
$ErrorActionPreference = 'Stop'
$root = Resolve-Path "$PSScriptRoot\..\.."
$out = Join-Path $root 'build\unr_fuzz'
New-Item -ItemType Directory -Force $out | Out-Null
$envCache = Get-ChildItem (Join-Path $root 'build') -Recurse -Filter msvc-env.txt | Select-Object -First 1
if (-not $envCache) { throw 'run build.ps1 once first (it caches the MSVC environment)' }
Get-Content $envCache.FullName | ForEach-Object { if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($Matches[1])" -Value $Matches[2] } }
$src = Join-Path $root 'src'
$files = @("$PSScriptRoot\unr_fuzz.cpp", "$src\unreal\unr_package.cpp", "$src\unreal\unr_asset.cpp", "$src\unreal\unr_inflate.cpp")
& cl.exe /nologo /std:c++20 /utf-8 /EHsc /W3 /O2 /Zi /MD /fsanitize=address /DUNICODE /D_UNICODE /DNOMINMAX "/I$src" "/Fo$out\\" "/Fe$out\unr_fuzz.exe" @files /link /DEBUG | Out-Null
if ($LASTEXITCODE) { throw 'unr_fuzz build failed' }
# ASan's runtime DLL lives next to cl.exe
$asanDir = Split-Path (Get-Command cl.exe).Source
Copy-Item "$asanDir\clang_rt.asan_dynamic-x86_64.dll" $out -Force -ErrorAction SilentlyContinue
$inputs = Get-ChildItem (Join-Path $root 'testdata\unreal') -Recurse -File -Include *.uasset, *.umap | ForEach-Object FullName
$p = Start-Process "$out\unr_fuzz.exe" -ArgumentList (@($Iterations, $Seed) + ($inputs | ForEach-Object { "`"$_`"" })) -NoNewWindow -PassThru -RedirectStandardOutput "$out\result.txt" -RedirectStandardError "$out\asan.txt"
if (-not $p.WaitForExit(1800000)) { Stop-Process -Id $p.Id -Force; Write-Host 'TIMEOUT' }
Get-Content "$out\result.txt"
if ((Get-Item "$out\asan.txt").Length) { Get-Content "$out\asan.txt" | Select-Object -First 40 }
Write-Host "exit code $($p.ExitCode)"
