#pragma once

// FTL PvP - spectating in an organised game: watch another player's fight, drawn by FTL itself (this copy plays
// the fight's host's messages back, as its guest does). See PvpSpectate.cpp.

#include <string>

namespace pvp { class JOut; }

void PvpSpectateTick();                     // every frame (PvpOrgTick)
void PvpSpectateRender();                   // the bar (PvpOrgRender)
bool PvpSpectateMouseDown(int x, int y);    // true = ours (while watching every click is)
bool PvpSpectateRightDown();                // true = ours (while watching every right click is)
bool PvpSpectateKeyDown(int key);
bool PvpSpectateWatching();                 // watching (or putting the watched fight up)
bool PvpSpectateArena();                    // the arena on screen is the watched fight's (not a fight of ours)
bool PvpSpectateBusy();                     // the same: the run on screen is the watched fight's
bool PvpSpectateBuildingRun();              // the run being started is for the watched fight (no shop, no fight of ours)
int PvpSpectateTarget();                    // the player watched (its ship is on the left)
void PvpSpectateWatch(int player);          // -1: stop
bool PvpSpectateCanWatch(int player);       // that player's fight is on and isn't ours
void PvpSpectateTestState(pvp::JOut &j);
#include <cstdint>
#include <vector>
void PvpSpectateSend(const std::vector<uint8_t> &msg); // a fight's host (or a watched AI fight): one game message for the watchers
