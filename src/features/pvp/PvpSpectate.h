#pragma once

// FTL PvP - spectating in an organised game (stage 5): watch another player's
// fight as a live picture of its screen. See PvpSpectate.cpp.

#include <string>

namespace pvp { class JOut; }

void PvpSpectateTick();                     // every frame (PvpOrgTick)
void PvpSpectateRender();                   // over everything, under the cursor (PvpOrgRender)
bool PvpSpectateMouseDown(int x, int y);    // true = ours (while watching every click is)
bool PvpSpectateKeyDown(int key);
bool PvpSpectateWatching();
int PvpSpectateTarget();
void PvpSpectateWatch(int player);          // -1: stop
bool PvpSpectateCanWatch(int player);       // that player's fight is on and isn't ours
void PvpSpectateTestState(pvp::JOut &j);
