// FTL PvP - Arena mode (milestone 2).
//
// When PvP is connected and you start a new run, the run becomes an arena:
//   * your chosen ship is announced to the opponent;
//   * once their ship is known, a hostile copy of it spawns at your beacon;
//   * the jump map is locked, so the fight can't be skipped;
//   * pausing is blocked (both games must run in real time);
//   * the enemy is shown full size (boss-style view) with its AI switched off.
//
// Next (milestone 4): the enemy mirrors the opponent's real ship live.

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
        if (G_->GetCApp() && G_->GetCApp()->gui) G_->GetCApp()->gui->combatControl.boss_visual = false;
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
    case ArenaState::Fighting: return "Arena: vs " + g_spawnedShip + " (AI off - live control coming next)";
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

// Called every frame from CApp::OnLoop (PvpHooks.cpp). That keeps running
// while FTL is paused or showing an event box, unlike WorldManager::OnLoop.
void PvpArenaTick()
{
    if (g_state != ArenaState::WaitingForOpponent) return;

    WorldManager *world = G_->GetWorld();
    if (!world || !world->bStartedGame || !world->playerShip) return;

    pvp::Session &session = PvpGetSession();
    const std::string &opponentShip = session.OpponentArenaShip();
    if (opponentShip.empty() || session.OpponentArenaEntries() == g_spawnedForEntry) return;

    if (world->playerShip->enemyShip)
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
    g_spawnedShip = opponentShip; // set first: the display hooks below check it during CreateShip
    if (SpawnOpponent(world, opponentShip))
    {
        g_state = ArenaState::Fighting;
    }
    else
    {
        g_spawnedShip.clear();
        g_problem = "could not spawn " + opponentShip + " (see pvp_netlog.txt)";
    }
}

static bool IsArenaOpponent(CompleteShip *ship)
{
    return ship && ship->shipManager && !g_spawnedShip.empty() && g_state != ArenaState::Inactive &&
           ship->shipManager->iShipId == 1 && ship->shipManager->myBlueprint.blueprintName == g_spawnedShip;
}

// ---- Wide view: show the opponent full size, the way Hyperspace shows boss
// ships, instead of squeezing a player-sized ship into the small enemy box.
// (Same changes Hyperspace's own boss hooks make in CustomEvents.cpp.)
HOOK_METHOD(CommandGui, AddEnemyShip, (CompleteShip *ship) -> void)
{
    LOG_HOOK("HOOK_METHOD -> CommandGui::AddEnemyShip -> Begin (PvpArena.cpp)\n")
    super(ship);
    if (!IsArenaOpponent(ship)) return;

    shipPosition.x = 150 + shipComplete->shipManager->ship.horizontal_shift;
    combatControl.playerShipPosition.x = shipPosition.x;
    space->shipPosition.x = shipPosition.x;
    ftlButton.bBossFight = true;
    shipStatus.bBossFight = true;
    PvpGetSession().Note("arena: wide view on (player ship moved left)");
}

HOOK_METHOD(CombatControl, AddEnemyShip, (CompleteShip *ship) -> void)
{
    LOG_HOOK("HOOK_METHOD -> CombatControl::AddEnemyShip -> Begin (PvpArena.cpp)\n")
    super(ship);
    if (!IsArenaOpponent(ship)) return;

    boxPosition.x = 5;
    boxPosition.y = 7;
    targetPosition.x = boxPosition.x + 261 - ShipGraph::GetShipInfo(ship->shipManager->iShipId)->shipBox.w / 2;
    targetPosition.y = boxPosition.y + 120;
    boss_visual = true;

    // Player ships are wider than enemy ships. If the opponent would run off
    // the right edge of the 1280px screen, slide the whole enemy panel left
    // (the player ship was already moved left in CommandGui::AddEnemyShip).
    const int screenWidth = 1280;
    const int margin = 60; // hull art extends past the room grid
    int shipWidth = ShipGraph::GetShipInfo(ship->shipManager->iShipId)->shipBox.w;
    int rightEdge = position.x + targetPosition.x + shipWidth + margin;
    int shift = rightEdge > screenWidth ? rightEdge - screenWidth : 0;
    position.x -= shift;

    char buf[160];
    snprintf(buf, sizeof(buf), "arena: enemy view ship_w=%d panel_x=%d target_x=%d shifted_left=%d",
             shipWidth, position.x, targetPosition.x, shift);
    PvpGetSession().Note(buf);
}

// ---- No AI: the opponent's copy is not flown by FTL. Until the live mirror
// (next milestone) it just sits there; after that, the real opponent flies it.
HOOK_METHOD(ShipAI, OnLoop, (bool hostile) -> void)
{
    LOG_HOOK("HOOK_METHOD -> ShipAI::OnLoop -> Begin (PvpArena.cpp)\n")
    if (g_state == ArenaState::Fighting && ship && ship->iShipId == 1) return;
    super(hostile);
}

// ---- No pausing in the arena: both games must keep running in real time.
// Exception: event windows (choice boxes). FTL's event flow relies on its own
// pause while a choice is open; blocking it froze the "Proceed with your
// mission" box (tested 2026-12-01). Arena runs only see the start event, so
// leave FTL alone while a choice box is open.
static bool ArenaBlocksPause(CommandGui *gui)
{
    return g_state != ArenaState::Inactive && gui && !gui->choiceBox.bOpen;
}

HOOK_METHOD(CommandGui, SetPaused, (bool val, bool isAutoPause) -> void)
{
    LOG_HOOK("HOOK_METHOD -> CommandGui::SetPaused -> Begin (PvpArena.cpp)\n")
    if (val && ArenaBlocksPause(this)) return;
    super(val, isAutoPause);
}

HOOK_METHOD(CommandGui, IsPaused, () -> bool)
{
    LOG_HOOK("HOOK_METHOD -> CommandGui::IsPaused -> Begin (PvpArena.cpp)\n")
    if (ArenaBlocksPause(this)) return false;
    return super();
}

// Lock the jump map during an arena run. Lowest priority = outermost hook,
// so this runs before every other StarMap::Open hook and can stop them all.
HOOK_METHOD_PRIORITY(StarMap, Open, -10000, () -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> StarMap::Open -> Begin (PvpArena.cpp)\n")
    if (g_state != ArenaState::Inactive) return;
    super();
}
