# Inspect the shipped PE images, including the 32-bit helper and both DLLs.
# Use an English MSVC toolchain for dumpbin's load configuration labels.
param([string]$Build = 'build\Release', [string]$Setup = '')
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'msvc-env.ps1')
Initialize-PlutoMsvc
$files = @('Pluto.exe','PlutoHook32.exe','PlutoHook32.dll','PlutoHook64.dll','PlutoThumbs64.dll') |
    ForEach-Object { Join-Path $Build $_ }
if ($Setup) { $files += $Setup }
if ((Get-Content -Raw (Join-Path $PSScriptRoot '..\src\core\version.h')) -notmatch 'GLIMPSE_VERSION_STR\s+"([^"]+)"') { throw 'No version in version.h' }
$version = $Matches[1]
foreach ($file in $files) {
    $image = Get-Item -LiteralPath $file
    $about = $image.VersionInfo
    if ($about.ProductName -ne 'Pluto' -or $about.ProductVersion -ne $version -or $about.FileVersion -ne $version) {
        throw "$file says it is $($about.ProductName) $($about.ProductVersion), expected Pluto $version"
    }
    $headers = (& dumpbin.exe /nologo /headers /loadconfig $image.FullName) -join [Environment]::NewLine
    if ($LASTEXITCODE) { throw "Cannot inspect $file" }
    foreach ($feature in 'Dynamic base','NX compatible','CF instrumented','CET compatible') {
        if ($headers -notmatch ("(?m)^\s*" + [regex]::Escape($feature) + "\s*$")) {
            throw "$file lacks $feature"
        }
    }
    if ($headers -notmatch '(?mi)^\s*0*[1-9a-f][0-9a-f]*\s+Guard CF function count\s*$') { throw "$file missing CFG targets" }
    # Windows' own DLLs come from System32, never from the folder the program was started in.
    if ($headers -notmatch '(?mi)^\s*0*800\s+Dependent Load Flag') { throw "$file may load Windows DLLs from its own folder" }
    $text = [Text.Encoding]::GetEncoding(28591).GetString([IO.File]::ReadAllBytes($image.FullName))
    if ($text -match '[A-Za-z]:\\Users\\') { throw "$file names a folder of the PC it was built on" }
    Write-Host "PASS $($image.Name) ASLR, DEP, CFG instrumentation and targets, CET compatibility, system DLL folder, version"
}
if (Test-Path -LiteralPath (Join-Path $Build 'msvc-env.txt')) {
    throw 'Unexpected environment snapshot. Test a fresh output directory.'
}
