# FTL PvP - make the signing key for the stable channel. RUN ONCE, ON YOUR OWN PC.
#
#   * The private key is written to  Documents\FTL-PvP-signing\private_key.dat,
#     encrypted for your Windows account (DPAPI): the file is useless on any
#     other PC or account. It is never uploaded and must never be committed.
#   * The public key is written into pvp_common.ps1 next to this script (the
#     one line `$PvpStablePublicKey = '...'`). Commit and push that file: the
#     launcher and installer your friends get carry it.
#
# If you lose the private key (new PC, Windows reinstall without a backup) you
# make a new one the same way, and your friends need the new launcher once.
# For a backup that works on another PC run:  pvp_keygen.ps1 -ExportBackup
# (writes the key UNENCRYPTED to a file you choose; keep it on a USB stick).

param([switch]$Force, [switch]$ExportBackup, [string]$ImportBackup = '')

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.Security
$Here = Split-Path -Parent $MyInvocation.MyCommand.Path
$KeyDir = Join-Path ([Environment]::GetFolderPath('MyDocuments')) 'FTL-PvP-signing'
$KeyFile = Join-Path $KeyDir 'private_key.dat'
$Common = Join-Path $Here 'pvp_common.ps1'

function Protect([string]$xml) {
    return [Security.Cryptography.ProtectedData]::Protect([Text.Encoding]::UTF8.GetBytes($xml), $null, 'CurrentUser')
}
function Unprotect([string]$path) {
    return [Text.Encoding]::UTF8.GetString([Security.Cryptography.ProtectedData]::Unprotect([IO.File]::ReadAllBytes($path), $null, 'CurrentUser'))
}
function Write-PublicKey([string]$privateXml) {
    $rsa = New-Object System.Security.Cryptography.RSACryptoServiceProvider
    $rsa.PersistKeyInCsp = $false
    $rsa.FromXmlString($privateXml)
    $pub = $rsa.ToXmlString($false)
    $text = [IO.File]::ReadAllText($Common)
    $line = '$PvpStablePublicKey = ''' + $pub + ''''
    $new = [regex]::Replace($text, '(?m)^\$PvpStablePublicKey = ''[^''\r\n]*''[ \t]*(?=\r?$)', { param($m) $line })
    if ($new -eq $text -and $text -notmatch [regex]::Escape($pub)) { throw "couldn't find the `$PvpStablePublicKey line in $Common" }
    [IO.File]::WriteAllText($Common, $new, (New-Object Text.UTF8Encoding $false))
    Write-Host "Public key written into $Common" -ForegroundColor Green
    $sha = [BitConverter]::ToString((New-Object Security.Cryptography.SHA256Managed).ComputeHash([Text.Encoding]::UTF8.GetBytes($pub))).Replace('-', '').ToLower()
    Write-Host "Key fingerprint (sha256 of the public key): $sha"
}

if ($ExportBackup) {
    if (-not (Test-Path $KeyFile)) { throw "no key at $KeyFile" }
    $out = Read-Host 'Write the UNENCRYPTED backup to which file? (e.g. E:\ftl-pvp-key-backup.xml)'
    [IO.File]::WriteAllText($out, (Unprotect $KeyFile))
    Write-Host "Backup written to $out. Anyone with this file can sign releases: keep it offline." -ForegroundColor Yellow
    exit 0
}

if ($ImportBackup) {
    $xml = [IO.File]::ReadAllText($ImportBackup)
    New-Item -ItemType Directory -Path $KeyDir -Force | Out-Null
    [IO.File]::WriteAllBytes($KeyFile, (Protect $xml))
    Write-PublicKey $xml
    Write-Host "Key imported to $KeyFile" -ForegroundColor Green
    exit 0
}

if ((Test-Path $KeyFile) -and -not $Force) {
    Write-Host "A signing key already exists at $KeyFile." -ForegroundColor Yellow
    Write-Host 'Nothing was changed. (The public key is written into pvp_common.ps1 again, in case that file was replaced.)'
    Write-PublicKey (Unprotect $KeyFile)
    exit 0
}

Write-Host 'Making a new RSA-3072 key (a few seconds)...'
$rsa = New-Object System.Security.Cryptography.RSACryptoServiceProvider 3072
$rsa.PersistKeyInCsp = $false
$private = $rsa.ToXmlString($true)
New-Item -ItemType Directory -Path $KeyDir -Force | Out-Null
[IO.File]::WriteAllBytes($KeyFile, (Protect $private))
Write-Host "Private key: $KeyFile (encrypted for this Windows account; never share or commit it)" -ForegroundColor Green
Write-PublicKey $private
Write-Host ''
Write-Host 'Next: commit and push pvp/release/pvp_common.ps1, then run pvp_publish_stable.ps1 to publish the first stable release.' -ForegroundColor Cyan
