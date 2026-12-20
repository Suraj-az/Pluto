<# Regression for the shared editor's Save and Save As contract. All inputs are disposable copies. #>
param(
    [Parameter(Mandatory)] [string]$Exe,
    [string]$OutParent = [IO.Path]::GetTempPath()
)
$ErrorActionPreference = 'Stop'
$Exe = (Resolve-Path -LiteralPath $Exe).Path
$Out = Join-Path (Resolve-Path -LiteralPath $OutParent).Path ('pluto-t002-' + [Guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $Out | Out-Null
Write-Host "Save regression output in $Out"

function Check([bool]$Passed, [string]$Message) {
    if (-not $Passed) { throw "FAIL $Message" }
    Write-Host "PASS $Message"
}

function Fixture([string]$Name, [string]$Text) {
    $file = Join-Path $Out $Name
    [IO.File]::WriteAllText($file, $Text)
    return $file
}

function RunEditor([string]$Name, [string]$InputPath, [string[]]$Steps) {
    $run = Join-Path $Out $Name
    New-Item -ItemType Directory -Path $run | Out-Null
    $stepFile = Join-Path $run 'steps.txt'
    [IO.File]::WriteAllLines($stepFile, $Steps)
    $shot = Join-Path $run 'host.png'
    $start = New-Object Diagnostics.ProcessStartInfo
    $start.FileName = $Exe
    $start.Arguments = "--snap `"$InputPath`" `"$shot`" --wait 60000 --timeout 60000"
    $start.UseShellExecute = $false
    $start.CreateNoWindow = $true
    $start.EnvironmentVariables['PLUTO_EDIT_TEST'] = "$InputPath|@$stepFile|$run"
    $start.EnvironmentVariables['PLUTO_EDIT_TEST_TIMEOUT'] = '28000'
    $p = [Diagnostics.Process]::Start($start)
    if (-not $p.WaitForExit(35000)) {
        $p.Kill()
        throw "Editor test '$Name' timed out"
    }
    $log = @(Get-Content -LiteralPath (Join-Path $run 'edit-test.txt') -Encoding utf8)
    if ($p.ExitCode -or ($log -match '\]\s+(?:FAIL\b|TIMEOUT\b|waitjob: TIMEOUT)')) { throw ($log -join [Environment]::NewLine) }
    return $log
}

function FileHash([string]$Path) { return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash }

$original = Fixture 'original.txt' 'original text'
$originalHash = FileHash $original
$collision = Fixture 'existing.txt' 'another document'
$collisionHash = FileHash $collision
$copy = Join-Path $Out 'new-copy.txt'
$log = RunEditor 'copy' $original @(
    'ckey:a', 'type:first edit', 'expect:dirty=1', 'snap:copy-first-editor.png',
    "saveas:$original", 'waitjob', 'expect:dirty=1',
    "saveas:$collision", 'waitjob', 'expect:dirty=1',
    "saveas:$copy", 'waitjob', 'expect:dirty=0'
)
Check ((FileHash $original) -eq $originalHash) 'Save As preserved the original'
Check ((FileHash $collision) -eq $collisionHash) 'declining replacement preserved the existing destination'
Check (([IO.File]::ReadAllText($copy)) -eq 'first edit') 'new copy contains the edit'
Check (@($log -match '\] onSaved: ').Count -eq 1) 'only the successful copy notified the host'

$log = RunEditor 'confirmed' $original @(
    'ckey:a', 'type:confirmed edit', 'answer:replace',
    "saveas:$collision", 'waitjob', 'expect:dirty=0',
    'ckey:a', 'type:resaved edit', 'answer:replace',
    'save', 'waitjob', 'expect:dirty=0'
)
Check ((FileHash $original) -eq $originalHash) 'replacing a different destination preserved the original'
Check (([IO.File]::ReadAllText($collision)) -eq 'resaved edit') 'approved replacement and subsequent Save both committed'
Check (@($log -match '\] onSaved: ').Count -eq 2) 'both committed saves notified the host'

$duel = Fixture 'two-editors.txt' 'initial'
$log = RunEditor 'stale-editor' $duel @(
    'ckey:a', 'type:stale edit', 'expect:dirty=1',
    "open:$duel", 'ckey:a', 'type:newer edit', 'answer:replace', 'save', 'waitjob', 'expect:dirty=0', 'close', 'wait:150',
    'expect:dirty=1', 'answer:replace', 'save', 'waitjob', 'expect:dirty=1'
)
Check (([IO.File]::ReadAllText($duel)) -eq 'newer edit') 'the stale window preserved the newer revision'
Check (@($log -match '\] onSaved: ').Count -eq 1) 'the stale window left its edit dirty and sent no saved notification'
Check ([bool]($log -match 'the destination changed')) 'the stale window reported the conflict'

$readonly = Fixture 'read-only.txt' 'keep these bytes'
$readOnlyHash = FileHash $readonly
[IO.File]::SetAttributes($readonly, [IO.FileAttributes]::ReadOnly)
try {
    $log = RunEditor 'read-only' $readonly @('ckey:a', 'type:recover this edit', 'answer:replace', 'save', 'waitjob', 'expect:dirty=1')
    Check ((FileHash $readonly) -eq $readOnlyHash) 'a denied replacement preserved the original bytes'
    Check (@($log -match '\] onSaved: ').Count -eq 0) 'a denied replacement sent no saved notification'
    $recoveries = @(Get-ChildItem -LiteralPath $Out -Filter '.pluto-save-*' -Directory -Force)
    Check ($recoveries.Count -eq 1) 'an encoded copy survived the denied commit'
    $recovery = Join-Path $recoveries[0].FullName 'edited.txt'
    Check (([IO.File]::ReadAllText($recovery)) -eq 'recover this edit') 'the recovery file contains the edit'
} finally {
    [IO.File]::SetAttributes($readonly, [IO.FileAttributes]::Normal)
}
