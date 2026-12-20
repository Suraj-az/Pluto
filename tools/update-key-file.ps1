# Shared by new-update-key.ps1 and sign-update.ps1: the encrypted private key file.
#   pluto-update-key 1 / iterations / salt / iv / data / mac, one per line. PBKDF2-SHA256 makes 64 bytes from the passphrase:
#   an AES-256-CBC key for the data and an HMAC-SHA256 key for everything above the mac line.
# PLUTO_KEY_PASSWORD answers the passphrase question (automated tests only). Windows PowerShell 5.1; ASCII-only.

function Read-KeyPassword([switch]$Confirm) {
    if ($env:PLUTO_KEY_PASSWORD) { return $env:PLUTO_KEY_PASSWORD }
    $plain = { param($s) $p = [Runtime.InteropServices.Marshal]::SecureStringToBSTR($s)
        try { [Runtime.InteropServices.Marshal]::PtrToStringBSTR($p) } finally { [Runtime.InteropServices.Marshal]::ZeroFreeBSTR($p) } }
    $a = & $plain (Read-Host 'Passphrase for the update key' -AsSecureString)
    if ($Confirm) {
        if ($a.Length -lt 12) { throw 'Use at least 12 characters.' }
        if ((& $plain (Read-Host 'The same passphrase again' -AsSecureString)) -cne $a) { throw 'The two passphrases differ.' }
    }
    return $a
}

function Get-KeyMaterial([string]$password, [byte[]]$salt, [int]$iterations) {
    $kdf = New-Object Security.Cryptography.Rfc2898DeriveBytes($password, $salt, $iterations, [Security.Cryptography.HashAlgorithmName]::SHA256)
    try { return ,$kdf.GetBytes(64) } finally { $kdf.Dispose() }
}

function Write-KeyFile([string]$path, [byte[]]$blob, [string]$password) {
    $rng = [Security.Cryptography.RandomNumberGenerator]::Create()
    $salt = New-Object byte[] 16; $rng.GetBytes($salt)
    $iterations = 600000
    $k = Get-KeyMaterial $password $salt $iterations
    $aes = [Security.Cryptography.Aes]::Create()
    $aes.Key = [byte[]]$k[0..31]
    $data = $aes.CreateEncryptor().TransformFinalBlock($blob, 0, $blob.Length)
    $head = "pluto-update-key 1`niterations $iterations`nsalt $([Convert]::ToBase64String($salt))`niv $([Convert]::ToBase64String($aes.IV))`ndata $([Convert]::ToBase64String($data))`n"
    $hmac = New-Object Security.Cryptography.HMACSHA256(,[byte[]]$k[32..63])
    $mac = [Convert]::ToBase64String($hmac.ComputeHash([Text.Encoding]::ASCII.GetBytes($head)))
    $f = [IO.File]::Open($path, 'CreateNew')
    try { $b = [Text.Encoding]::ASCII.GetBytes($head + "mac $mac`n"); $f.Write($b, 0, $b.Length) } finally { $f.Dispose() }
}

function Read-KeyFile([string]$path, [string]$password) {
    $text = [IO.File]::ReadAllText($path)
    if ($text -notmatch '(?s)\A(pluto-update-key 1\niterations (\d{1,8})\nsalt (\S+)\niv (\S+)\ndata (\S+)\n)mac (\S+)\n\z') { throw "$path isn't an update key" }
    $head, $n, $salt, $iv, $data, $mac = 1..6 | ForEach-Object { $Matches[$_] }
    $k = Get-KeyMaterial $password ([Convert]::FromBase64String($salt)) ([int]$n)
    $hmac = New-Object Security.Cryptography.HMACSHA256(,[byte[]]$k[32..63])
    if ([Convert]::ToBase64String($hmac.ComputeHash([Text.Encoding]::ASCII.GetBytes($head))) -cne $mac) { throw 'Wrong passphrase, or the key file is damaged.' }
    $aes = [Security.Cryptography.Aes]::Create()
    $aes.Key = [byte[]]$k[0..31]; $aes.IV = [Convert]::FromBase64String($iv)
    $d = [Convert]::FromBase64String($data)
    return ,$aes.CreateDecryptor().TransformFinalBlock($d, 0, $d.Length)
}

# EccPrivateBlob: magic (4), size (4), X (32), Y (32), d (32)
function Get-PublicHex([byte[]]$blob) { -join ($blob[8..71] | ForEach-Object { $_.ToString('x2') }) }
