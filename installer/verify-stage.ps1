# Verify the release inputs before packing and record the exact staged file inventory.
param([Parameter(Mandatory)][string]$Stage, [Parameter(Mandatory)][string]$Inventory, [string]$ExpectedSignerThumbprint)
$ErrorActionPreference = 'Stop'
$stageRoot = (Get-Item -LiteralPath $Stage).FullName.TrimEnd('\')   # the long form of a name like RUNNER~1, as Get-ChildItem returns it
$expected = @{}
foreach ($pin in (Get-Content -Raw -LiteralPath "$PSScriptRoot\release-inputs.json" | ConvertFrom-Json)) {
    $expected.Add($pin.path, $pin)
}
foreach ($name in 'Pluto.exe','PlutoThumbs64.dll','PlutoHook64.dll','PlutoHook32.dll','PlutoHook32.exe') {
    $expected.Add($name, $null)
}
$records = foreach ($f in (Get-ChildItem -LiteralPath $stageRoot -Recurse -Force -File | Sort-Object FullName)) {
    $name = $f.FullName.Substring($stageRoot.Length + 1)
    if (!$expected.ContainsKey($name)) { throw "Unexpected payload entry: $name" }
    $hash = (Get-FileHash -LiteralPath $f.FullName -Algorithm SHA256).Hash
    $pin = $expected[$name]
    if ($pin -and ($pin.sha256 -ne $hash -or $pin.size -ne $f.Length)) { throw "Release input mismatch: $name" }
    if (!$pin -and $ExpectedSignerThumbprint) {
        $sig = Get-AuthenticodeSignature -LiteralPath $f.FullName
        if ($sig.Status -ne 'Valid' -or $sig.SignerCertificate.Thumbprint -ne $ExpectedSignerThumbprint) {
            throw "Publisher verification failed: $name"
        }
    }
    if ($f.Extension -in '.dll','.exe') {
        $reader = [IO.BinaryReader]::new([IO.File]::OpenRead($f.FullName))
        try {
            $reader.BaseStream.Position = 60
            $reader.BaseStream.Position = $reader.ReadUInt32()
            $machine = if ($name -in 'PlutoHook32.dll','PlutoHook32.exe') { 0x14c } else { 0x8664 }
            if ($reader.ReadUInt32() -ne 0x4550 -or $reader.ReadUInt16() -ne $machine) { throw "Unexpected PE architecture: $name" }
        } finally { $reader.Dispose() }
    }
    $expected.Remove($name)
    [PSCustomObject]@{path=$name; bytes=$f.Length; sha256=$hash}
}
if ($expected.Count) { throw "Missing payload entries: $($expected.Keys -join ', ')" }
$records | ConvertTo-Json | Set-Content -Encoding UTF8 -LiteralPath $Inventory
