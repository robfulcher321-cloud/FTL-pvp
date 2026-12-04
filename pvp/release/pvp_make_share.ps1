# FTL PvP - a folder to give to friends: FTL with Multiverse and the PvP mod, ready to run (Robert, 2026-12-04:
# "everything they need in one folder ... USB or Dropbox it to them"). Run it AFTER "2 - Sign and publish stable
# release": the folder gets exactly the build that was published (pvp\release\out), so the in-game updater finds
# nothing to offer them.
#
# Makes, on your Desktop:
#   FTL PvP\        the game folder (about 1 GB): FTLGame.exe, ftl.dat (Multiverse is built into it), the mod
#                   (Hyperspace.dll + xinput1_4.dll which loads it), FTL's own DLLs, a clean pvp_config.txt and a
#                   read-me
#   FTL PvP.zip     the same folder in one file, for Dropbox / Google Drive
# Nothing of yours goes in: no logs, no test files, no release tools, no signing key, no saves (FTL keeps saves
# and settings in Documents).

$ErrorActionPreference = 'Stop'
$FtlDir = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$Out = Join-Path $PSScriptRoot 'out'
$Desk = [Environment]::GetFolderPath('Desktop')
$Dest = Join-Path $Desk 'FTL PvP'
$Zip = Join-Path $Desk 'FTL PvP.zip'

function Say($t, $c = 'Gray') { Write-Host $t -ForegroundColor $c }
function Fail($t) { Say ''; Say "STOPPED: $t" 'Red'; Say ''; exit 1 }

Say ''
Say 'FTL PvP - making the folder to give to friends' 'Cyan'
Say "  from: $FtlDir"
Say "  to:   $Dest  (and $Zip)"
Say ''

# ---- the published build
$manifestPath = Join-Path $Out 'manifest.json'
$dllPath = Join-Path $Out 'Hyperspace.dll'
if (!(Test-Path $manifestPath) -or !(Test-Path $dllPath)) { Fail 'nothing published yet (pvp\release\out has no manifest / DLL). Run "2 - Sign and publish stable release" first.' }
$m = Get-Content $manifestPath -Raw | ConvertFrom-Json
$want = $m.files.'Hyperspace.dll'.sha256.ToLower()
$have = (Get-FileHash $dllPath -Algorithm SHA256).Hash.ToLower()
if ($have -ne $want) { Fail 'pvp\release\out\Hyperspace.dll is not the one the published manifest names. Publish again.' }
Say "Published build $($m.build) (serial $($m.serial), $($m.published))" 'Green'
$installed = (Get-FileHash (Join-Path $FtlDir 'Hyperspace.dll') -Algorithm SHA256).Hash.ToLower()
if ($installed -ne $want) { Say '  (note: the Hyperspace.dll in your own FTL folder is a different build - the folder gets the published one)' 'Yellow' }

# ---- the game files: each one checked against the published manifest where it lists it
$files = @('FTLGame.exe', 'ftl.dat', 'xinput1_4.dll', 'bass.dll', 'bassmix.dll', 'steam_api.dll', 'steam_wrapper.dll')
foreach ($f in $files) { if (!(Test-Path (Join-Path $FtlDir $f))) { Fail "your FTL folder has no $f" } }
foreach ($f in @('FTLGame.exe', 'xinput1_4.dll', 'ftl.dat')) {
    $entry = $m.files.$f
    if (!$entry) { continue }
    $p = Join-Path $FtlDir $f
    if ((Get-Item $p).Length -ne [int64]$entry.size) { Fail "$f is not the one the release was made with (size differs) - run the FTL PvP installer again on this PC first" }
    if ($f -ne 'ftl.dat') {
        if ((Get-FileHash $p -Algorithm SHA256).Hash.ToLower() -ne $entry.sha256.ToLower()) { Fail "$f is not the one the release was made with" }
    }
}
Say 'Checking ftl.dat (1 GB, takes a few seconds)...'
if ((Get-FileHash (Join-Path $FtlDir 'ftl.dat') -Algorithm SHA256).Hash.ToLower() -ne $m.files.'ftl.dat'.sha256.ToLower()) {
    Fail 'ftl.dat (the game data with Multiverse) is not the one the release was made with - run the FTL PvP installer again on this PC first'
}
Say '  ftl.dat matches the release' 'Green'

# ---- the folder
if (Test-Path $Dest) { Say "Replacing the old $Dest"; Remove-Item $Dest -Recurse -Force }
New-Item -ItemType Directory -Path $Dest | Out-Null
foreach ($f in $files) {
    Say "  copying $f"
    Copy-Item (Join-Path $FtlDir $f) (Join-Path $Dest $f)
}
Copy-Item $dllPath (Join-Path $Dest 'Hyperspace.dll')
Set-Content -Path (Join-Path $Dest 'pvp_build.txt') -Value $m.build -Encoding ASCII
Set-Content -Path (Join-Path $Dest 'pvp_stable_serial.txt') -Value $m.serial -Encoding ASCII
# A clean config: the example with every setting explained (the organised game - HOST GAME / JOIN GAME - and the
# usual port). Nothing of yours.
$example = Join-Path $FtlDir 'pvp\pvp_config.example.txt'
if (Test-Path $example) { Copy-Item $example (Join-Path $Dest 'pvp_config.txt') }
else { Set-Content -Path (Join-Path $Dest 'pvp_config.txt') -Value "mode=lobby`r`nport=27015" -Encoding ASCII }
$readme = @"
FTL PvP  (build $($m.build))
=====================================

This folder is FTL: Faster Than Light with Multiverse and the FTL PvP mod, ready to play.
You need to own FTL (Steam / GOG) - this is a copy of a friend's install.

1. Put this folder anywhere (e.g. your Desktop). It doesn't touch your own FTL install or your saves.
2. Start FTLGame.exe.
3. Pick PvP when it asks "PvP or Solo?".
4. One player clicks HOST GAME, the others JOIN GAME.
   Everyone: Windows may ask about the firewall the first time - click Allow (fights are hosted by players too).
   Same house / same Wi-Fi: the game shows up in the JOIN GAME list by itself.
   Different houses: the easiest is a virtual LAN everyone joins (Radmin VPN, ZeroTier or Tailscale) -
   then it works as if you were in one house. (pvp_config.txt explains the other ways.)

Updates: when there is a new build, FTL asks when you pick PvP, downloads it, checks it and restarts by itself.
Everybody in a game needs the same build.
"@
Set-Content -Path (Join-Path $Dest 'READ ME - how to play.txt') -Value $readme -Encoding UTF8

$size = (Get-ChildItem $Dest -Recurse | Measure-Object -Property Length -Sum).Sum
Say ''
Say ("Folder done: {0:N2} GB" -f ($size / 1GB)) 'Green'

# ---- one file for uploading (Windows' own tar makes zips)
if (Test-Path $Zip) { Remove-Item $Zip -Force }
Say 'Zipping it (a minute or so)...'
$tar = Join-Path $env:SystemRoot 'System32\tar.exe'
if (Test-Path $tar) {
    Push-Location $Desk
    try { & $tar -a -c -f 'FTL PvP.zip' 'FTL PvP' } finally { Pop-Location }
} else {
    Compress-Archive -Path $Dest -DestinationPath $Zip
}
if (Test-Path $Zip) { Say ("Zip done: {0:N2} GB  ->  $Zip" -f ((Get-Item $Zip).Length / 1GB)) 'Green' }
else { Say 'The zip could not be made - give them the folder itself.' 'Yellow' }
Say ''
Say 'Give your friends the zip (Dropbox / Drive) or the folder (USB).' 'Cyan'
Say ''
