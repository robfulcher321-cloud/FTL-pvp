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
// An organised round's AI fight is on (an ordinary enemy, on this copy alone).
bool PvpArenaAiFighting();
bool PvpArenaCountingDown();
unsigned PvpArenaFightNo();    // which fight this copy is in (one more for each fight begun)    // the 3-2-1 before a fight: time stands still
void PvpArenaRenderCountdown(); // (MouseControl::OnRender)
// When this copy's AI fight began (pvp::NowMs; 0 = none).
uint64_t PvpArenaFightSince();

// Live combat (PvpCombat.cpp).
void PvpCombatTick();
void PvpCombatPreUpdate(); // before FTL's own update
void PvpCombatReset();
void PvpCombatSpectateSide(bool hostOnLeft, bool applyLoadouts); // spectating: the fight's host's ship on the left (no mirroring);
                                                                // the host's Loadouts are of our right-hand ship
void PvpCombatAiRecord(bool on);             // an AI fight on this copy is watched: record and send it as a host does
void PvpCombatWholeFrameNext();              // host: the next Frame whole (a spectator has just tuned in)
std::string PvpCombatStatus();

// The fight is paused because the connection dropped or went silent
// (PvpCombat.cpp decides; PvpArena.cpp holds FTL's pause).
bool PvpLinkPaused();
void PvpArenaLinkPause(bool on);

// The arena's scenery (PvpArena.cpp): the backdrop and planet this copy shows.
// The host picks them when the opponent's ship spawns; the guest is given the
// host's in every Frame (PvpCombat.cpp) and shows the same.
struct PvpScenery
{
    std::string back, planet; // image paths as EventGenerator::GetImageFromList gave them ("" = not chosen yet)
    int planetX = 0, planetY = 0, planetRot = 0;
    bool operator==(const PvpScenery &o) const { return back == o.back && planet == o.planet && planetX == o.planetX && planetY == o.planetY && planetRot == o.planetRot; }
};
const PvpScenery &PvpArenaScenery();
void PvpArenaSetScenery(const PvpScenery &s);

// Where a ship is drawn in the fight (PvpArena.cpp): a ship point p is at
// origin + scale * p on screen (scale < 1 when two big ships are scaled to fit);
// the opponent's, when mirrored, at origin.x + scale * (axis - p.x) across.
// ship: 0 ours, 1 the opponent's (this copy's numbering). False outside a fight.
bool PvpArenaView(int ship, float &originX, float &originY, float &scale, bool *mirror = nullptr, float *axis = nullptr);

// The opponent's ship drawn mirrored, so that it faces ours (0.13). One
// setting for the fight, the host's; a drawing matter only.
bool PvpArenaMirror();
int PvpArenaLastFit(std::string &ship);
void PvpLobbyGoOnceShopOpens(); // PvpLobby.cpp: the round's GO was given while this copy watched
void PvpArenaTestAiShip(const std::string &blueprint); // test interface: the next AI fights' enemy ("" = generated) // the last opponent's window check: px it sticks out (0 = fits)
void PvpArenaSetMirror(bool on, const char *who);

// Spectating (PvpArena.cpp): the arena with the watched fight's opponent ship (this run's ship is the watched one's).
bool PvpArenaSpectateBegin(const std::string &blueprint, const std::vector<uint8_t> &loadout, bool aiFight, std::string &why);
void PvpArenaSpectateEnd();
