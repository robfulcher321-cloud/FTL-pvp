# FTL PvP

Work-in-progress real-time multiplayer (1v1) for FTL: Faster Than Light, built
on a fork of FTL: Hyperspace. See [DESIGN.md](DESIGN.md) for how it works and
the milestone plan.

**Current milestone: 1 — Link.** Two copies of FTL connect, check that both have
the same versions and mods, and show the connection status on screen. No
gameplay sync yet.

## Try it

1. Install FTL + Hyperspace as normal (FTL downgraded to 1.6.9).
2. Replace `Hyperspace.dll` in your FTL folder with the one built by this repo
   (GitHub → Actions → latest "Build Linux & Windows" run → `hyperspace-binary`
   artifact → `build-windows-release/Hyperspace.dll`).
3. Copy `pvp_config.example.txt` into the FTL folder, renamed to `pvp_config.txt`.
4. Launch FTL from Steam, then launch `FTLGame.exe` from the FTL folder for a
   second copy.
5. Top-right of the screen: yellow while connecting, green
   `PvP: READY vs 127.0.0.1 (N ms)` when linked, red with a reason if versions
   or mods don't match.

Delete `pvp_config.txt` to switch PvP off.
