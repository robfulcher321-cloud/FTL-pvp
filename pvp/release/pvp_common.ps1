# FTL PvP - shared by the launcher, the installer and the release scripts.
# (Dot-sourced: . "$PSScriptRoot\pvp_common.ps1")
#
# The stable channel: a GitHub release "pvp-stable" holding
#   manifest.json   what a correct install consists of (hashes of every file)
#   manifest.sig    signature of manifest.json's exact bytes (RSA-3072, SHA-256)
#   Hyperspace.dll  the PvP build the manifest names
# The private key never leaves Robert's PC. The public key below is all a
# player's PC needs to check that a manifest really came from him: someone who
# took over the GitHub account or the download path can't sign one.

$PvpRepo = 'robfulcher321-cloud/FTL-pvp'

# Written by pvp_keygen.ps1 (the one line it changes). Empty = no stable
# channel yet: the launcher then follows the unsigned "pvp-latest" builds.
$PvpStablePublicKey = '<RSAKeyValue><Modulus>v5CnsxeFf4JLhIcHab6Tk4M8sMVEgucdV/+A4EB/khQMACmXZ792S1Nza11U7KrvL5wf0Llbu3D53XecGzWQOd22imUUfSoCd9vS9Pdh/Yi2TyyVZHNtxzespp413DfJ64V2UKRrQHdS/1mnK3H/UIzS6mudbj+QkFNv0pgw06JMWlHWHmLg9Adtv6q5+n5WQKLKawOFG5rCFujt68MnSWTLndtJf3mnTQ1dUVsa351EesAFFqTQUyO5kYHNFB95d6+HgIAb05ibv/blZJapKP2alGb4sNV8TxQH7/yxyC3Qpi/bKq6O9MJpce264ipi7eS+TbGSzXabImE5V2/gtMr3HTP8A2U1ejv+NtfZQKMJ5zt8IXbkRDztek9UOqGr955oS7lvxGcLsgalT86uNZ9ZuKXgRoL/VLepw1PcrBeTw8oQlJTFhVT63WBcpdAsHgzD+s1AK8GNPRWFZgL1op7SVt7V9wLpZoAKAoWMKmiwBZ1ZY30+RY6SoowySmuV</Modulus><Exponent>AQAB</Exponent></RSAKeyValue>'

function Get-PvpSha256([string]$Path) {
    return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLower()
}

function Test-PvpSignature([byte[]]$Bytes, [string]$SignatureBase64, [string]$PublicKeyXml) {
    if (-not $PublicKeyXml) { return $false }
    try {
        $rsa = New-Object System.Security.Cryptography.RSACryptoServiceProvider
        $rsa.PersistKeyInCsp = $false
        $rsa.FromXmlString($PublicKeyXml)
        $sig = [Convert]::FromBase64String($SignatureBase64.Trim())
        return $rsa.VerifyData($Bytes, 'SHA256', $sig)
    } catch {
        return $false
    }
}

# Release info through the GitHub API (downloading by asset id avoids the
# download cache that kept serving the previous build for minutes).
function Get-PvpRelease([string]$Tag) {
    $t = [DateTime]::UtcNow.Ticks
    return Invoke-RestMethod "https://api.github.com/repos/$PvpRepo/releases/tags/${Tag}?t=$t" `
        -Headers @{ 'Cache-Control' = 'no-cache'; 'User-Agent' = 'ftl-pvp' } -TimeoutSec 20
}

function Save-PvpAsset($Release, [string]$Tag, [string]$Name, [string]$Dest) {
    $asset = $null
    if ($Release) { $asset = $Release.assets | Where-Object { $_.name -eq $Name } | Select-Object -First 1 }
    if ($asset) {
        Invoke-WebRequest -Uri $asset.url -Headers @{ Accept = 'application/octet-stream'; 'User-Agent' = 'ftl-pvp' } `
            -OutFile $Dest -UseBasicParsing -TimeoutSec 600
    } else {
        Invoke-WebRequest -Uri "https://github.com/$PvpRepo/releases/download/$Tag/$Name" -OutFile $Dest -UseBasicParsing -TimeoutSec 600
    }
}

# Downloads manifest.json + manifest.sig of the stable release into $TempDir,
# checks the signature, and returns the manifest object (or throws).
function Get-PvpStableManifest([string]$TempDir) {
    if (-not $PvpStablePublicKey) { throw 'this copy has no stable-channel key built in' }
    $rel = Get-PvpRelease 'pvp-stable'
    $mPath = Join-Path $TempDir 'manifest.json'
    $sPath = Join-Path $TempDir 'manifest.sig'
    Save-PvpAsset $rel 'pvp-stable' 'manifest.json' $mPath
    Save-PvpAsset $rel 'pvp-stable' 'manifest.sig' $sPath
    $bytes = [IO.File]::ReadAllBytes($mPath)
    $sig = [IO.File]::ReadAllText($sPath)
    if (-not (Test-PvpSignature $bytes $sig $PvpStablePublicKey)) {
        throw 'THE STABLE RELEASE IS NOT SIGNED WITH THE KEY THIS COPY TRUSTS - nothing from it was installed'
    }
    $manifest = [Text.Encoding]::UTF8.GetString($bytes) | ConvertFrom-Json
    Add-Member -InputObject $manifest -NotePropertyName '_release' -NotePropertyValue $rel -Force
    return $manifest
}
