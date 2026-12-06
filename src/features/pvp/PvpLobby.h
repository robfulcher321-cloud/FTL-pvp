#pragma once

// FTL PvP - the lobby before a fight: names, the host's starting scrap, ship
// choice (FTL's own hangar), the shop (FTL's / Hyperspace's own store and
// upgrade screens) and Ready. See PvpLobby.cpp and pvp/DESIGN.md "Lobby and shop".

#include <cstdint>
#include <string>
#include <vector>

namespace pvp { class JOut; struct JVal; struct Config; }

void PvpLobbyStart(const pvp::Config &cfg);            // CApp::OnInit
void PvpLobbyTick();                                    // every frame, from CApp::OnLoop
bool PvpLobbyHandle(const std::vector<uint8_t> &frame, int from = -1); // a game message: true = it was the lobby's (from: in an organised game, the player the organiser got it from)
void PvpLobbyRender();                                  // the panel and the name tags (drawn just under the mouse cursor)
bool PvpLobbyMouseDown(int gameX, int gameY);           // true = the click was on the panel (FTL doesn't get it)
bool PvpLobbyKeyDown(int key, bool shift);              // true = typed into the name field

// Arena (PvpArena.cpp).
// A run was started with this ship. True: the shop comes first, and the arena
// must not announce the ship or put up the opponent until PvpLobbyShopping() is false.
bool PvpLobbyRunStarted(const std::string &ship);
bool PvpLobbyShopping();
void PvpLobbyArenaLeft();
std::string PvpLobbyStatus();                // one line for the overlay while shopping ("" otherwise)
bool PvpLobbyPlayerReady(int id);            // that player has pressed READY in this round's shop (as this copy knows)
void PvpArenaAnnounceShip();                 // PvpArena.cpp: the held-back ArenaShip goes out now

// A ghost (organised games): an enemy ship made of a player's blueprint gets that player's loadout (as the
// organiser keeps it: PvpLobby's Snapshot bytes) - systems and levels, reactor, weapons, drones, augments,
// crew, missiles, drone parts. For FTL's AI to fly. False: the bytes could not be read.
class ShipManager;
bool PvpLobbyApplyLoadout(ShipManager *ship, const std::vector<uint8_t> &loadout, std::string &log);

// A player's loadout at a glance (the players list's hover box): names as FTL shows them.
struct PvpLoadoutInfo
{
    std::vector<std::string> weapons, drones, augments;
    std::vector<std::pair<int, int>> systems; // type, level
    int crew = 0, reactor = 0;
};
bool PvpLobbyLoadoutInfo(const std::vector<uint8_t> &loadout, PvpLoadoutInfo &out);

// The player's name over a ship: 0 = this copy's own ship, 1 = the opponent's.
std::string PvpLobbyNameOf(int localShip);

// Test interface (PvpTestApi.cpp).
void PvpLobbyTestSkipShop(bool skip);        // the next run goes straight into the fight (what every older test expects)
void PvpLobbyTestState(pvp::JOut &j);        // state["lobby"]
void PvpLobbyTestAct(const pvp::JVal &req, pvp::JOut &j, std::string &err); // act lobby: op = name | scrap | ready | buy | upgrade | reactor | open_shop | page
