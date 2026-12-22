# Pluto - builds the reader fuzzer with AddressSanitizer and runs it on a folder of small sample files.
#   .\tools\readers\fuzz.ps1 -Samples <folder> [-Seconds 45] [-Seed 1] [-Jobs 8]
# Samples: what src\thumbs\tools\thumb_matrix.py and tools\test-reading-views.py leave in their work folders ("good", "files").
param([Parameter(Mandatory)][string[]]$Samples, [int]$Seconds = 45, [int]$Seed = 1, [int]$Jobs = 8)
$ErrorActionPreference = 'Stop'
$root = Resolve-Path "$PSScriptRoot\..\.."
$out = Join-Path $root 'build\reader_fuzz'
New-Item -ItemType Directory -Force $out | Out-Null
. (Join-Path $root 'tools\msvc-env.ps1')
Initialize-PlutoMsvc
$src = Join-Path $root 'src'
$files = @("$PSScriptRoot\reader_fuzz.cpp") + ('files\fil_thumbs', 'files\fil_saved', 'files\fil_zip', 'files\fil_rtf', 'files\fil_mail', 'image\img_raw', 'core\util' | ForEach-Object { "$src\$_.cpp" })
# Some Build Tools only carry the 32-bit AddressSanitizer runtime. The readers are the same code there, with a tighter address space.
$cl = (Get-Command cl.exe).Source
$asan = 'x86_64'
if (-not (Test-Path "$env:VCToolsInstallDir\lib\x64\clang_rt.asan_dynamic-x86_64.lib")) {
    $asan = 'i386'
    $cl = "$env:VCToolsInstallDir\bin\Hostx64\x86\cl.exe"
    $env:LIB = $env:LIB -replace '\\x64(?=;|\\|$)', '\x86'
}
Write-Host "AddressSanitizer $asan"
& $cl /nologo /std:c++20 /utf-8 /EHsc /W3 /O2 /Zi /MD /MP /fsanitize=address /DUNICODE /D_UNICODE /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS "/I$src" "/Fo$out\\" "/Fd$out\\" "/Fe$out\reader_fuzz.exe" @files /link /DEBUG user32.lib gdi32.lib shell32.lib shlwapi.lib ole32.lib oleaut32.lib windowscodecs.lib advapi32.lib
if ($LASTEXITCODE) { throw 'reader_fuzz build failed' }
Copy-Item "$(Split-Path $cl)\clang_rt.asan_dynamic-$asan.dll" $out -Force
$kinds = 'mp3 flac ogg opus m4a wav aiff mka mkv mp4 docx odt cbz zip kra sketch fig xd xmind procreate dwg skp max doc vsd cdr fcstd cr2 cr3 nef arw dng raf rw2 orf pef srw crw rtf msg vcf contact ai' -split ' '
$inputs = foreach ($k in $kinds) { Get-ChildItem $Samples -Recurse -File -Filter "*.$k" | Where-Object { $_.Extension -eq ".$k" -and $_.Length -gt 60 -and $_.Length -lt 1MB -and $_.BaseName -in 's', 'film', 'four', 'html', 'plain', 'rich', 'old', 'doc', 'people', 'win', 'nopdf' } | Select-Object -First 2 -ExpandProperty FullName }
if (-not $inputs) { throw 'No samples found' }
$run = 1..$Jobs | ForEach-Object {
    Start-Process "$out\reader_fuzz.exe" -ArgumentList (@($Seconds, ($Seed + $_), "`"$out\work$_`"") + ($inputs | ForEach-Object { "`"$_`"" })) -NoNewWindow -PassThru -RedirectStandardOutput "$out\result$_.txt" -RedirectStandardError "$out\asan$_.txt"
}
$null = $run | ForEach-Object { $_.Handle }   # keeps the exit codes
$bad = 0
for ($i = 0; $i -lt $Jobs; $i++) {
    if (-not $run[$i].WaitForExit(($Seconds + 60) * 1000)) { Stop-Process -Id $run[$i].Id -Force; Write-Host 'TIMEOUT' }
    if (-not $i -or $run[$i].ExitCode) { Get-Content "$out\result$($i + 1).txt" } else { Get-Content "$out\result$($i + 1).txt" -Tail 1 }
    if ($run[$i].ExitCode) { $bad++; Get-Content "$out\asan$($i + 1).txt" -TotalCount 40; Write-Host "exit code $($run[$i].ExitCode)" }
}
exit $bad
