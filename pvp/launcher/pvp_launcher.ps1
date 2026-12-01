# FTL PvP launcher
# Put this file (and the .bat files next to it) in your FTL folder, next to
# FTLGame.exe. Each launch it:
#   1. checks GitHub for a newer PvP build and installs it (keeps a backup),
#   2. makes sure pvp_config.txt exists,
#   3. starts FTL through Steam (and a second copy with -TwoCopies).
# If GitHub can't be reached, it just starts FTL with the build you have.

param([switch]$TwoCopies)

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

function Fail($text) {
    Say $text Red
    Read-Host 'Press Enter to close'
    exit 1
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
        Get-Release
        Download 'version.txt' (Join-Path $tmp 'version.txt')
        $remote = (Get-Content (Join-Path $tmp 'version.txt') -Raw).Trim()
        $local = ''
        if (Test-Path 'pvp_build.txt') { $local = (Get-Content 'pvp_build.txt' -Raw).Trim() }

        if ($remote -and $remote -ne $local) {
            Say "New PvP build $remote available (you have: $(if ($local) { $local } else { 'unknown' })). Downloading..." White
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

            if ($Release -and $Release.body) { Say "What's new:" Cyan; Say $Release.body }
        }
        else {
            Say "PvP build $local is up to date." Green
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
    "mode=auto`r`nip=127.0.0.1`r`nport=27015`r`n" | Set-Content 'pvp_config.txt' -Encoding ASCII -NoNewline
    Say 'Created pvp_config.txt (mode=auto, same PC).' White
}

# ---------------------------------------------------------------- launch
Say 'Starting FTL through Steam...' White
Start-Process "steam://rungameid/$SteamId"

if ($TwoCopies) {
    Say 'Starting a second copy for testing in 10 seconds...' White
    Start-Sleep -Seconds 10
    Start-Process -FilePath (Join-Path $Dir 'FTLGame.exe') -WorkingDirectory $Dir
    Say 'Reminder: don''t press Continue in either copy (they share save files). Click Skip on the crash popup.' Yellow
}

Start-Sleep -Seconds 4
