# FTL PvP launcher
# Put this file (and the .bat files next to it) in your FTL folder, next to
# FTLGame.exe. Each launch it:
#   1. checks GitHub for a newer PvP build and, if you say yes, installs it
#      (keeps a backup),
#   2. makes sure pvp_config.txt exists,
#   3. starts FTL through Steam (and a second copy with -TwoCopies).
# If GitHub can't be reached, it just starts FTL with the build you have.

param([switch]$TwoCopies, [string]$Channel = '', [switch]$TestApi)

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'   # much faster downloads in Windows PowerShell 5
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12

$Repo     = 'robfulcher321-cloud/FTL-pvp'
$Base     = "https://github.com/$Repo/releases/download/pvp-latest"
$SteamId  = '212680'
$Dir      = Split-Path -Parent $MyInvocation.MyCommand.Path
Set-Location $Dir
# Keep a copy of what the launcher printed (the window closes on its own).
$LogPath = Join-Path $Dir 'pvp_launcher_log.txt'
try { Set-Content -Path $LogPath -Value ("FTL PvP launcher " + (Get-Date -Format s)) -Encoding ASCII } catch { }

function Say($text, $color = 'Gray') {
    Write-Host $text -ForegroundColor $color
    try { Add-Content -Path $LogPath -Value $text -Encoding ASCII } catch { }
}

# Asks before installing an update: a Yes / No window (or a Y / N question in
# this window if no window can be shown). Returns $true for yes.
function Ask-Update($title, $text) {
    Say $text White
    try {
        Add-Type -AssemblyName System.Windows.Forms
        $r = [System.Windows.Forms.MessageBox]::Show($text, $title,
            [System.Windows.Forms.MessageBoxButtons]::YesNo,
            [System.Windows.Forms.MessageBoxIcon]::Question)
        $yes = ($r -eq [System.Windows.Forms.DialogResult]::Yes)
    }
    catch {
        $a = Read-Host 'Download and install it now? (Y/N)'
        $yes = ($a -match '^\s*[yY]')
    }
    Say ('Answer: ' + $(if ($yes) { 'yes' } else { 'no' }))
    return $yes
}

function Skip-Update($have) {
    Say "Keeping the build you have ($have)." Yellow
    Say 'Both players need the SAME build to play together - if your friend updated, update too (next launch will ask again).' Yellow
}

function Fail($text) {
    Say $text Red
    Read-Host 'Press Enter to close'
    exit 1
}

# Two channels:
#   stable  the signed "pvp-stable" release (pvp/release: a manifest signed
#           with a key that only exists on the publisher's PC; this launcher
#           carries the public half in pvp_common.ps1 and installs nothing
#           the manifest doesn't name). For players.
#   latest  the rolling, unsigned "pvp-latest" build of every push. For testing.
# Chosen by -Channel, else pvp_channel.txt, else stable when a key is built in.
$Common = Join-Path $Dir 'pvp_common.ps1'
$PvpStablePublicKey = ''
if (Test-Path $Common) { . $Common }
if (-not $Channel -and (Test-Path 'pvp_channel.txt')) { $Channel = (Get-Content 'pvp_channel.txt' -Raw).Trim().ToLower() }
if ($Channel -ne 'stable' -and $Channel -ne 'latest') { $Channel = if ($PvpStablePublicKey) { 'stable' } else { 'latest' } }
if ($Channel -eq 'stable' -and -not $PvpStablePublicKey) {
    Say 'No stable-channel key in this launcher yet: following the latest test builds.' Yellow
    $Channel = 'latest'
}

# Release info from the GitHub API. Downloading through the API (by asset id)
# avoids the github.com/.../releases/download cache, which kept serving the
# previous build for several minutes after a new one was published.
$Release = $null
function Get-Release {
    try {
        # The ?t= makes every request unique so no cache can hand back the
        # release from before the last build.
        $t = [DateTime]::UtcNow.Ticks
        $script:Release = Invoke-RestMethod "https://api.github.com/repos/$Repo/releases/tags/pvp-latest?t=$t" `
            -Headers @{ 'Cache-Control' = 'no-cache' } -TimeoutSec 15
        Say "Latest build on GitHub: $($script:Release.name)"
    } catch {
        $script:Release = $null
        Say "Couldn't ask the GitHub API ($($_.Exception.Message)); using the direct download link." Yellow
    }
}

function Download($name, $dest) {
    $asset = $null
    if ($Release) { $asset = $Release.assets | Where-Object { $_.name -eq $name } | Select-Object -First 1 }
    if ($asset) {
        Invoke-WebRequest -Uri $asset.url -Headers @{ Accept = 'application/octet-stream' } `
            -OutFile $dest -UseBasicParsing -TimeoutSec 60
    }
    else {
        Invoke-WebRequest -Uri "$Base/$name" -OutFile $dest -UseBasicParsing -TimeoutSec 60
    }
}

Say '=== FTL PvP launcher ===' Cyan

if (-not (Test-Path (Join-Path $Dir 'FTLGame.exe'))) {
    Fail 'This launcher must be in your FTL folder (next to FTLGame.exe).'
}

# ---------------------------------------------------------------- update
if (Get-Process -Name 'FTLGame' -ErrorAction SilentlyContinue) {
    Say 'FTL is already running, so the build can''t be replaced right now. Close FTL to update.' Yellow
}
else {
    $tmp = Join-Path $env:TEMP ('ftlpvp_' + [guid]::NewGuid().ToString('N'))
    New-Item -ItemType Directory -Path $tmp | Out-Null
    try {
        if ($Channel -eq 'stable') {
            # Only what a correctly signed manifest names is ever installed.
            $M = Get-PvpStableManifest $tmp
            $lastSerial = 0
            if (Test-Path 'pvp_stable_serial.txt') { $lastSerial = [int64](Get-Content 'pvp_stable_serial.txt' -Raw).Trim() }
            if ([int64]$M.serial -lt $lastSerial) { throw 'the stable release on GitHub is OLDER than the one installed here - not installing it' }
            $want = $M.files.'Hyperspace.dll'.sha256.ToLower()
            $have = ''
            if (Test-Path 'Hyperspace.dll') { $have = (Get-FileHash 'Hyperspace.dll' -Algorithm SHA256).Hash.ToLower() }
            $haveBuild = if (Test-Path 'pvp_build.txt') { (Get-Content 'pvp_build.txt' -Raw).Trim() } else { 'unknown' }
            $skipped = $false
            if ($have -ne $want -and -not (Ask-Update 'FTL PvP update' ("A new FTL PvP update is available (build $($M.build); you have $haveBuild).`n`nDo you want to download it now?"))) {
                Skip-Update $haveBuild
                $skipped = $true
            }
            elseif ($have -ne $want) {
                Say "Stable PvP build $($M.build) (signature OK). Downloading..." White
                $dll = Join-Path $tmp 'Hyperspace.dll'
                Save-PvpAsset $M._release 'pvp-stable' 'Hyperspace.dll' $dll
                if ((Get-FileHash $dll -Algorithm SHA256).Hash.ToLower() -ne $want) { throw 'the downloaded build is not the one the signed manifest names' }
                if (Test-Path 'Hyperspace.dll') { Copy-Item 'Hyperspace.dll' 'Hyperspace.dll.previous' -Force }
                Copy-Item $dll 'Hyperspace.dll' -Force
                Say "Updated to stable PvP build $($M.build)." Green
            }
            else { Say "Stable PvP build $($M.build) is up to date (signature OK)." Green }
            if (-not $skipped) {
                Set-Content 'pvp_build.txt' $M.build -Encoding ASCII
                Set-Content 'pvp_stable_serial.txt' $M.serial -Encoding ASCII
            }
            # The game data must be the release's too (the game checks it again when two players connect).
            if ((Test-Path 'ftl.dat') -and $M.files.'ftl.dat' -and ((Get-Item 'ftl.dat').Length -ne [int64]$M.files.'ftl.dat'.size)) {
                Say 'Your game data (ftl.dat: Multiverse / addons) is not the one the stable release was made with. Run the FTL PvP installer again to match it.' Yellow
            }
        }
        else {
        Get-Release
        Download 'version.txt' (Join-Path $tmp 'version.txt')
        $remote = (Get-Content (Join-Path $tmp 'version.txt') -Raw).Trim()
        $local = ''
        if (Test-Path 'pvp_build.txt') { $local = (Get-Content 'pvp_build.txt' -Raw).Trim() }

        $localName = if ($local) { $local } else { 'unknown' }
        $notes = ''
        if ($Release -and $Release.body) { $notes = "`n`nWhat's new:`n" + ($Release.body -split "`n" | Where-Object { $_ -notmatch '^(Co-Authored-By|Claude-Session):' } | Select-Object -First 12 | Out-String).Trim() }
        if ($remote -and $remote -ne $local -and -not (Ask-Update 'FTL PvP update' ("A new FTL PvP update is available (build $remote; you have $localName).$notes`n`nDo you want to download it now?"))) {
            Skip-Update $localName
        }
        elseif ($remote -and $remote -ne $local) {
            Say "New PvP build $remote (you have: $localName). Downloading..." White
            $dll = Join-Path $tmp 'Hyperspace.dll'
            Download 'Hyperspace.dll' $dll
            Download 'Hyperspace.dll.sha256' (Join-Path $tmp 'Hyperspace.dll.sha256')

            # Catches broken/partial downloads. (It can't protect against a
            # hacked GitHub account - 2FA on the account is what does that.)
            $expected = (Get-Content (Join-Path $tmp 'Hyperspace.dll.sha256') -Raw).Trim().ToLower()
            $actual = (Get-FileHash $dll -Algorithm SHA256).Hash.ToLower()
            if ($expected -ne $actual) { throw "download check failed (sha256 mismatch)" }

            if (Test-Path 'Hyperspace.dll') { Copy-Item 'Hyperspace.dll' 'Hyperspace.dll.previous' -Force }
            Copy-Item $dll 'Hyperspace.dll' -Force
            Set-Content 'pvp_build.txt' $remote -Encoding ASCII
            Say "Updated to PvP build $remote." Green
        }
        else {
            Say "PvP build $local is up to date." Green
        }
        }
    }
    catch {
        Say "Couldn't check for updates ($($_.Exception.Message)). Starting with the build you have." Yellow
    }
    finally {
        Remove-Item $tmp -Recurse -Force -ErrorAction SilentlyContinue
    }
}

# ---------------------------------------------------------------- config
if (-not (Test-Path 'pvp_config.txt')) {
    "mode=lobby`r`nport=27015`r`n" | Set-Content 'pvp_config.txt' -Encoding ASCII -NoNewline
    Say 'Created pvp_config.txt (mode=lobby: HOST GAME / JOIN GAME in the main menu).' White
}

# The test interface (pvp/mcp: a local program drives the game) is for the
# developer's two-copies test launch only. That launch (-TwoCopies -TestApi)
# adds its two lines to pvp_config.txt; every other launch removes them, so a
# normal game never runs with it on.
try {
    $cfgLines = @(Get-Content 'pvp_config.txt')
    $kept = @($cfgLines | Where-Object { $_ -notmatch '^\s*test_api(_port)?\s*=' })
    if ($TwoCopies -and $TestApi) { $kept += 'test_api=1'; $kept += 'test_api_port=27100' }
    if (($kept -join '|') -ne ($cfgLines -join '|')) {
        Set-Content 'pvp_config.txt' $kept -Encoding ASCII
        if ($TwoCopies -and $TestApi) { Say 'Test interface ON for this test launch (pvp_config.txt: test_api=1, ports 27100 / 27101).' Yellow }
        else { Say 'Removed the test interface lines (test_api) from pvp_config.txt: they are for the two-copies test launch only.' Yellow }
    }
} catch {
    Say "Couldn't check pvp_config.txt for the test interface lines ($($_.Exception.Message))." Yellow
}

# ---------------------------------------------------------------- launch
if (Test-Path (Join-Path $Dir 'steam_api.dll')) {
    Say 'Starting FTL through Steam...' White
    Start-Process "steam://rungameid/$SteamId"
}
else {
    # GOG / DRM-free copy: no Steam, so start the game itself.
    Say 'Starting FTL...' White
    Start-Process -FilePath (Join-Path $Dir 'FTLGame.exe') -WorkingDirectory $Dir
}

if ($TwoCopies) {
    Say 'Starting a second copy for testing in 10 seconds...' White
    Start-Sleep -Seconds 10
    Start-Process -FilePath (Join-Path $Dir 'FTLGame.exe') -WorkingDirectory $Dir
    Say 'Reminder: don''t press Continue in either copy (they share save files). Click Skip on the crash popup.' Yellow
}

Start-Sleep -Seconds 4
