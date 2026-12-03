#pragma once

// The in-game updater (PvpUpdater.cpp): after "PvP or Solo?" says PvP, checks the signed "pvp-stable" release on
// GitHub, offers a newer build, downloads and verifies it, swaps the DLL and restarts FTL. testApi: a copy a test
// harness drives (only runs when pvp_update_test.txt asks for it, and never installs).
void PvpCheckForUpdate(bool testApi);
