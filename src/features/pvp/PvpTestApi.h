#pragma once

// FTL PvP test interface: lets a test program on the same PC (pvp/mcp) ask
// this copy of the game for its state and press its controls, instead of
// reading screenshots and clicking the desktop.
//
// OFF unless pvp_config.txt has both `test_api=1` and `test_api_port=<port>`.
// Listens on 127.0.0.1 only. See PvpTestApi.cpp and pvp/mcp/README.md.

#include <cstdint>
#include <string>

namespace pvp { struct Config; }
struct CrewMember;
struct Projectile;

// Called from PvpHooks.cpp.
void PvpTestApiStart(const pvp::Config &cfg); // CApp::OnInit
void PvpTestApiTick();                        // CApp::GenInputEvents: after input, before FTL's update
void PvpTestApiStop();                        // CApp::OnExit
std::string PvpTestApiStatus();               // for the overlay; empty when off
int PvpTestApiPort();                         // the port this copy's test interface listens on; 0 when off

// What PvpCombat.cpp tells the test interface about the fight (read-only).
struct PvpTestInfo
{
    bool fighting = false, host = false, started = false, awaitResume = false, rosterDone = false, haveShown = false;
    uint32_t fightId = 0;
    int link = 0; // 0 ok, 1 paused for the connection, 2 over
    std::string linkWhy;
    int reconnects = 0, shotsFired = 0, liveShots = 0;
    // host
    int fairDelayMs = 0, guestBufferMs = -1, bytesPerFrame = 0, selfCheckFails = 0, held = 0, heldWaiting = 0;
    uint32_t framesSent = 0, ordersSeen = 0;
    // guest
    int bufferMs = 0, jitterMs = 0, behindMs = -1, framesQueued = 0, framesShown = 0, msSinceFrame = -1;
    int replayMismatch = 0, shotsLost = 0, resultsLate = 0, spawnProblems = 0, crewProblems = 0, droneProblems = 0, strays = 0;
    int ordersUnconfirmed = 0;
    uint32_t ordersSent = 0, clicksSent = 0;
};
void PvpTestGetInfo(PvpTestInfo &out);
int PvpTestCrewId(CrewMember *c);                       // the number both copies use for it, -1 if it has none
CrewMember *PvpTestCrewById(int localOwner, int id);    // localOwner: 0 = this copy's own crew, 1 = the opponent's
unsigned PvpTestProjectileId(Projectile *p);            // 0 = not tracked
std::vector<Door*> PvpTestDoors(ShipManager *ship);         // doors between rooms, then airlocks: the numbering the copies use
