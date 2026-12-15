// FTL PvP - spectating in an organised game: watching another player's fight, drawn by FTL itself.
//
// Robert (2026-12-04): "it should look the same as playing the game ... you can hover over things and get the same
// descriptions, you just can't control anything" - like Warcraft 3 / auto chess maps, the camera goes to another
// fight and back; not a picture of somebody's screen ("not like a Discord stream"). You can watch once your own
// fight is decided, when you are out of the game, or (tournament) when the fight on isn't yours; you pick a fight
// by clicking a player's bar in the health-bar stack. Your own ship makes way while you watch (FTL shows two
// ships: the watched player's on the left, its opponent's on the right - Robert: "yes swapped it", "same sides").
//
// How: a player fight already runs on its HOST's copy and is played back on its guest's from the host's game
// messages (PvpCombat.cpp: a Frame 60 times a second - both ships, crew, projectiles, events - every 60th one
// whole). A spectator is a third, read-only guest of that fight:
//   1. The fight's host, while anybody watches either of its two players (OrgPlayer::watching, in the
//      organiser's state), also gives every game message it sends to the organiser (Session's game tap ->
//      Organiser::SendPicture; "key" = a whole Frame), which passes them on to the watchers (HostPicture). A
//      line too slow for it drops messages until the next whole Frame; a Frame the spectator can't read for a
//      missing one is noticed by its check sum and skipped to the next whole one (as on a guest).
//   2. The spectator starts a run with the watched player's ship (PvpOrgRunWithShip: hangar, that ship, START -
//      no shop: PvpArena.cpp's run hook asks PvpSpectateBuildingRun), gives it that player's loadout as the
//      organiser accepted it, puts the opponent's ship up the same way (PvpArenaSpectateBegin), and switches its
//      link to the feed (Session::StartSpectate). From then on the combat code plays the fight exactly as a
//      guest does; nothing goes back (the session sends nothing while spectating), and every click and key on
//      the game is taken here (only the bars, the stack and hovering work).
//   3. Watching the fight's host: its ship is the left one, so the host's numbering is kept
//      (PvpCombatSpectateSide); watching its guest: mirrored, as the guest itself sees it.
//   4. Stopping (the bar's STOP, Esc, the fight over, the round over): the feed and the arena go; mid-round the
//      run goes too (to the round screen in the menu); your own ship is back with the next round's shop
//      (StepRunStart, as every round).
// AI and ghost fights run on one copy, with no guest: while one is watched, that copy records it and sends it
// exactly as a player fight's host does (PvpCombat.cpp: AiRec - the recording only, nothing in how it is played
// changes), plus the AI ship's blueprint and loadout every two seconds (it isn't in the organiser's state). The
// spectator waits for those, puts that ship up, and plays the frames with the fighter on the left.

#include "Global.h"
#include "features/pvp/PvpGame.h"
#include "features/pvp/PvpOrgGame.h"
#include "features/pvp/PvpSpectate.h"
#include "features/pvp/PvpLobby.h"
#include "features/pvp/PvpUi.h"
#include "features/pvp/net/PvpTestJson.h"
#include <algorithm>
#include <cstring>

using pvp::OrgPhase;

namespace
{
    enum Stage { ST_OFF, ST_BUILD, ST_WATCH };
    Stage g_stage = ST_OFF;
    int g_watch = -1;     // the player watched (its ship on the left)
    int g_other = -1;     // its opponent
    int g_host = -1;      // the fight's host (whose copy sends)
    bool g_ai = false;    // an AI / ghost fight: the right-hand ship comes from the feed (ArenaShip + Loadout)
    std::string g_aiShip;
    std::vector<uint8_t> g_aiLoadout;
    bool g_aiRecording = false; // our own AI fight is watched (PvpCombatAiRecord)
    uint64_t g_since = 0; // this stage since
    uint64_t g_doneSince = 0;
    bool g_toMenu = false; // stopped mid-round: out of the run, to the round screen
    std::string g_problem;
    uint32_t g_fed = 0, g_fedWhole = 0;
    uint64_t g_lastFedAt = 0;
    bool g_tapSet = false, g_wasWatched = false;
    uint32_t g_tapSent = 0;

    struct Btn { int x, y, w, h, act; };
    std::vector<Btn> g_btns;

    pvp::Session &Net() { return PvpGetSession(); }
    pvp::Organiser &Org() { return PvpOrg(); }

    // The fights one can watch now: one player of each player fight that is on (not ours).
    std::vector<int> Watchable()
    {
        std::vector<int> out;
        if (!Org().InGame()) return out;
        const pvp::OrgState &st = Org().State();
        if (st.phase != OrgPhase::Playing || !st.round.fighting) return out;
        bool tournament = st.round.kind == pvp::OrgRoundKind::Tournament;
        if (tournament && st.round.betting) return out; // (the next fight hasn't begun)
        // Our own fight comes first: nothing to watch until it is decided (Robert, 2026-12-04) - in the tournament,
        // while it is the fight that is on.
        int me = Org().MyId();
        if (!Org().Me().eliminated)
            for (size_t pi = 0; pi < st.round.pairings.size(); ++pi)
            {
                const pvp::OrgPairing &p = st.round.pairings[pi];
                if ((p.a == me || p.b == me) && !p.done && (!tournament || pi == st.round.current)) return out;
            }
        for (size_t pi = 0; pi < st.round.pairings.size(); ++pi)
        {
            const pvp::OrgPairing &p = st.round.pairings[pi];
            if (tournament && pi != st.round.current) continue;
            if (p.done || p.a == me || p.b == me || p.a >= pvp::ORG_MAX_PLAYERS) continue;
            if (p.b != pvp::ORG_NOBODY && p.host != p.a && p.host != p.b) continue;
            out.push_back(p.a);
        }
        return out;
    }

    std::string FightName(int id)
    {
        const pvp::OrgState &st = Org().State();
        if (id < 0 || id >= pvp::ORG_MAX_PLAYERS || !st.players[id].present) return "?";
        int o = st.OpponentOf(id);
        const pvp::OrgPairing *p = st.PairingOf(id);
        if (o >= 0) return st.players[id].name + "  v  " + st.players[o].name;
        if (p && p->ghost != pvp::ORG_NOBODY && p->ghost < pvp::ORG_MAX_PLAYERS) return st.players[id].name + "  v  GHOST of " + st.players[p->ghost].name;
        return st.players[id].name + "  v  AI";
    }

    void Stop(const std::string &why, bool toMenu)
    {
        if (g_stage == ST_OFF) return;
        Net().Note("spectate: stopped watching " + FightName(g_watch) + " (" + why + "); " + std::to_string(g_fed) + " messages played (" +
                   std::to_string(g_fedWhole) + " whole frames)");
        bool arena = g_stage == ST_WATCH;
        g_stage = ST_OFF;
        g_watch = g_other = g_host = -1;
        Org().Watch(-1);
        Net().StopSpectate(why);
        PvpCombatSpectateSide(false, false);
        g_ai = false;
        g_aiShip.clear();
        g_aiLoadout.clear();
        if (arena) PvpArenaSpectateEnd();
        // Mid-round, the watched ships' run goes (the round screen in the menu until our next run); at the end of
        // the round the next round's own run takes its place anyway.
        g_toMenu = toMenu;
    }

    bool RoundOn()
    {
        return Org().InGame() && Org().State().phase == OrgPhase::Playing && Org().State().round.fighting;
    }

    void StartWatching(int id)
    {
        if (id == g_watch && g_stage != ST_OFF) return;
        const pvp::OrgState &st = Org().State();
        if (id < 0 || id >= pvp::ORG_MAX_PLAYERS || !st.players[id].present) return;
        const pvp::OrgPairing *p = st.PairingOf(id);
        int other = st.OpponentOf(id);
        bool ai = p && p->b == pvp::ORG_NOBODY && p->a == id; // (an AI / ghost fight: it runs on the fighter's copy)
        if (!p || (!ai && (other < 0 || (p->host != id && p->host != other)))) { Net().Note("spectate: player " + std::to_string(id) + " has no fight to watch"); return; }
        if (st.players[id].ship.empty() || (!ai && st.players[other].ship.empty())) { Net().Note("spectate: no ship known for that fight yet"); return; }
        if (g_stage != ST_OFF) Stop("switching to " + FightName(id), false);
        g_watch = id;
        g_other = ai ? -1 : other;
        g_host = ai ? id : p->host;
        g_ai = ai;
        g_aiShip.clear();
        g_aiLoadout.clear();
        g_stage = ST_BUILD;
        g_since = pvp::NowMs();
        g_doneSince = 0;
        g_toMenu = false;
        g_problem.clear();
        g_fed = g_fedWhole = 0;
        g_lastFedAt = 0;
        Org().Watch(id);
        PvpOrgRunWithShip(st.players[id].ship, true);
        Net().Note("spectate: watching player " + std::to_string(id) + " (" + FightName(id) + "; the fight's host is player " + std::to_string(g_host) +
                   (g_host == id ? ": its numbering as it is" : ": mirrored, as its guest sees it") + ") - starting a run with " + st.players[id].ship);
    }

    void Step(int dir)
    {
        std::vector<int> all = Watchable();
        if (all.empty()) return;
        // (the fight we watch is listed by its first player)
        auto it = std::find_if(all.begin(), all.end(), [](int id) { return id == g_watch || Org().State().OpponentOf(id) == g_watch; });
        int i = it == all.end() ? 0 : (int)(it - all.begin()) + dir;
        i = ((i % (int)all.size()) + (int)all.size()) % (int)all.size();
        StartWatching(all[i]);
    }

    // ---- the fight's host: its game messages go out while somebody watches its fight
    void Tap(const std::vector<uint8_t> &msg)
    {
        if (msg.empty() || !Org().InGame() || !PvpArenaFighting() || !Org().FightWatched(Org().MyId())) return;
        PvpSpectateSend(msg);
    }

    // ---- the spectator's run is there: its ships, then the feed. 1 done, 0 not yet (an AI ship not heard of yet), -1 failed.
    int Begin()
    {
        const pvp::OrgState &st = Org().State();
        WorldManager *world = G_->GetWorld();
        if (!world || !world->playerShip || !world->playerShip->shipManager) { g_problem = "no run"; return -1; }
        if (g_ai && g_aiShip.empty()) return 0;
        const pvp::OrgPlayer &w = st.players[g_watch];
        std::string log;
        if (!PvpLobbyApplyLoadout(world->playerShip->shipManager, w.loadout, log)) log = "its loadout could not be read - the blueprint's own ship";
        Net().Note("spectate: " + w.name + "'s ship " + w.ship + ": " + log);
        std::string why;
        static const std::vector<uint8_t> none;
        if (!PvpArenaSpectateBegin(g_ai ? g_aiShip : st.players[g_other].ship, g_ai ? none : st.players[g_other].loadout, g_ai, why)) { g_problem = why; return -1; }
        // (watching a player fight's host: its numbering as it is, its Loadouts are of OUR left ship - not taken;
        // its guest, or an AI fight: the host's Loadouts are of the right-hand ship)
        PvpCombatSpectateSide(g_host == g_watch, g_ai || g_host != g_watch);
        Net().StartSpectate();
        if (g_ai && !g_aiLoadout.empty()) Net().FeedSpectate(g_aiLoadout);
        return 1;
    }

    void Box(int x, int y, int w, int h)
    {
        pvpui::Plate(x, y, w, h, pvpui::White());
    }
    void BarButton(int x, int y, int w, int h, const std::string &label, int act)
    {
        pvpui::Button(x, y, w, h, label);
        g_btns.push_back(Btn{ x, y, w, h, act });
    }
}

// ============================================================ entry points

void PvpSpectateSend(const std::vector<uint8_t> &msg)
{
    if (msg.empty() || !Org().InGame()) return;
    bool whole = msg[0] == (uint8_t)pvp::MsgType::Frame && msg.size() > 1 && msg[1] == 0;
    Org().SendPicture(msg, whole);
    ++g_tapSent;
}

bool PvpSpectateWatching() { return g_stage != ST_OFF; }
bool PvpSpectateArena() { return g_stage == ST_WATCH; }
bool PvpSpectateBusy() { return g_stage != ST_OFF; }
bool PvpSpectateBuildingRun() { return g_stage == ST_BUILD; }
int PvpSpectateTarget() { return g_watch; }
void PvpSpectateWatch(int player) { if (player < 0) Stop("asked", RoundOn() && !Org().Me().eliminated); else StartWatching(player); }
bool PvpSpectateCanWatch(int player)
{
    for (int id : Watchable())
        if (id == player || Org().State().OpponentOf(id) == player) return true;
    return false;
}

void PvpSpectateTick()
{
    if (!g_tapSet) { g_tapSet = true; Net().SetGameTap(Tap); }

    // Sending: somebody has just begun watching our fight - our next Frame is a whole one, so they can start.
    bool watched = Org().InGame() && PvpArenaFighting() && Net().IsHost() && !Net().Spectating() && Org().FightWatched(Org().MyId());
    if (watched && !g_wasWatched) { PvpCombatWholeFrameNext(); Net().Note("spectate: somebody watches our fight - sending it to the organiser"); }
    g_wasWatched = watched;
    // Our AI fight watched: recorded and sent the same way (PvpCombat.cpp).
    bool aiRec = Org().InGame() && PvpArenaAiFighting() && Org().Watched(Org().MyId());
    if (aiRec != g_aiRecording) Net().Note(aiRec ? "spectate: somebody watches our AI fight - recording it for them" : "spectate: nobody watches our AI fight any more");
    g_aiRecording = aiRec;
    PvpCombatAiRecord(aiRec);

    // Watching: what arrived.
    int from = -1;
    std::vector<uint8_t> payload;
    bool key = false;
    while (Org().PopPicture(from, payload, key))
    {
        if (from != g_host) continue;
        if (g_stage == ST_BUILD && g_ai && !payload.empty())
        {
            // (the AI ship, before it can be put up)
            pvp::Reader r(payload);
            pvp::MsgType t = r.Type();
            if (t == pvp::MsgType::ArenaShip) { std::string bp = r.Str(); if (r.Ok() && !bp.empty()) g_aiShip = bp; }
            else if (t == pvp::MsgType::Loadout) g_aiLoadout = payload;
            continue;
        }
        if (g_stage != ST_WATCH || !Net().Spectating()) continue;
        Net().FeedSpectate(payload);
        ++g_fed;
        if (key) ++g_fedWhole;
        g_lastFedAt = pvp::NowMs();
    }

    if (g_toMenu)
    {
        // Out of the watched ships' run, to the round screen (until the next round's run).
        CApp *app = G_->GetCApp();
        if (!RoundOn() || !app || app->menu.bOpen || Org().Me().eliminated) g_toMenu = false;
        else PvpOrgLeaveRunToMenu();
    }

    if (g_stage == ST_OFF)
    {
        // Out of the game, or not in the tournament's fight that is on: a fight is shown by itself.
        bool tournament = Org().InGame() && Org().State().round.kind == pvp::OrgRoundKind::Tournament;
        if (Org().InGame() && (Org().Me().eliminated || tournament) && g_problem.empty())
        {
            std::vector<int> all = Watchable();
            if (!all.empty()) StartWatching(all[0]);
        }
        return;
    }
    if (!RoundOn()) { Stop("the round's fights are over", false); return; }
    const pvp::OrgState &st = Org().State();
    const pvp::OrgPairing *mine = st.PairingOf(Org().MyId());
    bool tournament = st.round.kind == pvp::OrgRoundKind::Tournament;
    // (the tournament: from the betting for our fight on - the run for it has to be started again, before the fight)
    bool ourFightOn = mine && !mine->done && (!tournament || (st.round.current < st.round.pairings.size() && &st.round.pairings[st.round.current] == mine));
    if (!Org().Me().eliminated && ourFightOn) { Stop("our own fight goes on", false); return; }

    uint64_t now = pvp::NowMs();
    if (g_stage == ST_BUILD)
    {
        int r = PvpOrgRunWithShip(st.players[g_watch].ship, false);
        if (r < 0 || now - g_since > 25000)
        {
            g_problem = r < 0 ? "this copy could not start a run with " + st.players[g_watch].ship : "the run with the watched ship did not start in time";
            Stop(g_problem, !Org().Me().eliminated);
            return;
        }
        if (r == 0) return;
        int b = Begin();
        if (b == 0) return; // (the AI ship's blueprint comes with the feed, every two seconds)
        if (b < 0) { Stop("couldn't put the fight up: " + g_problem, !Org().Me().eliminated); return; }
        g_stage = ST_WATCH;
        g_since = now;
        Net().Note("spectate: " + FightName(g_watch) + " is up - playing the host's messages");
        return;
    }

    // Watching. The fight decided: its end is shown for a moment, then the next fight, or stop.
    const pvp::OrgPairing *pr = st.PairingOf(g_watch);
    if (!pr || pr->done)
    {
        if (!g_doneSince) g_doneSince = now;
        if (now - g_doneSince > 4000)
        {
            std::vector<int> all = Watchable();
            if (all.empty()) Stop("no fight left to watch", !Org().Me().eliminated);
            else StartWatching(all[0]);
        }
    }
    else g_doneSince = 0;
}

void PvpSpectateRender()
{
    g_btns.clear();
    if (g_stage == ST_OFF) return;
    const pvp::OrgState &st = Org().State();
    if (g_stage == ST_BUILD)
    {
        // (the hangar and the run starting are no sight: covered)
        CSurface::GL_DrawRect(0.f, 0.f, 1280.f, 720.f, GL_Color(0.f, 0.f, 0.f, 1.f));
        pvpui::Window(440, 300, 400, 120);
        pvpui::PrintCentre(pvpui::F_HEAD, 640, 326, "WATCHING  " + FightName(g_watch), pvpui::White());
        pvpui::PrintCentre(pvpui::F_TEXT, 640, 352, "tuning in...", pvpui::Dim());
        BarButton(580, 380, 120, 28, "STOP", 3);
        CSurface::GL_SetColor(COLOR_WHITE);
        return;
    }
    // The bar takes the round strip's place at the top (it was under it, over the enemy window's hull and shield
    // bars - Robert, 2026-12-16): whose fight, switch fight, the other side's view, stop.
    // (x from 380: left of it is our hull bar)
    const int x = 380, y = 2, w = 580, h = 28;
    Box(x, y, w, h);
    const pvp::OrgPairing *pr = st.PairingOf(g_watch);
    std::string what = "WATCHING  " + FightName(g_watch);
    if (pr && pr->done) what += pr->winner == pvp::ORG_BOTH ? "  -  both lost" : pr->winner < pvp::ORG_MAX_PLAYERS ? "  -  " + st.players[pr->winner].name + " won" : std::string();
    else if (!g_fedWhole) what += "  -  tuning in...";
    else if (pvp::NowMs() - g_lastFedAt > 3000) what += "  -  (no news from that fight)";
    pvpui::Print(pvpui::F_TEXT, x + 10, y + 7, what, pvpui::White());
    int bx = x + w - 4;
    BarButton(bx -= 66, y + 2, 64, 24, "STOP", 3);
    // A player fight: the other player's side of it (their ship on the left, as their own screen shows it).
    if (g_other >= 0 && !(pr && pr->done)) BarButton(bx -= 92, y + 2, 88, 24, "SWAP SIDE", 4);
    if (Watchable().size() > 1)
    {
        BarButton(bx -= 34, y + 2, 32, 24, ">", 2);
        BarButton(bx -= 34, y + 2, 32, 24, "<", 1);
    }
    CSurface::GL_SetColor(COLOR_WHITE);
}

bool PvpSpectateMouseDown(int x, int y)
{
    if (g_stage == ST_OFF) return false;
    for (const Btn &b : g_btns)
    {
        if (x < b.x || x >= b.x + b.w || y < b.y || y >= b.y + b.h) continue;
        if (b.act == 1) Step(-1);
        else if (b.act == 2) Step(1);
        else if (b.act == 4) { if (g_other >= 0) StartWatching(g_other); }
        else Stop("STOP", RoundOn() && !Org().Me().eliminated);
        return true;
    }
    return true; // (you watch: nothing in the game takes a click)
}

bool PvpSpectateRightDown()
{
    return g_stage != ST_OFF; // (nor a right click)
}

bool PvpSpectateKeyDown(int key)
{
    if (g_stage == ST_OFF) return false;
    if (key == 27) { Stop("Esc", RoundOn() && !Org().Me().eliminated); return true; }
    if (key == 276) { Step(-1); return true; } // left
    if (key == 275) { Step(1); return true; }  // right
    return true;
}

void PvpSpectateTestState(pvp::JOut &j)
{
    j.Obj();
    j.K("problem").S(g_problem).K("watching").I(g_watch).K("stage").S(g_stage == ST_OFF ? "off" : g_stage == ST_BUILD ? "starting a run" : "watching");
    j.K("opponent").I(g_other).K("fight_host").I(g_host).K("host_side").B(g_host >= 0 && g_host == g_watch);
    j.K("messages_played").I(g_fed).K("whole_frames").I(g_fedWhole).K("last_message_ms_ago").I(g_lastFedAt ? (long long)(pvp::NowMs() - g_lastFedAt) : -1);
    j.K("feed_open").B(Net().Spectating()).K("sending").B(g_wasWatched || g_aiRecording).K("ai_fight_recorded").B(g_aiRecording).K("messages_sent").I(g_tapSent);
    j.K("ai").B(g_ai).K("ai_ship").S(g_aiShip);
    j.K("watchable").Arr();
    for (int id : Watchable()) j.I(id);
    j.EndArr();
    j.EndObj();
}
