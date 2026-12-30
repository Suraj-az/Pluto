<#
  What a screen reader gets from a running Pluto window, as JSON lines (UI Automation, Windows PowerShell 5.1, ASCII only).
    powershell -File tools\read-screen.ps1 -ProcessId 1234 -Steps "list;press:Button:Undo;wait:200;list"
  Steps: list | press:<type>:<name> | focus:<type>:<name> | number:<name>:<value> | text:<name>:<value> | wait:<ms>
  Only the windows of the given process are read. Names match exactly, or from the start with a trailing *.
#>
param([Parameter(Mandatory)][int]$ProcessId, [string]$Steps = 'list', [string]$Class = '', [int]$Timeout = 15000)
$ErrorActionPreference = 'Stop'
[Console]::OutputEncoding = New-Object Text.UTF8Encoding($false)
Add-Type -AssemblyName UIAutomationClient, UIAutomationTypes
Add-Type -TypeDefinition @"
using System; using System.Text; using System.Collections.Generic; using System.Runtime.InteropServices;
public static class ReadScreen {
    delegate bool Cb(IntPtr h, IntPtr l);
    [DllImport("user32.dll")] static extern bool EnumWindows(Cb cb, IntPtr l);
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr h, out uint pid);
    [DllImport("user32.dll")] static extern bool IsWindowVisible(IntPtr h);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)] static extern int GetClassName(IntPtr h, StringBuilder s, int n);
    public static string[] Windows(int pid) {
        var r = new List<string>();
        EnumWindows((h, l) => { uint p; GetWindowThreadProcessId(h, out p); if (p == pid && IsWindowVisible(h)) { var s = new StringBuilder(200); GetClassName(h, s, 200); r.Add(h.ToInt64() + "|" + s); } return true; }, IntPtr.Zero);
        return r.ToArray();
    }
}
"@
$UIA = [Windows.Automation.AutomationElement]
$any = [Windows.Automation.Condition]::TrueCondition
function Get-Items {
    foreach ($w in [ReadScreen]::Windows($ProcessId)) {
        $h, $windowClass = $w -split '\|', 2
        if ($Class -and $windowClass -notlike $Class) { continue }
        try {
            $root = $UIA::FromHandle([IntPtr][long]$h)
            [pscustomobject]@{ Window = $windowClass; Element = $root; Root = $true }
            foreach ($e in $root.FindAll([Windows.Automation.TreeScope]::Descendants, $any)) { [pscustomobject]@{ Window = $windowClass; Element = $e; Root = $false } }
        } catch [Windows.Automation.ElementNotAvailableException] { }
    }
}
function Show-Item($i) {
    $e = $i.Element
    try {
        $c = $e.Current
        $o = [ordered]@{ window = $i.Window; root = $i.Root; type = $c.ControlType.ProgrammaticName -replace '^ControlType\.', ''; name = $c.Name; enabled = $c.IsEnabled
                         focused = $c.HasKeyboardFocus; hidden = $c.IsOffscreen; keys = $c.AcceleratorKey; help = $c.HelpText; id = $c.AutomationId }
        $r = $c.BoundingRectangle
        if (-not $r.IsEmpty) { $o.rect = @([int]$r.X, [int]$r.Y, [int]$r.Width, [int]$r.Height) }
        $o.can = @($e.GetSupportedPatterns() | ForEach-Object { $_.ProgrammaticName -replace 'PatternIdentifiers\.Pattern$', '' })
        if ('Value' -in $o.can) { $o.value = $e.GetCurrentPattern([Windows.Automation.ValuePattern]::Pattern).Current.Value }
        if ('Toggle' -in $o.can) { $o.on = $e.GetCurrentPattern([Windows.Automation.TogglePattern]::Pattern).Current.ToggleState -eq 'On' }
        if ('SelectionItem' -in $o.can) { $o.on = $e.GetCurrentPattern([Windows.Automation.SelectionItemPattern]::Pattern).Current.IsSelected }
        if ('RangeValue' -in $o.can) { $p = $e.GetCurrentPattern([Windows.Automation.RangeValuePattern]::Pattern).Current; $o.number = $p.Value; $o.low = $p.Minimum; $o.high = $p.Maximum }
        [pscustomobject]$o | ConvertTo-Json -Compress -Depth 4
    } catch [Windows.Automation.ElementNotAvailableException] { }
}
function Find-Item($type, $name) {
    $clock = [Diagnostics.Stopwatch]::StartNew()
    do {
        foreach ($i in Get-Items) {
            try {
                $c = $i.Element.Current
                if ((-not $type -or $c.ControlType.ProgrammaticName -eq "ControlType.$type") -and ($c.Name -ceq $name -or ($name.EndsWith('*') -and $c.Name.StartsWith($name.TrimEnd('*'))))) { return $i.Element }
            } catch [Windows.Automation.ElementNotAvailableException] { }
        }
        Start-Sleep -Milliseconds 60
    } while ($clock.ElapsedMilliseconds -lt $Timeout)
    throw "not found: $type '$name'"
}
# For transient windows the caller can warm up UI Automation before opening the window.
if ($ProcessId -eq 0) {
    $null = $UIA::RootElement
    [Console]::WriteLine('READY')
    $ProcessId = [int][Console]::ReadLine()
    if ($ProcessId -le 0) { throw 'Expected a process ID on standard input' }
}
$clock = [Diagnostics.Stopwatch]::StartNew()
while (-not [ReadScreen]::Windows($ProcessId).Count -and $clock.ElapsedMilliseconds -lt $Timeout) { Start-Sleep -Milliseconds 60 }
foreach ($s in $Steps -split ';') {
    $k, $a, $b = $s -split ':', 3
    switch ($k) {
        'wait' { Start-Sleep -Milliseconds ([int]$a) }
        'list' { foreach ($i in Get-Items) { Show-Item $i }; '{"end":true}' }
        'focus' { (Find-Item $a $b).SetFocus() }
        'number' { (Find-Item 'Slider' $a).GetCurrentPattern([Windows.Automation.RangeValuePattern]::Pattern).SetValue([double]$b) }
        'text' { (Find-Item 'Edit' $a).GetCurrentPattern([Windows.Automation.ValuePattern]::Pattern).SetValue($b) }
        'press' {
            $e = Find-Item $a $b
            $p = $null
            if ($e.TryGetCurrentPattern([Windows.Automation.InvokePattern]::Pattern, [ref]$p)) { $p.Invoke() }
            elseif ($e.TryGetCurrentPattern([Windows.Automation.TogglePattern]::Pattern, [ref]$p)) { $p.Toggle() }
            elseif ($e.TryGetCurrentPattern([Windows.Automation.SelectionItemPattern]::Pattern, [ref]$p)) { $p.Select() }
            elseif ($e.TryGetCurrentPattern([Windows.Automation.ExpandCollapsePattern]::Pattern, [ref]$p)) { $p.Expand() }
            else { throw "can't be pressed: $b" }
        }
        default { throw "unknown step $s" }
    }
}
