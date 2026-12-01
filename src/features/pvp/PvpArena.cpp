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
#include "CustomBackgroundObject.h"
#include <algorithm>
#include "features/pvp/PvpGame.h"

namespace
{
    enum class ArenaState { Inactive, WaitingForOpponent, Fighting };

    ArenaState g_state = ArenaState::Inactive;
    std::string g_myShip;
    std::string g_spawnedShip;
    uint32_t g_spawnedForEntry = 0;
    std::string g_problem;
    bool g_skippedStartBox = false;
    // Size of the enemy window while the arena opponent is shown (0,0 = use
    // FTL's own size). Fed to FTL through CombatControl::GetHostileBoxSize.
    Point g_boxSize(0, 0);
    int g_boxLogCount = 0;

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
        g_skippedStartBox = false;
        g_boxSize = Point(0, 0);
        PvpCombatReset();
    }

    // Swap the starting beacon's scenery (Multiverse's hangar is a set of
    // Hyperspace background objects) for a random open-space backdrop.
    void PrepareArenaSpace(WorldManager *world)
    {
        CustomBackgroundObjectManager *bg = CustomBackgroundObjectManager::instance;
        size_t cleared = 0;
        if (bg)
        {
            auto it = bg->backgroundObjects.find(bg->currentLocationIndex);
            if (it != bg->backgroundObjects.end())
            {
                cleared = it->second.size();
                it->second.clear();
            }
        }

        ImageDesc back = world->space.SwitchBackground("BACKGROUND");
        ImageDesc planet = world->space.SwitchPlanet("PLANET");
        PvpGetSession().Note("arena: scenery - cleared " + std::to_string(cleared) + " background objects, backdrop " +
                             (back.tex ? "ok" : "MISSING") + ", planet " + (planet.tex ? "ok" : "none"));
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

bool PvpArenaFighting() { return g_state == ArenaState::Fighting; }

std::string PvpArenaStatus()
{
    switch (g_state)
    {
    case ArenaState::Inactive: return std::string();
    case ArenaState::WaitingForOpponent:
        if (!g_problem.empty()) return "Arena: " + g_problem;
        return "Arena: waiting for opponent to start a run...";
    case ArenaState::Fighting: return "Arena: vs " + g_spawnedShip + " (live: weapons + hull)";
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
    g_skippedStartBox = false;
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
    if (g_state == ArenaState::Inactive) return;

    WorldManager *world = G_->GetWorld();
    if (!world || !world->bStartedGame || !world->playerShip) return;

    // No story text in PvP: close any event window (the start-of-run box).
    CommandGui *gui = world->commandGui;
    if (gui && gui->choiceBox.bOpen)
    {
        gui->choiceBox.Close();
        gui->event_pause = false;
        if (!g_skippedStartBox)
        {
            PvpGetSession().Note("arena: skipped start-of-run text");
            g_skippedStartBox = true;
        }
    }

    if (g_state != ArenaState::WaitingForOpponent) return;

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
    PrepareArenaSpace(world);
    g_spawnedShip = opponentShip; // set first: the display hooks below check it during CreateShip
    if (SpawnOpponent(world, opponentShip))
    {
        PvpCombatReset();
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
    super(ship); // runs CombatControl::AddEnemyShip (boss-style box) inside
    if (!IsArenaOpponent(ship)) return;

    // Layout: enemy window flush with the right edge of the 1280px screen,
    // your hull directly to its left. If both don't fit, your ship's engines
    // (left end) go off-screen first - the front of both ships stays visible.
    const int screenWidth = 1280, rightMargin = 2, gap = 0, maxOffLeft = 80;
    const ImageDesc &pImg = shipComplete->shipManager->ship.shipImage;
    int playerW = pImg.w;
    int frameW = g_boxSize.x > 0 ? g_boxSize.x : combatControl.GetHostileBoxSize().x;
    int frameLeft = screenWidth - rightMargin - frameW;
    int left = frameLeft - gap - playerW;
    if (left > 10) left = 10 + (left - 10) / 2; // spare room: split it
    if (left < -maxOffLeft) left = -maxOffLeft;

    shipPosition.x = left - pImg.x + shipComplete->shipManager->ship.horizontal_shift;
    combatControl.playerShipPosition.x = shipPosition.x;
    space->shipPosition.x = shipPosition.x;
    combatControl.position.x = frameLeft - combatControl.boxPosition.x;

    char buf[220];
    snprintf(buf, sizeof(buf), "arena: layout player_img_w=%d frame_w=%d player_left=%d frame_left=%d overlap=%d",
             playerW, frameW, left, frameLeft, std::max(0, left + playerW - frameLeft));
    PvpGetSession().Note(buf);

    ftlButton.bBossFight = true;
    shipStatus.bBossFight = true;

}

HOOK_METHOD(CombatControl, AddEnemyShip, (CompleteShip *ship) -> void)
{
    LOG_HOOK("HOOK_METHOD -> CombatControl::AddEnemyShip -> Begin (PvpArena.cpp)\n")
    super(ship);
    if (!IsArenaOpponent(ship)) return;

    boss_visual = true;
    boxPosition.x = 5;
    boxPosition.y = 7;

    // The enemy window clips anything outside it. Its size comes from
    // CombatControl::GetHostileBoxSize(), which FTL calls every frame to
    // draw the box, set the clipping stencil and rebuild hostileBoxFrame.
    // (Earlier builds replaced hostileBoxFrame directly; FTL ignored that
    // and kept drawing its fixed ~522 px boss box - confirmed on screen
    // 2026-12-01: the box was 522 wide while our frame said 639.)
    // So: work out the size the opponent's hull needs and hand it to FTL
    // through the GetHostileBoxSize hook below.
    //
    // Horizontal placement, measured from screenshots: FTL draws the room
    // grid at origin + shipBox.x and the hull image at origin + shipBox.x +
    // image.x. To put the hull image's left edge `padX` inside the box:
    //   origin = box + padX - shipBox.x - image.x
    const ImageDesc &img = ship->shipManager->ship.shipImage;
    const int padX = 40, padY = 20;
    g_boxSize = Point(0, 0);
    Point base = GetHostileBoxSize(); // FTL's own boss-box size
    const Globals::Rect &rooms = ShipGraph::GetShipInfo(ship->shipManager->iShipId)->shipBox;
    // Wide enough for whichever sticks out further, hull art or room grid.
    int contentLeft = std::min(img.x, 0);
    int contentRight = std::max(img.x + img.w, rooms.w);
    int frameW = (contentRight - contentLeft) + 2 * padX;
    int frameH = std::max(base.y, img.h + 2 * padY);
    g_boxSize = Point(frameW, frameH);
    g_boxLogCount = 0;

    targetPosition.x = boxPosition.x + padX - rooms.x - contentLeft;
    targetPosition.y = boxPosition.y + (frameH - img.h) / 2 - img.y;

    // Shield bubble: FTL positions it for enemy-style ships, so on a player
    // ship it sits off to one side. Centre it on the room grid instead.
    if (ship->shipManager->shieldSystem)
    {
        Globals::Ellipse e = ship->shipManager->ship.GetBaseEllipse();
        Point oldCenter = e.center;
        e.center.x = rooms.x + rooms.w / 2;
        e.center.y = rooms.y + rooms.h / 2;
        ship->shipManager->shieldSystem->SetBaseEllipse(e);
        char sb[160];
        snprintf(sb, sizeof(sb), "arena: shield centre moved %d,%d -> %d,%d (ellipse %.0fx%.0f)",
                 oldCenter.x, oldCenter.y, e.center.x, e.center.y, e.a, e.b);
        PvpGetSession().Note(sb);
    }

    char buf[220];
    snprintf(buf, sizeof(buf),
             "arena: enemy box ftl=%dx%d new=%dx%d hull_img=%dx%d at %d,%d rooms=%d,%d %dx%d target=%d,%d",
             base.x, base.y, frameW, frameH, img.w, img.h, img.x, img.y,
             rooms.x, rooms.y, rooms.w, rooms.h, targetPosition.x, targetPosition.y);
    PvpGetSession().Note(buf);
}

// Enemy window size while the arena opponent is shown (see above).
static bool ArenaBoxActive(CombatControl *cc)
{
    return g_state != ArenaState::Inactive && g_boxSize.x > 0 && cc->currentTarget && IsArenaOpponent(cc->currentTarget);
}

HOOK_METHOD(CombatControl, GetHostileBoxSize, () -> Point)
{
    LOG_HOOK("HOOK_METHOD -> CombatControl::GetHostileBoxSize -> Begin (PvpArena.cpp)\n")
    if (ArenaBoxActive(this))
    {
        if (g_boxLogCount < 6) { ++g_boxLogCount; PvpGetSession().Note("arena: GetHostileBoxSize -> override"); }
        return g_boxSize;
    }
    return super();
}

// FTL (re)builds the enemy window frame here. GetHostileBoxSize is tiny and
// may be inlined into its callers, so also override the size at this point.
HOOK_METHOD(CombatControl, UpdateHostileBoxFrame, (WindowFrame **pFrame, Point loc, Point size) -> void)
{
    LOG_HOOK("HOOK_METHOD -> CombatControl::UpdateHostileBoxFrame -> Begin (PvpArena.cpp)\n")
    if (ArenaBoxActive(this) && pFrame == &hostileBoxFrame)
    {
        if (g_boxLogCount < 12)
        {
            ++g_boxLogCount;
            char b[160];
            snprintf(b, sizeof(b), "arena: UpdateHostileBoxFrame loc=%d,%d size=%dx%d -> %dx%d",
                     loc.x, loc.y, size.x, size.y, g_boxSize.x, g_boxSize.y);
            PvpGetSession().Note(b);
        }
        size = g_boxSize;
    }
    super(pFrame, loc, size);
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
