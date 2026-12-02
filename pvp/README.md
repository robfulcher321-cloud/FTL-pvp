# FTL PvP

Work-in-progress real-time multiplayer (1v1) for FTL: Faster Than Light, built
on a fork of FTL: Hyperspace. See [DESIGN.md](DESIGN.md) for how it works and
the milestone plan.

**Starting the game (0.12):** a copy with a `pvp_config.txt` asks **PvP or
Solo?** before its window opens, however it is started. Solo is the normal
single-player game (Hyperspace + Multiverse) with PvP completely off for that
run; `pvp_config.txt` is not changed. `ask_mode=0` in `pvp_config.txt` stops
the question (always PvP).

**The opponent faces you (0.13):** in a fight your ship is on the left facing
right and the opponent's on the right facing left, on both screens (its
picture is mirrored; `mirror_opponent=0` in the host's `pvp_config.txt` gives
the old look with both ships facing right).

**Current state (0.13.0; the paragraph below describes the core, from 0.10):** two copies connect (same PC, LAN, through Steam's
networking or through a relay server), verify versions and mods (by what is
in `ftl.dat`, not its bytes), and starting a new run in both drops you into
a 1v1 fight. One copy (the host) runs the fight; the other (the guest) sends
its player's clicks and plays the fight back a jitter buffer later, frame by
frame. A dropped connection pauses both games and the fight resumes.

Every mechanic of FTL / Hyperspace / Multiverse 5.5.1 has its place in the
sync: [INVENTORY.md](INVENTORY.md) lists them entry by entry (generated and
checked by `pvp/tools/inventory.py`). **In code** - the Status table in
[DESIGN.md](DESIGN.md) says what has actually been seen working in a fight
(the basic fight, artillery, drones, boarding, up to 0.8.5) and what is
written but untested (everything since), with a checklist for the next test
session.

Checking a test: `python pvp/tools/sync_report.py pvp_netlog.txt` compares what
the two copies logged.

Testing by program instead of by screenshots: [mcp/README.md](mcp/README.md),
an MCP server that starts two copies, reads their state, presses their
controls and runs scripted sync tests through a test interface in the game
(off unless `pvp_config.txt` asks for it; for the developer's PC only).

## Easiest: the launcher

Copy everything in `pvp/launcher/` into your FTL folder (next to `FTLGame.exe`)
once. Then always start the game with:

* **FTL PvP.bat** - updates to the newest PvP build if there is one, then
  starts FTL through Steam.
* **FTL PvP - test 2 copies.bat** - same, plus a second copy for testing on one PC.

Builds come from the rolling `pvp-latest` release, which GitHub rebuilds on
every push to the `pvp` branch (`.github/workflows/pvp-release.yml`). The
previous DLL is kept as `Hyperspace.dll.previous`.

Security note: the `latest` channel is unsigned: whoever controls this GitHub
repo can put code on the PCs of people who follow it. Keep 2FA on the
account, and give friends the signed stable channel instead:

## Releases for friends (signed)

On the publisher's PC, from a copy of this repo (needs the GitHub CLI: `winget
install GitHub.cli`, then `gh auth login`):

1. Once: run `pvp/release/1 - Make signing key (once).bat`. It makes the key
   (private half in `Documents\FTL-PvP-signing`, encrypted for your Windows
   account, never uploaded) and writes the public half into
   `pvp/release/pvp_common.ps1`. Commit and push that file.
2. For each release: play the build you want to publish, close FTL, run
   `pvp/release/2 - Sign and publish stable release.bat`. The first time it
   writes `pvp_mods.txt` into your FTL folder (the mod zips in patch order;
   add direct download links if you have them) and asks you to run it again.
3. Friends download `FTL-PvP-Installer.zip` from the `pvp-stable` release,
   unzip it anywhere and run `Install FTL PvP.bat`.

Details, and what hasn't been tried yet (none of these scripts has been run):
"Releases for friends" in [DESIGN.md](DESIGN.md).

## Playing over the internet

`pvp_config.example.txt` explains the three ways: through Steam (each player
writes the other's Steam name or ID; nothing else to set up), through a relay
server (`python3 pvp/relay/relay.py` on any machine with a public address),
or a virtual LAN.

## Manual install

1. Install FTL + Hyperspace as normal (FTL downgraded to 1.6.9).
2. Replace `Hyperspace.dll` in your FTL folder with the one built by this repo
   (GitHub → Actions → latest "Build Linux & Windows" run on branch `pvp` →
   `hyperspace-binary` artifact → `build-windows-release/Hyperspace.dll`).
3. Copy `pvp_config.example.txt` into the FTL folder, renamed to `pvp_config.txt`.
4. Launch FTL from Steam, then launch `FTLGame.exe` from the FTL folder for a
   second copy.
5. Top-right of the screen: yellow while connecting, green
   `PvP: READY vs 127.0.0.1 (N ms)` when linked, red with a reason if versions
   or mods don't match.

6. Arena: once both say READY, start a **New Game** in both copies. Each should
   get the other's ship as an enemy at the first beacon.

Delete `pvp_config.txt` to switch PvP off.
