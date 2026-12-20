# Builds the tray harness from a build folder's MSVC environment, then runs the crash tests (test-tray.ps1).
param([string]$Build = 'build\Release')
$ErrorActionPreference = 'Stop'
& "$PSScriptRoot\build-harness.ps1" -From $Build
if ($LASTEXITCODE) { exit 1 }
& "$PSScriptRoot\test-tray.ps1"
exit $LASTEXITCODE
