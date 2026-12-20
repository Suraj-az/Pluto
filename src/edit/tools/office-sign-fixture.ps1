# Make or verify a disposable signed DOCX for the Office-preservation test.
# The self-signed key lives only in this process. No certificate is installed.
param([Parameter(Mandatory)][string]$Path, [switch]$Verify)
$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName WindowsBase
$mode = if ($Verify) { [IO.FileAccess]::Read } else { [IO.FileAccess]::ReadWrite }
$pkg = [IO.Packaging.Package]::Open($Path, [IO.FileMode]::Open, $mode)
try {
    $manager = [IO.Packaging.PackageDigitalSignatureManager]::new($pkg)
    if (!$Verify) {
        $key = [Security.Cryptography.RSA]::Create(2048)
        $request = [Security.Cryptography.X509Certificates.CertificateRequest]::new(
            'CN=Pluto disposable fixture', $key, [Security.Cryptography.HashAlgorithmName]::SHA256,
            [Security.Cryptography.RSASignaturePadding]::Pkcs1)
        $cert = $request.CreateSelfSigned([DateTimeOffset]::UtcNow.AddMinutes(-1), [DateTimeOffset]::UtcNow.AddDays(1))
        $manager.CertificateOption = [IO.Packaging.CertificateEmbeddingOption]::InSignaturePart
        $manager.HashAlgorithm = 'http://www.w3.org/2001/04/xmlenc#sha256'
        [Uri[]]$parts = @([Uri]::new('/word/document.xml', [UriKind]::Relative))
        $null = $manager.Sign($parts, $cert)
    }
    if ($manager.Signatures.Count -ne 1 -or $manager.VerifySignatures($false) -ne 'Success') {
        throw 'Word content signature verification failed'
    }
} finally {
    $pkg.Close()
    if ($cert) { $cert.Dispose() }
    if ($key) { $key.Dispose() }
}
