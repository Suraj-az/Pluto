# Run inside an offline disposable Windows Sandbox, with the build, fixtures
# and this script mounted read-only. Never starts a resident on the host.
param([string]$InputDir = 'C:\PlutoInputs', [string]$Report = 'C:\PlutoResults\protected.txt')
$ErrorActionPreference = 'Stop'
if ($env:USERNAME -ne 'WDAGUtilityAccount' -or (Get-Process -Name Pluto -ErrorAction SilentlyContinue)) {
    throw 'Requires a clean Windows Sandbox session'
}
$root = Join-Path $env:LOCALAPPDATA ('PlutoTests\build\' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $root -Force | Out-Null
$exe = Join-Path $root 'Pluto.exe'
$cases = 'alpha.png','sample.pdf','small.txt','cube_ascii.fbx','h264.mp4'
foreach ($f in (@('Pluto.exe','pdfium.dll','libmpv-2.dll') + $cases)) {
    Copy-Item -LiteralPath (Join-Path $InputDir $f) -Destination $root
}
function Test-PlutoProcess([string]$ArgsLine, [int]$Expected) {
    $process = Start-Process -FilePath $exe -WindowStyle Hidden -ArgumentList $ArgsLine -PassThru
    $null = $process.Handle
    if (!$process.WaitForExit(60000)) { Stop-Process -InputObject $process; throw "Timeout $ArgsLine" }
    if ($process.ExitCode -ne $Expected) { throw "$ArgsLine returned $($process.ExitCode), expected $Expected" }
}
function Get-IsolatedChild {
    Get-CimInstance Win32_Process -Filter "Name='Pluto.exe'" |
        Where-Object { $_.ExecutablePath -eq $exe -and $_.CommandLine -like '*--protected-worker*' }
}
'Checking isolated preview' | Set-Content -LiteralPath $Report
try {
    foreach ($f in $cases) {
        $inputFile = Join-Path $root $f
        $hash = (Get-FileHash $inputFile).Hash
        Test-PlutoProcess "--isolation-test $inputFile" 0
        if ((Get-FileHash $inputFile).Hash -ne $hash) { throw "$f changed" }
        "PASS restricted token, access checks, renderer and original hash for $f" | Add-Content $Report
    }
    Test-PlutoProcess "--protected-worker $root\alpha.png --test" 5
    Test-PlutoProcess "--deps-verify $root\pdfium.dll" 87
    'PASS direct worker entry rejected and retired command refused' | Add-Content $Report
    foreach ($policy in 'downloads','all') {
        $file = if ($policy -eq 'downloads') { "$root\alpha.png" } else { "$root\small.txt" }
        if ($policy -eq 'downloads') {
            Set-Content -LiteralPath $file -Stream Zone.Identifier -Value "[ZoneTransfer]`r`nZoneId=3" -Encoding Ascii
        }
        @('[Pluto]','onboarded=1','autostart=0','thumbs=0','update.auto=0',"preview.protection=$policy") |
            Set-Content -LiteralPath "$root\pluto.ini" -Encoding Ascii
        $broker = Start-Process -FilePath $exe -WindowStyle Hidden -ArgumentList "--preview $file --no-welcome-tour" -PassThru
        $null = $broker.Handle
        try {
            $until = [DateTime]::UtcNow.AddSeconds(35)
            do {
                Start-Sleep -Milliseconds 300
                $child = Get-IsolatedChild
            } until ($child -or $broker.HasExited -or [DateTime]::UtcNow -gt $until)
            if (!$child) { throw "$policy did not start an isolated renderer" }
            Start-Sleep -Seconds 1
            if (!(Get-IsolatedChild)) { throw "$policy renderer exited early" }
            "PASS $policy routed a real preview to an isolated process" | Add-Content $Report
        } finally {
            if (!$broker.HasExited) { Test-PlutoProcess '--quit' 0 }
            if (!$broker.WaitForExit(20000)) { throw "Timeout waiting for $policy broker shutdown" }
        }
        Start-Sleep -Seconds 2
        if (Get-IsolatedChild) { throw 'Isolated process survived shutdown' }
    }
    if (Get-ChildItem $env:TEMP -Directory -Filter 'Pluto.View.*') { throw 'Temporary input directory remains' }
    'PASS worker shutdown and stage cleanup' | Add-Content $Report
} catch {
    "FAIL $_" | Add-Content $Report
    exit 1
}
