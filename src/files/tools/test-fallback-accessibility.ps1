# Windows PowerShell, against a development executable. Uses only the disposable preview PID.
param([Parameter(Mandatory)][string]$Exe, [Parameter(Mandatory)][string]$Out)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName UIAutomationClient
Add-Type -AssemblyName UIAutomationTypes
$folder = New-Item -ItemType Directory -Force -Path (Join-Path $Out ([guid]::NewGuid().ToString('N')))
$fixture = Join-Path $folder 'fallback.plutotest'
[IO.File]::WriteAllBytes($fixture, [byte[]](0..255))
$shot = Join-Path $folder 'fallback.png'
$report = Join-Path $folder 'status.txt'
$start = New-Object Diagnostics.ProcessStartInfo
$start.FileName = (Resolve-Path -LiteralPath $Exe).Path
$start.Arguments = '--snap "{0}" "{1}" --out "{2}" --wait 6500 --timeout 15000 --script "expect:Would open fallback.plutotest"' -f $fixture,$shot,$report
$start.UseShellExecute = $false
$start.EnvironmentVariables['PLUTO_FILES_DRYRUN'] = '1'
$proc = [Diagnostics.Process]::Start($start)
try {
    Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public static class PlutoWindowLookup {
    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    public static extern IntPtr FindWindowEx(IntPtr parent, IntPtr after, string cls, string text);
    [DllImport("user32.dll")]
    public static extern uint GetWindowThreadProcessId(IntPtr hwnd, out uint pid);
}
"@
    $byButton = New-Object Windows.Automation.PropertyCondition(
        [Windows.Automation.AutomationElement]::ControlTypeProperty, [Windows.Automation.ControlType]::Button)
    $clock = [Diagnostics.Stopwatch]::StartNew()
    $controls = @{}
    while ($clock.ElapsedMilliseconds -lt 12000 -and !$proc.HasExited) {
        $handle = [IntPtr]::Zero
        do {
            $handle = [PlutoWindowLookup]::FindWindowEx([IntPtr]::Zero, $handle, 'PlutoHost', 'Pluto')
            if ($handle -eq [IntPtr]::Zero) { break }
            [uint32]$owner = 0
            [void][PlutoWindowLookup]::GetWindowThreadProcessId($handle, [ref]$owner)
        } while ($owner -ne $proc.Id)
        if ($handle -ne [IntPtr]::Zero) {
            $window = [Windows.Automation.AutomationElement]::FromHandle($handle)
            $byCanvas = New-Object Windows.Automation.PropertyCondition(
                [Windows.Automation.AutomationElement]::ClassNameProperty, 'PlutoCanvas')
            $canvas = $window.FindFirst([Windows.Automation.TreeScope]::Children, $byCanvas)
            if (!$canvas) { Start-Sleep -Milliseconds 50; continue }
            foreach ($item in $canvas.FindAll([Windows.Automation.TreeScope]::Descendants, $byButton)) {
                $controls[$item.Current.Name] = $item
            }
        }
        if ($controls.ContainsKey('Show in folder')) { break }
        Start-Sleep -Milliseconds 80
    }
    $byTitle = New-Object Windows.Automation.PropertyCondition(
        [Windows.Automation.AutomationElement]::ClassNameProperty, 'PlutoTitle')
    $title = $window.FindFirst([Windows.Automation.TreeScope]::Children, $byTitle)
    $titles = @($title.FindAll([Windows.Automation.TreeScope]::Children, $byButton) | ForEach-Object { $_.Current.Name })
    if ('More options' -notin $titles -or 'Close preview' -notin $titles) { throw "Missing title controls: $titles" }
    foreach ($name in @('Open', ('Open with' + [char]0x2026), 'Show in folder')) {
        $button = $controls[$name]
        if (!$button -or !$button.Current.IsEnabled -or $button.Current.BoundingRectangle.IsEmpty) {
            throw "Missing enabled native button with bounds: $name"
        }
        $pattern = $button.GetCurrentPattern([Windows.Automation.InvokePattern]::Pattern)
        if (!$pattern) { throw "Missing Invoke pattern for $name" }
        if ($name -eq 'Open') { $pattern.Invoke() }
    }
    if (!$proc.WaitForExit(18000)) { throw 'Preview timed out' }
    if ($proc.ExitCode -or !(Select-String -LiteralPath $report -SimpleMatch 'expect "Would open fallback.plutotest": PASS')) {
        throw "Dry-run invocation failed. See $report"
    }
    "PASS Three native buttons with names, bounds and Invoke. Open reached the selected file. $report"
} finally {
    if (!$proc.HasExited) { $proc.Kill(); $proc.WaitForExit(5000) | Out-Null }
    $proc.Dispose()
}
