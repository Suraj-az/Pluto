# Pluto - test tones with known tempo / key / tuning / signal faults for the music analysis.
#   .\tools\make-analysis-tones.ps1 [-Out testdata\audio\analysis]
# Then: build\w6\Pluto.exe --analyze testdata\audio\analysis\*.* --out r.txt   (one line per file: measured values)
# Everything is generated with FFmpeg's lavfi sources (aevalsrc / anoisesrc); nothing is downloaded.
param([string]$Out = "$PSScriptRoot\..\testdata\audio\analysis", [string]$Ffmpeg = "")

$ErrorActionPreference = 'Stop'
if (-not $Ffmpeg) { $Ffmpeg = "$PSScriptRoot\..\third_party\ffmpeg\ffmpeg.exe" }
New-Item -ItemType Directory -Force $Out | Out-Null
$Out = (Resolve-Path $Out).Path

function FF([string[]]$a) {
    $p = Start-Process -FilePath $Ffmpeg -ArgumentList (@('-hide_banner', '-loglevel', 'error', '-y') + $a) -NoNewWindow -PassThru -Wait
    if ($p.ExitCode -ne 0) { throw "ffmpeg failed: $($a -join ' ')" }
}
function Gen([string]$expr, [double]$dur, [string]$file, [string[]]$codec = @('-c:a', 'pcm_s16le'), [int]$rate = 44100, [string]$af = '') {
    $src = "aevalsrc='$expr':s=${rate}:d=$dur"
    $a = @('-f', 'lavfi', '-i', $src)
    if ($af) { $a += @('-af', $af) }
    FF ($a + $codec + @("$Out\$file"))
}
$inv = [System.Globalization.CultureInfo]::InvariantCulture
function N([double]$v) { $v.ToString('0.######', $inv) }

# ---- tempo: decaying 1 kHz clicks, and a kick + off-beat hat pattern
foreach ($bpm in 90, 120, 128, 174) {
    $p = N (60.0 / $bpm)
    Gen "0.8*sin(2*PI*1000*t)*exp(-mod(t,$p)*60)" 60 "click_${bpm}bpm.wav"
}
foreach ($bpm in 100, 128) {
    $p = N (60.0 / $bpm); $h = N (30.0 / $bpm)
    Gen "0.7*sin(2*PI*55*mod(t,$p))*exp(-mod(t,$p)*18)+0.25*(random(0)*2-1)*exp(-mod(t+$h,$p)*90)" 60 "beat_${bpm}bpm.wav"
}

# ---- key + tuning: chord progressions of harmonic tones (1, 1/2, 1/3 overtones), 2 s per chord, looped
function ChordExpr([object[]]$chords, [double]$a4 = 440, [double]$slot = 2) {
    $n = $chords.Count; $cycle = N ($n * $slot)
    $parts = @()
    for ($i = 0; $i -lt $n; $i++) {
        $notes = $chords[$i]; $terms = @()
        foreach ($m in $notes) {
            $f = N ($a4 * [math]::Pow(2, ($m - 69) / 12.0))
            $terms += "sin(2*PI*$f*t)+0.5*sin(4*PI*$f*t)+0.33*sin(6*PI*$f*t)"
        }
        $g = N (0.5 / ($notes.Count * 1.83))
        $parts += @{ lo = $i * $slot; hi = ($i + 1) * $slot; e = "$g*(" + ($terms -join '+') + ")" }
    }
    $x = "mod(t,$cycle)"
    $e = '0'
    for ($i = $n - 1; $i -ge 0; $i--) { $e = "if(lt($x,$(N $parts[$i].hi)),$($parts[$i].e),$e)" }
    return $e
}
# MIDI: C4 = 60, A4 = 69. Chords with the root in the bass.
$keys = [ordered]@{
    'Am'  = @(@(45, 57, 60, 64), @(50, 62, 65, 69), @(40, 56, 59, 64), @(45, 57, 60, 64))   # i iv V i (A minor)
    'C'   = @(@(48, 60, 64, 67), @(53, 60, 65, 69), @(43, 59, 62, 67), @(48, 60, 64, 67))   # I IV V I (C major)
    'G'   = @(@(43, 59, 62, 67), @(48, 60, 64, 67), @(50, 62, 66, 69), @(43, 59, 62, 67))   # G major
    'Eb'  = @(@(51, 63, 67, 70), @(56, 63, 68, 72), @(46, 62, 65, 70), @(51, 63, 67, 70))   # E-flat major
    'Fsm' = @(@(42, 61, 66, 69), @(47, 59, 62, 66), @(49, 61, 65, 68), @(42, 61, 66, 69))   # F-sharp minor
    'Dm'  = @(@(50, 62, 65, 69), @(43, 58, 62, 67), @(45, 61, 64, 69), @(50, 62, 65, 69))   # D minor
}
foreach ($k in $keys.Keys) { Gen (ChordExpr $keys[$k]) 32 "chords_$k.wav" }
# Scales: C major and A harmonic minor, 0.4 s per note up and down
function ScaleExpr([int[]]$notes, [double]$a4 = 440) {
    $seq = $notes + $notes[($notes.Count - 2)..1]
    $chords = @(); foreach ($m in $seq) { $chords += , @($m) }
    return ChordExpr $chords $a4 0.4
}
Gen (ScaleExpr @(60, 62, 64, 65, 67, 69, 71, 72)) 30 "scale_C_major.wav"
Gen (ScaleExpr @(57, 59, 60, 62, 64, 65, 68, 69)) 30 "scale_A_minor.wav"
# Tuning: the A minor progression at A4 = 432 / 440 / 445 Hz
foreach ($a4 in 432, 440, 445) { Gen (ChordExpr $keys['Am'] $a4) 32 "tuning_${a4}hz_Am.wav" }

# ---- signal faults
Gen "max(-1,min(1,1.6*sin(2*PI*440*t)))" 10 "clipped_sine.wav"
Gen "0.5*sin(2*PI*440*t)+0.05" 10 "dc_offset_5pct.wav"
Gen "0.5*sin(2*PI*440*t)" 10 "silence_1s_2s.wav" -af "adelay=1000:all=1,apad=pad_dur=2"
Gen "0.5*sin(2*PI*440*t)|0.5*sin(2*PI*440*t)" 10 "stereo_identical.wav"
Gen "0.5*sin(2*PI*440*t)|-0.5*sin(2*PI*440*t)" 10 "stereo_out_of_phase.wav"
# 16-bit noise stored in 24 bits (padded) vs real 24-bit
FF @('-f', 'lavfi', '-i', 'anoisesrc=c=pink:a=0.3:d=10:r=44100', '-c:a', 'pcm_s16le', "$Out\_noise16.wav")
FF @('-i', "$Out\_noise16.wav", '-c:a', 'pcm_s24le', "$Out\bits_16_in_24.wav")
FF @('-f', 'lavfi', '-i', 'anoisesrc=c=pink:a=0.3:d=10:r=44100', '-c:a', 'pcm_s24le', "$Out\bits_24_real.wav")
FF @('-i', "$Out\_noise16.wav", '-c:a', 'flac', "$Out\bits_16_flac.flac")
Remove-Item "$Out\_noise16.wav"
# Frequency cut-off: full-band pink noise (FLAC), the same low-passed hard at 16 kHz (FLAC), and a real MP3 at 128 kb/s decoded back to WAV
FF @('-f', 'lavfi', '-i', 'anoisesrc=c=pink:a=0.3:d=20:r=44100', '-ac', '2', '-c:a', 'flac', "$Out\fullband_noise.flac")
FF @('-f', 'lavfi', '-i', 'anoisesrc=c=pink:a=0.3:d=20:r=44100', '-af', "firequalizer=gain='if(lt(f,16000),0,-200)':delay=0.05:accuracy=1", '-ac', '2', '-c:a', 'flac', "$Out\cutoff16k_noise.flac")
FF @('-i', "$Out\fullband_noise.flac", '-c:a', 'libmp3lame', '-b:a', '128k', "$Out\noise_128k.mp3")
FF @('-i', "$Out\noise_128k.mp3", '-c:a', 'pcm_s16le', "$Out\mp3_decoded_to_wav.wav")
# A 5-minute "song": the 128 BPM beat over the D minor progression (longer than the 4-minute key / tempo window), FLAC stereo
$p = N (60.0 / 128); $h = N (30.0 / 128)
$beat = "0.5*sin(2*PI*55*mod(t,$p))*exp(-mod(t,$p)*18)+0.15*(random(0)*2-1)*exp(-mod(t+$h,$p)*90)"
FF @('-f', 'lavfi', '-i', "aevalsrc='$beat':s=44100:d=300", '-f', 'lavfi', '-i', "aevalsrc='$(ChordExpr $keys['Dm'])':s=44100:d=300",
     '-filter_complex', '[0][1]amix=inputs=2:normalize=0,pan=stereo|c0=c0|c1=0.8*c0', '-c:a', 'flac', "$Out\song_5min_128bpm_Dm.flac")
Get-ChildItem $Out | ForEach-Object { '{0,-28} {1,10:n0}' -f $_.Name, $_.Length }
