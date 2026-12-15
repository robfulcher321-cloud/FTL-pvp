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
#include <cmath>
#include "features/pvp/PvpUi.h"
#include "features/pvp/PvpGame.h"
#include "features/pvp/PvpSpectate.h"
#include "features/pvp/PvpLobby.h"
#include "features/pvp/PvpOrgGame.h"
#include "features/pvp/PvpMirror.h"
static void BeginFight(const char *what);

extern std::string g_pvpLastEventLoaded; // CustomEvents.cpp: the event an open event window comes from

namespace
{
    // AiFight (organised games, stage 4): this player's round is against an ordinary Multiverse enemy, on this
    // copy alone - FTL's own enemy, drawn and flown the normal way (upright in the enemy window, its AI on). Of
    // the arena only the closed jump map and the skipped event text apply to it.
    enum class ArenaState { Inactive, WaitingForOpponent, Fighting, AiFight };

    ArenaState g_state = ArenaState::Inactive;
    // A fight between two players (or waiting for one): everything below that changes how the opponent's ship
    // is drawn, flown or paused applies only then, never to an AI fight.
    // Spectating an AI / ghost fight (PvpSpectate.cpp): the combat code plays it as a player fight, but it is
    // ruled as the fighter's own copy has it - an AI fight's rules (drawn like every arena fight: the measured window).
    bool g_specAi = false;
    bool ArenaPvp() { return (g_state == ArenaState::WaitingForOpponent || g_state == ArenaState::Fighting) && !g_specAi; }
    // Every fight in the arena - a player's, an AI's, a ghost's, one watched - is drawn the same way: the
    // opponent's window measured to its ship, both ships scaled to fit the screen (Robert, 2026-12-06: AI and
    // ghost ships stuck out of FTL's fixed window). The rules of a player fight stay ArenaPvp's.
    bool ArenaFightOn() { return g_state == ArenaState::Fighting || g_state == ArenaState::AiFight; }
    std::string g_aiShip;      // the AI fight's enemy blueprint
    uint64_t g_aiSince = 0;
    // 3-2-1 before every fight (Robert, 2026-12-04: "just so you can get ready"): both ships on screen, time
    // stopped (CommandGui::IsPaused answers yes; nothing charges, the sudden-death clock doesn't count it).
    const uint64_t COUNTDOWN_MS = 3000;
    uint64_t g_countdownFrom = 0;
    uint32_t g_fightNo = 0; // one more for every fight this copy has begun
    bool CountingDown() { return g_countdownFrom && pvp::NowMs() - g_countdownFrom < COUNTDOWN_MS; }
    std::string g_myShip;
    std::string g_spawnedShip;
    // The opponent's arena entry (their Nth "start a run") we last fought.
    // Kept across our own runs: a rematch only starts once THEY have started
    // a new run too, never against the ship of the fight that just ended.
    uint32_t g_spawnedForEntry = 0;
    std::string g_problem;
    bool g_skippedStartBox = false;
    bool g_menuNoted = false;      // an MV menu was let open in the shop (noted once)
    uint64_t g_menuSaidAt = 0;     // "only between rounds" said (not every frame)
    // Size of the enemy window while the arena opponent is shown (0,0 = use
    // FTL's own size). Fed to FTL through CombatControl::GetHostileBoxSize.
    Point g_boxSize(0, 0);
    int g_boxLogCount = 0;
    GL_Texture *g_boxTex = nullptr;
    GL_Texture *g_maskTex = nullptr;
    bool g_boxDrawLogged = false;

    // Scale to fit: two big ships (seen 2026-12-03: PLAYER_SHIP_FLAGSHIP against
    // PLAYER_SHIP_PLEASUREFLAG) don't fit side by side on FTL's 1280 px screen.
    // One scale for the fight, worked out from both ships' sizes the same way
    // on both copies, applied in one place when a ship is drawn (about the
    // ship's own origin: screen = origin + scale * ship point) and undone in
    // one place when the mouse comes in (CommandGui's mouse functions, below).
    // 1 = FTL's own size: nothing below does anything then.
    float g_scale = 1.f;
    bool g_inRenderTarget = false;
    int g_ownBaseY = 0, g_ownSetY = -100000;
    int g_mouseHeld = -1; // which ship's mapping the held left button started with (-1 not held, 0 ours, 1 theirs, 2 neither)

    // The opponent faces us (0.13). Both ships are player ships, drawn bow to
    // the right, so a fight looked like a chase. With g_mirror the opponent's
    // view is drawn mirrored left to right about the middle of what is shown
    // of it: a ship point p is at origin + scale * (axis - p.x) across (down
    // is unchanged). It is the same one transform as scale to fit, with the
    // x scale negative; the fight itself (every position FTL and the wire
    // work with) is untouched, so the two copies need not even agree - they
    // do, because the host's setting travels in every Frame.
    bool g_mirror = true;          // in force for the fight on screen (the setting, unless the opponent is enemy art)
    bool g_mirrorSetting = true;   // the setting: pvp_config.txt mirror_opponent / the host's
    bool g_enemyArt = false;       // the opponent's hull art stands up (an enemy-style ship): never mirrored
    // Any ship CreateShip puts up while this is set is the arena opponent (an AI fight's enemy: which blueprint
    // FTL's generator picks is not known before it is made).
    bool g_spawningAnyOpponent = false;
    std::string g_testAiShip;      // test interface: the next AI fights' enemy blueprint ("" = FTL's generator)
    int g_lastFitOver = 0;         // the last opponent's window check: px its ship sticks out (0 = fits)
    std::string g_lastFitShip;
    int g_mirrorAxis = 0;
    bool g_mirrorDraw = false; // FTL is drawing inside the mirrored view right now

    void LeaveArena(const char *why)
    {
        g_specAi = false;
        if (g_state == ArenaState::Inactive) return;
        PvpGetSession().Note(std::string("arena: left (") + why + ")");
        PvpGetSession().SendArenaLeave();
        g_state = ArenaState::Inactive;
        if (G_->GetCApp() && G_->GetCApp()->gui) G_->GetCApp()->gui->combatControl.boss_visual = false;
        g_myShip.clear();
        g_spawnedShip.clear();
        g_aiShip.clear();
        g_problem.clear();
        g_skippedStartBox = false;
        g_boxSize = Point(0, 0);
        g_scale = 1.f;
        g_mouseHeld = -1;
        g_mirrorDraw = false;
        g_enemyArt = false;
        g_mirror = g_mirrorSetting;
        PvpCombatReset();
        PvpLobbyArenaLeft();
    }

    // What EventGenerator::GetImageFromList answers while the arena picks its
    // scenery: noted (the host's own random pick) or dictated (the guest
    // showing the host's pick). SpaceManager::SwitchBackground / SwitchPlanet
    // (FTLGame.exe 0x416e85 / 0x4169bd) ask it for one image of a list.
    std::string *g_imageNote = nullptr;
    const std::string *g_imageForce = nullptr;
    PvpScenery g_scenery;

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

        g_scenery = PvpScenery();
        g_imageNote = &g_scenery.back;
        ImageDesc back = world->space.SwitchBackground("BACKGROUND");
        g_imageNote = &g_scenery.planet;
        ImageDesc planet = world->space.SwitchPlanet("PLANET");
        g_imageNote = nullptr;
        g_scenery.planetX = world->space.currentPlanet.x;
        g_scenery.planetY = world->space.currentPlanet.y;
        g_scenery.planetRot = world->space.currentPlanet.rot;
        PvpGetSession().Note("arena: scenery - cleared " + std::to_string(cleared) + " background objects, backdrop " +
                             (back.tex ? "ok" : "MISSING") + ", planet " + (planet.tex ? "ok" : "none"));
        PvpGetSession().Note("arena: scenery picked here: backdrop '" + g_scenery.back + "', planet '" + g_scenery.planet + "' at " + std::to_string(g_scenery.planetX) + "," +
                             std::to_string(g_scenery.planetY) + " turned " + std::to_string(g_scenery.planetRot) + (PvpGetSession().IsHost() ? " (the guest gets the same)" : " (until the host's arrives)"));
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

namespace
{
    // The AI fight's enemy: an ordinary Multiverse ship of a faction one meets in a run, made by FTL's own ship
    // generator for the sector level the organiser gives the round (0 - 7: weak early, slowly harder). Elite
    // lists never (Robert, 2026-12-04). No surrender, no escape: it fights to the end.
    bool SpawnAi(WorldManager *world, int level, uint32_t seed)
    {
        // Every hostile ship list a Multiverse run meets: the factions' fight lists, pirates, slavers, ghosts,
        // hackers, knights ...; the elite and super-elite lists are kept below but not used (no elites in AI rounds).
        // FTL's generator scales each ship to the level (systems, weapons, crew).
        static const char *const normal[] = {
            "LIST_SHIPS_PIRATE_ALL", "LIST_SHIPS_SLAVER_ALL", "LIST_SHIPS_REBEL_FIGHT", "LIST_SHIPS_AUTO_FIGHT", "LIST_SHIPS_MANTIS_FIGHT",
            "LIST_SHIPS_FREEMANTIS_FIGHT", "LIST_SHIPS_SLUG_FIGHT", "LIST_SHIPS_ZOLTAN_FIGHT", "LIST_SHIPS_LANIUS_FIGHT", "LIST_SHIPS_ENGI_FIGHT",
            "LIST_SHIPS_ROCK_FIGHT", "LIST_SHIPS_CRYSTAL_FIGHT", "LIST_SHIPS_FED_FIGHT", "LIST_SHIPS_LOSTSUN_FIGHT", "LIST_SHIPS_COALITION_FIGHT",
            "LIST_SHIPS_DUSKBRINGER_FIGHT", "LIST_SHIPS_ORCHID_FIGHT", "LIST_SHIPS_VAMPWEED_FIGHT", "LIST_SHIPS_DYNASTY_FIGHT", "LIST_SHIPS_SUZERAIN_FIGHT",
            "LIST_SHIPS_MILITIA_FIGHT", "LIST_SHIPS_CULTIST_FIGHT", "LIST_SHIPS_CLAN_FIGHT", "LIST_SHIPS_SEPARATIST_FIGHT", "LIST_SHIPS_LEECH_FIGHT",
            "LIST_SHIPS_SHELL_FIGHT", "LIST_SHIPS_SIREN_FIGHT", "LIST_SHIPS_MORPH_FIGHT", "LIST_SHIPS_OUTCAST_FIGHT", "LIST_SHIPS_UNION_FIGHT",
            "LIST_SHIPS_HEKTAR_FIGHT", "LIST_SHIPS_SSLG_FIGHT", "LIST_SHIPS_BISHOP_FIGHT", "LIST_SHIPS_ALKRAM_FIGHT", "LIST_SHIPS_CARETAKER_FIGHT",
            "LIST_SHIPS_INFERNUM_FIGHT", "LIST_SHIPS_GHOST", "LIST_SHIPS_HACKER", "LIST_SHIPS_KNIGHT",
        };
        static const char *const elite[] = {
            "LIST_SHIPS_REBEL_ELITE_FIGHT", "LIST_SHIPS_ZOLTAN_ELITE_FIGHT", "LIST_SHIPS_ENGI_ELITE_FIGHT", "LIST_SHIPS_SLUG_ELITE_FIGHT",
            "LIST_SHIPS_LANIUS_ELITE_FIGHT", "LIST_SHIPS_ROCK_ELITE_FIGHT", "LIST_SHIPS_CRYSTAL_ELITE_FIGHT", "LIST_SHIPS_FED_ELITE_FIGHT",
            "LIST_SHIPS_COALITION_ELITE_FIGHT", "LIST_SHIPS_DUSKBRINGER_ELITE_FIGHT", "LIST_SHIPS_DYNASTY_ELITE_FIGHT", "LIST_SHIPS_FREEMANTIS_ELITE_FIGHT",
            "LIST_SHIPS_LEECH_ELITE_FIGHT", "LIST_SHIPS_MILITIA_ELITE_FIGHT", "LIST_SHIPS_ORCHID_ELITE_FIGHT", "LIST_SHIPS_SHELL_ELITE_FIGHT",
            "LIST_SHIPS_VAMPWEED_ELITE_FIGHT",
        };
        static const char *const superElite[] = { "LIST_SHIPS_REBEL_SELITE_FIGHT", "LIST_SHIPS_ROCK_SELITE_FIGHT" };
        level = std::max(0, std::min(7, level));
        BlueprintManager *bm = G_->GetBlueprints();
        auto have = [bm](const char *const *names, size_t n) { std::vector<std::string> v; for (size_t i = 0; i < n; ++i) if (!bm->GetBlueprintList(names[i]).empty()) v.push_back(names[i]); return v; };
        std::vector<std::string> lists = have(normal, sizeof(normal) / sizeof(normal[0]));
        bool eliteRound = false; // (no elite ships in AI rounds - Robert, 2026-12-04; the level is capped at 3 too)
        if (eliteRound)
        {
            std::vector<std::string> e = have(elite, sizeof(elite) / sizeof(elite[0]));
            if (level >= 7) { std::vector<std::string> se = have(superElite, sizeof(superElite) / sizeof(superElite[0])); e.insert(e.end(), se.begin(), se.end()); }
            if (!e.empty()) lists = e;
        }
        ShipEvent evt = G_->GetEventGenerator()->GetShipEvent("PVP_ARENA_OPPONENT");
        evt.present = true;
        evt.hostile = true;
        evt.name = "PVP_AI_OPPONENT";
        evt.blueprint = "";
        evt.blueprintList.clear();
        evt.auto_blueprint = lists.empty() ? std::string("PIRATE") : lists[seed % lists.size()];
        if (!g_testAiShip.empty()) { evt.auto_blueprint = ""; evt.blueprint = g_testAiShip; } // (test interface only)
        evt.surrender = "";
        evt.escape = "";
        evt.gotaway = "";
        evt.shipSeed = (int)(seed & 0x7fffffff);
        // FTL's ship generator builds an enemy for the run's sector level: the round's level, for this one ship.
        int was = world->starMap.worldLevel;
        world->starMap.worldLevel = level;
        g_spawningAnyOpponent = true; // (laid out like any arena opponent: CombatControl::AddEnemyShip below)
        CompleteShip *enemy = world->CreateShip(&evt, false);
        g_spawningAnyOpponent = false;
        world->starMap.worldLevel = was;
        if (enemy && enemy->shipManager) g_spawnedShip = enemy->shipManager->myBlueprint.blueprintName;
        if (!enemy || !enemy->shipManager)
        {
            PvpGetSession().Note("arena: AI fight - CreateShip returned nothing for " + evt.auto_blueprint);
            return false;
        }
        g_aiShip = enemy->shipManager->myBlueprint.blueprintName;
        PvpGetSession().Note("arena: AI fight - " + g_aiShip + " from " + evt.auto_blueprint + " at sector level " + std::to_string(level) + " (" + std::to_string(enemy->shipManager->ship.hullIntegrity.second) + " hull)");
        return true;
    }
}

namespace
{
    // A ghost: a copy of a player's ship, as the organiser last accepted it, flown by FTL's AI (organised games,
    // the one left over when the number of players is odd). Drawn and flown like any enemy.
    bool SpawnGhost(WorldManager *world, const pvp::OrgPlayer &who)
    {
        ShipEvent evt = G_->GetEventGenerator()->GetShipEvent("PVP_ARENA_OPPONENT");
        evt.present = true;
        evt.hostile = true;
        evt.name = "PVP_GHOST";
        evt.blueprint = who.ship;
        evt.auto_blueprint = "";
        evt.blueprintList.clear();
        evt.surrender = "";
        evt.escape = "";
        evt.gotaway = "";
        g_spawnedShip = who.ship; // (laid out like any arena opponent: CombatControl::AddEnemyShip below)
        CompleteShip *enemy = world->CreateShip(&evt, false);
        if (!enemy || !enemy->shipManager)
        {
            g_spawnedShip.clear();
            PvpGetSession().Note("arena: ghost - CreateShip returned nothing for " + who.ship);
            return false;
        }
        std::string log;
        bool ok = PvpLobbyApplyLoadout(enemy->shipManager, who.loadout, log);
        g_aiShip = "the GHOST of " + who.name;
        PvpGetSession().Note("arena: ghost of '" + who.name + "' (" + who.ship + "): " + (ok ? log : std::string("its loadout could not be read - the blueprint's own ship")));
        return true;
    }
}

bool PvpArenaFighting() { return g_state == ArenaState::Fighting; }
bool PvpArenaAiFighting() { return g_state == ArenaState::AiFight; }
uint64_t PvpArenaFightSince() { return g_state == ArenaState::AiFight ? g_aiSince : 0; }

HOOK_METHOD(EventGenerator, GetImageFromList, (const std::string &listName) -> std::string)
{
    LOG_HOOK("HOOK_METHOD -> EventGenerator::GetImageFromList -> Begin (PvpArena.cpp)\n")
    if (g_imageForce) return *g_imageForce;
    std::string got = super(listName);
    if (g_imageNote) *g_imageNote = got;
    return got;
}

const PvpScenery &PvpArenaScenery() { return g_scenery; }

// Guest: show the backdrop and planet the host picked, through the same two
// FTL functions, with the list's answer dictated; the planet's place and turn
// (rolled inside SwitchPlanet) are then set to the host's.
void PvpArenaSetScenery(const PvpScenery &s)
{
    WorldManager *world = G_->GetWorld();
    if (g_state != ArenaState::Fighting || !world || s.back.empty() || s == g_scenery) return;
    // SwitchPlanet asks the list again for as long as it gets the planet that
    // is already shown (FTLGame.exe 0x416a00: cmp currentPlanet.tex / je back
    // to GetImageFromList). With the answer dictated that never ends: the
    // guest's copy hung and died at the start of a fight in which it had rolled
    // the host's planet itself (2026-12-02, build e6a99ab). So nothing is
    // "already shown" when the host's pick is put up.
    world->space.currentPlanet.tex = nullptr;
    world->space.currentBack = nullptr;
    g_imageForce = &s.back;
    world->space.SwitchBackground("BACKGROUND");
    g_imageForce = &s.planet;
    world->space.SwitchPlanet("PLANET");
    g_imageForce = nullptr;
    world->space.currentPlanet.x = s.planetX;
    world->space.currentPlanet.y = s.planetY;
    world->space.currentPlanet.rot = s.planetRot;
    world->space.UpdatePlanetImage();
    g_scenery = s;
    PvpGetSession().Note("arena: scenery is the host's: backdrop '" + s.back + "', planet '" + s.planet + "' at " + std::to_string(s.planetX) + "," + std::to_string(s.planetY) +
                         " turned " + std::to_string(s.planetRot));
}

std::string PvpArenaStatus()
{
    switch (g_state)
    {
    case ArenaState::Inactive: return std::string();
    case ArenaState::WaitingForOpponent:
        if (!g_problem.empty()) return "Arena: " + g_problem;
        if (PvpLobbyShopping()) return PvpLobbyStatus();
        return "Arena: waiting for opponent to start a run...";
    case ArenaState::Fighting:
    {
        // FTL has no "you won" window for a destroyed enemy; say it here.
        ShipManager *me = G_->GetShipManager(0), *them = G_->GetShipManager(1);
        if (them && them->bDestroyed && !(me && me->bDestroyed)) return "Arena: VICTORY - opponent destroyed (Esc > Hangar for a rematch)";
        if (me && me->bDestroyed) return "Arena: defeated";
        return "Arena: vs " + g_spawnedShip;
    }
    case ArenaState::AiFight:
    {
        ShipManager *me = G_->GetShipManager(0), *them = G_->GetShipManager(1);
        if (me && me->bDestroyed) return "AI fight: defeated";
        if (!them || them->bDestroyed) return "AI fight: VICTORY";
        return "AI fight: vs " + g_aiShip;
    }
    }
    return std::string();
}

// New run started from the hangar.
HOOK_METHOD(WorldManager, StartGame, (ShipManager *ship) -> void)
{
    LOG_HOOK("HOOK_METHOD -> WorldManager::StartGame -> Begin (PvpArena.cpp)\n")
    super(ship);

    pvp::Session &session = PvpGetSession();
    // A run started only to show another player's fight (PvpSpectate.cpp): no shop, no fight of ours.
    if (PvpSpectateBuildingRun()) { LeaveArena("a run for spectating"); return; }
    // (an organised game: the run of a round begins while the fight link may still be coming up)
    bool organised = PvpOrg().InGame() && PvpOrg().State().phase == pvp::OrgPhase::Playing;
    if ((!session.IsReady() && !organised) || !ship) return;

    // Straight from a finished fight into a new run (defeat screen ->
    // hangar -> start): that fight is over for the opponent too.
    LeaveArena("new run");
    g_myShip = ship->myBlueprint.blueprintName;
    g_skippedStartBox = false;
    g_spawnedShip.clear();
    g_problem.clear();
    g_state = ArenaState::WaitingForOpponent;
    // With the lobby on, the shop comes first: the ship is announced (and the
    // opponent's put up) when the host says GO (PvpLobby.cpp).
    if (!PvpLobbyRunStarted(g_myShip)) session.SendArenaShip(g_myShip);
}

void PvpArenaAnnounceShip()
{
    if (g_state != ArenaState::WaitingForOpponent || g_myShip.empty()) return;
    PvpGetSession().SendArenaShip(g_myShip);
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
// MV's speed buttons (where FTL's jump button was): a PvP run has no jump, and in a fight the frame is timed at
// speed 0 anyway (PvpCombat.cpp) - they did nothing. Not drawn while a PvP run is on (RenderEvents.cpp asks).
bool PvpHideSpeedUi()
{
    return g_state != ArenaState::Inactive || PvpLobbyShopping();
}

namespace
{
    // Each ship's hacking drone in the space the game moves drones in, aimed at the other ship. Hyperspace puts it
    // there only when a beacon with an enemy ship loads (WorldManager::CreateLocation) or when hacking is bought
    // with an enemy present (ShipManager::AddSystem). The arena makes its opponent with CreateShip, and the organiser's
    // runs get hacking in the shop (bought, or put back each round) with no enemy: the drone was launched and sat
    // still, never moved (Robert's 2026-12-15 game: "hacking didn't seem to work"; seen again 2026-12-16 in a 3-copy
    // test - deployed, speed 0, and space.drones empty).
    void EnsureHackingDrones(WorldManager *world)
    {
        ShipManager *ships[2] = { world->playerShip ? world->playerShip->shipManager : nullptr, nullptr };
        if (world->playerShip && world->playerShip->enemyShip) ships[1] = world->playerShip->enemyShip->shipManager;
        auto &drones = world->space.drones;
        for (ShipManager *ship : ships)
        {
            if (!ship || !ship->hackingSystem) continue;
            HackingDrone *d = &ship->hackingSystem->drone;
            ShipManager *target = ship->current_target;
            // (aimed only while it is home: a launched drone keeps the flight it has)
            if (target && !d->deployed && d->movementTarget != &target->_targetable) d->SetMovementTarget(&target->_targetable);
            if (std::find(drones.begin(), drones.end(), static_cast<SpaceDrone*>(d)) == drones.end())
            {
                drones.push_back(d);
                PvpGetSession().Note(std::string("arena: ship ") + std::to_string(ship->iShipId) + "'s hacking drone put into space" + (target ? " (aimed at the other ship)" : " (no other ship yet)"));
            }
        }
    }
}

void PvpArenaTick()
{
    if (g_state == ArenaState::Inactive) return;

    WorldManager *world = G_->GetWorld();
    if (!world || !world->bStartedGame || !world->playerShip) return;

    if (ArenaFightOn()) EnsureHackingDrones(world);

    // No story text in PvP: close any event window (the start-of-run box). Except MV's own menus behind its buttons
    // - the toggle menu (drone / weapon modes) and the jukebox - between rounds, in the shop: like the real game,
    // where they work out of combat (Robert, 2026-12-06: "toggle should only work in the hangar between rounds").
    CommandGui *gui = world->commandGui;
    // (Not the storage menu: a stored item is outside the ship the round's check knows, and would be lost. Its whole
    // tree is other events; the toggle menu's are all COMBAT_CHECK_..., the jukebox's STORAGE_CHECK_JUKEBOX.)
    bool menu = g_pvpLastEventLoaded.rfind("COMBAT_CHECK", 0) == 0 || g_pvpLastEventLoaded.rfind("STORAGE_CHECK_JUKEBOX", 0) == 0;
    if (gui && gui->choiceBox.bOpen && menu && g_skippedStartBox && PvpLobbyShopping())
    {
        if (!g_menuNoted) { PvpGetSession().Note("arena: MV's menu " + g_pvpLastEventLoaded + " open in the shop"); g_menuNoted = true; }
    }
    else if (gui && gui->choiceBox.bOpen)
    {
        if (menu && g_skippedStartBox && pvp::NowMs() - g_menuSaidAt > 3000)
        {
            g_menuSaidAt = pvp::NowMs();
            PvpGetSession().Note("arena: MV's menu " + g_pvpLastEventLoaded + " closed: only between rounds, in the shop");
        }
        gui->choiceBox.Close();
        gui->event_pause = false;
        if (!g_skippedStartBox)
        {
            PvpGetSession().Note("arena: skipped start-of-run text");
            g_skippedStartBox = true;
        }
    }

    if ((g_state == ArenaState::Fighting || g_state == ArenaState::AiFight) && gui && !PvpLinkPaused() && !gui->choiceBox.bOpen && (gui->bPaused || gui->bAutoPaused))
    {
        // FTL's pause flag set without passing SetPaused's arena check: a window
        // that had lost the focus when the run started (FTL pauses for that) keeps
        // bPaused for the whole fight. The fight runs on (IsPaused answers "no"),
        // but the PAUSED banner is drawn and CommandGui::OnLoop performs no
        // teleporter order while the flag is set (FTLGame.exe 0x522571). Seen
        // 2026-12-02 on the host's copy, the one without the focus: bPaused = 1,
        // banner on its screenshots, its teleporter press ignored in a full run.
        gui->bPaused = false;
        gui->bAutoPaused = false;
        static uint64_t lastNote = 0;
        uint64_t now = pvp::NowMs();
        if (now - lastNote > 5000) { lastNote = now; PvpGetSession().Note("arena: FTL's pause flag was set (window without focus?) - cleared, a fight has no pause"); }
    }
    if (g_state == ArenaState::Fighting)
    {
        // Always a fight: FTL shows a neutral ship without rooms and refuses
        // teleporting / mind control onto it (seen 2026-12-02, flagship vs Engi).
        CompleteShip *enemy = world->playerShip->enemyShip;
        // (Not once its hull is gone: FTL turns a destroyed ship non-hostile ~3 s into its explosion, and turning
        // it back every frame only filled the log - 449 lines in the 2026-12-06 session, all after hull 0.)
        if (enemy && enemy->shipManager && !enemy->shipManager->_targetable.hostile && !enemy->shipManager->bDestroyed &&
            enemy->shipManager->ship.hullIntegrity.first > 0)
        {
            enemy->shipManager->_targetable.hostile = true;
            PvpGetSession().Note("arena: opponent ship was not hostile - set hostile");
        }
    }
    if (g_state != ArenaState::WaitingForOpponent) return;
    if (PvpLobbyShopping()) return; // still in the shop: nobody is put up before GO

    // An organised round without an opponent for us: an AI fight on this copy.
    if (PvpOrg().InGame() && PvpOrg().State().phase == pvp::OrgPhase::Playing && PvpOrg().State().round.fighting)
    {
        const pvp::OrgState &os = PvpOrg().State();
        const pvp::OrgPairing *pair = os.PairingOf(PvpOrg().MyId());
        bool tournament = os.round.kind == pvp::OrgRoundKind::Tournament;
        bool turn = !tournament || (!os.round.betting && os.round.current < os.round.pairings.size() && &os.round.pairings[os.round.current] == pair);
        if (pair && pair->b == pvp::ORG_NOBODY && !PvpOrg().Me().eliminated && turn && (!tournament || pair->ghost != pvp::ORG_NOBODY))
        {
            if (world->playerShip->enemyShip) return;
            uint32_t seed = os.gameId * 2654435761u + os.round.number * 7919u + (uint32_t)PvpOrg().MyId() * 104729u;
            bool ghost = pair->ghost != pvp::ORG_NOBODY && pair->ghost < pvp::ORG_MAX_PLAYERS && os.players[pair->ghost].present;
            if (ghost ? SpawnGhost(world, os.players[pair->ghost]) : SpawnAi(world, os.round.aiLevel, seed))
            {
                g_state = ArenaState::AiFight;
                g_aiSince = pvp::NowMs();
                if (CommandGui *g = world->commandGui) if (g->shipScreens.bOpen) g->shipScreens.Close();
                BeginFight(ghost ? "fight against a ghost" : "AI fight");
            }
            else g_problem = "could not put up an AI ship (see pvp_netlog.txt)";
            return;
        }
    }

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
        BeginFight("player fight");
        // A ship screen (upgrades / crew / equipment) left open by the run before
        // stays "open" into this one, and while any window is open FTL performs no
        // teleporter order (CommandGui::OnLoop, FTLGame.exe 0x522571-0x522581:
        // bPaused / menu_pause; menu_pause is set at 0x522431 for any open window).
        // Seen 2026-12-02: after a test had overfilled the cargo (FTL opens the
        // equipment screen for that) every later fight ignored teleporter presses
        // on both copies. A fight starts with them closed.
        if (CommandGui *g = world->commandGui)
        {
            if (g->shipScreens.bOpen || g->equipScreen.bOpen || g->upgradeScreen.bOpen || g->crewScreen.bOpen)
            {
                g->shipScreens.Close();
                g->equipScreen.bOpen = false;
                g->upgradeScreen.bOpen = false;
                g->crewScreen.bOpen = false;
                PvpGetSession().Note("arena: a ship screen was still open from before - closed for the fight");
            }
        }
    }
    else
    {
        g_spawnedShip.clear();
        g_problem = "could not spawn " + opponentShip + " (see pvp_netlog.txt)";
    }
}

// Spectating (PvpSpectate.cpp): this run's ship is the watched player's; the opponent's ship is put up from the
// organiser's copy of its loadout, and the arena is a player fight (the combat code plays it as that fight's
// guest, from the host's frames the organiser passes on). No countdown: the fight is already on.
bool PvpArenaSpectateBegin(const std::string &blueprint, const std::vector<uint8_t> &loadout, bool aiFight, std::string &why)
{
    WorldManager *world = G_->GetWorld();
    if (!world || !world->bStartedGame || !world->playerShip) { why = "no run"; return false; }
    if (world->playerShip->enemyShip) { why = "another ship is already at this beacon"; return false; }
    LeaveArena("spectating: a new arena");
    PrepareArenaSpace(world);
    g_spawnedShip = blueprint;
    g_myShip = world->playerShip->shipManager ? world->playerShip->shipManager->myBlueprint.blueprintName : std::string();
    // (an arena opponent only while the arena is on: CombatControl::AddEnemyShip lays out the wide enemy window
    // as the spawn happens - seen 2026-12-04: spawned while Inactive, the spectator had FTL's small enemy box)
    // (an AI fight's ship too, since 2026-12-06: the fighter's copy measures its window the same way)
    g_specAi = aiFight;
    g_state = ArenaState::WaitingForOpponent; // (an AI fight too: every arena fight has the measured window)
    if (!SpawnOpponent(world, blueprint)) { g_spawnedShip.clear(); g_state = ArenaState::Inactive; g_specAi = false; why = "could not put up " + blueprint; return false; }
    CompleteShip *enemy = world->playerShip->enemyShip;
    std::string log;
    if (enemy && enemy->shipManager && !PvpLobbyApplyLoadout(enemy->shipManager, loadout, log)) log = "its loadout could not be read - the blueprint's own ship";
    PvpGetSession().Note("spectate: the opponent's ship " + blueprint + ": " + log);
    PvpCombatReset();
    g_state = ArenaState::Fighting;
    g_countdownFrom = 0;
    if (CommandGui *g = world->commandGui)
    {
        if (g->shipScreens.bOpen) g->shipScreens.Close();
        g->equipScreen.bOpen = false;
        g->upgradeScreen.bOpen = false;
        g->crewScreen.bOpen = false;
    }
    return true;
}

void PvpArenaSpectateEnd() { LeaveArena("spectating ended"); g_specAi = false; }

// A fight begins: weapons empty (they charged in the shop: play-test 2026-12-03, "weapons fully charged at the
// start of the fight"), then the 3-2-1.
static void BeginFight(const char *what)
{
    int emptied = 0;
    for (int s = 0; s < 2; ++s)
    {
        ShipManager *sm = G_->GetShipManager(s);
        if (!sm) continue;
        if (sm->weaponSystem)
            for (ProjectileFactory *pf : sm->weaponSystem->weapons)
                if (pf) { pf->cooldown.first = 0.f; pf->subCooldown.first = 0.f; pf->chargeLevel = 0; pf->fireWhenReady = false; ++emptied; }
        for (ArtillerySystem *a : sm->artillerySystems)
            if (a && a->projectileFactory) { a->projectileFactory->cooldown.first = 0.f; a->projectileFactory->chargeLevel = 0; ++emptied; }
    }
    // Hull in a round of player fights (and its ghost fights): a share of each ship's own that grows round by round
    // (Robert, 2026-12-06). From the blueprint's hull, so a tournament's second fight isn't cut twice. Both copies do
    // it; the host's figures are the ones the frames carry.
    int pct = PvpOrgFightHullPercent();
    std::string hullNote;
    if (pct < 100)
        for (int s = 0; s < 2; ++s)
        {
            ShipManager *sm = G_->GetShipManager(s);
            if (!sm) continue;
            int full = std::max(sm->myBlueprint.health, 1);
            int hull = std::max(1, (int)std::lround(full * pct / 100.0));
            sm->ship.hullIntegrity.second = hull;
            sm->ship.hullIntegrity.first = hull;
            hullNote += (hullNote.empty() ? "" : ", ") + std::string("ship ") + std::to_string(s) + " " + std::to_string(hull) + " of " + std::to_string(full);
        }
    g_countdownFrom = pvp::NowMs();
    ++g_fightNo;
    PvpGetSession().Note(std::string("arena: ") + what + " - " + std::to_string(emptied) + " weapon(s) emptied, 3-2-1 countdown (time stopped)" +
                         (pct < 100 ? "; hull " + std::to_string(pct) + "% (" + hullNote + ")" : std::string()));
}

unsigned PvpArenaFightNo() { return g_fightNo; }
bool PvpArenaCountingDown() { return (g_state == ArenaState::Fighting || g_state == ArenaState::AiFight) && CountingDown(); }

// The 3-2-1, big in the middle of the screen (drawn over everything, from MouseControl::OnRender): one of FTL's
// windows (pvpui::Window = FTL's WindowFrame), GET READY in FTL's button font and the number in FTL's title
// lettering, in the yellow FTL gives what is selected.
void PvpArenaRenderCountdown()
{
    if (!PvpArenaCountingDown()) return;
    uint64_t gone = pvp::NowMs() - g_countdownFrom;
    int n = 3 - (int)(gone / 1000);
    if (n < 1) return;
    float t = (float)(gone % 1000) / 1000.f; // (each number shrinks a little and fades in its second)
    float scale = 3.4f - 0.9f * t;
    pvpui::Window(520, 240, 240, 184);
    pvpui::PrintCentre(pvpui::F_BTN, 640, 256, "GET READY", pvpui::White());
    GL_Color c = pvpui::Yellow();
    c.a = 1.f - 0.4f * t;
    pvpui::PrintTitle(640, (int)(352.f - 16.f * scale), scale, std::to_string(n), c); // (the number stays centred on y 352 as it shrinks)
    CSurface::GL_SetColor(COLOR_WHITE);
}

static bool IsArenaOpponent(CompleteShip *ship)
{
    return ship && ship->shipManager && g_state != ArenaState::Inactive && ship->shipManager->iShipId == 1 &&
           (g_spawningAnyOpponent || (!g_spawnedShip.empty() && ship->shipManager->myBlueprint.blueprintName == g_spawnedShip));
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
    const float sc = g_scale;
    // What of our ship has to fit, in the ship's own points: the hull art
    // (as placed until now), the room grid and the shield bubble.
    ShipManager *me = shipComplete->shipManager;
    const Globals::Rect &myRooms = ShipGraph::GetShipInfo(0)->shipBox;
    Globals::Ellipse myBubble = me->shieldSystem ? me->shieldSystem->baseShield : me->ship.GetBaseEllipse();
    int hullLeft = pImg.x - me->ship.horizontal_shift;
    int ownLeft = std::min(std::min(hullLeft, myRooms.x), myBubble.center.x - (int)myBubble.a);
    int ownRight = std::max(std::max(hullLeft + pImg.w, myRooms.x + myRooms.w), myBubble.center.x + (int)myBubble.a);
    int playerW = (int)std::lround((ownRight - ownLeft) * sc);
    int frameW = g_boxSize.x > 0 ? g_boxSize.x : combatControl.GetHostileBoxSize().x;
    int frameLeft = screenWidth - rightMargin - frameW;
    int left = frameLeft - gap - playerW;
    if (left > 10) left = 10 + (left - 10) / 2; // spare room: split it
    if (left < -maxOffLeft) left = -maxOffLeft;

    // (drawn at shipPosition + scale * ship point: see RenderPlayerShip below)
    shipPosition.x = left - (int)std::lround(sc * ownLeft);
    // The hull stays centred at the height FTL gave it. FTL's own y is kept
    // to start from: a second fight with the same ship must not shift again.
    if (shipPosition.y != g_ownSetY) g_ownBaseY = shipPosition.y;
    shipPosition.y = g_ownBaseY + (int)std::lround((1.f - sc) * (pImg.y + pImg.h / 2));
    g_ownSetY = shipPosition.y;
    combatControl.playerShipPosition.y = shipPosition.y;
    space->shipPosition.y = shipPosition.y;
    combatControl.playerShipPosition.x = shipPosition.x;
    space->shipPosition.x = shipPosition.x;
    combatControl.position.x = frameLeft - combatControl.boxPosition.x;

    char buf[220];
    snprintf(buf, sizeof(buf), "arena: layout scale=%.2f player_img_w=%d frame_w=%d player_left=%d frame_left=%d overlap=%d ship_at=%d,%d",
             sc, playerW, frameW, left, frameLeft, std::max(0, left + playerW - frameLeft), shipPosition.x, shipPosition.y);
    PvpGetSession().Note(buf);

    ftlButton.bBossFight = true;
    shipStatus.bBossFight = true;

    // The mouse on a scaled / mirrored ship is handed to FTL as the full-size,
    // unmirrored position (below). FTL then sees our room grid reach as far
    // right as it would at full size, and the opponent's start where it would
    // unmirrored: if those two ranges met, a point on one ship could be taken
    // for a room of the other. Said once per fight, with the numbers.
    {
        const Globals::Rect &theirRooms = ShipGraph::GetShipInfo(1)->shipBox;
        int ownRight = shipPosition.x + myRooms.x + myRooms.w;
        int theirLeft = combatControl.position.x + combatControl.targetPosition.x + theirRooms.x;
        char mb[200];
        snprintf(mb, sizeof(mb), "arena: mouse ranges as FTL sees them: our rooms end at x=%d, the opponent's start at x=%d (%s)", ownRight, theirLeft,
                 ownRight + 14 < theirLeft - 14 ? "apart" : "THEY MEET: a click near the facing ends could go to the wrong ship");
        PvpGetSession().Note(mb);
    }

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
    g_boxSize = Point(0, 0);
    Point base = GetHostileBoxSize(); // FTL's own boss-box size
    const Globals::Rect &rooms = ShipGraph::GetShipInfo(ship->shipManager->iShipId)->shipBox;
    // Wide enough for whichever sticks out further, hull art or room grid.
    // What has to fit: the hull art, the room grid and the shield bubble
    // (which is centred on the room grid below). Measured from the room
    // grid's left edge. (Until 0.12 the bubble was left out: the hulls of
    // two flagships fit, 530 + 641 px, and what crossed into the other ship's
    // area was the bubble, 682 and 804 px wide.)
    // All of it measured from the room grid's top left corner (the hull art's position is given from there, as
    // the bubble's centre is put below). Vertically too: until 2026-12-06 only the hull art's height was fitted
    // and its top was taken from the ship's origin, not the room grid's - right for ships whose rooms start at
    // 0,0 (the player ships), off by the grid's offset for an enemy-style ship, and the bubble could stick out.
    auto extent = [](ShipManager *sm, int id, int &left, int &right, int &top, int &bottom)
    {
        const ImageDesc &im = sm->ship.shipImage;
        const Globals::Rect &rm = ShipGraph::GetShipInfo(id)->shipBox;
        Globals::Ellipse el = sm->ship.GetBaseEllipse();
        left = std::min(std::min(im.x, 0), rm.w / 2 - (int)el.a);
        right = std::max(std::max(im.x + im.w, rm.w), rm.w / 2 + (int)el.a);
        top = std::min(std::min(im.y, 0), rm.h / 2 - (int)el.b);
        bottom = std::max(std::max(im.y + im.h, rm.h), rm.h / 2 + (int)el.b);
    };
    int contentLeft = 0, contentRight = 0, contentTop = 0, contentBottom = 0;
    extent(ship->shipManager, ship->shipManager->iShipId, contentLeft, contentRight, contentTop, contentBottom);
    const int contentH = contentBottom - contentTop;

    // Scale to fit. Both copies get the same number: the sum of the two
    // ships' widths and the taller one's height are the same whichever of
    // them is "ours". Up to 1278 px fits FTL's way (40 px of window around
    // the opponent, our engines up to 80 px off the left edge, as before);
    // past that both are scaled so that everything is on screen, with 10 px
    // around the opponent.
    g_scale = 1.f;
    int padX = 40;
    const int padY = 20;
    // The window is never taller than FTL's own (598: below it are the weapon and drone bars).
    const int maxFrameH = std::max(base.y, 598);
    ShipManager *own = G_->GetShipManager(0);
    if (own)
    {
        int ol = 0, orr = 0, ot = 0, ob = 0;
        extent(own, 0, ol, orr, ot, ob);
        // (the window is at least FTL's own boss box wide, below: a small enemy still takes that room)
        int sumW = (orr - ol) + std::max(contentRight - contentLeft, base.x - 2 * padX);
        int maxH = std::max(ob - ot, contentH);
        float sc = 1.f;
        if (sumW > 1278) sc = 1258.f / (float)sumW;
        if (maxH > maxFrameH - 2 * padY) sc = std::min(sc, (float)(maxFrameH - 2 * padY) / (float)maxH);
        sc = std::floor(sc * 100.f) / 100.f;
        // Both on the screen side by side: our ship (at most 80 px off the left edge, CommandGui::AddEnemyShip)
        // and the window, which is at least FTL's boss box wide - so a small enemy's window does not grow into
        // a wide ship of ours (13 px measured for the widest pairs, window_sweep.py).
        auto fits = [&](float k) {
            int pad = k < 1.f ? 10 : 40;
            int win = std::max((int)std::lround((contentRight - contentLeft) * k) + 2 * pad, base.x);
            return (int)std::lround((orr - ol) * k) + win <= 1280 - 2 + 80;
        };
        while (sc > 0.5f && !fits(sc)) sc -= 0.01f;
        g_scale = std::max(0.5f, std::min(1.f, sc));
        if (g_scale < 1.f) padX = 10;
        char sb[200];
        snprintf(sb, sizeof(sb), "arena: scale to fit = %.2f (ships with their shield bubbles: widths %d + %d = %d, tallest %d)",
                 g_scale, orr - ol, contentRight - contentLeft, sumW, maxH);
        PvpGetSession().Note(sb);
    }
    const float sc = g_scale;

    // Never narrower than FTL's own boss box: FTL places the window's texts (the ship's class, its relationship)
    // for that width, and a small AI ship's narrower window put them off the screen (seen 2026-12-06). The ship
    // is centred in what is spare.
    int needW = (int)std::lround((contentRight - contentLeft) * sc) + 2 * padX;
    int frameW = std::max(needW, base.x);
    padX += (frameW - needW) / 2;
    int frameH = std::min(maxFrameH, std::max(base.y, (int)std::lround(contentH * sc) + 2 * padY));
    g_boxSize = Point(frameW, frameH);
    g_boxLogCount = 0;
    g_boxDrawLogged = false;

    // (drawn at position + targetPosition + scale * ship point: see OnRenderShip below)
    // Mirrored, it is drawn about the middle of the same span (see g_mirror):
    // what was padX from the window's left edge is then padX from its right.
    g_mirrorAxis = 2 * rooms.x + contentLeft + contentRight;
    targetPosition.x = boxPosition.x + padX - (int)std::lround(sc * (rooms.x + contentLeft));
    targetPosition.y = boxPosition.y + (frameH - (int)std::lround(contentH * sc)) / 2 - (int)std::lround(sc * (rooms.y + contentTop));

    // An AI fight's enemy is an enemy-style ship (hull art standing up, as FTL draws its enemies): not mirrored,
    // it faces nothing. Player ships (a player's, a ghost's) are. Watching an AI fight, the art tells.
    g_enemyArt = g_spawningAnyOpponent || (g_specAi && img.h > img.w);
    g_mirror = g_mirrorSetting && !g_enemyArt;

    // Does it fit? Where hull art, room grid and shield bubble land, against the window (in the window's own
    // points; mirrored or not, the span is the same).
    {
        auto X = [&](int shipX) { return targetPosition.x + sc * shipX; };
        auto Y = [&](int shipY) { return targetPosition.y + sc * shipY; };
        float l = X(rooms.x + contentLeft), r = X(rooms.x + contentRight), t = Y(rooms.y + contentTop), b = Y(rooms.y + contentBottom);
        float bl = (float)boxPosition.x, br = (float)(boxPosition.x + frameW), bt = (float)boxPosition.y, bb = (float)(boxPosition.y + frameH);
        int over = (int)std::ceil(std::max(std::max(bl - l, r - br), std::max(bt - t, b - bb)));
        char fb[220];
        snprintf(fb, sizeof(fb), "arena: fit %s - %s in a %dx%d window at scale %.2f: ship %d..%d x %d..%d, window %d..%d x %d..%d%s",
                 over > 0 ? "NO" : "ok", ship->shipManager->myBlueprint.blueprintName.c_str(), frameW, frameH, sc,
                 (int)l, (int)r, (int)t, (int)b, (int)bl, (int)br, (int)bt, (int)bb,
                 over > 0 ? (" - sticks out by " + std::to_string(over) + " px").c_str() : "");
        PvpGetSession().Note(fb);
        g_lastFitOver = over;
        g_lastFitShip = ship->shipManager->myBlueprint.blueprintName;
    }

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

    char buf[260];
    snprintf(buf, sizeof(buf),
             "arena: enemy box ftl=%dx%d new=%dx%d hull_img=%dx%d at %d,%d rooms=%d,%d %dx%d target=%d,%d mirror=%d axis=%d",
             base.x, base.y, frameW, frameH, img.w, img.h, img.x, img.y,
             rooms.x, rooms.y, rooms.w, rooms.h, targetPosition.x, targetPosition.y, g_mirror ? 1 : 0, g_mirrorAxis);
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

// How FTL really draws the enemy window (read from FTLGame.exe 1.6.9,
// CombatControl::DrawHostileBox @0x55e190 and IsPointInTargetBox @0x55e8d0):
// the box is the image combatUI/box_hostiles_boss.png (523x598) tinted with
// the hostility colour, and the clipping area is box_hostiles_boss_mask.png
// written into the stencil buffer. Both take their size from the images, so
// no size setting can widen them. In the arena we draw them ourselves,
// stretched to g_boxSize: the left part (TARGET tab, hull bar) and the right
// edge are drawn 1:1 and a thin plain column between them is stretched.
namespace
{
    void DrawWideBoxImage(GL_Texture *t, float x, float y, float w, float h, GL_Color c)
    {
        const float W = (float)t->width_;
        const float right = 79.f, mid = 4.f;
        if (W <= right + mid + 1.f || w <= W)
        {
            CSurface::GL_BlitImagePartial(t, x, y, w, h, 0.f, 1.f, 0.f, 1.f, 1.f, c, false);
            return;
        }
        const float left = W - right - mid;
        CSurface::GL_BlitImagePartial(t, x, y, left, h, 0.f, left / W, 0.f, 1.f, 1.f, c, false);
        CSurface::GL_BlitImagePartial(t, x + left, y, w - left - right, h, left / W, (left + mid) / W, 0.f, 1.f, 1.f, c, false);
        CSurface::GL_BlitImagePartial(t, x + w - right, y, right, h, (W - right) / W, 1.f, 0.f, 1.f, 1.f, c, false);
    }
}

// High priority = innermost hook, so Hyperspace's own DrawHostileBox hook
// (which records the colour for the enemy icons) still runs around this one.
HOOK_METHOD_PRIORITY(CombatControl, DrawHostileBox, 9999, (GL_Color color, int stencilBit) -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CombatControl::DrawHostileBox -> Begin (PvpArena.cpp)\n")
    if (!ArenaBoxActive(this)) { super(color, stencilBit); return; }

    if (!g_boxTex) g_boxTex = G_->GetResources()->GetImageId("combatUI/box_hostiles_boss.png");
    if (!g_maskTex) g_maskTex = G_->GetResources()->GetImageId("combatUI/box_hostiles_boss_mask.png");
    if (!g_boxTex || !g_maskTex) { super(color, stencilBit); return; }

    float x = (float)(position.x + boxPosition.x);
    float y = (float)(position.y + boxPosition.y);
    float w = (float)g_boxSize.x, h = (float)g_boxSize.y;

    DrawWideBoxImage(g_boxTex, x, y, w, h, color);
    CSurface::GL_SetStencilMode(STENCIL_SET, stencilBit, stencilBit);
    DrawWideBoxImage(g_maskTex, x, y, w, h, GL_Color(1.f, 1.f, 1.f, 1.f));
    CSurface::GL_SetStencilMode(STENCIL_IGNORE, 0, 0);

    if (!g_boxDrawLogged)
    {
        g_boxDrawLogged = true;
        char b[200];
        snprintf(b, sizeof(b), "arena: drawing wide enemy box at %.0f,%.0f size %.0fx%.0f (box image %dx%d, mask %dx%d)",
                 x, y, w, h, g_boxTex->width_, g_boxTex->height_, g_maskTex->width_, g_maskTex->height_);
        PvpGetSession().Note(b);
    }
}

// Clicks on the opponent's ship: FTL tests them against the image size too.
HOOK_METHOD(CombatControl, IsPointInTargetBox, (int x, int y) -> bool)
{
    LOG_HOOK("HOOK_METHOD -> CombatControl::IsPointInTargetBox -> Begin (PvpArena.cpp)\n")
    if (!ArenaBoxActive(this)) return super(x, y);
    int bx = position.x + boxPosition.x, by = position.y + boxPosition.y;
    if (x >= bx && x < bx + g_boxSize.x && y >= by && y < by + g_boxSize.y) return true;
    if (g_scale >= 1.f && !g_mirror) return false;
    // A point on the scaled / mirrored ship comes in as the ship point FTL
    // would have had there at full size, unmirrored (see the mouse functions
    // below), which can lie outside the window: it counts where it is on screen.
    int ox = position.x + targetPosition.x, oy = position.y + targetPosition.y;
    float lx = (float)(x - ox);
    if (g_mirror) lx = (float)g_mirrorAxis - lx;
    int sx = ox + (int)std::lround(lx * g_scale), sy = oy + (int)std::lround((y - oy) * g_scale);
    return sx >= bx && sx < bx + g_boxSize.x && sy >= by && sy < by + g_boxSize.y;
}

// ---- Scale to fit and the mirror: drawing. FTL draws our ship in
// CommandGui::RenderPlayerShip (0x51eea0: translate to a centre, scale by the
// jump animation's factor, translate back, translate to shipPosition,
// CompleteShip::OnRenderShip with its shots and drones, the self-aiming
// marks) and the opponent's in CombatControl::RenderTarget (0x55ff00: the
// window and its clipping, GL_PushMatrix 0x5600d4, translate to position +
// targetPosition, OnRenderShip, ShipManager::RenderChargeBars, the teleporter
// / hacking / mind control marks, the beam aiming circle,
// WeaponControl::RenderAiming 0x5603cd, GL_PopMatrix 0x5603d2; then the
// window's texts and system icons). Ours: FTL's own factor with shipPosition
// as the centre. Theirs: one transform put in after FTL's translate, at the
// first thing drawn there (the same place Hyperspace's unused ShipZoom.cpp
// chose), which FTL's own pop takes away again: the scale, and for the mirror
// a negative x scale about the axis. Everything FTL draws between those two
// calls follows: hull, floor, rooms, interiors, doors, walls, the shield
// bubble, weapons on their mounts, crew, fire, breaches, shots and drones in
// that ship's space, beams, the aiming marks.
// "ENEMY FTL CHARGING" (CombatControl's ftlWarning): nobody jumps away in the arena - an AI round's enemy is
// kept from it (ShipManager::OnLoop above) - so the warning tells of nothing. Not drawn in an arena fight.
// (Stopping its tracker each tick did not do it, tested 2026-12-06: FTL starts it again before it is drawn.)
static bool ArenaHidesWarning(WarningMessage *w)
{
    CommandGui *gui = G_->GetCApp() ? G_->GetCApp()->gui : nullptr;
    return g_state != ArenaState::Inactive && gui && w == &gui->combatControl.ftlWarning;
}
HOOK_METHOD(WarningMessage, OnRender, () -> void)
{
    LOG_HOOK("HOOK_METHOD -> WarningMessage::OnRender -> Begin (PvpArena.cpp)\n")
    if (ArenaHidesWarning(this)) return;
    super();
}
HOOK_METHOD(WarningMessage, RenderWithAlpha, (float alpha) -> void)
{
    LOG_HOOK("HOOK_METHOD -> WarningMessage::RenderWithAlpha -> Begin (PvpArena.cpp)\n")
    if (ArenaHidesWarning(this)) return;
    super(alpha);
}

HOOK_METHOD_PRIORITY(CommandGui, RenderPlayerShip, -1000, (Point &shipCenter, float jumpScale) -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CommandGui::RenderPlayerShip -> Begin (PvpArena.cpp)\n")
    if (g_scale >= 1.f || !ArenaFightOn()) { super(shipCenter, jumpScale); return; }
    Point centre = shipPosition;
    super(centre, jumpScale * g_scale);
}

// What is mirrored with the picture and must not be: pictures that carry
// digits, letters or a direction of their own. Each is drawn where the mirror
// puts it and turned back about its own middle (PvpUnflip). The four marks
// RenderTarget draws itself are FTL's CachedImages, which have a mirror
// switch of their own: mirrored twice is the right way round.
namespace
{
    void MirrorTargetMarks(CombatControl *cc, bool on)
    {
        CachedImage *marks[] = { &cc->teleportTarget_send, &cc->teleportTarget_return, &cc->hackTarget, &cc->mindTarget };
        for (CachedImage *m : marks)
            if (m->mirrored != on) m->SetMirrored(on);
    }
}

HOOK_METHOD_PRIORITY(CombatControl, RenderTarget, -1000, () -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CombatControl::RenderTarget -> Begin (PvpArena.cpp)\n")
    bool arena = ArenaBoxActive(this);
    g_inRenderTarget = arena && (g_scale < 1.f || g_mirror);
    MirrorTargetMarks(this, arena && g_mirror);
    super();
    g_inRenderTarget = false;
    g_mirrorDraw = false;
}

HOOK_METHOD_PRIORITY(CompleteShip, OnRenderShip, -1000, (bool unk1, bool unk2) -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CompleteShip::OnRenderShip -> Begin (PvpArena.cpp)\n")
    if (g_inRenderTarget)
    {
        g_inRenderTarget = false;
        if (g_mirror)
        {
            CSurface::GL_Translate(g_scale * (float)g_mirrorAxis, 0.f, 0.f);
            CSurface::GL_Scale(-g_scale, g_scale, 1.f);
            g_mirrorDraw = true;
        }
        else CSurface::GL_Scale(g_scale, g_scale, 1.f);
    }
    super(unk1, unk2);
}

// The last thing FTL draws in the opponent's view before it pops the matrix
// (0x5603cd, reached on every path through RenderTarget's drawing): what is
// drawn after it is the window's own, at full size and unmirrored.
HOOK_METHOD_PRIORITY(WeaponControl, RenderAiming, -1000, () -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> WeaponControl::RenderAiming -> Begin (PvpArena.cpp)\n")
    super();
    g_mirrorDraw = false;
}

bool PvpArenaMirrorDrawing() { return g_mirrorDraw; }

PvpUnflip::PvpUnflip(float centreX) : on(g_mirrorDraw)
{
    if (!on) return;
    CSurface::GL_PushMatrix();
    CSurface::GL_Translate(2.f * centreX, 0.f, 0.f);
    CSurface::GL_Scale(-1.f, 1.f, 1.f);
}

PvpUnflip::~PvpUnflip()
{
    if (on) CSurface::GL_PopMatrix();
}

// A system's icon in its room (ShipSystem::OnRender 0x6141d0: two primitives
// built at the room's place, drawn by ShipManager::OnRender 0x49b2d8 for
// every system).
HOOK_METHOD_PRIORITY(ShipSystem, OnRender, -1000, () -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> ShipSystem::OnRender -> Begin (PvpArena.cpp)\n")
    if (!g_mirrorDraw) return super();
    ShipGraph *graph = ShipGraph::GetShipInfo(_shipObj.iShipId);
    if (!graph || roomId < 0) return super();
    PvpUnflip turnBack(graph->GetRoomCenter(roomId).x);
    super();
}

// Damage numbers, MISS, RESIST (DamageMessage::OnRender 0x59cca0: number
// pictures around `position`), on the ship, its shield and its drones.
HOOK_METHOD_PRIORITY(DamageMessage, OnRender, -1000, () -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> DamageMessage::OnRender -> Begin (PvpArena.cpp)\n")
    if (!g_mirrorDraw) return super();
    PvpUnflip turnBack(position.x);
    super();
}

// ---- Scale to fit and the mirror: the mouse. Everything FTL does with the
// mouse on a ship (crew, doors, aiming, beams, hacking, mind control,
// teleporter, temporal, tooltips) starts in CommandGui's five mouse functions,
// which take the ship's origin off the mouse position. So a mouse position on
// a scaled / mirrored ship is handed to FTL as the position that ship point
// has at full size, unmirrored: the inverse of the drawing transform.
//   Our ship (scaled only): on its room grid (plus a margin for airlocks);
// the rest of that side of the screen is FTL's own interface.
//   The opponent's, mirrored: the whole of its window, so that a beam's
// second point or a selection box may leave the room grid - except the two
// strips of the window that are FTL's interface and not the ship (the hull
// and shield bars at the top, the row of system icons at the bottom, which
// CombatControl::MouseMove 0x567840 tests with the same position), unless a
// room is drawn there. Scaled only: its room grid, as for ours.
// A drag keeps the mapping it started with (a crew selection box that leaves
// the ship).
namespace
{
    struct ShipView { Point o; float s; bool mirror; float axis; };

    bool ArenaShipView(CommandGui *gui, int ship, ShipView &v)
    {
        if (!gui) return false;
        v.s = g_scale; v.mirror = false; v.axis = 0.f;
        if (ship == 0) { v.o = gui->shipPosition; return true; }
        CombatControl &cc = gui->combatControl;
        if (!ArenaBoxActive(&cc)) return false;
        v.o = Point(cc.position.x + cc.targetPosition.x, cc.position.y + cc.targetPosition.y);
        v.mirror = g_mirror; v.axis = (float)g_mirrorAxis;
        return true;
    }

    // screen -> ship point, and back
    void ToShip(const ShipView &v, int x, int y, float &lx, float &ly)
    {
        lx = (x - v.o.x) / v.s; ly = (y - v.o.y) / v.s;
        if (v.mirror) lx = v.axis - lx;
    }
    Point ToScreen(const ShipView &v, float lx, float ly)
    {
        if (v.mirror) lx = v.axis - lx;
        return Point(v.o.x + (int)std::lround(lx * v.s), v.o.y + (int)std::lround(ly * v.s));
    }

    const int kBoxTopStrip = 80, kBoxBottomStrip = 50; // the window's bars / its system icons (1280 x 720 points)

    bool OnMappedShip(CommandGui *gui, int ship, int x, int y)
    {
        ShipView v;
        if (!ArenaShipView(gui, ship, v) || !G_->GetShipManager(ship)) return false;
        CombatControl &cc = gui->combatControl;
        int bx = cc.position.x + cc.boxPosition.x, by = cc.position.y + cc.boxPosition.y;
        bool inBox = ArenaBoxActive(&cc) && x >= bx && x < bx + g_boxSize.x && y >= by && y < by + g_boxSize.y;
        if (inBox != (ship == 1)) return false;
        const Globals::Rect &r = ShipGraph::GetShipInfo(ship)->shipBox;
        const float m = 14.f;
        float lx, ly;
        ToShip(v, x, y, lx, ly);
        if (lx >= r.x - m && lx <= r.x + r.w + m && ly >= r.y - m && ly <= r.y + r.h + m) return true;
        if (!v.mirror) return false;
        return y >= by + kBoxTopStrip && y < by + g_boxSize.y - kBoxBottomStrip;
    }

    // which: -1 = by where the mouse is. Returns the ship whose mapping was used (2 = none).
    int MapMouse(CommandGui *gui, int &x, int &y, int which)
    {
        if ((g_scale >= 1.f && !g_mirror) || !ArenaFightOn()) return 2;
        if (which < 0) which = OnMappedShip(gui, 1, x, y) ? 1 : (g_scale < 1.f && OnMappedShip(gui, 0, x, y)) ? 0 : 2;
        ShipView v;
        if (which > 1 || !ArenaShipView(gui, which, v)) return 2;
        if (v.s >= 1.f && !v.mirror) return 2;
        float lx, ly;
        ToShip(v, x, y, lx, ly);
        x = v.o.x + (int)std::lround(lx);
        y = v.o.y + (int)std::lround(ly);
        return which;
    }
}

// (Innermost: Hyperspace's own hooks on these are for its buttons, which are
// drawn at full size and get the real position.)
HOOK_METHOD_PRIORITY(CommandGui, MouseMove, 9999, (int mX, int mY) -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CommandGui::MouseMove -> Begin (PvpArena.cpp)\n")
    MapMouse(this, mX, mY, crewControl.mouseDown ? g_mouseHeld : -1);
    super(mX, mY);
}

HOOK_METHOD_PRIORITY(CommandGui, LButtonDown, 9999, (int mX, int mY, bool shiftHeld) -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CommandGui::LButtonDown -> Begin (PvpArena.cpp)\n")
    g_mouseHeld = MapMouse(this, mX, mY, -1);
    if (g_scale >= 1.f && !g_mirror) g_mouseHeld = -1;
    super(mX, mY, shiftHeld);
}

HOOK_METHOD_PRIORITY(CommandGui, LButtonUp, 9999, (int mX, int mY, bool shiftHeld) -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CommandGui::LButtonUp -> Begin (PvpArena.cpp)\n")
    MapMouse(this, mX, mY, crewControl.mouseDown ? g_mouseHeld : -1);
    g_mouseHeld = -1;
    super(mX, mY, shiftHeld);
}

HOOK_METHOD_PRIORITY(CommandGui, RButtonDown, 9999, (int mX, int mY, bool shiftHeld) -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CommandGui::RButtonDown -> Begin (PvpArena.cpp)\n")
    MapMouse(this, mX, mY, -1);
    super(mX, mY, shiftHeld);
}

HOOK_METHOD_PRIORITY(CommandGui, RButtonUp, 9999, (int mX, int mY, bool shiftHeld) -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CommandGui::RButtonUp -> Begin (PvpArena.cpp)\n")
    MapMouse(this, mX, mY, -1);
    super(mX, mY, shiftHeld);
}

// The crew selection box is drawn from the two mouse positions CrewControl
// keeps while the button is down (FTL's interface, at full size; 0x4f4250-
// 0x4f42cb): for the time it is drawn they are where the mouse really was.
HOOK_METHOD_PRIORITY(CrewControl, OnRender, -1000, () -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CrewControl::OnRender -> Begin (PvpArena.cpp)\n")
    ShipView v;
    CommandGui *gui = G_->GetCApp() ? G_->GetCApp()->gui : nullptr;
    if (!ArenaFightOn() || !mouseDown || g_mouseHeld < 0 || g_mouseHeld > 1 ||
        !ArenaShipView(gui, g_mouseHeld, v) || (v.s >= 1.f && !v.mirror)) { super(); return; }
    Point first = firstMouse, current = currentMouse;
    // (what FTL was handed is origin + the ship point, full size and unmirrored)
    firstMouse = ToScreen(v, (float)(first.x - v.o.x), (float)(first.y - v.o.y));
    currentMouse = ToScreen(v, (float)(current.x - v.o.x), (float)(current.y - v.o.y));
    super();
    firstMouse = first;
    currentMouse = current;
}

// For the name tags (PvpLobby.cpp) and the test interface: where a ship's
// point is on screen.
bool PvpArenaView(int ship, float &originX, float &originY, float &scale, bool *mirror, float *axis)
{
    ShipView v;
    CommandGui *gui = G_->GetCApp() ? G_->GetCApp()->gui : nullptr;
    if (!ArenaFightOn() || !ArenaShipView(gui, ship, v)) return false;
    originX = (float)v.o.x; originY = (float)v.o.y; scale = v.s;
    if (mirror) *mirror = v.mirror;
    if (axis) *axis = v.axis;
    return true;
}

// The setting in force: the host's (pvp_config.txt mirror_opponent=, default
// on); the guest is given it in every Frame (PvpCombat.cpp).
bool PvpArenaMirror() { return g_mirrorSetting; }
// The test interface: the last opponent's window check.
int PvpArenaLastFit(std::string &ship) { ship = g_lastFitShip; return g_lastFitOver; }
void PvpArenaTestAiShip(const std::string &blueprint) { g_testAiShip = blueprint; }
void PvpArenaSetMirror(bool on, const char *who)
{
    if (on == g_mirrorSetting) return;
    g_mirrorSetting = on;
    g_mirror = on && !g_enemyArt;
    g_mouseHeld = -1;
    PvpGetSession().Note(std::string("arena: the opponent's ship is drawn ") + (on ? "mirrored (it faces ours)" : "as it is (both ships face right)") + " - " + who);
}

// ---- No AI: the opponent's copy is not flown by FTL. Until the live mirror
// (next milestone) it just sits there; after that, the real opponent flies it.
HOOK_METHOD(ShipAI, OnLoop, (bool hostile) -> void)
{
    LOG_HOOK("HOOK_METHOD -> ShipAI::OnLoop -> Begin (PvpArena.cpp)\n")
    if (g_state == ArenaState::AiFight && ship && ship->iShipId == 1)
    {
        // An AI round's enemy never runs or gives up, whatever its event or its
        // own thresholds say (play-test 2026-12-03: AI ships jumped away).
        escaping = false;
        surrendered = false;
        escapeThreshold = -1;
        surrenderThreshold = -1;
        escapeTimer = 0.f;
        if (ship->bJumping) { ship->bJumping = false; ship->jump_timer.first = 0.f; }
    }
    if (g_state == ArenaState::Fighting && ship && ship->iShipId == 1)
    {
        // FTL runs a ship's crew brain from here (FTLGame.exe 0x601317), so
        // blocking the ship AI also stopped the opponent's crew from ever
        // repairing or fighting (Robert, 2026-12-02: a crew member stood in
        // a damaged engine room and never repaired). The host keeps the
        // crew brain; PvpCombat.cpp makes it treat them as a player's crew.
        if (PvpGetSession().IsHost()) crewAI.OnLoop();
        return;
    }
    super(hostile);
}

// ---- Crew on the opponent's ship act like a player's crew: FTL's enemy
// crew brain walked the guest's crew around on the host on its own (tested
// 2026-12-02: 11 -> 12 -> 3 -> 1 with no order). Switching the whole crew
// brain off also stopped them repairing (Robert, 2026-12-02). FTL runs the
// same brain for the player's ship with bAIon off - in-room repairs and
// fighting, no walking - so do exactly that.
HOOK_METHOD(CrewAI, OnLoop, () -> void)
{
    LOG_HOOK("HOOK_METHOD -> CrewAI::OnLoop -> Begin (PvpArena.cpp)\n")
    if (g_state == ArenaState::Fighting && ship && ship->iShipId == 1 && bAIon)
    {
        bAIon = false;
        PvpGetSession().Note("arena: opponent ship's crew brain set to player mode (no AI walking)");
    }
    super();
}

// ---- No pausing in the arena: both games must keep running in real time.
// Exception: event windows (choice boxes). FTL's event flow relies on its own
// pause while a choice is open; blocking it froze the "Proceed with your
// mission" box (tested 2026-12-01). Arena runs only see the start event, so
// leave FTL alone while a choice box is open.
static bool g_linkPause = false; // the fight waits for the connection (PvpCombat.cpp)
static bool g_ourPauseCall = false;

static bool ArenaBlocksPause(CommandGui *gui)
{
    // No pause in a player fight, nor in an AI round's (Robert, 2026-12-04: "you can't pause in the AI fight").
    return (ArenaPvp() || g_state == ArenaState::AiFight) && gui && !gui->choiceBox.bOpen;
}

// The one pause an arena fight has: both games stop while the connection is
// down or silent, and neither player can lift it.
void PvpArenaLinkPause(bool on)
{
    g_linkPause = on;
    CommandGui *gui = G_->GetWorld() ? G_->GetWorld()->commandGui : nullptr;
    if (!gui) return;
    g_ourPauseCall = true;
    gui->SetPaused(on, false);
    g_ourPauseCall = false;
}

HOOK_METHOD(CommandGui, SetPaused, (bool val, bool isAutoPause) -> void)
{
    LOG_HOOK("HOOK_METHOD -> CommandGui::SetPaused -> Begin (PvpArena.cpp)\n")
    if (g_ourPauseCall) { super(val, isAutoPause); return; }
    if (g_linkPause && ArenaPvp()) return; // held until the line is back
    if (val && ArenaBlocksPause(this)) return;
    super(val, isAutoPause);
}

HOOK_METHOD(CommandGui, IsPaused, () -> bool)
{
    LOG_HOOK("HOOK_METHOD -> CommandGui::IsPaused -> Begin (PvpArena.cpp)\n")
    if (PvpArenaCountingDown()) { super(); return true; }
    if (g_linkPause && ArenaPvp()) { super(); return true; }
    if (ArenaBlocksPause(this)) return false;
    return super();
}

// Lock the jump map during an arena run. Lowest priority = outermost hook,
// so this runs before every other StarMap::Open hook and can stop them all.
HOOK_METHOD_PRIORITY(StarMap, Open, -10000, () -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> StarMap::Open -> Begin (PvpArena.cpp)\n")
    if (g_state != ArenaState::Inactive || PvpLobbyShopping()) return; // (nor from the shop: nobody ever jumps - Robert, 2026-12-04)
    super();
}

// No JUMP button where nobody may jump (Robert, 2026-12-04: "we don't need JUMP, remove JUMP"): wherever the jump
// map is locked (the hook above), FTL's FTL-drive button (CommandGui::ftlButton: the JUMP button with its
// pilot / engines pull-out, img/buttons/FTL/*) is not drawn, has no mouse on it and takes no click. Highest
// priority = innermost hook: only FTL's own button goes; what other hooks draw around it stays (Hyperspace
// draws a mod's event buttons from its FTLButton::OnRender hook - EventButtons.cpp).
static bool PvpNoJump() { return g_state != ArenaState::Inactive || PvpLobbyShopping(); }

HOOK_METHOD_PRIORITY(FTLButton, OnRender, 9999, () -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> FTLButton::OnRender -> Begin (PvpArena.cpp)\n")
    if (PvpNoJump()) return;
    super();
}

HOOK_METHOD_PRIORITY(FTLButton, MouseMove, 9999, (int mX, int mY, bool silent) -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> FTLButton::MouseMove -> Begin (PvpArena.cpp)\n")
    if (PvpNoJump())
    {
        bHover = false;
        bHoverRaw = bHoverPilot = bHoverEngine = false; // (no tooltip for a button that is not there)
        return;
    }
    super(mX, mY, silent);
}

HOOK_METHOD_PRIORITY(FTLButton, MouseClick, 9999, (int mX, int mY) -> bool)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> FTLButton::MouseClick -> Begin (PvpArena.cpp)\n")
    if (PvpNoJump()) return false;
    return super(mX, mY);
}

// ---- The opponent's rooms look like a player ship's rooms.
// FTL draws a system room's interior picture (the med unit, the consoles,
// the engines ...: ShipSystem::interiorImage and its "on" / "manned" glows)
// for ship 0 only: ShipSystem::OnRenderFloor (FTLGame.exe 0x6156d0) tests
// iShipId at 0x615713 and draws nothing for any other ship, and
// CloakingSystem::OnRenderFloor (0x609680) returns at once. The pictures
// themselves are loaded for every ship (ShipManager::AddSystem 0x49d0aa ->
// ShipSystem::SetFloorImage, no ship test), and ShipManager::OnRender
// (0x49adcf) already calls OnRenderFloor only for rooms the viewer's sensors
// show (ShipGraph::GetRoomBlackedOut). So in the arena, where the opponent is
// a player ship, its interiors were loaded and then not drawn - on both
// copies (Robert, 0.11.0: he could not see why a square of the opponent's
// medbay could not be walked on). Here the test is passed for the opponent's
// systems, for the length of FTL's own drawing call; nothing else in that
// call reads the ship number.
HOOK_METHOD_PRIORITY(ShipSystem, OnRenderFloor, -1000, () -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> ShipSystem::OnRenderFloor -> Begin (PvpArena.cpp)\n")
    if (g_state == ArenaState::Inactive || _shipObj.iShipId != 1) return super();
    _shipObj.iShipId = 0;
    super();
    _shipObj.iShipId = 1;
}

HOOK_METHOD_PRIORITY(CloakingSystem, OnRenderFloor, -1000, () -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CloakingSystem::OnRenderFloor -> Begin (PvpArena.cpp)\n")
    if (g_state == ArenaState::Inactive || _shipObj.iShipId != 1) return super();
    _shipObj.iShipId = 0;
    super();
    _shipObj.iShipId = 1;
}

// For a ship that isn't ship 0, FTL draws its stand-in console (the small
// computer every enemy room has) where the room's station is
// (Room::OnRenderSystem 0x46a8f0: the iShipId test at 0x46a9ce). A room whose
// interior picture is now drawn has its console in that picture, as on the
// player's own ship: the stand-in is left out there, and kept for a system
// room that has no interior picture.
HOOK_METHOD_PRIORITY(Room, OnRenderSystem, -1000, (int glowLevel) -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> Room::OnRenderSystem -> Begin (PvpArena.cpp)\n")
    if (g_state == ArenaState::Inactive || _shipObject.iShipId != 1) return super(glowLevel);
    ShipManager *ship = G_->GetShipManager(1);
    ShipSystem *sys = ship ? ship->GetSystemInRoom(iRoomId) : nullptr;
    if (!sys || !sys->interiorImage) return super(glowLevel);
    _shipObject.iShipId = 0;
    super(glowLevel);
    _shipObject.iShipId = 1;
}

// ---- Drones orbit the shield bubble shots are tested against.
// A combat drone flies from point to point on an ellipse 15 % outside its
// target's "shield shape" and fires from those points, so its shots start
// outside the bubble and meet the shield (ShipManager::CollisionShield,
// FTLGame.exe 0x498830, only reports a shield hit for a shot that crosses the
// bubble's edge: a shot that starts inside goes through). The shield shape a
// drone asks for is Ship::GetBaseEllipse (ShipManager::GetShieldShape
// 0x724250), which for a ship that isn't ship 0 is placed for an enemy
// layout; the arena centres the opponent's bubble on its rooms instead
// (above, and the Loadout's bubble), but only in the shield system. So for
// the opponent's ship the orbit was centred 110 px below the bubble (MV
// Kestrel: orbit round 251,285, bubble round 251,175, both 350 x 220), half
// of its points lay inside the bubble, and a drone's shots fired from there
// went straight through the shield - for the host's drones only, since the
// host's own ship is ship 0 on the copy that runs the fight (Robert, 0.11.0;
// measured on 3d288cb: 12 of 12 shots at ship 0 met the shield, about half
// of the shots at ship 1 did not). In the arena a ship's shield shape is its
// shield system's bubble, for everything that asks.
HOOK_METHOD_PRIORITY(ShipManager, GetShieldShape, -1000, () -> Globals::Ellipse)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> ShipManager::GetShieldShape -> Begin (PvpArena.cpp)\n")
    if (g_state == ArenaState::Inactive || g_boxSize.x <= 0 || !shieldSystem) return super();
    return shieldSystem->baseShield;
}

// The same for a destination FTL has just picked, should the call above not
// be the one a drone's request reaches (it asks through its target's
// Targetable interface): the point is moved from the ellipse FTL used to the
// shield system's.
namespace
{
    void ArenaFixDroneDestination(SpaceDrone *d)
    {
        if (g_state == ArenaState::Inactive || g_boxSize.x <= 0 || !d || !d->movementTarget) return;
        ShipManager *ship = (d->currentSpace == 0 || d->currentSpace == 1) ? G_->GetShipManager(d->currentSpace) : nullptr;
        if (!ship || !ship->shieldSystem || d->movementTarget != &ship->_targetable) return;
        Globals::Ellipse used = d->movementTarget->GetShieldShape();
        const Globals::Ellipse &real = ship->shieldSystem->baseShield;
        if (used.center.x == real.center.x && used.center.y == real.center.y && used.a == real.a && used.b == real.b) return;
        if (used.a < 1.f || used.b < 1.f) return;
        Pointf was = d->destinationLocation;
        d->destinationLocation.x = real.center.x + (was.x - used.center.x) * real.a / used.a;
        d->destinationLocation.y = real.center.y + (was.y - used.center.y) * real.b / used.b;
        static int noted = 0;
        if (noted < 3)
        {
            ++noted;
            char b[220];
            snprintf(b, sizeof(b), "arena: drone destination moved from FTL's ellipse (%d,%d) to the shield bubble (%d,%d): %.0f,%.0f -> %.0f,%.0f", used.center.x, used.center.y,
                     real.center.x, real.center.y, was.x, was.y, d->destinationLocation.x, d->destinationLocation.y);
            PvpGetSession().Note(b);
        }
    }
}

HOOK_METHOD_PRIORITY(CombatDrone, PickDestination, -1000, () -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CombatDrone::PickDestination -> Begin (PvpArena.cpp)\n")
    super();
    Pointf picked = destinationLocation;
    ArenaFixDroneDestination(this);
    if (picked.x != destinationLocation.x || picked.y != destinationLocation.y)
    {
        // (the way it flies there, as Hyperspace's own PickDestination works it out)
        float h = std::atan2(destinationLocation.y - lastDestination.y, destinationLocation.x - lastDestination.x) * 180.f / 3.141592654f;
        heading = h < 0.f ? h + 360.f : h;
    }
}
