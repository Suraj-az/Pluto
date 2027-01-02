<#
  Runs every automated Pluto test suite against one build, each with a hard timeout, and prints a pass / fail table.

    powershell -ExecutionPolicy Bypass -File tools\test-all.ps1 -Build build\Release [-Python build\pyenv\Scripts\python.exe]

  -Build     folder with Pluto.exe (and the DLLs build.ps1 puts beside it)
  -TestData  generated test data (tools\make-testdata.ps1); default .\testdata
  -Python    interpreter with tools\requirements-test.txt installed (default: build\pyenv if present, else python)
  -Only      run only suites whose name contains one of these words
  -Timeout   seconds per suite (default 600)
  -Lanes     suites at a time (default 1); the ones that build something or measure time run alone
  -Ci        only the reader and thumbnail suites that make their own files and need no desktop, sound or test data

  Logs: build\test-all-<time>\<suite>.log. Exit code = number of failed suites. Never touches the installed Pluto,
  never runs resident mode, writes no registry keys. Windows PowerShell 5.1 compatible; keep this file ASCII-only.
#>
param([string]$Build = 'build\Release', [string]$TestData = '', [string]$Python = '', [string[]]$Only = @(), [int]$Timeout = 600, [int]$Lanes = 1, [switch]$Ci)
# -File passes 'a,b' as one string: split it.
$Only = @($Only | ForEach-Object { $_ -split ',' } | Where-Object { $_ })
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot -Parent
Set-Location $root
$bin = (Resolve-Path $Build).Path
# Some suites join the repo root with the build folder: give them a relative path.
$binRel = (Resolve-Path -Relative $bin) -replace '^\.\\', ''
$exe = Join-Path $bin 'Pluto.exe'
if (-not (Test-Path $exe)) { throw "no Pluto.exe in $bin" }
if (-not $TestData) { $TestData = Join-Path $root 'testdata' }
if ($Ci) { $TestData = Join-Path $root 'build\no-testdata'; New-Item -ItemType Directory -Force $TestData | Out-Null }
$TestData = (Resolve-Path $TestData).Path
if (-not $Python) {
    $venv = Join-Path $root 'build\pyenv\Scripts\python.exe'
    $Python = if (Test-Path $venv) { $venv } else { 'python' }
}
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$out = Join-Path $root "build\test-all-$stamp"
New-Item -ItemType Directory -Force $out | Out-Null
$ps = Join-Path $env:SystemRoot 'System32\WindowsPowerShell\v1.0\powershell.exe'
$vba = Join-Path $root 'build\office-example-vba.bin'
$jpeg = Get-ChildItem $TestData -Recurse -Filter *.jpg -File | Select-Object -First 1
$pdf, $film = 'sample.pdf', 'h264.mp4' | ForEach-Object { "$(Get-ChildItem $TestData -Recurse -Filter $_ -File | Select-Object -First 1 -ExpandProperty FullName)" }

# name, interpreter (py | ps), arguments
$suites = @(
    @('native-checks',       'ps', @('tools\test-native.ps1', '-Build', $bin, '-Out', "$out\native", '-TestData', $TestData, '-Python', $Python)),
    @('preview-preferences', 'py', @('tools\test-preview-preferences.py', $bin, $TestData, "$out\preferences")),
    @('vfx-previews',        'py', @('tools\test-vfx-previews.py', '--pluto', $exe)),
    @('inapp-menus',         'ps', @('src\menu\tools\test-inapp.ps1', '-Build', $bin, '-TestData', $TestData, '-Out', "$out\inapp")),
    @('media-tools',         'py', @('tools\test-media-tools.py', $bin)),
    @('workspace',           'py', @('tools\test-workspace.py', $exe, "$out\workspace")),
    @('media-startup',       'py', @('src\media\tools\test-media-startup.py', $exe)),
    @('vendor-sources',      'py', @('tools\check-vendors.py')),
    @('extra-formats',       'py', @('tools\test-extra-formats.py', $exe, "$out\extra-formats")),
    @('format-inventory',    'py', @('tools\format-inventory.py', $exe, "$out\formats.json", '--check')),
    @('format-samples',      'py', @('tools\test-format-samples.py', $exe, $TestData, "$out\format-samples")),
    @('preview-contracts',   'py', @('tools\test-preview-contracts.py', $exe, $TestData)),
    @('preview-metrics',     'py', @('tools\test-preview-metrics.py')),
    @('preview-outcomes',    'py', @('tools\test-preview-outcomes.py', $exe, $TestData, "$out\outcomes")),
    @('screen-reader',       'py', @('tools\test-screen-reader.py', $exe, $TestData, "$out\screen-reader")),
    @('fallback-a11y',       'ps', @('src\files\tools\test-fallback-accessibility.ps1', '-Exe', $exe, '-Out', "$out\fallback")),
    @('playback-a11y',       'ps', @('src\media\tools\test-playback-accessibility.ps1', '-Exe', $exe, '-Out', "$out\playback")),
    @('save',                'ps', @('src\edit\tools\test-save.ps1', '-Exe', $exe, '-OutParent', $out)),
    @('editor-preservation', 'py', @('src\edit\tools\test-editor-preservation.py', $exe, $TestData, "$out\edit")),
    @('preview-resources',   'ps', @('tools\test-preview-resources.ps1')),
    @('reader-recovery',     'py', @('tools\test-reader-recovery.py', $exe, "$out\reader-recovery")),
    @('damaged-walk',        'py', @('tools\test-damaged-walk.py', $exe, "$out\damaged-walk", $TestData)),
    @('killed-save',         'py', @('src\edit\tools\test-killed-save.py', $exe, $TestData, "$out\killed-save")),
    @('every-editor',        'py', @('src\edit\tools\test-every-editor.py', $exe, $TestData, "$out\every-editor")),
    @('office-preservation', 'py', @('src\edit\tools\test-office-preservation.py', $exe, "$out\office", $vba)),
    @('trim-audition',       'py', @('src\edit\tools\test-trim-audition.py', $exe, "$out\trim")),
    @('video-editor',        'py', @('src\edit\tools\test-video-editor.py', $exe, "$out\video")),
    @('video-match',         'py', @('src\edit\tools\test-video-match.py', $exe, "$out\match")),
    @('audio-cleanup',       'py', @('src\edit\tools\test-audio-cleanup.py', $exe, "$out\cleanup")),
    @('organize',            'py', @('src\edit\tools\test-organize-preservation.py', $exe, "$out\organize")),
    @('copy-reviews',        'py', @('src\edit\tools\test-copy-reviews.py', "$out\copy", '--exe', $exe)),
    @('image-comparison',    'py', @('tools\test-image-comparison.py', "$out\compare", '--exe', $exe)),
    @('pdf-page-ocr',        'py', @('tools\test-pdf-page-ocr.py', "$out\ocr", '--exe', $exe)),
    @('project-inspection',  'py', @('tools\test-project-inspection.py', "$out\project", '--exe', $exe)),
    @('image-pdf',           'ps', @('tools\test-image-pdf.ps1', '-Exe', $exe, '-TestData', $TestData, '-Out', "$out\image-pdf")),
    @('file-drag',           'py', @('tools\test-file-drag.py', '--pluto', $exe)),
    @('features',            'py', @('tools\test-features.py', $exe, $TestData, "$out\features")),
    @('quick-jobs',          'ps', @('src\menu\tools\test-jobs.ps1', '-Build', $binRel, '-TestData', $TestData, '-Out', "$out\jobs-quick")),
    @('views',               'py', @('src\docs\tools\test-views.py', $exe, "$out\views")),
    @('ui-catalog',          'py', @('tools\test-ui-catalog.py')),
    @('vector-previews',     'py', @('src\files\tools\test-vector-previews.py', $exe, "$out\vector-previews")),
    @('archives',            'py', @('src\files\tools\test-archives.py', $exe, "$out\archives")),
    @('media-lists',         'py', @('tools\test-media-lists.py', $exe, "$out\media-lists")),
    @('navigation',          'py', @('tools\test-navigation.py', $exe, "$out\navigation", $pdf, $film)),
    @('pdf-tiles',           'py', @('tools\test-pdf-tiles.py', $exe, "$out\pdf-tiles")),
    @('attachments',         'py', @('tools\test-attachments.py', $exe, "$out\attachments")),
    @('reading-views',       'py', @('tools\test-reading-views.py', $exe, "$out\reading")),
    @('comics',              'py', @('src\files\tools\test-comics.py', $exe, "$out\comics")),
    @('books',               'py', @('tools\test-books.py', $exe, "$out\books")),
    @('ebooks',              'py', @('src\files\tools\test-epub.py', $exe, "$out\ebooks")),
    @('databases',           'py', @('src\files\tools\test-sqlite.py', $exe, "$out\databases")),
    @('worksheets',          'py', @('tools\test-worksheets.py', $exe, "$out\worksheets")),
    @('documents',           'py', @('tools\test-documents.py', $exe, "$out\documents")),
    @('svg',                 'py', @('tools\test-svg.py', $build, "$out\svg")),
    @('sequence-budget',     'py', @('tools\test-sequence-budget.py', $exe, "$out\sequence-budget")),
    @('waveform',            'py', @('tools\test-waveform.py', $exe, "$out\waveform")),
    @('xcf',                 'py', @('tools\test-xcf.py', $exe, "$out\xcf")),
    @('models',              'py', @('tools\test-models.py', $exe, "$out\models")),
    @('layers',              'py', @('tools\test-layers.py', $exe, "$out\layers")),
    @('range',               'py', @('tools\test-range.py', $exe, "$out\range")),
    @('sprites',             'py', @('tools\test-sprites.py', $exe, "$out\sprites")),
    @('gcode',               'py', @('tools\test-gcode.py', $exe, "$out\gcode")),
    @('old-office',          'py', @('tools\test-old-office.py', $exe, "$out\old-office")),
    @('lottie',              'py', @('tools\test-lottie.py', $exe, "$out\lottie")),
    @('cad',                 'py', @('tools\test-cad.py', $exe, "$out\cad")),
    @('palettes',            'py', @('tools\test-palettes.py', $exe, "$out\palettes")),
    @('more-types',          'py', @('tools\test-more-types.py', $exe, "$out\more-types")),
    @('live-refresh',        'py', @('tools\test-live-refresh.py', $exe, "$out\live")),
    @('calendars',           'py', @('tools\test-calendars.py', $exe, "$out\calendars")),
    @('programs',            'py', @('tools\test-programs.py', $exe, "$out\programs")),
    @('json',                'py', @('tools\test-json.py', $exe, "$out\json")),
    @('logs',                'py', @('tools\test-logs.py', $exe, "$out\logs")),
    @('progressive-docs',    'py', @('tools\test-progressive-docs.py', $exe, "$out\progressive-docs")),
    @('thumbnails',          'py', @('src\thumbs\tools\thumb_matrix.py', $exe, "$out\thumbs", '--testdata', $TestData)),
    @('thumbnail-service',   'py', @('src\thumbs\tools\test_thumb_service.py', $bin, $TestData, "$out\thumb-service")),
    @('window-size',         'py', @('tools\test-window.py', $bin, $TestData, "$out\window")),
    @('image-view',          'py', @('tools\test-image-view.py', $bin, $TestData, "$out\image-view")),
    @('idle',                'py', @('tools\test-idle.py', $exe, $TestData, "$out\idle")),
    @('storage',             'ps', @('src\core\tools\test-storage.ps1', '-Out', "$out\storage")),
    @('settings-inventory',  'py', @('src\core\tools\test_prefs.py')),
    @('changelog',           'py', @('tools\test-changelog.py')),
    @('update',              'py', @('tools\test-update.py')),
    @('confetti',            'ps', @('src\setup\tools\test-confetti.ps1', '-Pictures', "$out\confetti")),
    @('setup-move',          'ps', @('src\setup\tools\test-move.ps1', '-Python', $Python)),
    @('setup-window',        'ps', @('src\setup\tools\test-setup-window.ps1', '-Out', "$out\setup-window")),
    @('stage-verification',  'py', @('installer\test-stage-verification.py'))
)
if ($jpeg) { $suites += ,@('job-cancellation', 'py', @('src\menu\tools\test-job-cancellation.py', $exe, $jpeg.FullName, "$out\jobs")) }
$suites += ,@('tray-crash', 'ps', @('src\tray\tools\test-tray-crash.ps1', '-Build', $binRel))
# Exercise legacy component rollback only with temporary fixtures.
$suites += ,@('deps', 'ps', @('src\tray\tools\test-deps.ps1', '-Build', $binRel, '-Work', "$env:TEMP\pluto-deps-$stamp"))
# The app-window harness: settings persistence, parser limits and the Settings self-test.
$harness = Join-Path $root 'build\appwin-harness\appwin_harness.exe'
$suites += ,@('harness-build',       'ps', @('src\tray\tools\build-appwin-harness.ps1', '-From', $binRel))
# The other editors: each script takes the app and a new folder.
foreach ($kind in 'pdf', 'csv', 'text', 'office', 'large', 'model', 'font', 'image', 'audio', 'subtitle', 'archive', 'rename', 'animation', 'output', 'save', 'video',
                 'shortcut') {
    foreach ($t in Get-ChildItem (Join-Path $root "src\edit\tools\test-$kind-*.py")) {
        if ($t.BaseName -eq 'test-office-reference' -or $t.BaseName.Substring(5) -in @($suites | ForEach-Object { $_[0] })) { continue }   # needs another program; listed above
        $suites += ,@($t.BaseName.Substring(5), 'py', @("src\edit\tools\$($t.Name)", $exe, "$out\$($t.BaseName)"))
    }
}
# The workbook editor, with two console checks of its model and of the formulas.
foreach ($check in 'sheet_check', 'calc_check') { $suites += ,@("build-$($check.Replace('_', '-'))", 'ps', @('src\tray\tools\build-appwin-harness.ps1', '-From', $binRel, '-Source', "src\edit\tools\$check.cpp")) }
$suites += ,@('workbook-editor',     'py', @('src\edit\tools\test-sheet-editor.py', $exe, "$out\workbooks", (Split-Path $harness)))
$suites += ,@('settings-persistence','py', @('tools\test-settings-persistence.py', $harness))
$suites += ,@('shortcut-bindings',   'ps', @('src\tray\tools\run-harness.ps1', '-Harness', $harness, '-Out', "$out\bindings", '-Mode', 'shortcuts'))
$suites += ,@('guide-search',        'ps', @('src\tray\tools\run-harness.ps1', '-Harness', $harness, '-Out', "$out\guide-search", '-Mode', 'guide-search'))
$suites += ,@('guide-pages',         'ps', @('src\tray\tools\run-harness.ps1', '-Harness', $harness, '-Out', "$out\guide-pages", '-Mode', 'guide'))
$suites += ,@('inner-files',         'py', @('tools\test-inner-files.py', $exe, "$out\inner-files"))
$suites += ,@('window-reader',       'py', @('src\tray\tools\test-window-reader.py', $harness, "$out\window-reader"))
$suites += ,@('preview-routing',     'ps', @('tools\test-preview-routing.ps1', '-Build', $binRel, '-Fixtures', $TestData))
$suites += ,@('preview-interaction', 'py', @('tools\test-preview-interaction.py', $exe, $TestData, "$out\interaction"))
$suites += ,@('display',             'py', @('tools\test-display.py', $exe, $harness, $TestData, "$out\display"))
$suites += ,@('parser-limits',       'py', @('tools\test-parser-limits.py', $harness, "$out\parser"))

# What GitHub runs after every push: see .github\workflows\build.yml. Exact names, so a renamed suite is noticed.
$ciSuites = 'ui-catalog', 'vector-previews', 'vendor-sources', 'format-inventory', 'extra-formats', 'svg', 'xcf', 'cad', 'lottie', 'palettes', 'gcode', 'layers', 'range', 'sprites', 'old-office',
            'ebooks', 'books', 'comics', 'databases', 'documents', 'worksheets', 'json', 'logs', 'progressive-docs', 'calendars', 'more-types', 'programs', 'thumbnails',
            'harness-build', 'parser-limits', 'preview-resources', 'damaged-walk', 'pdf-redact', 'pdf-forms', 'large-edits', 'model-fidelity', 'font-axes'
if ($Ci) {
    $missing = @($ciSuites | Where-Object { $_ -notin @($suites | ForEach-Object { $_[0] }) })
    if ($missing) { throw "unknown suites: $missing" }
    $suites = @($suites | Where-Object { $_[0] -in $ciSuites })
}

function Quote([string]$a) { if ($a -match '[\s"]') { '"' + ($a -replace '"', '\"') + '"' } else { $a } }
# Builds come first: other suites need them. Suites that time something get the PC to themselves at the end.
$alone = 'native-checks', 'inapp-menus', 'video-editor', 'screen-reader', 'window-reader', 'harness-build', 'idle', 'reader-recovery', 'navigation', 'build-sheet-check', 'build-calc-check', 'preview-outcomes', 'csv-large', 'large-edits', 'video-match', 'live-refresh', 'thumbnail-service', 'job-cancellation', 'file-drag'
$suites = @($suites | Where-Object { $n = $_[0]; -not $Only.Count -or ($Only | Where-Object { $n -like "*$_*" }) })
if ($Lanes -gt 1) {
    $suites = @($suites | Where-Object { $_[0] -like '*build*' }) + @($suites | Where-Object { $_[0] -notlike '*build*' -and $_[0] -notin $alone }) +
              @($suites | Where-Object { $_[0] -notlike '*build*' -and $_[0] -in $alone })
}
$script:results = @()
$running = @()

function Start-Suite($s) {
    $name, $kind, $args_ = $s
    $log = Join-Path $out "$name.log"
    $file = if ($kind -eq 'py') { $Python } else { $ps }
    $argList = if ($kind -eq 'py') { $args_ } else { @('-NoProfile', '-ExecutionPolicy', 'Bypass', '-File') + $args_ }
    $line = ($argList | ForEach-Object { Quote $_ }) -join ' '
    $p = Start-Process -FilePath $file -ArgumentList $line -NoNewWindow -PassThru -RedirectStandardOutput $log -RedirectStandardError "$log.err"
    $null = $p.Handle   # keeps the process handle so ExitCode is available after the exit
    $limit = if ($name -eq 'video-editor') { [Math]::Max($Timeout, 2400) } else { $Timeout }   # 70 cases, about 15 minutes
    [pscustomobject]@{ Name = $name; Process = $p; Log = $log; Limit = $limit; Watch = [Diagnostics.Stopwatch]::StartNew(); Alone = $name -in $alone }
}
function Complete-Suite($r, $code) {
    $secs = [int]$r.Watch.Elapsed.TotalSeconds
    if ((Test-Path "$($r.Log).err") -and (Get-Item "$($r.Log).err").Length) { Get-Content "$($r.Log).err" | Add-Content $r.Log }
    Remove-Item "$($r.Log).err" -ErrorAction SilentlyContinue
    $text = if ($code -eq 0) { 'pass' } else { "FAIL ($code)" }
    $script:results += [pscustomobject]@{ Suite = $r.Name; Result = $text; Seconds = $secs }
    Write-Host ("{0,-22} {1,-14} {2,4}s" -f $r.Name, $text, $secs)
    if ($Ci -and $code -ne 0) {   # what failed, then how it ended
        $lines = @(Get-Content $r.Log -Encoding UTF8)
        $wrong = @($lines | Where-Object { $_ -match '^\s*FAIL|WRONG' } | Select-Object -First 150)
        $wrong + @($lines | Select-Object -Last $(if ($wrong.Count) { 3 } else { 25 })) | ForEach-Object { Write-Host "    $($_.Substring(0, [Math]::Min(600, $_.Length)))" }
    }
}

$next = 0
while ($next -lt $suites.Count -or $running.Count) {
    while ($next -lt $suites.Count -and $running.Count -lt $Lanes) {
        $solo = $suites[$next][0] -in $alone
        if ($running.Count -and ($solo -or $running[0].Alone)) { break }
        $running += Start-Suite $suites[$next]
        ++$next
    }
    Start-Sleep -Milliseconds 100
    $left = @()
    foreach ($r in $running) {
        if ($r.Process.HasExited) { $r.Process.WaitForExit(); Complete-Suite $r $r.Process.ExitCode }
        elseif ($r.Watch.Elapsed.TotalSeconds -gt $r.Limit) { & cmd.exe /c "taskkill /T /F /PID $($r.Process.Id) >nul 2>&1"; $r.Process.WaitForExit(5000) | Out-Null; Complete-Suite $r 'timeout' }
        else { $left += $r }
    }
    $running = $left
}
$failed = @($results | Where-Object { $_.Result -ne 'pass' }).Count
Write-Host ""
Write-Host ("{0} of {1} suites passed. Logs: {2}" -f ($results.Count - $failed), $results.Count, $out)
exit $failed
