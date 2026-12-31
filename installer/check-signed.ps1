<#
  Checks the Windows signature of files that came back from SignPath and returns the thumbprint of the certificate.

    powershell -ExecutionPolicy Bypass -File installer\check-signed.ps1 -Path build\Release\Pluto.exe,dist\PlutoSetup-2.0.0.exe [-Test]

  Every file needs a valid, timestamped signature of SignPath Foundation, all with one certificate.
  -Test  the files were signed with a test certificate, which Windows doesn't trust: only its presence is checked
  Windows PowerShell 5.1; keep this file ASCII-only.
#>
param([Parameter(Mandatory)] [string[]]$Path, [switch]$Test)
$ErrorActionPreference = 'Stop'
$thumb = ''
foreach ($file in $Path) {
    $sig = Get-AuthenticodeSignature -LiteralPath $file
    $name = Split-Path $file -Leaf
    if (-not $sig.SignerCertificate) { throw "$name isn't signed" }
    if ($sig.Status -eq 'HashMismatch') { throw "$name was changed after it was signed" }
    if (-not $Test) {
        if ($sig.Status -ne 'Valid') { throw "$name has no valid signature: $($sig.Status)" }
        if ($sig.SignerCertificate.GetNameInfo('SimpleName', $false) -cne 'SignPath Foundation') { throw "$name is signed by $($sig.SignerCertificate.Subject)" }
        if (-not $sig.TimeStamperCertificate) { throw "$name has no timestamp, so its signature would end with the certificate" }
    }
    if ($thumb -and $thumb -ne $sig.SignerCertificate.Thumbprint) { throw "$name is signed with another certificate" }
    $thumb = $sig.SignerCertificate.Thumbprint
    Write-Host "PASS $name signed by $($sig.SignerCertificate.GetNameInfo('SimpleName', $false))"
}
$thumb
