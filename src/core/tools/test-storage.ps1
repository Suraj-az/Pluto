# The cache cleaner with made-up folders: compiles its console check and runs it.
#   powershell -ExecutionPolicy Bypass -File src\core\tools\test-storage.ps1 [-Out build\storage-test]
param([string]$Out = 'build\storage-test')
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
Set-Location $root
. (Join-Path $root 'tools\msvc-env.ps1')
Initialize-PlutoMsvc
New-Item -ItemType Directory -Force $Out | Out-Null
$Out = (Resolve-Path $Out).Path
& cl.exe /nologo /std:c++20 /utf-8 /EHsc /W3 /permissive- /O2 /MT /DUNICODE /D_UNICODE /DNOMINMAX "/I$root\src" "/Fo$Out\\" "/Fe$Out\storage_cache_test.exe" `
    "$root\src\core\tools\storage_cache_test.cpp" "$root\src\core\storage_cache.cpp" /link /SUBSYSTEM:CONSOLE user32.lib shell32.lib ole32.lib advapi32.lib
if ($LASTEXITCODE) { throw 'compile failed' }
$env:TEMP = $env:TMP = $Out   # it makes and removes its own folder there
$p = Start-Process "$Out\storage_cache_test.exe" -NoNewWindow -PassThru
$null = $p.Handle
if (-not $p.WaitForExit(60000)) { $p.Kill(); throw 'timed out' }
exit $p.ExitCode
