// FTL PvP - Arena mode (milestone 2).
//
// When PvP is connected and you start a new run, the run becomes an arena:
//   * your chosen ship is announced to the opponent;
//   * once their ship is known, a hostile copy of it spawns at your beacon;
//   * the jump map is locked, so the fight can't be skipped.
//
// The enemy is still flown by FTL's AI for now. Replacing the AI with the
// opponent's real actions is milestone 4 (puppet ship), see pvp/DESIGN.md.

#include "Global.h"
#include "features/pvp/PvpGame.h"

namespace
{
    enum class ArenaState { Inactive, WaitingForOpponent, Fighting };

    ArenaState g_state = ArenaState::Inactive;
    std::string g_myShip;
    std::string g_spawnedShip;
    uint32_t g_spawnedForEntry = 0;
    std::string g_problem;

    void LeaveArena(const char *why)
    {
        if (g_state == ArenaState::Inactive) return;
        PvpGetSession().Note(std::string("arena: left (") + why + ")");
        PvpGetSession().SendArenaLeave();
        g_state = ArenaState::Inactive;
        g_myShip.clear();
        g_spawnedShip.clear();
        g_problem.clear();
    }

    bool SpawnOpponent(WorldManager *world, const std::string &blueprint)
    {
        pvp::Session &session = PvpGetSession();

        // Start from a game-constructed ShipEvent, then point it at the
        // opponent's ship. No surrender/escape text: the enemy fights to the end.
        ShipEvent evt = G_->GetEventGenerator()->GetShipEvent("PVP_ARENA_OPPONENT");
        session.Note(std::string("arena: base ship event present=") + (evt.present ? "1" : "0"));
        evt.present = true;
        evt.hostile = true;
        evt.name = "PVP_ARENA_OPPONENT";
        evt.blueprint = blueprint;
        evt.auto_blueprint = "";
        evt.blueprintList.clear();
        evt.surrender = "";
        evt.escape = "";
        evt.gotaway = "";

        session.Note("arena: spawning opponent ship " + blueprint);
        CompleteShip *enemy = world->CreateShip(&evt, false);
        if (!enemy)
        {
            session.Note("arena: CreateShip returned null");
            return false;
        }
        session.Note("arena: opponent ship spawned");
        return true;
    }
}

std::string PvpArenaStatus()
{
    switch (g_state)
    {
    case ArenaState::Inactive: return std::string();
    case ArenaState::WaitingForOpponent:
        if (!g_problem.empty()) return "Arena: " + g_problem;
        return "Arena: waiting for opponent to start a run...";
    case ArenaState::Fighting: return "Arena: fighting " + g_spawnedShip + " (AI-controlled for now)";
    }
    return std::string();
}

// New run started from the hangar.
HOOK_METHOD(WorldManager, StartGame, (ShipManager *ship) -> void)
{
    LOG_HOOK("HOOK_METHOD -> WorldManager::StartGame -> Begin (PvpArena.cpp)\n")
    super(ship);

    pvp::Session &session = PvpGetSession();
    if (!session.IsReady() || !ship) return;

    g_myShip = ship->myBlueprint.blueprintName;
    g_spawnedShip.clear();
    g_problem.clear();
    g_spawnedForEntry = 0;
    g_state = ArenaState::WaitingForOpponent;
    session.SendArenaShip(g_myShip);
}

// Continuing a saved run is never an arena.
HOOK_METHOD(WorldManager, LoadGame, (const std::string &fileName) -> void)
{
    LOG_HOOK("HOOK_METHOD -> WorldManager::LoadGame -> Begin (PvpArena.cpp)\n")
    LeaveArena("loaded a saved game");
    super(fileName);
}

HOOK_METHOD(MainMenu, Open, () -> bool)
{
    LOG_HOOK("HOOK_METHOD -> MainMenu::Open -> Begin (PvpArena.cpp)\n")
    LeaveArena("main menu");
    return super();
}

HOOK_METHOD(WorldManager, OnLoop, () -> void)
{
    LOG_HOOK("HOOK_METHOD -> WorldManager::OnLoop -> Begin (PvpArena.cpp)\n")
    super();

    if (g_state != ArenaState::WaitingForOpponent) return;

    pvp::Session &session = PvpGetSession();
    const std::string &opponentShip = session.OpponentArenaShip();
    if (opponentShip.empty() || session.OpponentArenaEntries() == g_spawnedForEntry) return;
    if (!playerShip) return;

    if (playerShip->enemyShip)
    {
        // Something else already put an enemy here (e.g. a mod's start beacon).
        if (g_problem.empty())
        {
            g_problem = "another ship is already at this beacon - start a new run";
            session.Note("arena: " + g_problem);
        }
        return;
    }

    g_spawnedForEntry = session.OpponentArenaEntries();
    if (SpawnOpponent(this, opponentShip))
    {
        g_spawnedShip = opponentShip;
        g_state = ArenaState::Fighting;
    }
    else
    {
        g_problem = "could not spawn " + opponentShip + " (see pvp_netlog.txt)";
    }
}

// Lock the jump map during an arena run. Lowest priority = outermost hook,
// so this runs before every other StarMap::Open hook and can stop them all.
HOOK_METHOD_PRIORITY(StarMap, Open, -10000, () -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> StarMap::Open -> Begin (PvpArena.cpp)\n")
    if (g_state != ArenaState::Inactive) return;
    super();
}
