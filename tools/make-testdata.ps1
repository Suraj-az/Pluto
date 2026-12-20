# Generates a test library in testdata\ with the system FFmpeg. Safe to re-run (skips existing files).
param([string]$Dir = (Join-Path $PSScriptRoot '..\testdata'))
$ErrorActionPreference = 'Continue'
$Dir = [IO.Path]::GetFullPath($Dir)
New-Item -ItemType Directory -Force "$Dir\video", "$Dir\audio", "$Dir\image", "$Dir\docs", "$Dir\misc" | Out-Null
$ff = (Get-Command ffmpeg -ErrorAction SilentlyContinue).Source
if (-not $ff) { throw 'ffmpeg not found on PATH' }

function F([string]$out, [string]$cmd) {
    if (Test-Path $out) { return }
    $p = Start-Process $ff -ArgumentList "-hide_banner -loglevel error -y $cmd `"$out`"" -NoNewWindow -Wait -PassThru
    $ok = (Test-Path $out) -and $p.ExitCode -eq 0
    Write-Host ("{0} {1}" -f ($(if ($ok) { 'ok  ' } else { 'FAIL' })), (Split-Path $out -Leaf))
}

$src = '-f lavfi -i testsrc2=size=1920x1080:rate=25:duration=6 -f lavfi -i sine=frequency=440:duration=6'
$src4k = '-f lavfi -i testsrc2=size=3840x2160:rate=24:duration=5 -f lavfi -i sine=frequency=330:duration=5'
F "$Dir\video\prores_422hq_1080p.mov" "$src -c:v prores_ks -profile:v 3 -c:a pcm_s16le -shortest"
F "$Dir\video\prores_4444_alpha.mov" "-f lavfi -i testsrc2=size=1280x720:rate=25:duration=4,format=yuva444p10le -c:v prores_ks -profile:v 4 -pix_fmt yuva444p10le"
F "$Dir\video\prores_422hq_4k.mov" "$src4k -c:v prores_ks -profile:v 3 -c:a pcm_s24le -shortest"
F "$Dir\video\hevc_iphone_style.mov" "$src -c:v libx265 -tag:v hvc1 -pix_fmt yuv420p10le -c:a aac -shortest"
F "$Dir\video\h264.mp4" "$src -c:v libx264 -pix_fmt yuv420p -c:a aac -shortest"
F "$Dir\video\h264_portrait.mp4" "-f lavfi -i testsrc2=size=1080x1920:rate=30:duration=4 -c:v libx264 -pix_fmt yuv420p"
F "$Dir\video\vp9.webm" "$src -c:v libvpx-vp9 -b:v 1M -deadline realtime -c:a libopus -shortest"
F "$Dir\video\av1.mkv" "$src -c:v libsvtav1 -preset 12 -c:a libopus -shortest"
F "$Dir\video\dnxhr_hq.mxf" "-f lavfi -i testsrc2=size=1920x1080:rate=25:duration=6 -f lavfi -i sine=frequency=440:duration=6:sample_rate=48000 -c:v dnxhd -profile:v dnxhr_hq -pix_fmt yuv422p -c:a pcm_s16le -shortest"
F "$Dir\video\qtrle_animation.mov" "-f lavfi -i testsrc2=size=640x360:rate=25:duration=3 -c:v qtrle"
F "$Dir\video\mpeg2.ts" "$src -c:v mpeg2video -q:v 4 -c:a mp2 -shortest"
F "$Dir\video\xvid.avi" "$src -c:v mpeg4 -q:v 5 -c:a mp3 -shortest"
F "$Dir\video\wmv.wmv" "$src -c:v wmv2 -c:a wmav2 -shortest"
if (-not (Test-Path "$Dir\video\subs.srt")) {
    Set-Content -Encoding UTF8 "$Dir\video\subs.srt" "1`r`n00:00:00,500 --> 00:00:04,000`r`nPluto subtitle test`r`n"
}
F "$Dir\video\h264_with_subs.mkv" "$src -i `"$Dir\video\subs.srt`" -map 0:v -map 1:a -map 2:s -c:v libx264 -pix_fmt yuv420p -c:a aac -c:s srt -shortest"

F "$Dir\audio\tone.mp3" "-f lavfi -i sine=frequency=440:duration=5 -c:a libmp3lame -b:a 192k"
F "$Dir\audio\tone.flac" "-f lavfi -i sine=frequency=550:duration=5 -c:a flac"
F "$Dir\audio\tone.wav" "-f lavfi -i sine=frequency=660:duration=5 -c:a pcm_s24le"
F "$Dir\audio\tone.m4a" "-f lavfi -i sine=frequency=770:duration=5 -c:a aac"
F "$Dir\audio\tone.opus" "-f lavfi -i sine=frequency=880:duration=5 -c:a libopus"
F "$Dir\audio\tone.aiff" "-f lavfi -i sine=frequency=990:duration=5 -c:a pcm_s16be"

$img = '-f lavfi -i testsrc2=size=2400x1600:rate=1 -frames:v 1'
F "$Dir\image\photo.jpg" "$img -q:v 3"
F "$Dir\image\huge_12000x8000.jpg" "-f lavfi -i testsrc2=size=12000x8000:rate=1 -frames:v 1 -q:v 4"
F "$Dir\image\image.png" "$img"
F "$Dir\image\alpha.png" "-f lavfi -i testsrc2=size=800x600:rate=1,format=rgba,geq=r='r(X,Y)':g='g(X,Y)':b='b(X,Y)':a='255*(X/W)' -frames:v 1"
F "$Dir\image\image.bmp" "$img"
F "$Dir\image\image16.tiff" "$img -pix_fmt rgb48le"
F "$Dir\image\image.webp" "$img -c:v libwebp -quality 80"
F "$Dir\image\image.avif" "$img -c:v libaom-av1 -still-picture 1 -crf 30 -cpu-used 8"
F "$Dir\image\image.exr" "$img -pix_fmt gbrpf32le -c:v exr"
F "$Dir\image\image.dpx" "$img -pix_fmt rgb48le"
F "$Dir\image\image.tga" "$img"
F "$Dir\image\image.jxl" "$img -c:v libjxl"
F "$Dir\image\image.ico" "-f lavfi -i testsrc2=size=256x256:rate=1 -frames:v 1"
F "$Dir\image\animated.gif" "-f lavfi -i testsrc2=size=480x270:rate=12:duration=3 -filter_complex `"split[a][b];[a]palettegen[p];[b][p]paletteuse`""
F "$Dir\image\animated.webp" "-f lavfi -i testsrc2=size=480x270:rate=12:duration=2 -c:v libwebp -loop 0"
if (-not (Test-Path "$Dir\image\vector.svg")) {
    Set-Content -Encoding UTF8 "$Dir\image\vector.svg" @'
<svg xmlns="http://www.w3.org/2000/svg" width="640" height="400" viewBox="0 0 640 400">
  <rect width="640" height="400" fill="#203040"/>
  <circle cx="200" cy="200" r="120" fill="#60cdff"/>
  <rect x="340" y="90" width="220" height="220" rx="24" fill="#ffb84d"/>
  <text x="320" y="380" font-family="Segoe UI" font-size="28" fill="white" text-anchor="middle">Pluto SVG</text>
</svg>
'@
}

# docs
Copy-Item "$PSScriptRoot\..\src\core\host.cpp" "$Dir\docs\code_sample.cpp" -ErrorAction SilentlyContinue
Copy-Item "$PSScriptRoot\..\build.ps1" "$Dir\docs\script.ps1" -ErrorAction SilentlyContinue
if (-not (Test-Path "$Dir\docs\notes.md")) {
    Set-Content -Encoding UTF8 "$Dir\docs\notes.md" "# Pluto notes`n`nA **markdown** file with a list:`n`n- one`n- two`n- three`n`n``````cpp`nint main() { return 0; }`n```````n`n> A quote.`n"
}
if (-not (Test-Path "$Dir\docs\data.json")) { Set-Content -Encoding UTF8 "$Dir\docs\data.json" '{"name":"Pluto","version":1,"formats":["mov","mkv","pdf"],"nested":{"ok":true,"n":42}}' }
if (-not (Test-Path "$Dir\docs\table.csv")) { Set-Content -Encoding UTF8 "$Dir\docs\table.csv" "name,size,type`nclip01.mov,1.2 GB,ProRes`nclip02.mkv,700 MB,H.264`nphoto.exr,48 MB,EXR`n" }
if (-not (Test-Path "$Dir\docs\big.log")) {
    $sb = [Text.StringBuilder]::new()
    for ($i = 0; $i -lt 400000; $i++) { [void]$sb.AppendLine("2026-11-20 12:00:00.$('{0:d3}' -f ($i % 1000)) INFO worker[$($i % 8)] processed item $i in $($i % 97) ms") }
    [IO.File]::WriteAllText("$Dir\docs\big.log", $sb.ToString())
}
if (-not (Test-Path "$Dir\docs\utf16.txt")) {
    # (script must stay ASCII: Windows PowerShell 5.1 reads BOM-less files as ANSI)
    $t = "UTF-16 text: h" + [char]0xE9 + "llo w" + [char]0xF6 + "rld " + [char]0x65E5 + [char]0x672C + [char]0x8A9E + " " + [char]0x2713 + "`r`n"
    [IO.File]::WriteAllText("$Dir\docs\utf16.txt", $t, [Text.Encoding]::Unicode)
}
if (-not (Test-Path "$Dir\misc\archive.zip")) { Compress-Archive -Path "$Dir\docs\*" -DestinationPath "$Dir\misc\archive.zip" }
if (-not (Test-Path "$Dir\misc\archive.tar.gz")) { tar -czf "$Dir\misc\archive.tar.gz" -C "$Dir\docs" . }
if (-not (Test-Path "$Dir\misc\font.ttf")) { Copy-Item "$env:WINDIR\Fonts\segoeui.ttf" "$Dir\misc\font.ttf" -ErrorAction SilentlyContinue }
if (-not (Test-Path "$Dir\misc\unknown.bin")) { [IO.File]::WriteAllBytes("$Dir\misc\unknown.bin", [byte[]](0..255)) }
if (-not (Test-Path "$Dir\misc\no_extension_text")) { Set-Content "$Dir\misc\no_extension_text" "This file has no extension but is plain text." }
Write-Host "testdata ready: $Dir"
