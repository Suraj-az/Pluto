<#
  Builds the shell module test harness (console). Not part of build.ps1.
    .\src\shell\test\build_test.ps1 -Out C:\tmp\shelltest
    C:\tmp\shelltest\shell_test.exe --all --scratch C:\tmp\shelltest
  Needs build\shell\msvc-env.txt (run ".\build.ps1 -Modules shell -Out build\shell" once).
#>
param([string]$Out = (Join-Path $env:TEMP 'pluto-shell-test'))
$ErrorActionPreference = 'Stop'
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$envCache = Join-Path $root 'build\shell\msvc-env.txt'
if (-not (Test-Path $envCache)) { throw "missing $envCache - run .\build.ps1 -Modules shell -Out build\shell first" }
Get-Content $envCache | ForEach-Object { if ($_ -match '^([^=]+)=(.*)$') { Set-Item -Path "env:$($Matches[1])" -Value $Matches[2] } }
New-Item -ItemType Directory -Force $Out | Out-Null
$src = Join-Path $root 'src'
$files = @("$src\shell\test\shell_test.cpp", "$src\shell\shell_hook.cpp", "$src\shell\shell_view.cpp",
           "$src\shell\shell_main.cpp", "$src\shell\shell_dialog.cpp", "$src\shell\shell_other.cpp", "$src\core\util.cpp", "$src\core\config.cpp")
$clArgs = @('/nologo', '/std:c++20', '/utf-8', '/EHsc', '/W4', '/permissive-', '/O2', '/MT', '/Zi', '/DNDEBUG',
            '/DUNICODE', '/D_UNICODE', '/DNOMINMAX', '/D_WIN32_WINNT=0x0A00', '/DWINVER=0x0A00', '/D_CRT_SECURE_NO_WARNINGS',
            '/DGLIMPSE_WITH_SHELL', "/I$src", "/Fo$Out\", "/Fd$Out\vc.pdb", "/Fe$Out\shell_test.exe") + $files +
           @('/link', '/SUBSYSTEM:CONSOLE', 'user32.lib', 'gdi32.lib', 'shell32.lib', 'shlwapi.lib', 'ole32.lib', 'oleaut32.lib',
             'uuid.lib', 'advapi32.lib', 'windowscodecs.lib', 'propsys.lib')
& cl.exe @clArgs
if ($LASTEXITCODE) { throw 'build failed' }
# dialog support binaries (built by build.ps1 -Modules shell)
foreach ($b in 'PlutoHook64.dll', 'PlutoHook32.dll', 'PlutoHook32.exe') {
    $from = Join-Path $root "build\Release\$b"
    if (Test-Path $from) { Copy-Item $from $Out -Force }
}
Write-Host "Built $Out\shell_test.exe"

