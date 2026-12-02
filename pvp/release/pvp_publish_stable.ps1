# FTL PvP - sign and publish a stable release. Run on YOUR PC (the one with the
# signing key from pvp_keygen.ps1), from a copy of the repo, after you have
# played the build you are about to publish.
#
#   powershell -ExecutionPolicy Bypass -File pvp\release\pvp_publish_stable.ps1
#   ... -FtlDir "D:\Steam\steamapps\common\FTL Faster Than Light"   (if it isn't found)
#   ... -DryRun     (build and sign everything into pvp\release\out, upload nothing)
#
# What it does:
#   1. takes the PvP build that is installed in your FTL folder right now
#      (Hyperspace.dll + pvp_build.txt) - the one you tested;
#   2. records what a correct install looks like FROM YOUR OWN GAME FILES:
#      sha256 of FTLGame.exe (1.6.9), xinput1_4.dll, ftl.dat (Multiverse +
#      addons, as patched on your PC) and of every mod zip in the order in
#      pvp_mods.txt;
#   3. writes manifest.json, signs it with your private key (manifest.sig);
#   4. packs the installer for friends (FTL-PvP-Installer.zip);
#   5. replaces the GitHub release "pvp-stable" with these files.
# Needs the GitHub CLI once:  winget install GitHub.cli   then   gh auth login

param([string]$FtlDir = '', [switch]$DryRun, [string]$Notes = '')

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
Add-Type -AssemblyName System.Security
$Here = Split-Path -Parent $MyInvocation.MyCommand.Path
. (Join-Path $Here 'pvp_common.ps1')
$PvpDir = Split-Path -Parent $Here

function Say($t, $c = 'Gray') { Write-Host $t -ForegroundColor $c }

if (-not $PvpStablePublicKey) { throw 'pvp_common.ps1 has no public key yet: run pvp_keygen.ps1 first.' }
$KeyFile = Join-Path (Join-Path ([Environment]::GetFolderPath('MyDocuments')) 'FTL-PvP-signing') 'private_key.dat'
if (-not (Test-Path $KeyFile)) { throw "No private key at $KeyFile (it only exists on the PC where pvp_keygen.ps1 was run)." }
$privateXml = [Text.Encoding]::UTF8.GetString([Security.Cryptography.ProtectedData]::Unprotect([IO.File]::ReadAllBytes($KeyFile), $null, 'CurrentUser'))
$rsa = New-Object System.Security.Cryptography.RSACryptoServiceProvider
$rsa.PersistKeyInCsp = $false
$rsa.FromXmlString($privateXml)
if ($rsa.ToXmlString($false) -ne $PvpStablePublicKey) { throw 'The private key on this PC does not belong to the public key in pvp_common.ps1.' }

# ---- the FTL folder
if (-not $FtlDir) {
    foreach ($guess in @('D:\Steam\steamapps\common\FTL Faster Than Light', "${env:ProgramFiles(x86)}\Steam\steamapps\common\FTL Faster Than Light")) {
        if (Test-Path (Join-Path $guess 'FTLGame.exe')) { $FtlDir = $guess; break }
    }
}
if (-not $FtlDir -or -not (Test-Path (Join-Path $FtlDir 'FTLGame.exe'))) { throw 'FTL folder not found: pass -FtlDir "<folder with FTLGame.exe>".' }
Say "FTL folder: $FtlDir" Cyan
if (Get-Process -Name 'FTLGame' -ErrorAction SilentlyContinue) { throw 'Close FTL first (its files are being read).' }

$build = ''
if (Test-Path (Join-Path $FtlDir 'pvp_build.txt')) { $build = (Get-Content (Join-Path $FtlDir 'pvp_build.txt') -Raw).Trim() }
if (-not $build) { throw 'pvp_build.txt is missing in the FTL folder: start the game once through the launcher.' }

# ---- mods, in patch order. pvp_mods.txt (in the FTL folder), one per line:
#        file name in mods\ | where a player can download it (direct link, optional)
#      Made from your mods folder the first time; edit it to add an addon
#      (e.g. GenGibs) or a download link, then publish again.
$modsFile = Join-Path $FtlDir 'pvp_mods.txt'
if (-not (Test-Path $modsFile)) {
    $found = Get-ChildItem (Join-Path $FtlDir 'mods') -File | Where-Object { ($_.Extension -in @('.zip', '.ftl')) -and ($_.Name -notmatch 'Read Me') } |
        Sort-Object @{ Expression = { if ($_.Name -match 'Assets') { 0 } elseif ($_.Name -match 'Data') { 1 } else { 2 } } }, Name
    $lines = @('# FTL PvP stable release: the mods that make up ftl.dat, in patch order.',
               '# file name in mods\ | direct download link for players (optional; without one the installer asks them to fetch the file themselves)')
    foreach ($f in $found) { $lines += ($f.Name + ' | ') }
    Set-Content -Path $modsFile -Value $lines -Encoding UTF8
    Say "Created $modsFile from your mods folder. Check the order (it must be the order you patched in), add download links if you have them, then run this script again." Yellow
    exit 0
}
$mods = @()
foreach ($line in (Get-Content $modsFile)) {
    $l = $line.Trim()
    if (-not $l -or $l.StartsWith('#')) { continue }
    $parts = $l.Split('|')
    $name = $parts[0].Trim()
    $url = ''
    if ($parts.Count -gt 1) { $url = $parts[1].Trim() }
    $path = Join-Path (Join-Path $FtlDir 'mods') $name
    if (-not (Test-Path -LiteralPath $path)) { throw "pvp_mods.txt names '$name' but it isn't in $FtlDir\mods" }
    Say "  hashing $name ..."
    $mods += [ordered]@{ name = $name; size = (Get-Item -LiteralPath $path).Length; sha256 = (Get-PvpSha256 $path); url = $url }
}

Say 'Hashing game files (ftl.dat is about 1 GB, this takes a moment)...'
$files = [ordered]@{}
foreach ($n in @('Hyperspace.dll', 'FTLGame.exe', 'xinput1_4.dll', 'ftl.dat')) {
    $p = Join-Path $FtlDir $n
    if (-not (Test-Path $p)) { throw "$n is missing in the FTL folder" }
    $files[$n] = [ordered]@{ size = (Get-Item $p).Length; sha256 = (Get-PvpSha256 $p) }
}

$vanillaPath = Join-Path $FtlDir 'ftl.dat.vanilla'
if (Test-Path $vanillaPath) { $files['ftl.dat.vanilla'] = [ordered]@{ size = (Get-Item $vanillaPath).Length; sha256 = (Get-PvpSha256 $vanillaPath) } }

$serial = [int64]([DateTime]::UtcNow - [DateTime]'2026-01-01').TotalMinutes
$manifest = [ordered]@{
    format             = 1
    serial             = $serial                 # only ever goes up: a launcher refuses an older manifest
    published          = [DateTime]::UtcNow.ToString('s') + 'Z'
    build              = $build
    hyperspace_release = 'v1.23.2'               # the official Hyperspace release this fork is built on (its loader, xinput1_4.dll, is used)
    files              = $files
    mods               = $mods
}
$Out = Join-Path $Here 'out'
if (Test-Path $Out) { Remove-Item $Out -Recurse -Force }
New-Item -ItemType Directory -Path $Out | Out-Null
$json = $manifest | ConvertTo-Json -Depth 6
$bytes = (New-Object Text.UTF8Encoding $false).GetBytes($json)
[IO.File]::WriteAllBytes((Join-Path $Out 'manifest.json'), $bytes)
$sig = [Convert]::ToBase64String($rsa.SignData($bytes, 'SHA256'))
[IO.File]::WriteAllText((Join-Path $Out 'manifest.sig'), $sig)
if (-not (Test-PvpSignature ([IO.File]::ReadAllBytes((Join-Path $Out 'manifest.json'))) $sig $PvpStablePublicKey)) { throw 'the signature just made does not verify - nothing published' }
Copy-Item (Join-Path $FtlDir 'Hyperspace.dll') (Join-Path $Out 'Hyperspace.dll')
Say "Signed manifest for build $build (serial $serial)." Green

# ---- the installer zip friends download
$pack = Join-Path $Out 'FTL-PvP-Installer'
New-Item -ItemType Directory -Path $pack | Out-Null
Copy-Item (Join-Path $PvpDir 'installer\Install FTL PvP.bat') $pack
Copy-Item (Join-Path $PvpDir 'installer\pvp_install.ps1') $pack
# (what the unmodded Steam game data consists of, for a GOG / other-store copy to be compared with; names and checksums only)
$steamList = Join-Path $PvpDir 'installer\pvp_steam_vanilla_data.txt'
if (Test-Path $steamList) { Copy-Item $steamList $pack }
Copy-Item (Join-Path $Here 'pvp_common.ps1') $pack
Copy-Item (Join-Path $PvpDir 'launcher\FTL PvP.bat') $pack
Copy-Item (Join-Path $PvpDir 'launcher\pvp_launcher.ps1') $pack
# The test interface must never be on in a config that goes to players: refuse to pack one that has it.
if (Select-String -Path (Join-Path $PvpDir 'pvp_config.example.txt') -Pattern '^\s*test_api' -Quiet) { throw 'refusing to publish: pvp_config.example.txt turns the test interface on (test_api)' }
Copy-Item (Join-Path $PvpDir 'pvp_config.example.txt') $pack
$zip = Join-Path $Out 'FTL-PvP-Installer.zip'
Compress-Archive -Path (Join-Path $pack '*') -DestinationPath $zip -Force
Remove-Item $pack -Recurse -Force

if ($DryRun) { Say "Dry run: everything is in $Out, nothing was uploaded." Yellow; exit 0 }

if (-not (Get-Command gh -ErrorAction SilentlyContinue)) { throw 'The GitHub CLI (gh) is not installed: winget install GitHub.cli, then gh auth login.' }
if (-not $Notes) { $Notes = "FTL PvP stable, build $build. Download FTL-PvP-Installer.zip, unzip it anywhere and run 'Install FTL PvP.bat'." }
Say 'Publishing to the pvp-stable release...'
$ErrorActionPreference = 'Continue'
& gh release delete pvp-stable -R $PvpRepo --cleanup-tag -y 2>$null | Out-Null
$ErrorActionPreference = 'Stop'
& gh release create pvp-stable (Join-Path $Out 'manifest.json') (Join-Path $Out 'manifest.sig') (Join-Path $Out 'Hyperspace.dll') $zip `
    -R $PvpRepo --target pvp --title "FTL PvP stable ($build)" --notes $Notes
if ($LASTEXITCODE -ne 0) { throw 'gh could not create the release (are you logged in? gh auth status)' }
Say "Published. Friends: https://github.com/$PvpRepo/releases/tag/pvp-stable" Green
