param([Parameter(Mandatory)][string]$Exe, [Parameter(Mandatory)][string]$Out)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName UIAutomationClient
Add-Type -AssemblyName UIAutomationTypes
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public static class PlaybackWindowLookup {
    [DllImport("user32.dll", CharSet=CharSet.Unicode)]
    public static extern IntPtr FindWindowEx(IntPtr parent, IntPtr after, string cls, string name);
    [DllImport("user32.dll")]
    public static extern uint GetWindowThreadProcessId(IntPtr hwnd, out uint pid);
}
"@
$folder = New-Item -ItemType Directory -Force -Path (Join-Path $Out ([guid]::NewGuid().ToString('N')))
# Thirty seconds of silent mono PCM. No dependencies on codecs or a microphone.
$wav = Join-Path $folder 'silence.wav'
$writer = New-Object IO.BinaryWriter([IO.File]::Create($wav))
try {
    $bytes = 8000 * 2 * 30
    $writer.Write([Text.Encoding]::ASCII.GetBytes('RIFF'))
    $writer.Write([int]($bytes + 36))
    $writer.Write([Text.Encoding]::ASCII.GetBytes('WAVEfmt '))
    $writer.Write([int]16); $writer.Write([int16]1); $writer.Write([int16]1)
    $writer.Write([int]8000); $writer.Write([int]16000); $writer.Write([int16]2); $writer.Write([int16]16)
    $writer.Write([Text.Encoding]::ASCII.GetBytes('data'))
    $writer.Write([int]$bytes); $writer.Write((New-Object byte[] $bytes))
} finally { $writer.Dispose() }
$start = New-Object Diagnostics.ProcessStartInfo
$start.FileName = (Resolve-Path $Exe).Path
$start.Arguments = '--snap "{0}" "{1}" --wait 20000 --timeout 25000' -f $wav,(Join-Path $folder 'media.png')
$start.UseShellExecute = $false
$start.EnvironmentVariables['PLUTO_MPV_OPTS'] = 'ao=null'
$proc = [Diagnostics.Process]::Start($start)
try {
    $timer = [Diagnostics.Stopwatch]::StartNew()
    $buttons = @{}
    while ($timer.ElapsedMilliseconds -lt 15000 -and !$proc.HasExited) {
        $h = [IntPtr]::Zero
        do {
            $h = [PlaybackWindowLookup]::FindWindowEx([IntPtr]::Zero, $h, 'PlutoOverlay', [NullString]::Value)
            if ($h -eq [IntPtr]::Zero) { break }
            [uint32]$pidFound = 0
            [void][PlaybackWindowLookup]::GetWindowThreadProcessId($h, [ref]$pidFound)
            if ($pidFound -ne $proc.Id) { continue }
            $overlay = [Windows.Automation.AutomationElement]::FromHandle($h)
            foreach ($control in $overlay.FindAll([Windows.Automation.TreeScope]::Children,[Windows.Automation.Condition]::TrueCondition)) {
                $buttons[$control.Current.Name] = $control
            }
        } while ($h -ne [IntPtr]::Zero)
        if ($buttons.ContainsKey('Volume (%)') -and $buttons['Volume (%)'].Current.IsEnabled) { break }
        Start-Sleep -Milliseconds 80
    }
    $mute = $buttons['Mute'].GetCurrentPattern([Windows.Automation.TogglePattern]::Pattern)
    $before = $mute.Current.ToggleState
    $mute.Toggle()
    for ($i=0; $i -lt 40 -and $before -eq $mute.Current.ToggleState; $i++) { Start-Sleep -Milliseconds 50 }
    if ($before -eq $mute.Current.ToggleState) { throw 'Mute did not toggle' }
    $volume = $buttons['Volume (%)'].GetCurrentPattern([Windows.Automation.RangeValuePattern]::Pattern)
    $volume.SetValue(37)
    for ($i=0; $i -lt 40 -and $volume.Current.Value -ne 37; $i++) { Start-Sleep -Milliseconds 50 }
    if ($volume.Current.Value -ne 37) { throw 'Volume did not reach 37 percent' }
    $seek = $buttons['Playback position (%)'].GetCurrentPattern([Windows.Automation.RangeValuePattern]::Pattern)
    if ($seek.Current.Minimum -ne 0 -or $seek.Current.Maximum -ne 100) { throw 'Unexpected seek range' }
    $seek.SetValue(55)
    for ($i=0; $i -lt 40 -and [Math]::Abs($seek.Current.Value - 55) -gt 8; $i++) { Start-Sleep -Milliseconds 50 }
    if ([Math]::Abs($seek.Current.Value - 55) -gt 8) { throw 'Seek did not reach requested position' }
    if (!$proc.WaitForExit(30000) -or $proc.ExitCode) { throw 'Preview failed or timed out' }
    'PASS playback mute, volume and seek through Windows UI Automation'
} finally {
    if (!$proc.HasExited) { $proc.Kill(); [void]$proc.WaitForExit(5000) }
    $proc.Dispose()
}
