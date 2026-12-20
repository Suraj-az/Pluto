<#
  Makes the key that signs Pluto's updates. Done once, by the maintainer, on their own PC.

    powershell -ExecutionPolicy Bypass -File tools\new-update-key.ps1 -Key "D:\Safe place\pluto.plutokey"

  Asks for a passphrase. Writes
    -Key                      the private key, encrypted with the passphrase. Keep it and a backup outside this folder.
                              Whoever has the file and the passphrase can publish updates. Without them nobody can:
                              every installed Pluto would then need one manual download.
    src\core\update_key.h     the public key. It belongs in git; only versions built with it accept the updates.

  Windows PowerShell 5.1; keep this file ASCII-only.
#>
param([Parameter(Mandatory)] [string]$Key, [string]$Header = '')
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'update-key-file.ps1')
$root = Split-Path $PSScriptRoot -Parent
if (-not $Header) { $Header = Join-Path $root 'src\core\update_key.h' }
$Key = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Key)
if (Test-Path -LiteralPath $Key) { throw "$Key exists already. A key is never overwritten." }
if ($Key.StartsWith((Join-Path $root ''), [StringComparison]::OrdinalIgnoreCase)) { throw 'Keep the private key outside the source folder.' }
if (-not (Test-Path -LiteralPath (Split-Path $Key -Parent))) { throw "The folder $(Split-Path $Key -Parent) doesn't exist." }
$text = [IO.File]::ReadAllText($Header)
if ($text -notmatch 'kUpdateKey\[\] = "[0-9a-f]*";') { throw "$Header doesn't look as expected" }
if ($text -match 'kUpdateKey\[\] = "[0-9a-f]{128}";') {
    Write-Warning 'update_key.h has a key already. Copies of Pluto built with the old one will not accept updates signed with the new one.'
    if (-not $env:PLUTO_KEY_PASSWORD -and (Read-Host 'Type REPLACE to go on') -cne 'REPLACE') { throw 'Nothing was changed.' }
}

$password = Read-KeyPassword -Confirm
$params = New-Object Security.Cryptography.CngKeyCreationParameters
$params.ExportPolicy = [Security.Cryptography.CngExportPolicies]::AllowPlaintextExport
$cng = [Security.Cryptography.CngKey]::Create([Security.Cryptography.CngAlgorithm]::ECDsaP256, [NullString]::Value, $params)   # no name: not stored by Windows ($null would become an empty name, which is stored)
if (-not $cng.IsEphemeral) { $cng.Delete(); throw 'Windows stored the key. Nothing was changed.' }
$blob = $cng.Export([Security.Cryptography.CngKeyBlobFormat]::EccPrivateBlob)
try {
    Write-KeyFile $Key $blob $password
    $public = Get-PublicHex $blob
    [IO.File]::WriteAllText($Header, ($text -replace 'kUpdateKey\[\] = "[0-9a-f]*";', "kUpdateKey[] = `"$public`";"))
} finally { [Array]::Clear($blob, 0, $blob.Length); $cng.Dispose() }
Write-Host "Private key:  $Key"
Write-Host "Public key:   $Header"
Write-Host 'Make a backup of the private key now and keep the passphrase somewhere safe.'
