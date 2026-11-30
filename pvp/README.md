# FTL PvP

Work-in-progress real-time multiplayer (1v1) for FTL: Faster Than Light, built
on a fork of FTL: Hyperspace. See [DESIGN.md](DESIGN.md) for how it works and
the milestone plan.

**Current milestone: 2 — Arena.** Two copies of FTL connect and verify versions
and mods (milestone 1). Starting a new run while connected drops a hostile copy
of your opponent's ship at your starting beacon and locks the jump map. The
enemy is still AI-controlled; real player control comes in milestone 4.

## Easiest: the launcher

Copy everything in `pvp/launcher/` into your FTL folder (next to `FTLGame.exe`)
once. Then always start the game with:

* **FTL PvP.bat** - updates to the newest PvP build if there is one, then
  starts FTL through Steam.
* **FTL PvP - test 2 copies.bat** - same, plus a second copy for testing on one PC.

Builds come from the rolling `pvp-latest` release, which GitHub rebuilds on
every push to the `pvp` branch (`.github/workflows/pvp-release.yml`). The
previous DLL is kept as `Hyperspace.dll.previous`.

Security note: auto-update means whoever controls this GitHub repo can put
code on players' PCs. Keep 2FA on the account.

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
