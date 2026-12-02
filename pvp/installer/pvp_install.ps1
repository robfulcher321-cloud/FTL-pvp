# FTL PvP - installer for players. Unzip FTL-PvP-Installer.zip anywhere and
# run "Install FTL PvP.bat". You need FTL: Faster Than Light (Steam, GOG or
# another store's Windows copy).
#
# It brings your FTL folder to exactly the files of the signed stable release,
# step by step, and skips every step whose result is already right (so it is
# safe to run again, and an install made with the official Multiverse
# installer passes straight through):
#   1. finds your FTL folder;
#   2. fetches the stable release's signed list of files and checks its signature;
#   3. FTL 1.6.9: applies the official downgrade patch (FTL-Hyperspace/FTL-Version-Rollback);
#   4. Hyperspace loader (xinput1_4.dll) from the official Hyperspace release;
#   5. Multiverse and addons: downloads the mod zips named in the signed list
#      (official sources), checks each against its hash, and patches ftl.dat
#      with ftlman (the mod manager the official Multiverse installer uses);
#   6. the PvP build of Hyperspace.dll, the launcher and pvp_config.txt.
# Every downloaded file is checked against the signed list before it is used.
# Your original files are kept: FTLGame_orig.exe, ftl.dat.vanilla.

param([string]$FtlDir = '')

$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
[Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
$Here = Split-Path -Parent $MyInvocation.MyCommand.Path
. (Join-Path $Here 'pvp_common.ps1')

function Say($t, $c = 'Gray') { Write-Host $t -ForegroundColor $c }
function Stop-Install($t) { Say '' ; Say $t Red; Read-Host 'Press Enter to close'; exit 1 }
# Runs a program and returns its exit code. With $ErrorActionPreference = 'Stop',
# Windows PowerShell 5.1 turns anything a program writes to stderr into a fatal
# error when the output is redirected - so it is switched off around the call.
function Invoke-Native([string]$exe, [string[]]$argv, [switch]$Quiet) {
    $old = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try {
        if ($Quiet) { & $exe @argv 2>&1 | Out-Null }
        else { & $exe @argv 2>&1 | ForEach-Object { Write-Host "$_" } }
        return $LASTEXITCODE
    }
    finally { $ErrorActionPreference = $old }
}

function Get-Web($url, $dest) {
    Invoke-WebRequest -Uri $url -OutFile $dest -UseBasicParsing -TimeoutSec 3600 -Headers @{ 'User-Agent' = 'ftl-pvp-installer' }
}
function Get-GitHubJson($path) {
    return Invoke-RestMethod "https://api.github.com/$path" -Headers @{ 'User-Agent' = 'ftl-pvp-installer' } -TimeoutSec 30
}
function Test-Hash($path, $want) { return (Test-Path -LiteralPath $path) -and ((Get-PvpSha256 $path) -eq $want.ToLower()) }

# What is inside an ftl.dat. FTL's game data is a "PKG" archive:
#   "PKG" + line feed, U16 header size, U16 entry size, U32 entries, U32 size of the path region (big-endian),
#   per entry: U32 path hash, U8 flags (bit 0: deflated), U24 offset of its path, U32 data offset, U32 stored size, U32 unpacked size,
#   then the paths (zero-terminated), then the data.
# Returns $null when the file is not such an archive, else an object with
#   Entries (path / offset / stored / deflated), Hyperspace (it holds data/hyperspace.xml),
#   ModAppendix (it holds mod-appendix/...: a mod manager has patched mods in).
# Only the index is read (well under a megabyte), not the game data.
function Get-FtlDatInfo([string]$path) {
    $fs = [IO.File]::OpenRead($path)
    try {
        $head = New-Object byte[] 16
        if ($fs.Read($head, 0, 16) -ne 16) { return $null }
        if ($head[0] -ne 0x50 -or $head[1] -ne 0x4B -or $head[2] -ne 0x47 -or $head[3] -ne 0x0A) { return $null }
        $headerSize = ([int]$head[4] * 256) + [int]$head[5]
        $entrySize = ([int]$head[6] * 256) + [int]$head[7]
        $count = ([int64]$head[8] * 16777216) + ([int64]$head[9] * 65536) + ([int64]$head[10] * 256) + [int64]$head[11]
        $pathBytes = ([int64]$head[12] * 16777216) + ([int64]$head[13] * 65536) + ([int64]$head[14] * 256) + [int64]$head[15]
        if ($headerSize -lt 16 -or $entrySize -lt 20 -or $count -gt 2000000 -or ($headerSize + $count * $entrySize + $pathBytes) -gt $fs.Length) { return $null }
        $index = New-Object byte[] ([int]($count * $entrySize))
        $names = New-Object byte[] ([int]$pathBytes)
        $fs.Position = $headerSize
        if ($index.Length -gt 0 -and $fs.Read($index, 0, $index.Length) -ne $index.Length) { return $null }
        if ($names.Length -gt 0 -and $fs.Read($names, 0, $names.Length) -ne $names.Length) { return $null }
        $latin = [Text.Encoding]::GetEncoding(28591)
        $entries = New-Object System.Collections.ArrayList
        $hs = $false; $ma = $false
        for ($i = 0; $i -lt $count; $i++) {
            $o = [int]($i * $entrySize)
            $pathOff = ([int]$index[$o + 5] * 65536) + ([int]$index[$o + 6] * 256) + [int]$index[$o + 7]
            if ($pathOff -ge $names.Length) { return $null }
            $end = [Array]::IndexOf($names, [byte]0, $pathOff)
            if ($end -lt 0) { $end = $names.Length }
            $name = $latin.GetString($names, $pathOff, $end - $pathOff).Replace([char]92, [char]47)
            $e = New-Object PSObject -Property @{
                Path     = $name
                Deflated = (([int]$index[$o + 4] -band 1) -ne 0)
                Offset   = ([int64]$index[$o + 8] * 16777216) + ([int64]$index[$o + 9] * 65536) + ([int64]$index[$o + 10] * 256) + [int64]$index[$o + 11]
                Stored   = ([int64]$index[$o + 12] * 16777216) + ([int64]$index[$o + 13] * 65536) + ([int64]$index[$o + 14] * 256) + [int64]$index[$o + 15]
            }
            [void]$entries.Add($e)
            $lower = $name.ToLowerInvariant()
            if ($lower -eq 'data/hyperspace.xml') { $hs = $true }
            if ($lower.StartsWith('mod-appendix/')) { $ma = $true }
        }
        return New-Object PSObject -Property @{ Entries = $entries; Hyperspace = $hs; ModAppendix = $ma }
    }
    finally { $fs.Close() }
}

# The files under data/ of an ftl.dat, as "path<tab>size<tab>sha1 of the content" (what
# pvp_steam_vanilla_data.txt lists for the Steam copy), in a hashtable by path.
function Get-FtlDatDataListing([string]$path, $info) {
    $list = @{}
    $sha = [Security.Cryptography.SHA1]::Create()
    $fs = [IO.File]::OpenRead($path)
    try {
        foreach ($e in $info.Entries) {
            if (-not $e.Path.StartsWith('data/')) { continue }
            $buf = New-Object byte[] ([int]$e.Stored)
            $fs.Position = $e.Offset
            if ($buf.Length -gt 0) { [void]$fs.Read($buf, 0, $buf.Length) }
            if ($e.Deflated -and $buf.Length -gt 2) {
                # stored with zlib: two header bytes, then a raw deflate stream
                try {
                    $src = New-Object IO.MemoryStream(, $buf)
                    $src.Position = 2
                    $z = New-Object IO.Compression.DeflateStream($src, [IO.Compression.CompressionMode]::Decompress)
                    $out = New-Object IO.MemoryStream
                    $z.CopyTo($out)
                    $buf = $out.ToArray()
                } catch { }
            }
            $list[$e.Path] = ('{0}' -f $buf.Length) + "`t" + (([BitConverter]::ToString($sha.ComputeHash($buf))) -replace '-', '').ToLower()
        }
    }
    finally { $fs.Close() }
    return $list
}

Say '=== FTL PvP installer ===' Cyan

# ---------------------------------------------------------------- 1. FTL folder
function Find-Ftl {
    $roots = @()
    foreach ($key in @('HKCU:\Software\Valve\Steam', 'HKLM:\SOFTWARE\WOW6432Node\Valve\Steam', 'HKLM:\SOFTWARE\Valve\Steam')) {
        try {
            $p = Get-ItemProperty -Path $key -ErrorAction Stop
            foreach ($n in @('SteamPath', 'InstallPath')) { if ($p.$n) { $roots += ($p.$n -replace '/', '\') } }
        } catch { }
    }
    $libs = @()
    foreach ($r in ($roots | Select-Object -Unique)) {
        $libs += $r
        $vdf = Join-Path $r 'steamapps\libraryfolders.vdf'
        if (Test-Path $vdf) {
            foreach ($m in [regex]::Matches((Get-Content $vdf -Raw), '"path"\s+"([^"]+)"')) { $libs += ($m.Groups[1].Value -replace '\\\\', '\') }
        }
    }
    foreach ($l in ($libs | Select-Object -Unique)) {
        $d = Join-Path $l 'steamapps\common\FTL Faster Than Light'
        if (Test-Path (Join-Path $d 'FTLGame.exe')) { return $d }
    }
    # GOG (Galaxy's and the offline installer's usual folders, and GOG's registry entries)
    $gog = @('C:\GOG Games\FTL Advanced Edition', 'D:\GOG Games\FTL Advanced Edition',
             "${env:ProgramFiles(x86)}\GOG Galaxy\Games\FTL Advanced Edition", "${env:ProgramFiles}\GOG Galaxy\Games\FTL Advanced Edition")
    foreach ($key in @('HKLM:\SOFTWARE\WOW6432Node\GOG.com\Games', 'HKLM:\SOFTWARE\GOG.com\Games')) {
        try { foreach ($g in (Get-ChildItem $key -ErrorAction Stop)) { $gp = (Get-ItemProperty $g.PSPath -ErrorAction SilentlyContinue).path; if ($gp) { $gog += $gp } } } catch { }
    }
    foreach ($d in $gog) { if ($d -and (Test-Path (Join-Path $d 'FTLGame.exe'))) { return $d } }
    return ''
}
if (-not $FtlDir) { $FtlDir = Find-Ftl }
while (-not $FtlDir -or -not (Test-Path (Join-Path $FtlDir 'FTLGame.exe'))) {
    Say "Couldn't find FTL. Steam: right-click FTL > Manage > Browse local files. GOG Galaxy: FTL > Manage installation > Show folder. Copy the folder's address." Yellow
    $FtlDir = (Read-Host 'Paste the FTL folder here').Trim('"', ' ')
}
Say "FTL folder: $FtlDir" Green
if (Get-Process -Name 'FTLGame' -ErrorAction SilentlyContinue) { Stop-Install 'FTL is running. Close it and run the installer again.' }

$Tmp = Join-Path $env:TEMP ('ftlpvp_install_' + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Path $Tmp | Out-Null
try {
    # ------------------------------------------------------------ 2. signed list
    Say 'Fetching the stable release...'
    try { $M = Get-PvpStableManifest $Tmp } catch { Stop-Install "Can't use the stable release: $($_.Exception.Message)" }
    Say "Stable release: build $($M.build), published $($M.published) - signature OK." Green

    # ------------------------------------------------------------ 3. FTL 1.6.9
    $exe = Join-Path $FtlDir 'FTLGame.exe'
    if (Test-Hash $exe $M.files.'FTLGame.exe'.sha256) { Say 'FTL 1.6.9: already right.' Green }
    else {
        Say 'Downgrading FTL to 1.6.9 (official FTL-Hyperspace rollback patches)...'
        $orig = Join-Path $FtlDir 'FTLGame_orig.exe'
        # An earlier downgrade attempt (or another Hyperspace install): start from the untouched game file.
        $source = $exe
        if (Test-Path $orig) { $source = $orig }
        $zip = Join-Path $Tmp 'rollback.zip'
        Get-Web 'https://github.com/FTL-Hyperspace/FTL-Version-Rollback/archive/refs/heads/main.zip' $zip
        Expand-Archive -Path $zip -DestinationPath (Join-Path $Tmp 'rollback') -Force
        $patchDir = (Get-ChildItem (Join-Path $Tmp 'rollback') -Recurse -Directory -Filter 'patch' | Select-Object -First 1).FullName
        $apply = Join-Path $patchDir 'bpsapply.exe'
        if (-not (Test-Path $apply)) { Stop-Install "The rollback download doesn't contain patch\bpsapply.exe (its layout changed). Downgrade with the official Hyperspace / Multiverse installer, then run this again." }
        $work = Join-Path $Tmp 'FTLGame.exe'
        $done = $false
        # Steam's patches first; each patch only applies to the exact file it was made for.
        $patches = @(Get-ChildItem $patchDir -Filter 'Steam-*.bps') + @(Get-ChildItem $patchDir -Filter '*.bps' | Where-Object { $_.Name -notlike 'Steam-*' })
        # A .bps patch checks the checksum of the file it starts from and of the
        # file it makes, so a patch that applies without an error has made the
        # official 1.6.9 for that store (Steam's is byte-identical to the
        # release's; GOG / Epic / Humble ones are their store's own 1.6.9,
        # which Hyperspace supports the same way).
        $applied = ''
        foreach ($p in $patches) {
            Copy-Item -LiteralPath $source -Destination $work -Force
            $rc = Invoke-Native $apply @($work, $p.FullName) -Quiet
            if ($rc -eq 0) { $applied = $p.Name; break }
        }
        if ($applied) {
            $done = $true
            Say "  applied $applied"
            if (-not (Test-Hash $work $M.files.'FTLGame.exe'.sha256)) { Say "  (this is the $(($applied -split '[-.]')[0]) edition's 1.6.9, not Steam's - fine for Hyperspace and PvP)" }
        }
        if (-not $done) { Stop-Install "None of the official patches turns your FTLGame.exe into 1.6.9 (supported: Steam 1.6.12-1.6.22, GOG 1.6.12-1.6.13b, Epic / EA / Origin / Humble / Microsoft 1.6.12). Steam: verify the game's files (Properties > Installed Files). GOG: in GOG Galaxy, Manage installation > Verify / Repair. Then run this again." }
        if (-not (Test-Path $orig)) { Copy-Item -LiteralPath $exe -Destination $orig }
        Copy-Item -LiteralPath $work -Destination $exe -Force
        Say 'FTL 1.6.9: done (your original is FTLGame_orig.exe).' Green
    }

    # ------------------------------------------------------------ 4. Hyperspace loader
    $loader = Join-Path $FtlDir 'xinput1_4.dll'
    if (Test-Hash $loader $M.files.'xinput1_4.dll'.sha256) { Say 'Hyperspace loader: already right.' Green }
    else {
        Say "Fetching the Hyperspace loader from the official Hyperspace release $($M.hyperspace_release)..."
        $rel = Get-GitHubJson "repos/FTL-Hyperspace/FTL-Hyperspace/releases/tags/$($M.hyperspace_release)"
        $found = $false
        foreach ($a in ($rel.assets | Where-Object { $_.name -like '*.zip' })) {
            $z = Join-Path $Tmp ('hs_' + $a.name)
            Get-Web $a.browser_download_url $z
            $dir = Join-Path $Tmp ('hs_' + [IO.Path]::GetFileNameWithoutExtension($a.name))
            Expand-Archive -Path $z -DestinationPath $dir -Force
            foreach ($cand in (Get-ChildItem $dir -Recurse -File -Filter 'xinput1_4.dll')) {
                if (Test-Hash $cand.FullName $M.files.'xinput1_4.dll'.sha256) { Copy-Item -LiteralPath $cand.FullName -Destination $loader -Force; $found = $true; break }
            }
            if ($found) { break }
        }
        if (-not $found) { Stop-Install "Couldn't find the matching xinput1_4.dll in Hyperspace $($M.hyperspace_release). Install Hyperspace with the official installer, then run this again." }
        Say 'Hyperspace loader: done.' Green
    }

    # ------------------------------------------------------------ 5. Multiverse + addons -> ftl.dat
    $dat = Join-Path $FtlDir 'ftl.dat'
    $datOk = ((Get-Item $dat).Length -eq [int64]$M.files.'ftl.dat'.size)
    if ($datOk) { Say 'Checking ftl.dat (about 1 GB)...'; $datOk = Test-Hash $dat $M.files.'ftl.dat'.sha256 }
    if ($datOk) { Say 'Multiverse + addons: already right.' Green }
    else {
        $modsDir = Join-Path $FtlDir 'mods'
        New-Item -ItemType Directory -Path $modsDir -Force | Out-Null
        $paths = @()
        foreach ($mod in $M.mods) {
            $p = Join-Path $modsDir $mod.name
            if (-not (Test-Hash $p $mod.sha256)) {
                if ($mod.url) {
                    Say "Downloading $($mod.name) ($([math]::Round($mod.size / 1MB)) MB)..."
                    try { Get-Web $mod.url $p } catch { Say "  download failed: $($_.Exception.Message)" Yellow }
                }
                if (-not (Test-Hash $p $mod.sha256)) {
                    Say '' ; Say "This file is needed and couldn't be fetched automatically:" Yellow
                    Say "    $($mod.name)   ($([math]::Round($mod.size / 1MB)) MB)" White
                    Say "Download it from its official page (Multiverse: the 'Manual install' links in the Multiverse thread on the Subset Games forum," Yellow
                    Say "or the FTL-Multiverse-Team GitHub mirror linked there) and put it, with exactly that name, into:" Yellow
                    Say "    $modsDir" White
                    Read-Host 'Press Enter when it is there'
                    if (-not (Test-Hash $p $mod.sha256)) { Stop-Install "$($mod.name) is missing or isn't the same file the stable release was made with (wrong version?)." }
                }
            }
            Say "  ok: $($mod.name)" Green
            $paths += $p
        }
        # ftl.dat must start from the unmodded game: keep / restore the vanilla copy.
        $vanilla = Join-Path $FtlDir 'ftl.dat.vanilla'
        $vanillaHash = ''
        if ($M.files.'ftl.dat.vanilla') { $vanillaHash = $M.files.'ftl.dat.vanilla'.sha256 }
        if (-not (Test-Path $vanilla)) {
            # Is this the unmodded game's ftl.dat? The Steam copy's is known by its hash.
            # Another store's (GOG, Epic ...) is its own file, so it is judged by what
            # is in it: FTL's own archive with no file a mod install leaves behind
            # (Hyperspace's data/hyperspace.xml, a mod manager's mod-appendix/).
            if (-not ($vanillaHash -and (Test-Hash $dat $vanillaHash))) {
                $how = "Get the unmodded file back and run this again. Steam: FTL > Properties > Installed Files > Verify integrity of game files. GOG Galaxy: FTL > Manage installation > Verify / Repair. Other stores, or GOG's offline installer: reinstall FTL."
                $info = $null
                try { $info = Get-FtlDatInfo $dat } catch { $info = $null }
                if (-not $info) { Stop-Install "Your ftl.dat can't be read as FTL's game data and there is no ftl.dat.vanilla to start from. $how" }
                if ($info.Hyperspace -or $info.ModAppendix) {
                    $what = @()
                    if ($info.Hyperspace) { $what += 'Hyperspace (data/hyperspace.xml)' }
                    if ($info.ModAppendix) { $what += "a mod manager's files (mod-appendix/)" }
                    Stop-Install "Your ftl.dat already has mods patched in - it contains $($what -join ' and ') - and there is no ftl.dat.vanilla (the unmodded game data) to start from. $how"
                }
                Say "Your ftl.dat is not the Steam copy's file, but it is FTL's own game data with no mod files in it ($($info.Entries.Count) files): taken as your store's unmodded game data." Yellow
                # Does it play the same as the Steam copy's? What decides that is every file under data/.
                $ref = Join-Path $Here 'pvp_steam_vanilla_data.txt'
                if (Test-Path $ref) {
                    try {
                        $steam = @{}
                        foreach ($line in (Get-Content -LiteralPath $ref)) {
                            if ($line.StartsWith('#') -or -not $line.Trim()) { continue }
                            $parts = $line.Split("`t")
                            if ($parts.Length -ge 3) { $steam[$parts[0]] = $parts[1] + "`t" + $parts[2] }
                        }
                        $mine = Get-FtlDatDataListing $dat $info
                        $diff = @()
                        foreach ($k in ($steam.Keys | Sort-Object)) {
                            if (-not $mine.ContainsKey($k)) { $diff += "only in the Steam copy`t$k" }
                            elseif ($mine[$k] -ne $steam[$k]) { $diff += "different`t$k`t(yours: $(($mine[$k] -split "`t")[0]) bytes, Steam: $(($steam[$k] -split "`t")[0]) bytes)" }
                        }
                        foreach ($k in ($mine.Keys | Sort-Object)) { if (-not $steam.ContainsKey($k)) { $diff += "only in your copy`t$k" } }
                        $report = Join-Path $FtlDir 'pvp_vanilla_data_diff.txt'
                        if ($diff.Count -eq 0) {
                            Say "  Its $($mine.Count) game-data files (data/) are the same as the Steam copy's, file for file: you can play against Steam players." Green
                            Set-Content -LiteralPath $report -Value "The data/ files of this copy's unmodded ftl.dat are identical to the Steam copy's ($($mine.Count) files)." -Encoding UTF8
                        } else {
                            Say "  $($diff.Count) of its game-data files (data/) are not the same as the Steam copy's:" Yellow
                            $diff | Select-Object -First 12 | ForEach-Object { Say "    $_" Yellow }
                            if ($diff.Count -gt 12) { Say "    ... ($($diff.Count - 12) more)" Yellow }
                            Say "  The whole list is in $report" Yellow
                            Say "  The game compares game data when two players connect. If it then says the installed mods differ, send that file to whoever runs your stable release: it says exactly what is different between the two stores' copies." Yellow
                            Set-Content -LiteralPath $report -Value (@("Unmodded ftl.dat of this copy against the Steam copy's (files under data/): $($diff.Count) difference(s)") + $diff) -Encoding UTF8
                        }
                    } catch { Say "  (couldn't compare its game-data files with the Steam copy's: $($_.Exception.Message))" Yellow }
                }
            }
            Say 'Keeping your unmodded ftl.dat as ftl.dat.vanilla ...'
            Copy-Item -LiteralPath $dat -Destination $vanilla
        } else {
            if ($vanillaHash -and -not (Test-Hash $vanilla $vanillaHash)) { Say 'Note: your ftl.dat.vanilla is not the same unmodded file the stable release started from.' Yellow }
            Copy-Item -LiteralPath $vanilla -Destination $dat -Force
        }
        $ftlman = Join-Path $FtlDir 'ftlman.exe'
        if (-not (Test-Path $ftlman)) {
            Say 'Fetching ftlman (the mod manager) from its official release...'
            $rel = Get-GitHubJson 'repos/afishhh/ftlman/releases/latest'
            $asset = $rel.assets | Where-Object { $_.name -match 'windows' -and $_.name -match '\.(zip|exe)$' } | Select-Object -First 1
            if (-not $asset) { Stop-Install "Couldn't find a Windows download in ftlman's latest release. Get ftlman.exe from github.com/afishhh/ftlman, put it in the FTL folder and run this again." }
            $f = Join-Path $Tmp $asset.name
            Get-Web $asset.browser_download_url $f
            if ($asset.name -like '*.zip') {
                Expand-Archive -Path $f -DestinationPath (Join-Path $Tmp 'ftlman') -Force
                $f = (Get-ChildItem (Join-Path $Tmp 'ftlman') -Recurse -File -Filter 'ftlman.exe' | Select-Object -First 1).FullName
            }
            Copy-Item -LiteralPath $f -Destination $ftlman
        }
        Say 'Patching ftl.dat with ftlman (a few minutes)...'
        $rc = Invoke-Native $ftlman (@('patch', '--data-dir', $FtlDir) + $paths)
        if ($rc -ne 0) {
            # (older / newer ftlman: the folder option before the command)
            $rc = Invoke-Native $ftlman (@('--data-dir', $FtlDir, 'patch') + $paths)
        }
        if ($rc -ne 0) { Stop-Install 'ftlman could not patch the game data (see its message above).' }
        Say 'Checking the result...'
        if (-not (Test-Hash $dat $M.files.'ftl.dat'.sha256)) {
            Say '' ; Say 'ftl.dat was patched but is not byte-for-byte what the stable release expects.' Yellow
            Say 'The game will tell you when you connect: if it says "installed mods differ", send the file pvp_install_log.txt from your TEMP folder (type %TEMP% in Explorer) to whoever runs your stable release.' Yellow
        } else { Say 'Multiverse + addons: done, identical to the stable release.' Green }
    }

    # ------------------------------------------------------------ 6. PvP build, launcher, config
    $dll = Join-Path $FtlDir 'Hyperspace.dll'
    if (Test-Hash $dll $M.files.'Hyperspace.dll'.sha256) { Say 'PvP build: already right.' Green }
    else {
        $new = Join-Path $Tmp 'Hyperspace.dll'
        Save-PvpAsset $M._release 'pvp-stable' 'Hyperspace.dll' $new
        if (-not (Test-Hash $new $M.files.'Hyperspace.dll'.sha256)) { Stop-Install 'The downloaded Hyperspace.dll is not the one the signed list names. Nothing was installed; try again later.' }
        if (Test-Path $dll) { Copy-Item -LiteralPath $dll -Destination (Join-Path $FtlDir 'Hyperspace.dll.previous') -Force }
        Copy-Item -LiteralPath $new -Destination $dll -Force
        Say "PvP build $($M.build): installed." Green
    }
    Set-Content -Path (Join-Path $FtlDir 'pvp_build.txt') -Value $M.build -Encoding ASCII
    Set-Content -Path (Join-Path $FtlDir 'pvp_stable_serial.txt') -Value $M.serial -Encoding ASCII
    Set-Content -Path (Join-Path $FtlDir 'pvp_channel.txt') -Value 'stable' -Encoding ASCII
    foreach ($f in @('FTL PvP.bat', 'pvp_launcher.ps1', 'pvp_common.ps1', 'pvp_config.example.txt')) {
        Copy-Item -LiteralPath (Join-Path $Here $f) -Destination (Join-Path $FtlDir $f) -Force
    }
    if (-not (Test-Path (Join-Path $FtlDir 'pvp_config.txt'))) {
        Copy-Item -LiteralPath (Join-Path $Here 'pvp_config.example.txt') -Destination (Join-Path $FtlDir 'pvp_config.txt')
        Say 'Created pvp_config.txt - open it and fill in how you connect to your opponent (the file explains the choices).' Yellow
    }
    # A shortcut on the desktop.
    try {
        $sh = New-Object -ComObject WScript.Shell
        $lnk = $sh.CreateShortcut((Join-Path ([Environment]::GetFolderPath('Desktop')) 'FTL PvP.lnk'))
        $lnk.TargetPath = Join-Path $FtlDir 'FTL PvP.bat'
        $lnk.WorkingDirectory = $FtlDir
        $lnk.IconLocation = (Join-Path $FtlDir 'FTLGame.exe') + ',0'
        $lnk.Save()
        Say 'Shortcut "FTL PvP" put on your desktop.' Green
    } catch { }

    Say ''
    Say 'All done. Start the game with "FTL PvP" (desktop shortcut, or FTL PvP.bat in the FTL folder).' Cyan
    Say 'It keeps the PvP build up to date from the signed stable release.' Cyan
}
finally {
    Remove-Item $Tmp -Recurse -Force -ErrorAction SilentlyContinue
}
Read-Host 'Press Enter to close'
