# Offline Settings tests. All program, installer and log fixtures are inert text.
param([string]$Harness='build\appwin-harness\appwin_harness.exe')
$ErrorActionPreference='Stop'
$root=(Resolve-Path (Join-Path $PSScriptRoot '..\..\..')).Path
$dir=Join-Path $root ('build\support-'+[guid]::NewGuid().ToString('N'))
$logs=Join-Path $dir 'diagnostic-fixtures'
$shots=Join-Path $dir 'shots'
New-Item -ItemType Directory -Path "$logs\crash",$shots | Out-Null
Copy-Item -LiteralPath $Harness -Destination "$dir\appwin_harness.exe"
foreach ($name in @('Pluto.exe','ffmpeg.exe','ffprobe.exe','libmpv-2.dll','pdfium.dll','PlutoHook32.exe','PlutoHook32.dll',
                    'PlutoHook64.dll','PlutoThumbs64.dll')) {
    [IO.File]::WriteAllText("$dir\$name","fixture $name")
}
[IO.File]::WriteAllText("$logs\source.exe",'original installer fixture')
[IO.File]::WriteAllText("$logs\edit.log",'2026-12-16 13:01:02.003 [123] E C:\Users\TestAccount\private-project.mov')
[IO.File]::WriteAllText("$logs\worker.log",'2026-12-16 14:01:02.003 [123] I other private files')
[IO.File]::WriteAllText("$logs\pluto.1.log",'old')
[IO.File]::WriteAllText("$logs\crash\pluto-20261216-130102.dmp",'never copied')
[IO.File]::WriteAllText("$logs\crash\pluto-20261216-130102.txt",@"
Pluto synthetic crash report
Time: 2026-12-16 13:01:02
Process: editor (pid 123, thread 456)
Error: 0xC0000005 Access violation
Where: Pluto.exe + 0x0066EBC7
File: C:\Users\TestAccount\private-project.mov
Dump: pluto-20261216-130102.dmp
"@,[Text.Encoding]::Unicode)
Write-Host "Fixtures and captures in $dir"
function Invoke-SupportTest([string]$Mode) {
    $result=Join-Path $dir "$Mode-results.txt"
    $errors=Join-Path $dir "$Mode-errors.txt"
    $p=Start-Process -FilePath "$dir\appwin_harness.exe" -WorkingDirectory $dir -WindowStyle Hidden -PassThru -ArgumentList "$Mode ""$shots""" -RedirectStandardOutput $result -RedirectStandardError $errors
    $null=$p.Handle
    if (!$p.WaitForExit(55000)) { Stop-Process -Id $p.Id -Force; throw 'Settings test timed out' }
    Get-Content $result,$errors
    if ($p.ExitCode -ne 0 -or !(Select-String -Quiet -LiteralPath $result -Pattern '^PASS ')) { throw "Settings test $Mode failed ($($p.ExitCode))" }
}
Invoke-SupportTest 'support'
$receipt=[IO.File]::ReadAllText("$dir\.pluto-repair",[Text.Encoding]::Unicode)
if ($receipt.Split([char]10)[1] -ne (Get-FileHash -LiteralPath "$logs\source.exe" -Algorithm SHA256).Hash) {
    throw 'Package hash mismatch'
}
[IO.File]::AppendAllText("$dir\ffmpeg.exe",'changed')
Rename-Item -LiteralPath "$dir\PlutoHook32.exe" -NewName 'missing.fixture'
Invoke-SupportTest 'support-damage'
[IO.File]::WriteAllText("$dir\.pluto-repair",'malformed')
Invoke-SupportTest 'support-legacy'
