#pragma once

// Shared between the PvP game-hook files (PvpHooks.cpp, PvpArena.cpp).
#include "features/pvp/PvpSession.h"

// The one PvP session for this copy of FTL.
pvp::Session &PvpGetSession();

// One-line arena status for the on-screen overlay (empty when not in an arena).
std::string PvpArenaStatus();

// Arena per-frame update; runs even while FTL is paused.
void PvpArenaTick();

// True once the opponent's copy has spawned and the fight is on.
bool PvpArenaFighting();

// Live combat (PvpCombat.cpp).
void PvpCombatTick();
void PvpCombatPreUpdate(); // before FTL's own update
void PvpCombatReset();
std::string PvpCombatStatus();

// The fight is paused because the connection dropped or went silent
// (PvpCombat.cpp decides; PvpArena.cpp holds FTL's pause).
bool PvpLinkPaused();
void PvpArenaLinkPause(bool on);
