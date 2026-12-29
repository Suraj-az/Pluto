# No installation or registration. Use a different TMP in the child process.
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
. (Join-Path $PSScriptRoot 'msvc-env.ps1')
Initialize-PlutoMsvc
$dir = Join-Path $root ('build\resource-test-' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $dir | Out-Null
Push-Location $dir
try {
    & cl.exe /nologo /std:c++20 /EHsc /utf-8 /W3 /O2 /MT "/I$root\src" "$PSScriptRoot\test-preview-resources.cpp" ole32.lib
    if ($LASTEXITCODE) { throw 'resource test compile failed' }
    & .\test-preview-resources.exe (Join-Path $dir 'temp')
    if ($LASTEXITCODE) { throw 'resource test failed' }
} finally { Pop-Location }
