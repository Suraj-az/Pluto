# One mode of the app-window harness in a folder of its own (its settings file is made beside it).
param([Parameter(Mandatory)][string]$Harness, [Parameter(Mandatory)][string]$Out, [Parameter(Mandatory)][string]$Mode)
$ErrorActionPreference = 'Stop'
New-Item -ItemType Directory -Force $Out | Out-Null
$Out = (Resolve-Path $Out).Path
Copy-Item $Harness $Out
$p = Start-Process (Join-Path $Out (Split-Path $Harness -Leaf)) -ArgumentList $Mode, "`"$Out\pictures`"" -WorkingDirectory $Out -NoNewWindow -PassThru
$null = $p.Handle
if (-not $p.WaitForExit(280000)) { $p.Kill(); throw 'timed out' }
exit $p.ExitCode
