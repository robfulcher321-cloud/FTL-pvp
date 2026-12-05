#pragma once

// FTL PvP - an organised game inside FTL (0.14): the main menu's Host game /
// Join game, the lobby, the ship draft, the fight link the organiser asks
// for, the players' colours. See PvpOrgGame.cpp, PvpOrganiser.h and
// pvp/DESIGN.md "Organised games".

#include "features/pvp/PvpOrganiser.h"

namespace pvp { class JOut; struct JVal; struct Config; }

pvp::Organiser &PvpOrg();

void PvpOrgStart(const pvp::Config &cfg);       // CApp::OnInit
void PvpOrgTick();                               // every frame (also while the window has no focus)
void PvpOrgRender();                             // the menu screens (drawn just under the mouse cursor)
bool PvpOrgMouseDown(int gameX, int gameY);      // true = the click was ours (FTL doesn't get it)
bool PvpOrgKeyDown(int key, bool shift);         // true = typed into one of our fields
void PvpOrgStop();                               // CApp::OnExit

// A player's colour in a fight of an organised game: localShip 0 = this
// copy's own ship, 1 = the opponent's. False outside one (a direct 1v1, an AI
// fight): FTL's own colours stay.
bool PvpOrgShipColour(int localShip, float &r, float &g, float &b);
// Spectating (PvpSpectate.cpp): a run with that ship (a step a frame: 0 going on, 1 done, -1 failed); out to the menu.
int PvpOrgRunWithShip(const std::string &ship, bool restart);
int PvpOrgFightHullPercent();       // the hull this round's fights have, % of each ship's own (Robert, 2026-12-06)
void PvpOrgLeaveRunToMenu();

// Test interface (PvpTestApi.cpp).
void PvpOrgTestState(pvp::JOut &j);                                          // state["org"]
void PvpOrgTestAct(const pvp::JVal &req, pvp::JOut &j, std::string &err);   // act org: op = host | join | list | leave | name | colour | ready | settings | kick | start | pick | back | join_address
void PvpOrgTestShipValues(const pvp::JVal &req, pvp::JOut &j, std::string &err); // cmd ship_values
