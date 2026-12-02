#pragma once

// "PvP or Solo?" - asked once, before FTL opens its window (PvpModeDialog.cpp).
enum class PvpModeChoice { PvP = 1, Solo = 2, Quit = 3 };

// pvpConfigured: pvp_config.txt exists and its mode is not off.
// askMode: its ask_mode setting (0 = don't ask, PvP).
// testApi: it has test_api=1 (never asked, except by the test hook file).
// Returns PvP or Solo; closing the window quits the game from inside.
PvpModeChoice PvpAskMode(bool pvpConfigured, bool askMode, bool testApi);
