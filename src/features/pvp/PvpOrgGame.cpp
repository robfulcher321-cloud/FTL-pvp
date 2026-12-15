// FTL PvP - an organised game inside FTL (0.14, organiser protocol 1).
//
// What the player sees, all in FTL's main menu:
//
//   HOST GAME / JOIN GAME   FTL's own menu, which in a PvP run reads HOST GAME, JOIN
//                           GAME, OPTIONS, QUIT (MenuLayout, near the end of this file)
//   join                    the games found on the local network (ZeroTier /
//                           Radmin count as one), click one; or an address
//   lobby                   the slots with every player's name, colour and
//                           ready state; your name; your colour (eight to
//                           pick from, one each); the host's settings
//                           (players, rounds, starting scrap, draft); kick;
//                           READY / START GAME
//   draft                   three ships each: picture, name, value, the scrap
//                           you would start with; pick one
//   round                   the run starts by itself with the ship picked;
//                           from there it is the shop and the fight that
//                           existed before (PvpLobby.cpp, PvpArena.cpp), with
//                           the organiser as the shop's host for everybody
//
// What this file does under that: it owns this copy's pvp::Organiser, starts
// and stops the fight link (pvp::Session) the organiser asks for, reports the
// fight's result, hands the shop's messages to PvpLobby.cpp, gives every
// player its colour in a fight (name tag: PvpLobby.cpp; crew outline: the
// hook at the end), and works out what a ship is worth from the game's
// blueprints (PvpShipValue.h).
//
// Everything drawn is in FTL's own 1280 x 720 frame, with FTL's own look:
// its window frame, button colours and fonts (PvpUi.h, pvp/UI_REDESIGN.md).

#include "Global.h"
#include "Colors.h"
#include "CustomShipSelect.h"
#include "CustomDamage.h"
#include "features/pvp/PvpGame.h"
#include "features/pvp/PvpUi.h"
#include "CustomColors.h"
#include "features/pvp/PvpLobby.h"
#include "features/pvp/PvpOrgGame.h"
#include "features/pvp/PvpSpectate.h"
#include "features/pvp/PvpShipValue.h"
#include "features/pvp/net/PvpTestJson.h"

#include <algorithm>
#include <cmath>
#include <set>
#include <cstdio>
#include <cstring>
#include <map>

#ifdef _WIN32
#include <windows.h>
#endif

using pvp::OrgPhase;
using pvp::OrgPlayer;
using pvp::OrgState;

namespace
{
    pvp::Organiser g_org;
    pvp::Config g_cfg;
    pvp::LanGameList *g_list = nullptr;
    bool g_on = false;              // a PvP run (not Solo, not mode=off)
    bool g_joinOpen = false;
    std::string g_name, g_address;  // the two text fields
    int g_edit = 0;                 // 0 none, 1 the name, 2 the address
    std::string g_note;
    uint64_t g_noteAt = 0;
    pvp::OrgSettings g_hostSet;     // what Host game starts with (the config's, then whatever the host last set)
    // The round this copy has acted on.
    uint32_t g_runRound = 0, g_listenSent = 0;
    uint64_t g_linkRound = 0, g_resultRound = 0; // per fight (FightKey): the round-robin tournament has several fights per player
    uint64_t g_runFightKey = 0; // the fight (FightKey) this run of ours has fought, 0: none yet
    // The end of our fight, held on screen (Robert, 2026-12-04: "no explosion or victory message, it just cuts
    // straight back to the hangar"): the ships stay up with VICTORY / DEFEAT for END_HOLD_MS before the run is left.
    const uint64_t END_HOLD_MS = 4500;
    uint32_t g_overKey = 0;   // the round whose fight of ours has ended
    uint64_t g_overAt = 0;
    int g_overResult = 0;     // 1 won, -1 lost, 2 both lost
    int g_runStep = 0;
    uint64_t g_runStepAt = 0;
    bool g_linkStarted = false;
    uint32_t g_seenRevision = 0;
    // The draft's INFO: FTL's own hangar, opened on one of the ships offered, as a preview (-1 = not previewing).
    int g_preview = -1;

    pvp::Session &Net() { return PvpGetSession(); }
    CApp *App() { return G_ ? G_->GetCApp() : nullptr; }
    void Note(const std::string &s) { Net().Note(s); }
    void Say(const std::string &s) { g_note = s; g_noteAt = pvp::NowMs(); }
    uint32_t RoundKey() { return g_org.State().gameId * 31u + g_org.State().draftNo * 1000u + g_org.State().round.number; }

    GL_Color ColourOf(int c, float alpha = 1.f)
    {
        const pvp::OrgColour &o = pvp::ORG_PALETTE[c & 7];
        return GL_Color(o.r / 255.f, o.g / 255.f, o.b / 255.f, alpha);
    }

    // ------------------------------------------------------------ what a ship is worth

    int ReactorBarCost(const std::string &ship, int level)
    {
        // CustomReactor.cpp, ReactorButton::OnClick: the price of the bar after `level`.
        const CustomShipDefinition &def = CustomShipSelect::GetInstance()->GetDefinition(ship);
        const std::vector<int> &prices = def.reactorPrices;
        int col = level / 5 + 1;
        if (col >= 0 && col < (int)prices.size() && prices[col] >= 0) return prices[col];
        return (prices.empty() ? 15 : prices[0]) + (col - 1) * def.reactorPriceIncrement;
    }

    bool ShipInput(const std::string &ship, pvp::ShipValueInput &in, ShipBlueprint **out = nullptr)
    {
        BlueprintManager *bm = G_->GetBlueprints();
        ShipBlueprint *sb = bm->GetShipBlueprint(ship, -1);
        if (!sb || sb->blueprintName != ship) return false;
        if (out) *out = sb;
        for (const std::string &w : sb->weapons) { auto it = bm->weaponBlueprints.find(w); in.weaponCosts.push_back(it == bm->weaponBlueprints.end() ? 0 : it->second.desc.cost); }
        for (const std::string &d : sb->drones) { auto it = bm->droneBlueprints.find(d); in.droneCosts.push_back(it == bm->droneBlueprints.end() ? 0 : it->second.desc.cost); }
        // An augment with no use in one fight counts 0 (PvpShipValue.h, ShipValueAugmentCounts); it stays in the count.
        auto augCost = [bm](const std::string &a) -> int {
            auto it = bm->augmentBlueprints.find(a);
            return it == bm->augmentBlueprints.end() || !pvp::ShipValueAugmentCounts(a) ? 0 : it->second.desc.cost;
        };
        for (const std::string &a : sb->augments) in.augmentCosts.push_back(augCost(a));
        const CustomShipDefinition &def = CustomShipSelect::GetInstance()->GetDefinition(ship);
        for (const auto &h : def.hiddenAugs)
        {
            for (int k = 0; k < h.second && k < 8; ++k) in.augmentCosts.push_back(augCost(h.first));
        }
        for (int type : sb->systems)
        {
            auto ti = sb->systemInfo.find(type);
            if (ti == sb->systemInfo.end()) continue;
            pvp::ShipValueSystem s;
            s.name = ShipSystem::SystemIdToName(type);
            s.level = std::max(1, ti->second.powerLevel);
            if (SystemBlueprint *sys = bm->GetSystemBlueprint(s.name))
            {
                s.buyCost = sys->desc.cost;
                s.soldAtLevel = std::max(1, sys->startPower);
                s.upgradeCosts = sys->upgradeCosts;
            }
            in.systems.push_back(s);
        }
        for (int l = 0; l < sb->maxPower && l < 60; ++l) in.reactorBarCosts.push_back(ReactorBarCost(ship, l));
        auto crewCost = [bm](const std::string &race) -> int {
            auto it = bm->crewBlueprints.find(race);
            return it == bm->crewBlueprints.end() ? 0 : it->second.desc.cost;
        };
        // The blueprint's <crewCount amount class>: one entry per crew member in defaultCrew; named ones in customCrew.
        for (const std::string &race : sb->defaultCrew) in.crewCosts.push_back(crewCost(race));
        for (const CrewBlueprint &c : sb->customCrew) in.crewCosts.push_back(crewCost(c.name));
        for (const CrewPlacementDefinition &c : def.crewList)
        {
            if (!c.isList) { in.crewCosts.push_back(crewCost(c.species)); continue; }
            // One of a list, picked when the run starts: the list's average.
            std::vector<std::string> races = bm->GetBlueprintList(c.species);
            long sum = 0;
            for (const std::string &r : races) sum += crewCost(r);
            in.crewCosts.push_back(races.empty() ? 0 : (int)(sum / (long)races.size()));
        }
        in.hull = sb->health;
        in.missiles = sb->missiles;
        in.droneParts = sb->drone_count;
        in.fuel = def.startingFuel >= 0 ? def.startingFuel : 16;
        ItemBlueprint *mi = bm->GetItemBlueprint("missiles"), *dr = bm->GetItemBlueprint("drones"), *fu = bm->GetItemBlueprint("fuel");
        if (mi && mi->desc.cost > 0) in.missilePrice = mi->desc.cost;
        if (dr && dr->desc.cost > 0) in.dronePartPrice = dr->desc.cost;
        if (fu && fu->desc.cost > 0) in.fuelPrice = fu->desc.cost;
        return true;
    }

    struct ShipRow { std::string ship, name, cls; pvp::ShipValue v; pvp::ShipValueInput in; };

    // Every ship and layout the hangar offers in PvP (all of them: PvpLobby.cpp "every ship in the hangar").
    const std::vector<ShipRow> &AllShips()
    {
        static std::vector<ShipRow> rows;
        static bool done = false;
        if (done) return rows;
        done = true;
        std::vector<std::string> names;
        static const char *suffix[3] = { "", "_2", "_3" };
        CustomShipSelect *sel = CustomShipSelect::GetInstance();
        ScoreKeeper *sk = G_->GetScoreKeeper();
        if (sk && !(sel && sel->hideFirstPage))
            for (int i = 0; i < 10; ++i)
            {
                std::string base = sk->GetShipBlueprint(i);
                if (base.empty()) continue;
                for (int v = 0; v < 3; ++v) names.push_back(base + suffix[v]);
            }
        for (int i = 0; sel && i < (int)sel->customShipOrder.size(); ++i)
            if (ShipButtonDefinition *def = sel->GetOrderedShipButtonDefinition(i))
                for (int v = 0; v < 3; ++v)
                    if (def->VariantExists(v)) names.push_back(def->name + suffix[v]);
        for (const std::string &n : names)
        {
            bool have = false;
            for (const ShipRow &r : rows) if (r.ship == n) have = true;
            if (have) continue;
            ShipRow row;
            ShipBlueprint *sb = nullptr;
            if (!ShipInput(n, row.in, &sb)) continue;
            row.ship = n;
            row.name = sb->name.GetText();
            row.cls = sb->shipClass.GetText();
            row.v = pvp::ComputeShipValue(row.in);
            row.v.correction = pvp::ShipValueCorrection(n);
            rows.push_back(row);
        }
        return rows;
    }

    std::vector<pvp::OrgOffer> DraftPool()
    {
        std::vector<pvp::OrgOffer> pool;
        for (const ShipRow &r : AllShips())
        {
            pvp::OrgOffer o;
            o.ship = r.ship;
            o.name = r.cls.empty() ? r.name : r.cls;
            o.value = r.v.Total();
            pool.push_back(o);
        }
        return pool;
    }

    // ------------------------------------------------------------ host, join, leave

    pvp::Organiser::Identity Identity()
    {
        pvp::Organiser::Identity id;
        id.hello = Net().Mine();
        id.hello.resumeRole = 0; id.hello.resumeFight = 0; id.hello.orgGame = 0; id.hello.orgPlayer = 0;
        id.name = g_name;
        id.wantColour = 0;
        return id;
    }

    void StopList()
    {
        if (g_list) { g_list->Stop(); delete g_list; g_list = nullptr; }
    }

    void ResetRound()
    {
        g_runRound = g_linkRound = g_resultRound = g_listenSent = 0;
        g_runStep = 0;
        if (g_linkStarted) { Net().Park("left the organised game"); g_linkStarted = false; }
    }

    bool DoHost(std::string &err)
    {
        if (!g_on) { err = "not a PvP run"; return false; }
        if (!Net().Hashed()) { err = "still checking the game data - try again in a moment"; return false; }
        Net().Park("hosting a game");
        ResetRound();
        if (!g_org.Host(g_cfg.LobbyPort(), Identity(), g_hostSet, g_cfg.gameName)) { err = g_org.Problem(); return false; }
        g_joinOpen = false;
        StopList();
        return true;
    }

    bool DoJoin(const std::string &addrIn, std::string &err)
    {
        if (!g_on) { err = "not a PvP run"; return false; }
        if (!Net().Hashed()) { err = "still checking the game data - try again in a moment"; return false; }
        std::string addr = addrIn;
        int port = g_cfg.LobbyPort();
        size_t colon = addr.rfind(':');
        if (colon != std::string::npos) { int p = std::atoi(addr.c_str() + colon + 1); if (p > 0 && p < 65536) port = p; addr = addr.substr(0, colon); }
        if (addr.empty()) { err = "type the host's address first (for example 10.147.17.5)"; return false; }
        Net().Park("joining a game");
        ResetRound();
        if (!g_org.Join(addr, (uint16_t)port, Identity())) { err = g_org.Problem(); return false; }
        return true;
    }

    void DoLeave(const std::string &why)
    {
        g_org.Leave(why);
        ResetRound();
    }

    void OpenJoin()
    {
        g_joinOpen = true;
        g_org.ClearProblem();
        if (!g_list) g_list = new pvp::LanGameList(g_cfg.LobbyPort());
        if (!g_list->Start()) Say("Can't look for games: " + g_list->Problem());
        else
        {
            std::string asked;
            for (const std::string &a : pvp::UdpSocket::LocalAddresses()) asked += " " + a;
            Note("org: looking for games on UDP port " + std::to_string(g_cfg.LobbyPort()) + "; this PC's networks:" + (asked.empty() ? " (none found - only this PC)" : asked));
        }
    }

    // ------------------------------------------------------------ the fight link and the run

    bool ResolveShip(const std::string &name, int &id, int &variant)
    {
        if (CustomShipSelect *sel = CustomShipSelect::GetInstance())
        {
            std::pair<int, int> r = sel->GetShipIdAndVariantFromName(name);
            if (r.first >= 0) { id = r.first + 100; variant = r.second; return true; }
        }
        if (ScoreKeeper *sk = G_->GetScoreKeeper())
        {
            std::pair<int, int> r = sk->GetShipId(name);
            if (r.first >= 0) { id = r.first; variant = r.second; return true; }
        }
        return false;
    }

    // The drafted ship's run starts by itself: the menu's NEW GAME, the ship, the hangar's START.
    bool WeLost();
    // Ship `id`'s own crew are all gone: none alive aboard either ship, none waiting in its clone bay.
    bool CrewGone(int id)
    {
        int alive = 0;
        for (int s = 0; s < 2; ++s)
            if (ShipManager *sm = G_->GetShipManager(s))
                for (CrewMember *c : sm->vCrewList)
                    if (c && c->iShipId == id && !c->bDead && !c->IsDrone() && !c->bOutOfGame) ++alive;
        if (alive > 0) return false;
        std::vector<CrewMember*> clones;
        G_->GetCrewFactory()->GetCloneReadyList(clones, id == 0);
        return clones.empty();
    }
    void FightOver(int result)
    {
        if (g_overKey == PvpArenaFightNo()) return;
        g_overKey = PvpArenaFightNo();
        g_overAt = pvp::NowMs();
        g_overResult = result;
    }
    // (the arena showing a fight we watch is not a fight of ours)
    bool InArenaFight() { return (PvpArenaFighting() && !PvpSpectateArena()) || PvpArenaAiFighting(); }
    bool HoldingEnd()
    {
        if (!InArenaFight()) return false;
        // The next round came before this copy knew how its fight ended (the last fight of a round: the organiser
        // moves on at once): the end is shown now, as this copy sees it.
        if (g_overKey != PvpArenaFightNo())
        {
            ShipManager *mine = G_->GetShipManager(0), *theirs = G_->GetShipManager(1);
            bool lost = (mine && mine->bDestroyed) || WeLost();
            bool won = theirs && theirs->bDestroyed;
            FightOver(lost && won ? 2 : lost ? -1 : won ? 1 : (g_org.Me().winStreak > 0 ? 1 : -1));
        }
        return pvp::NowMs() - g_overAt < END_HOLD_MS;
    }

    void StepRunStart()
    {
        const OrgState &st = g_org.State();
        const OrgPlayer &me = g_org.Me();
        if (st.phase != OrgPhase::Playing || me.ship.empty() || me.eliminated || g_runRound == RoundKey()) return;
        if (PvpSpectateBusy()) return; // (it ends when the round's fights are over: then our own run)
        CApp *app = App();
        WorldManager *world = G_->GetWorld();
        if (!app || !world) return;
        uint64_t now = pvp::NowMs();
        if (now - g_runStepAt < 150) return;
        ShipBuilder &hangar = app->menu.shipBuilder;
        if (!app->menu.bOpen)
        {
            // In a run already (the last round's fight): out of it first, by the Esc menu's "hangar" - once the
            // end of that fight has been on screen for a moment.
            if (HoldingEnd()) return;
            if (g_runStep == 0 && world->bStartedGame && app->gui)
            {
                if (app->gui->gameover) app->gui->gameOverScreen.command = 6; else app->gui->menuBox.command = 6;
                g_runStep = 1; g_runStepAt = now;
            }
            return;
        }
        if (!hangar.bOpen) { app->menu.OpenShipBuilder(); g_runStep = 1; g_runStepAt = now; return; }
        if (!hangar.currentShip) return;
        if (hangar.currentShip->myBlueprint.blueprintName != me.ship)
        {
            int id = -1, variant = 0;
            if (!ResolveShip(me.ship, id, variant)) { Say("This copy has no ship '" + me.ship + "'."); Note("org: the hangar has no ship '" + me.ship + "'"); g_runRound = RoundKey(); return; }
            hangar.SwitchShip(id, variant);
            g_runStepAt = now;
            if (!hangar.currentShip || hangar.currentShip->myBlueprint.blueprintName != me.ship)
            {
                if (++g_runStep > 20) { Note("org: the hangar would not switch to " + me.ship); g_runRound = RoundKey(); }
            }
            return;
        }
        Note("org: round " + std::to_string(st.round.number) + ": starting the run with the drafted ship " + me.ship + " (scrap " + std::to_string(me.scrap) + ")");
        hangar.Finish();
        g_runRound = RoundKey();
        g_runFightKey = 0; // (a new run: no fight fought in it yet)
        g_runStep = 0;
        g_runStepAt = now;
    }

    // Spectating (PvpSpectate.cpp): a run with another player's ship - out of the run we are in (once the end of
    // our own fight has been on screen), into the hangar, that ship, START. As StepRunStart, a step a frame.
    int RunWithShip(const std::string &ship, bool restart)
    {
        static int step = 0, tries = 0;
        static uint64_t at = 0;
        if (restart) { step = 0; tries = 0; at = 0; }
        CApp *app = App();
        WorldManager *world = G_->GetWorld();
        if (!app || !world) return 0;
        uint64_t now = pvp::NowMs();
        if (now - at < 150) return 0;
        ShipBuilder &hangar = app->menu.shipBuilder;
        if (step == 3)
        {
            if (!app->menu.bOpen && world->bStartedGame && world->playerShip && world->playerShip->shipManager && world->playerShip->shipManager->myBlueprint.blueprintName == ship) return 1;
            return now - at > 10000 ? -1 : 0;
        }
        if (!app->menu.bOpen)
        {
            if (HoldingEnd()) return 0;
            if (world->bStartedGame && app->gui && (step == 0 || now - at > 4000))
            {
                if (app->gui->gameover) app->gui->gameOverScreen.command = 6; else app->gui->menuBox.command = 6;
                step = 1; at = now;
            }
            return 0;
        }
        if (!hangar.bOpen) { app->menu.OpenShipBuilder(); step = 1; at = now; return 0; }
        if (!hangar.currentShip) return 0;
        if (hangar.currentShip->myBlueprint.blueprintName != ship)
        {
            int id = -1, variant = 0;
            if (!ResolveShip(ship, id, variant)) { Note("spectate: the hangar has no ship '" + ship + "'"); return -1; }
            hangar.SwitchShip(id, variant);
            at = now;
            return ++tries > 20 ? -1 : 0;
        }
        hangar.Finish();
        step = 3; at = now;
        return 0;
    }

    // Out of a run to the main menu (the Esc menu's "hangar", or the game-over screen's): the round screen and the
    // end of the game are drawn there.
    void LeaveRunToMenu()
    {
        CApp *app = App();
        WorldManager *world = G_->GetWorld();
        if (!app || !world) return;
        static uint64_t last = 0;
        uint64_t now = pvp::NowMs();
        if (now - last < 1000) return;
        if (app->menu.bOpen)
        {
            if (app->menu.shipBuilder.bOpen && g_preview < 0) { last = now; app->menu.shipBuilder.Close(); } // (the hangar hides our screens)
            return;
        }
        if (!world->bStartedGame || !app->gui) return;
        if (HoldingEnd()) return;
        last = now;
        // The Esc menu's "main menu" (or the game-over window's).
        if (app->gui->gameover) app->gui->gameOverScreen.command = 5; else app->gui->menuBox.command = 5;
    }

    // How well a ship comes out of a fight, 0 - 1000: the measure of a stomp (the loser's meta HP damage scales
    // with the WINNER's condition, like TFT counting the winner's units left) and the time limit's tiebreak.
    // Weights (Robert, 2026-12-03: crew builds win without hull damage, hazards count a little):
    //   hull left 35 %, crew alive 20 %, crew health 20 % (dead = 0), systems' health 15 %, free of fires and
    //   breaches 10 %. Crew are counted wherever they are (aboard the other ship too); the crew a ship had at the
    //   start of the fight is the most seen during it.
    struct CrewStart { int count = 0; float hp = 0.f; };
    CrewStart g_crewStart[2];
    uint32_t g_crewStartRound = 0;
    void CountCrew(int ship, int &alive, float &hp)
    {
        alive = 0; hp = 0.f;
        std::set<CrewMember*> seen; // (a boarder may be listed by both ships)
        for (int s = 0; s < 2; ++s)
        {
            ShipManager *m = G_->GetShipManager(s);
            if (!m) continue;
            for (CrewMember *c : m->vCrewList)
                if (c && c->iShipId == ship && !c->bDead && !c->IsDrone() && seen.insert(c).second) { ++alive; hp += std::max(0.f, c->health.first); }
        }
        // Crew waiting in their clone bay are not lost yet: alive, at 0 health. Only a clone the bay loses (off
        // for 3 s without Backup DNA: FTL takes it out of the queue) is a crew death (Robert, 2026-12-03).
        std::vector<CrewMember*> queue;
        G_->GetCrewFactory()->GetCloneReadyList(queue, ship == 0);
        for (CrewMember *c : queue) if (c && c->iShipId == ship && seen.insert(c).second) ++alive;
    }
    void NoteCrewStart()
    {
        if (g_crewStartRound != RoundKey()) { g_crewStartRound = RoundKey(); g_crewStart[0] = g_crewStart[1] = CrewStart(); }
        for (int s = 0; s < 2; ++s)
        {
            int alive; float hp;
            CountCrew(s, alive, hp);
            g_crewStart[s].count = std::max(g_crewStart[s].count, alive);
            g_crewStart[s].hp = std::max(g_crewStart[s].hp, hp);
        }
    }
    int Condition(int ship)
    {
        ShipManager *m = G_->GetShipManager(ship);
        if (!m || m->bDestroyed) return 0;
        double hull = m->ship.hullIntegrity.second > 0 ? std::max(0, m->ship.hullIntegrity.first) / (double)m->ship.hullIntegrity.second : 0.0;
        int alive; float hp;
        CountCrew(ship, alive, hp);
        const CrewStart &cs = g_crewStart[ship & 1];
        double crewAlive = cs.count > 0 ? std::min(1.0, alive / (double)cs.count) : 1.0; // (a ship without crew: an automated one)
        double crewHp = cs.hp > 0.f ? std::min(1.0, hp / (double)cs.hp) : 1.0;
        double sys = 0.0; int n = 0;
        for (ShipSystem *x : m->vSystemList) if (x && x->healthState.second > 0) { sys += std::max(0, x->healthState.first) / (double)x->healthState.second; ++n; }
        sys = n ? sys / n : 1.0;
        int rooms = std::max(1, (int)m->ship.vRoomList.size());
        int hazards = m->GetFireCount() + (int)m->ship.GetHullBreaches(true).size();
        double clean = 1.0 - std::min(1.0, hazards / (double)rooms);
        double score = 0.35 * hull + 0.20 * crewAlive + 0.20 * crewHp + 0.15 * sys + 0.10 * clean;
        return std::max(0, std::min(1000, (int)(score * 1000.0 + 0.5)));
    }
    // How close a ship came to losing: its LOWEST condition during the fight. The stomp is measured with this,
    // not with the condition at the end - so a winner who has the other side beaten gains nothing by stalling to
    // repair, put out fires, heal or clone before finishing it (Robert, 2026-12-03).
    int g_lowest[2] = { 1000, 1000 };
    uint32_t g_lowestRound = 0;
    uint64_t g_lowestAt = 0, g_fightSeenAt = 0;
    void SampleLowest()
    {
        uint64_t now = pvp::NowMs();
        if (g_lowestRound != RoundKey()) { g_lowestRound = RoundKey(); g_lowest[0] = g_lowest[1] = 1000; g_fightSeenAt = now; }
        if (now - g_fightSeenAt < 2000 || now - g_lowestAt < 250) return; // (the ships settle first; four looks a second)
        g_lowestAt = now;
        for (int s = 0; s < 2; ++s) if (G_->GetShipManager(s)) g_lowest[s] = std::min(g_lowest[s], Condition(s));
    }
    int Lowest(int ship) { SampleLowest(); return std::min(g_lowest[ship & 1], Condition(ship)); }

    // FTL's own verdict on this copy's ship: destroyed, or game over - its whole crew dead with nobody left to clone
    // (CommandGui::CheckGameover: the same rule as a normal run, clone bay and Backup DNA included).
    bool WeLost()
    {
        ShipManager *mine = G_->GetShipManager(0);
        if (mine && mine->bDestroyed) return true;
        CApp *app = App();
        return app && app->gui && app->gui->gameover;
    }

    // ---- sudden death (Robert, 2026-12-03, instead of a time limit): after the settings' fightSeconds (5 min) of
    // a fight an anti-ship battery fires at BOTH ships - FTL's own ASB shot (PDS_SHOT, from the planet), through
    // shields - one shot at each every 8 s, twice as often every minute after (4 s, 2 s, 1 s ...) until a ship is
    // down. Counted in fight time (an AI fight's pause stops it). In a player fight the fight's host fires; the
    // shots reach the guest like any projectile no weapon fired (PvpCombat.cpp EV_SPAWN). The stomp counts the
    // battery's damage like any other: it is part of the fight.
    struct FightClock { uint64_t key = 0, lastTick = 0; double secs = 0.0, next = 0.0; int shots = 0, landed[2] = { 0, 0 }, direct[2] = { 0, 0 }; };
    FightClock g_clock;
    // Every battery shot hits (Robert, 2026-12-05: "make it hit guaranteed"). Seen 2026-12-05: 39 shots at each
    // ship, 10 hit one and 4 the other. Not evasion (a battery shot's CollisionCheck calls DamageArea with forceHit):
    // a shot that starts beyond the edge of its ship's window (about 800 px out) is deleted by FTL in its first frame,
    // and with the planet towards a corner most of them started there. Now the shots start inside the window, both
    // of a volley the same distance from where they land; and a shot that is gone before it got there (anything
    // else that removes it) does its damage anyway, directly at its target point.
    struct BatteryShot { Projectile *p; int selfId; int ship; Pointf to; Damage dmg; bool passed; };
    std::vector<BatteryShot> g_battery;
    uint64_t FightKey()
    {
        const OrgState &st = g_org.State();
        return (uint64_t)RoundKey() * 64u + (st.round.kind == pvp::OrgRoundKind::Tournament ? (st.round.current & 63u) : 0u);
    }
    int SuddenDeathStart() { return std::max(10, (int)g_org.State().set.fightSeconds); }
    // 0 before sudden death, then 1, 2, 3 ... (each a minute; the battery's rate doubles with each).
    int SuddenDeathLevel() { return g_clock.secs < SuddenDeathStart() ? 0 : 1 + (int)((g_clock.secs - SuddenDeathStart()) / 60.0); }
    Point BatteryPlanet()
    {
        WorldManager *world = G_->GetWorld();
        if (!world) return Point(0, 0);
        SpaceManager &sm = world->space;
        // From the planet, as FTL's own battery (SpaceManager::UpdatePDS).
        return Point(sm.currentPlanet.x + sm.currentPlanet.w / 2 - sm.shipPosition.x, sm.currentPlanet.y + sm.currentPlanet.h / 2 - sm.shipPosition.y);
    }
    // How far back towards the planet a shot at `to` can start and still be inside its ship's window.
    float BatteryRoom(Pointf to, Point planet)
    {
        const float EDGE = 700.f; // (FTL deletes a projectile at about 800 px out)
        float dx = (float)planet.x - to.x, dy = (float)planet.y - to.y, len = std::sqrt(dx * dx + dy * dy);
        if (len < 1.f) { dx = 0.f; dy = -1.f; len = 1.f; }
        dx /= len; dy /= len;
        float room = 700.f;
        if (dx > 0.001f) room = std::min(room, (EDGE - to.x) / dx);
        if (dx < -0.001f) room = std::min(room, (-EDGE - to.x) / dx);
        if (dy > 0.001f) room = std::min(room, (EDGE - to.y) / dy);
        if (dy < -0.001f) room = std::min(room, (-EDGE - to.y) / dy);
        return std::max(60.f, room);
    }
    void FireBattery(int ship, Pointf to, float flight, Point planet)
    {
        WorldManager *world = G_->GetWorld();
        ShipManager *t = G_->GetShipManager(ship);
        WeaponBlueprint *bp = G_->GetBlueprints()->GetWeaponBlueprint("PDS_SHOT");
        if (!world || !t || t->bDestroyed || !bp) return;
        SpaceManager &sm = world->space;
        // Where it lands stays random; how far it flies doesn't: both shots of a volley start the same distance
        // from where they land, in the planet's direction, so both ships are hit at the same moment (Robert, 2026-12-04).
        float dx = (float)planet.x - to.x, dy = (float)planet.y - to.y, len = std::sqrt(dx * dx + dy * dy);
        if (len < 1.f) { dx = 0.f; dy = -1.f; len = 1.f; }
        Point from((int)(to.x + dx / len * flight), (int)(to.y + dy / len * flight));
        PDSFire *p = sm.CreatePDSFire(bp, from, to, ship, true);
        if (p)
        {
            p->damage.iShieldPiercing = 10; // (through shields, as the battery in a run)
            // FTL starts a battery shot in the space it reckons the point is in, and one that has to cross from one
            // ship's window to the other's arrives later (seen 2026-12-04: the same volley hit one ship 0.6 s after
            // the other). The whole flight is in the target's own window, from the same distance, for both.
            p->currentSpace = ship;
            p->position = Pointf((float)from.x, (float)from.y);
            p->last_position = p->position;
            p->startPoint = p->position;
            BatteryShot b;
            b.p = p; b.selfId = p->selfId; b.ship = ship; b.to = to; b.dmg = p->damage; b.passed = false;
            g_battery.push_back(b);
        }
        else
        {
            // (no projectile: the damage all the same)
            ++g_clock.direct[ship & 1];
            t->DamageArea(to, bp->damage, true);
        }
        if (++g_clock.shots == 1 || g_clock.shots % 50 == 0)
            Note("org: sudden death - the battery fires at both ships (" + std::to_string(g_clock.shots) + " shots so far, level " + std::to_string(SuddenDeathLevel()) +
                 "; landed " + std::to_string(g_clock.landed[0]) + " / " + std::to_string(g_clock.landed[1]) + ", of them done directly " +
                 std::to_string(g_clock.direct[0]) + " / " + std::to_string(g_clock.direct[1]) + ")");
    }
    // Every frame: a battery shot either reaches its point (FTL's own hit) or, if it is gone before that, its
    // damage is done here.
    void TrackBattery()
    {
        if (g_battery.empty()) return;
        WorldManager *world = G_->GetWorld();
        const std::vector<Projectile*> *live = world ? &world->space.projectiles : nullptr;
        for (size_t i = 0; i < g_battery.size();)
        {
            BatteryShot &b = g_battery[i];
            Projectile *p = nullptr;
            if (live)
                for (Projectile *q : *live)
                    if (q == b.p && q->selfId == b.selfId) { p = q; break; }
            if (p)
            {
                if (!b.passed && static_cast<PDSFire*>(p)->PDSFire::passedTarget) { b.passed = true; ++g_clock.landed[b.ship & 1]; }
                if (!b.passed) { ++i; continue; }
            }
            else if (!b.passed)
            {
                ShipManager *t = G_->GetShipManager(b.ship);
                if (t && !t->bDestroyed)
                {
                    ++g_clock.landed[b.ship & 1];
                    ++g_clock.direct[b.ship & 1];
                    Projectile *was = CustomDamageManager::currentProjectile;
                    CustomDamageManager::currentProjectile = nullptr;
                    bool hit = t->DamageArea(b.to, b.dmg, true);
                    CustomDamageManager::currentProjectile = was;
                    Note("org: sudden death - a battery shot at ship " + std::to_string(b.ship) + " was gone before it landed: its damage done directly (" + (hit ? "hit" : "no room there") + ")");
                }
            }
            g_battery.erase(g_battery.begin() + i);
        }
    }
    void TickSuddenDeath(bool fires)
    {
        uint64_t now = pvp::NowMs();
        if (g_clock.key != FightKey()) { g_clock = FightClock(); g_clock.key = FightKey(); g_clock.lastTick = now; g_battery.clear(); }
        double dt = std::min(0.25, (now - g_clock.lastTick) / 1000.0);
        g_clock.lastTick = now;
        CApp *app = App();
        bool paused = app && app->gui && app->gui->IsPaused();
        if (!paused) g_clock.secs += dt;
        if (fires) TrackBattery();
        int level = SuddenDeathLevel();
        if (!fires || level == 0 || paused) return;
        double every = std::max(0.25, 8.0 / (double)(1 << std::min(level - 1, 5)));
        if (g_clock.next <= 0.0) g_clock.next = g_clock.secs;
        if (g_clock.secs < g_clock.next) return;
        g_clock.next = g_clock.secs + every;
        // One volley: a shot at each ship, both from the same distance (the shorter of the two that fit).
        ShipManager *s0 = G_->GetShipManager(0), *s1 = G_->GetShipManager(1);
        if (!s0 || !s1) return;
        Point planet = BatteryPlanet();
        Pointf to0 = s0->GetRandomRoomCenter(), to1 = s1->GetRandomRoomCenter();
        float flight = std::min(BatteryRoom(to0, planet), BatteryRoom(to1, planet));
        FireBattery(0, to0, flight, planet);
        FireBattery(1, to1, flight, planet);
    }
    bool FightClockOn() { return g_clock.key == FightKey() && g_clock.key != 0 && (PvpArenaFighting() || PvpArenaAiFighting()) && !PvpSpectateArena(); }

    void ReportOnce(const OrgState &st, uint8_t winner, const std::string &how, int stomp = 500)
    {
        g_resultRound = FightKey();
        FightOver(winner == pvp::ORG_BOTH ? 2 : winner == (uint8_t)g_org.MyId() ? 1 : -1);
        ShipManager *mine = G_->GetShipManager(0);
        int missiles = mine ? mine->GetMissileCount() : -1, parts = mine ? mine->GetDroneCount() : -1;
        // (a player fight: the opponent's too - its copy may never report, see HostResult)
        ShipManager *theirs = PvpArenaFighting() ? G_->GetShipManager(1) : nullptr;
        int oppMissiles = theirs ? theirs->GetMissileCount() : -1, oppParts = theirs ? theirs->GetDroneCount() : -1;
        Note("org: round " + std::to_string(st.round.number) + ": " + how + " - reporting " +
             (winner == pvp::ORG_AI ? std::string("the AI") : winner == pvp::ORG_NOBODY ? std::string("nobody") : "player " + std::to_string(winner) + " '" + st.players[winner].name + "'") +
             " as the winner (its condition " + std::to_string(stomp / 10) + "%); " + std::to_string(missiles) + " missiles and " + std::to_string(parts) + " drone parts left");
        g_org.ReportResult(st.round.number, winner, missiles, parts, stomp, oppMissiles, oppParts);
    }

    void TickRound()
    {
        const OrgState &st = g_org.State();
        pvp::Session &net = Net();
        if (!g_org.InGame() || st.phase == OrgPhase::Lobby || st.phase == OrgPhase::Draft || st.phase == OrgPhase::Over)
        {
            // (not under a fight that is still on screen: the link goes when the player has left that run)
            if (g_linkStarted && !PvpArenaFighting()) { net.Park(g_org.InGame() ? "back in the lobby" : "left the organised game"); g_linkStarted = false; }
            g_linkRound = 0;
            if (g_org.InGame() && st.phase == OrgPhase::Over) LeaveRunToMenu(); // (the end of the game is shown in the menu)
            return;
        }
        int me = g_org.MyId();
        const pvp::OrgPairing *pair = st.PairingOf(me);
        int opp = st.OpponentOf(me);
        // The fight on screen when a round begins is the last round's (its end still showing): never this round's
        // result. 2026-12-15 game: round 5 began 8 ms after round 4's ghost fight was lost, and that lost fight was
        // reported again as round 5's AI fight (-22 meta HP while the round-5 fight had not begun; won later); and
        // a won AI fight was reported as the next round's ghost fight. A result only counts for a fight begun since.
        // (per fight, not per round: the round-robin tournament's next fight of ours begins while the last one's end
        // is still on screen)
        static uint64_t keySeen = 0;
        static unsigned staleFight = ~0u;
        if (FightKey() != keySeen) { keySeen = FightKey(); staleFight = PvpArenaFightNo(); }
        const bool fightOfThisRound = PvpArenaFightNo() != staleFight;
        bool tournament = st.round.kind == pvp::OrgRoundKind::Tournament;
        // Our fight decided (by either copy's report): the end is shown, whoever reported it. (The tournament: the
        // fight our run fought, which may no longer be the one that is on.)
        {
            const pvp::OrgPairing *fought = pair;
            if (tournament && g_runFightKey / 64u == (uint64_t)RoundKey() && (g_runFightKey % 64u) < st.round.pairings.size())
                fought = &st.round.pairings[g_runFightKey % 64u];
            if (fought && fought->done && InArenaFight())
                FightOver(fought->winner == pvp::ORG_BOTH ? 2 : fought->winner == (uint8_t)me ? 1 : -1);
        }
        // The tournament: our next fight, after one of ours in this run (a new run with the drafted ship, as after
        // watching - the fight's GO was the round's, long given).
        if (tournament && st.round.fighting && pair && !pair->done && st.round.current < st.round.pairings.size() &&
            &st.round.pairings[st.round.current] == pair && g_runFightKey != 0 && g_runFightKey != FightKey() &&
            g_runRound == RoundKey() && !PvpSpectateBusy() && !g_org.Me().eliminated)
        {
            Note("org: tournament: our next fight (" + std::to_string(st.round.current + 1) + ") - a new run for it");
            g_runRound = 0; g_runStep = 0; g_runFightKey = 0;
            // The last fight's link down now, before the new run enters its arena: its "we are in the arena" must
            // not go to the last opponent, and parking later would forget it (seen 2026-12-16 in a 3-copy test:
            // the new run told the old opponent, the next fight's host waited for it for ever).
            if (g_linkStarted) { net.Park("our next tournament fight"); g_linkStarted = false; }
            PvpLobbyGoOnceShopOpens();
        }
        if (g_org.Me().eliminated)
        {
            // Out of the game: no more runs; the round screen in the menu says how the others are doing.
            if (g_linkStarted && !PvpArenaFighting()) { net.Park("eliminated"); g_linkStarted = false; }
            if (!PvpArenaFighting() && !PvpArenaAiFighting() && !PvpSpectateBusy()) LeaveRunToMenu();
            return;
        }
        // The fight's time limit (the organiser's countdown): the ship with more hull left, in per cent, wins.
        // The tournament's fights come one after another: a pair's link only when its turn has come.
        bool ourTurn = !tournament || (st.round.fighting && !st.round.betting && st.round.current < st.round.pairings.size() && &st.round.pairings[st.round.current] == pair);
        if (st.phase == OrgPhase::Playing && pair && opp >= 0 && ourTurn)
        {
            // The fight link the organiser asks for: the pair's host listens and says where; the other calls.
            if (g_linkRound != FightKey())
            {
                // (the tournament's next fight with another player: StartLink says Bye on the last one's link and
                // keeps our arena ship, which the new link's handshake sends again; Park would forget it)
                if (pair->host == me)
                {
                    g_linkRound = FightKey();
                    g_linkStarted = true;
                    g_listenSent = 0;
                    net.StartLink(true, "", g_cfg.port, 8, st.gameId, me, opp);
                }
                else if (pair->hostPort)
                {
                    g_linkRound = FightKey();
                    g_linkStarted = true;
                    net.StartLink(false, g_org.FightAddress(*pair), pair->hostPort, 1, st.gameId, me, opp);
                }
            }
            if (pair->host == me && net.ListenPort() && pair->hostPort != net.ListenPort())
            {
                uint64_t now = pvp::NowMs();
                static uint64_t lastSent = 0;
                if (g_listenSent != net.ListenPort() || now - lastSent > 2000) { g_listenSent = net.ListenPort(); lastSent = now; g_org.ReportListening(st.round.number, net.ListenPort()); }
            }
            // The result, once: the ship that is destroyed (or whose crew is gone) has lost; an opponent who left
            // has lost; both ships down together: both lose. No time limit: sudden death ends every fight.
            // (the arena of a fight we are only watching is not ours: seen 2026-12-04, a new round began while this copy
            // still showed another player's won AI fight, and that was reported as our win of the new round's fight)
            if (PvpArenaFighting() && !PvpSpectateArena() && fightOfThisRound) g_runFightKey = FightKey(); // (this run has fought this fight)
            if (g_resultRound != FightKey() && !pair->done && fightOfThisRound && PvpArenaFighting() && !PvpSpectateArena())
            {
                NoteCrewStart();
                SampleLowest();
                TickSuddenDeath(Net().IsHost()); // (the fight's host fires; the shots reach the guest like any other)
                ShipManager *mine = G_->GetShipManager(0), *theirs = G_->GetShipManager(1);
                // A crew wiped out is judged by the fight's host only: it runs the real crew. The guest's own FTL
                // "game over" can come up while its crew are alive on the host (2026-12-04 test: a guest using the
                // Ex-Duskbringer's abilities reported its own crew dead and lost a fight it was still in).
                bool host = net.IsHost();
                static uint64_t theirCrewGoneSince = 0;
                bool theirCrewGone = host && CrewGone(1);
                if (!theirCrewGone) theirCrewGoneSince = 0; else if (!theirCrewGoneSince) theirCrewGoneSince = pvp::NowMs();
                bool weLost = host ? WeLost() : (mine && mine->bDestroyed);
                if (mine && mine->bDestroyed && theirs && theirs->bDestroyed) ReportOnce(st, pvp::ORG_BOTH, "both ships are destroyed: both lose", 500);
                else if (weLost) ReportOnce(st, (uint8_t)opp, mine && mine->bDestroyed ? "our ship is destroyed" : "our crew is dead (game over)", Lowest(1));
                else if (theirs && theirs->bDestroyed) ReportOnce(st, (uint8_t)me, "the opponent's ship is destroyed", Lowest(0));
                else if (theirCrewGone && pvp::NowMs() - theirCrewGoneSince > 2000) ReportOnce(st, (uint8_t)me, "the opponent's crew is dead (none left to clone)", Lowest(0));
                else if (net.PeerLeft()) ReportOnce(st, (uint8_t)me, "the opponent left the fight", Lowest(0));
            }
        }
        else if (st.phase == OrgPhase::Playing && pair && pair->b == pvp::ORG_NOBODY && (!tournament || (ourTurn && pair->ghost != pvp::ORG_NOBODY)))
        {
            // An AI fight on this copy (PvpArena.cpp put the enemy up after GO).
            if (g_linkStarted && !PvpArenaFighting()) { net.Park("an AI round"); g_linkStarted = false; }
            if (g_resultRound != FightKey() && !pair->done && fightOfThisRound && PvpArenaAiFighting())
            {
                NoteCrewStart();
                SampleLowest();
                TickSuddenDeath(true);
                ShipManager *mine = G_->GetShipManager(0), *theirs = G_->GetShipManager(1);
                static int crewAtStart = -1;
                static uint32_t crewRound = 0;
                if (crewRound != RoundKey() && theirs) { crewRound = RoundKey(); crewAtStart = theirs->CountCrew(false); }
                // The enemy's crew dead, and none of them waiting in its clone bay (an AI ship clones too, as in a
                // run): held for 2 s, so a clone that is about to come back does.
                std::vector<CrewMember*> clones;
                if (theirs) G_->GetCrewFactory()->GetCloneReadyList(clones, false);
                static uint64_t deadSince = 0;
                bool deadNow = theirs && crewAtStart > 0 && theirs->CountCrew(false) == 0 && clones.empty() && pvp::NowMs() - PvpArenaFightSince() > 3000;
                if (!deadNow) deadSince = 0; else if (!deadSince) deadSince = pvp::NowMs();
                bool crewDead = deadNow && pvp::NowMs() - deadSince > 2000;
                if (WeLost()) ReportOnce(st, pvp::ORG_AI, std::string(mine && mine->bDestroyed ? "our ship is destroyed" : "our crew is dead (game over)") + (pair->ghost != pvp::ORG_NOBODY ? " - the ghost wins" : " - the AI wins"), Lowest(1));
                else if ((!theirs || theirs->bDestroyed) && pvp::NowMs() - PvpArenaFightSince() > 2000) ReportOnce(st, (uint8_t)me, "the enemy ship is destroyed", Lowest(0));
                else if (crewDead) ReportOnce(st, (uint8_t)me, "the enemy's crew is dead", Lowest(0));
            }
        }
        // The tournament: a player watches the fights before its own (2026-12-15: after watching, its copy sat on
        // the main menu - the run it had left to watch was not started again, and HANGAR showed another ship,
        // which the host then refused). Once watching ends with our own fight still to come, our run is
        // started again with the drafted ship, as at the start of a round.
        static bool watched = false;
        bool watching = PvpSpectateBusy();
        if (watched && !watching && st.phase == OrgPhase::Playing && !g_org.Me().eliminated)
        {
            bool ours = !tournament || (st.round.current < st.round.pairings.size() && &st.round.pairings[st.round.current] == pair);
            if (pair && !pair->done && ours && g_runRound == RoundKey())
            {
                Note("org: watching is over and our fight is still to come - starting our run again");
                g_runRound = 0; g_runStep = 0; g_runFightKey = 0;
                if (g_linkStarted && !PvpArenaFighting()) { Net().Park("our next tournament fight"); g_linkStarted = false; } // (a link of an earlier fight of ours)
                if (st.round.fighting) PvpLobbyGoOnceShopOpens();
            }
        }
        watched = watching;
        StepRunStart();
    }

    // ------------------------------------------------------------ the screens

    enum Scr { S_NONE, S_CHOICE, S_JOIN, S_LOBBY, S_DRAFT, S_ROUND, S_PREVIEW, S_OVER };
    bool Previewing()
    {
        return g_preview >= 0 && g_org.InGame() && g_org.State().phase == OrgPhase::Draft && g_preview < (int)g_org.Me().offers.size();
    }
    Scr Screen()
    {
        CApp *app = App();
        if (!g_on || !app || !app->menu.bOpen) return S_NONE;
        if (app->menu.shipBuilder.bOpen) return Previewing() && !app->menu.shipBuilder.shipSelect.bOpen ? S_PREVIEW : S_NONE;
        if (g_org.InGame())
        {
            switch (g_org.State().phase)
            {
            case OrgPhase::Lobby: return S_LOBBY;
            case OrgPhase::Results: return S_LOBBY;
            case OrgPhase::Draft: return S_DRAFT;
            case OrgPhase::Playing: return S_ROUND;
            case OrgPhase::Over: return S_OVER;
            }
        }
        if (g_org.Joining() || g_joinOpen) return S_JOIN;
        if (Net().IsReady()) return S_NONE; // a direct 1v1 link is up: its own lobby panel (PvpLobby.cpp)
        return S_CHOICE;
    }
    const char *ScreenName(Scr s) { static const char *n[] = { "none", "choice", "join", "lobby", "draft", "round", "preview", "over" }; return n[s]; }

    enum Act { A_INFO = 100, A_INFO_BACK, A_HOST, A_JOIN_OPEN, A_JOIN_BACK, A_JOIN_GAME, A_JOIN_ADDR, A_EDIT_NAME, A_EDIT_ADDR, A_COLOUR, A_READY, A_START, A_LEAVE, A_KICK, A_SLOTS, A_ROUNDS, A_SCRAP, A_DRAFT, A_PICK, A_BACK_LOBBY, A_WATCH, A_BET, A_BET_AMOUNT, A_META, A_SHOPTIME, A_SUDDEN, A_HANGAR, A_HULL_START, A_HULL_STEP, A_AI_DIFF, A_HELP };
    struct Btn { int x, y, w, h, act, arg; std::string label; };
    std::vector<Btn> g_btns;
    bool g_help = false; // the ? page (how the organised game works) is open

    Point Mouse()
    {
        MouseControl *m = G_->GetMouseControl();
        return m ? m->position : Point(-1, -1);
    }

    // ---- Everything below is drawn with FTL's own look (PvpUi.h): FTL's window frame for a screen, FTL's button
    // ---- colours and fonts, its off-white / grey / yellow for text.
    const GL_Color &C_TEXT = g_defaultTextButtonColors[1]; // FTL's off-white (a mod's <colors> change it with FTL's buttons)
    const GL_Color C_DIM(150.f / 255.f, 165.f / 255.f, 160.f / 255.f, 1.f), C_GOOD(120.f / 255.f, 1.f, 120.f / 255.f, 1.f), C_BAD(1.f, 80.f / 255.f, 70.f / 255.f, 1.f);
    const int F_SMALL = pvpui::F_SMALL, F_TEXT = pvpui::F_TEXT, F_HEAD = pvpui::F_HEAD, F_BIG = pvpui::F_BIG;

    void Text(int size, int x, int y, const std::string &t, GL_Color c) { pvpui::Print(size, x, y, t, c); }
    // `t` cut to `width` pixels with "..." (a line that would run into the next column).
    std::string Fit(int size, const std::string &t, int width)
    {
        if (freetype::easy_measureWidth(size, t) <= width) return t;
        std::string s = t;
        while (!s.empty() && freetype::easy_measureWidth(size, s + "...") > width) s.pop_back();
        return s + "...";
    }
    void TextCentre(int size, int x, int y, const std::string &t, GL_Color c) { pvpui::PrintCentre(size, x, y, t, c); }
    void TextRight(int size, int x, int y, const std::string &t, GL_Color c) { pvpui::PrintRight(size, x, y, t, c); }
    // A button (FTL's TextButton look, lit under the mouse, pressed in on a click): drawn now, remembered for the
    // next click. `lit`: 1 = on (green), 2 = cannot be pressed (grey).
    void UiButton(int x, int y, int w, int h, const std::string &label, int act, int arg = 0, int lit = 0)
    {
        pvpui::Button(x, y, w, h, label, lit);
        if (lit != 2) { Btn b = { x, y, w, h, act, arg, label }; g_btns.push_back(b); }
    }
    void Swatch(int x, int y, int w, int h, int colour)
    {
        CSurface::GL_DrawRect((float)x, (float)y, (float)w, (float)h, ColourOf(colour));
        CSurface::GL_DrawRectOutline(x, y, w, h, pvpui::Ink(), 1.f);
    }
    // A screen of ours: FTL's window frame with its title across the top.
    void Frame(int x, int y, int w, int h, const std::string &title)
    {
        pvpui::Window(x, y, w, h);
        TextCentre(F_BIG, x + w / 2, y + 16, title, C_TEXT);
        pvpui::Divider(x + 18, y + 56, w - 36); // (at +50 it ran through the title's g / y)
    }
    // A strip of one line at the top of the screen, in the style of FTL's small boxes.
    void Strip(int x, int y, int w, const std::string &t)
    {
        pvpui::Plate(x, y, w, 26, C_TEXT);
        TextCentre(F_SMALL, x + w / 2, y + 7, t, C_TEXT);
    }

    std::string NoteNow()
    {
        if (!g_org.Problem().empty()) return g_org.Problem();
        return !g_note.empty() && pvp::NowMs() - g_noteAt < 12000 ? g_note : std::string();
    }

    // FTL's main menu in a PvP run (MenuLayout, at the end of this file): which of its entries are ours.
    enum { MB_HOST, MB_JOIN, MB_HANGAR, MB_COUNT };
    const char *const MENU_WORD[MB_COUNT] = { "HOST GAME", "JOIN GAME", "HANGAR" };
    const int MENU_ACT[MB_COUNT] = { A_HOST, A_JOIN_OPEN, A_HANGAR };
    struct Button *g_menuBtn[MB_COUNT] = {};
    // The title screen itself, with none of FTL's own screens over it (options, stats, credits, the hangar ...).
    bool TitleLevel()
    {
        CApp *app = App();
        if (!app || !app->menu.bOpen) return false;
        MainMenu &m = app->menu;
        return !m.shipBuilder.bOpen && !m.optionScreen.bOpen && !m.bScoreScreen && !m.bCreditScreen && !m.bSelectSave && !m.changelog.bOpen;
    }
    // Our entries of the menu, as buttons for a click (and for the test interface's list of buttons).
    void MenuButtons()
    {
        if (!TitleLevel()) return;
        const std::vector<struct Button*> &shown = App()->menu.buttons;
        for (int i = 0; i < MB_COUNT; ++i)
        {
            struct Button *mb = g_menuBtn[i];
            if (!mb || std::find(shown.begin(), shown.end(), mb) == shown.end()) continue;
            Btn b = { mb->hitbox.x, mb->hitbox.y, mb->hitbox.w, mb->hitbox.h, MENU_ACT[i], 0, MENU_WORD[i] };
            g_btns.push_back(b);
        }
    }

    // Nothing of ours is connected yet: FTL's own menu, as HOST GAME / JOIN GAME / OPTIONS / QUIT (MenuLayout).
    // Here only what the menu has no place for: which build this is, and why HOST or JOIN did not work.
    void DrawChoice()
    {
        if (!TitleLevel()) return;
        TextRight(F_SMALL, 1196, 380, std::string("FTL PVP ") + pvp::PVP_MOD_VERSION, C_DIM);
        std::string note = NoteNow();
        if (note.empty()) return;
        // (under the menu's last entry, as wide as the column)
        pvpui::Plate(760, 634, 444, 54, C_BAD);
        pvpui::PrintWrapped(F_SMALL, 772, 642, 420, note, C_BAD);
    }

    void NameField(int x, int y)
    {
        Text(F_SMALL, x, y + 8, "YOUR NAME", C_DIM);
        pvpui::Field(x + 84, y, 190, 26, g_name, "click to type", g_edit == 1);
        Btn b = { x + 84, y, 190, 26, A_EDIT_NAME, 0, g_name };
        g_btns.push_back(b);
    }

    void DrawJoin()
    {
        int x = 240, y = 66, w = 800, h = 588;
        pvpui::Shade();
        Frame(x, y, w, h, "JOIN GAME");
        NameField(x + 20, y + 64);
        if (g_org.Joining())
        {
            TextCentre(F_HEAD, x + w / 2, y + 240, "Joining " + g_org.HostAddress() + " ...", C_TEXT);
            UiButton(x + w / 2 - 75, y + h - 54, 150, 34, "CANCEL", A_LEAVE);
            return;
        }
        Text(F_SMALL, x + 20, y + 104, "GAMES ON YOUR NETWORK (LAN, ZeroTier, Radmin) - click one to join", C_DIM);
        const std::vector<pvp::GameAd> none;
        const std::vector<pvp::GameAd> &games = g_list ? g_list->Games() : none;
        for (size_t i = 0; i < games.size() && i < 8; ++i)
        {
            const pvp::GameAd &g = games[i];
            bool same = g.pvpVersion == pvp::PVP_MOD_VERSION && g.protocol == pvp::PROTOCOL_VERSION;
            bool open = g.phase == OrgPhase::Lobby && g.players < g.slots && same;
            std::string line = g.name + "   -   host " + g.hostName + "   -   " + std::to_string(g.players) + " / " + std::to_string(g.slots) + " players   -   " + g.address +
                               (same ? (g.phase != OrgPhase::Lobby ? "   (started)" : (g.players >= g.slots ? "   (full)" : "")) : "   (PvP " + g.pvpVersion + ": another build)");
            // A row of the list: lit under the mouse, pressed in on the click, grey when it cannot be joined.
            int rx = x + 20, ry = y + 126 + (int)i * 40, rw = w - 40, rh = 34;
            pvpui::Row(rx, ry, rw, rh, open);
            Text(F_TEXT, rx + 12, ry + 10 + (open && pvpui::Hot(rx, ry, rw, rh) == 2 ? 1 : 0), line, open ? C_TEXT : C_DIM);
            if (open) { Btn b = { rx, ry, rw, rh, A_JOIN_GAME, (int)i, line }; g_btns.push_back(b); }
        }
        if (games.empty()) Text(F_SMALL, x + 34, y + 138, "No games found yet. The host presses HOST GAME; everybody has to be on the same network.", C_DIM);
        Text(F_SMALL, x + 20, y + h - 122, "OR JOIN BY ADDRESS (the host's IP, e.g. its ZeroTier address)", C_DIM);
        pvpui::Field(x + 20, y + h - 100, 300, 30, g_address, "click to type an address", g_edit == 2);
        { Btn b = { x + 20, y + h - 100, 300, 30, A_EDIT_ADDR, 0, g_address }; g_btns.push_back(b); }
        UiButton(x + 330, y + h - 100, 110, 30, "JOIN", A_JOIN_ADDR);
        UiButton(x + w - 170, y + h - 54, 150, 34, "BACK", A_JOIN_BACK);
        std::string note = NoteNow();
        if (!note.empty()) pvpui::PrintWrapped(F_SMALL, x + 20, y + h - 56, w - 220, note, C_BAD);
    }

    std::string ResultLine(const OrgState &st, const pvp::OrgPairing &p)
    {
        if (p.b == pvp::ORG_NOBODY) return st.players[p.a].name + " had no opponent";
        std::string a = st.players[p.a].name, b = st.players[p.b].name;
        if (!p.done) return a + " v " + b + ": fighting";
        if (p.winner == pvp::ORG_NOBODY) return a + " v " + b + ": no winner";
        return st.players[p.winner].name + " beat " + (p.winner == p.a ? b : a);
    }

    void DrawLobby()
    {
        const OrgState &st = g_org.State();
        const OrgPlayer &me = g_org.Me();
        bool host = g_org.IsHost(), results = st.phase == OrgPhase::Results;
        int x = 170, y = 40, w = 940, h = 640;
        pvpui::Shade();
        Frame(x, y, w, h, "PVP LOBBY  -  " + st.gameName);
        UiButton(x + w - 56, y + 16, 34, 30, "?", A_HELP); // (how the game works)
        Text(F_SMALL, x + 20, y + 60, std::to_string(st.Count()) + " of " + std::to_string((int)st.set.slots) + " players" + (host ? "   -   you are the host" : "   -   host: " + st.players[0].name), C_DIM);

        // The slots.
        const int top = y + 82;
        for (int i = 0; i < st.set.slots && i < pvp::ORG_MAX_PLAYERS; ++i)
        {
            const OrgPlayer &p = st.players[i];
            int ry = top + i * 46;
            pvpui::Slot(x + 20, ry, 516, 40, i == g_org.MyId() ? C_TEXT : GL_Color(C_DIM.r, C_DIM.g, C_DIM.b, 0.6f));
            if (!p.present) { Text(F_TEXT, x + 64, ry + 13, "open", C_DIM); continue; }
            Swatch(x + 28, ry + 8, 24, 24, p.colour);
            Text(F_TEXT, x + 64, ry + 13, p.name, ColourOf(p.colour));
            std::string status = i == 0 ? "HOST" : (p.ready ? "READY" : "not ready");
            if (!p.connected) status = "connection lost";
            if (results) status = std::to_string(p.wins) + " won, " + std::to_string(p.losses) + " lost";
            Text(F_TEXT, x + 304, ry + 13, status, (i == 0 || p.ready) && p.connected ? C_GOOD : C_DIM);
            if (host && i != 0 && !results) UiButton(x + 458, ry + 7, 70, 26, "KICK", A_KICK, i);
        }

        // You.
        int cx = x + 560, cy = top;
        NameField(cx, cy);
        Text(F_SMALL, cx, cy + 44, "COLOUR", C_DIM);
        uint8_t used = 0;
        for (int i = 0; i < pvp::ORG_MAX_PLAYERS; ++i) if (st.players[i].present && i != g_org.MyId()) used |= (uint8_t)(1u << st.players[i].colour);
        for (int c = 0; c < pvp::ORG_MAX_PLAYERS; ++c)
        {
            int sx = cx + 84 + c * 34, sy = cy + 36;
            bool taken = (used & (1u << c)) != 0;
            // (a colour that can be taken: FTL's yellow edge under the mouse, a pixel down on the click)
            int hot = taken || results ? 0 : pvpui::Hot(sx, sy, 28, 28);
            int dy = hot == 2 ? 1 : 0;
            CSurface::GL_DrawRect((float)sx, (float)(sy + dy), 28.f, 28.f, ColourOf(c, taken ? 0.25f : 1.f));
            CSurface::GL_DrawRectOutline(sx, sy + dy, 28, 28, me.colour == c ? C_TEXT : hot ? pvpui::Yellow() : pvpui::Ink(), me.colour == c ? 3.f : hot ? 2.f : 1.f);
            if (taken) { CSurface::GL_DrawLine((float)sx + 4, (float)sy + 4, (float)sx + 24, (float)sy + 24, 2.f, pvpui::Ink()); }
            else if (!results) { Btn b = { sx, sy, 28, 28, A_COLOUR, c, pvp::ORG_PALETTE[c].name }; g_btns.push_back(b); }
        }
        Text(F_SMALL, cx + 84, cy + 70, std::string(pvp::ORG_PALETTE[me.colour].name) + ": your name tag and crew outline", ColourOf(me.colour));

        // The host's settings.
        int sy = cy + 104;
        Text(F_SMALL, cx, sy, host ? "GAME SETTINGS" : "GAME SETTINGS (the host's)", C_DIM);
        auto row = [&](int n, const char *label, const std::string &value) {
            Text(F_TEXT, cx, sy + 27 + n * 36, label, C_TEXT);
            TextCentre(F_HEAD, cx + 236, sy + 27 + n * 36, value, C_TEXT);
        };
        row(0, "PLAYERS", std::to_string((int)st.set.slots));
        row(1, "ROUNDS", st.set.lastStanding ? std::string("UNTIL 1 LEFT") : std::to_string((int)st.set.rounds));
        row(2, "SCRAP", std::to_string(st.set.scrap));
        row(3, "SHIP DRAFT", st.set.draft ? "3 ships each" : "off (hangar)");
        row(4, "META HP", std::to_string(st.set.metaHp));
        row(5, "SHOP TIME", std::to_string(st.set.shopSeconds) + " s");
        row(6, "SUDDEN DEATH", std::to_string(st.set.fightSeconds / 60) + (st.set.fightSeconds % 60 ? ":" + std::to_string(st.set.fightSeconds % 60) : std::string()) + " min"); // ("after 5 min" ran into the buttons)
        row(7, "PVP HULL", std::to_string((int)st.set.hullStart) + "%");
        row(8, "HULL PER ROUND", "+" + std::to_string((int)st.set.hullStep) + "%");
        row(9, "AI DIFFICULTY", pvp::OrgAiDifficultyName(st.set.aiDifficulty));
        if (host && !results)
        {
            UiButton(cx + 160, sy + 20, 34, 26, "-", A_SLOTS, -1); UiButton(cx + 278, sy + 20, 34, 26, "+", A_SLOTS, 1);
            UiButton(cx + 124, sy + 56, 34, 26, "-", A_ROUNDS, -1); UiButton(cx + 316, sy + 56, 34, 26, "+", A_ROUNDS, 1); // (wide apart: "UNTIL 1 LEFT" ran under them)
            UiButton(cx + 124, sy + 92, 36, 26, "-50", A_SCRAP, -50); UiButton(cx + 162, sy + 92, 36, 26, "-10", A_SCRAP, -10);
            UiButton(cx + 276, sy + 92, 36, 26, "+10", A_SCRAP, 10); UiButton(cx + 314, sy + 92, 36, 26, "+50", A_SCRAP, 50);
            UiButton(cx + 300, sy + 128, 60, 26, st.set.draft ? "OFF" : "ON", A_DRAFT, 0);
            UiButton(cx + 162, sy + 164, 36, 26, "-10", A_META, -10); UiButton(cx + 276, sy + 164, 36, 26, "+10", A_META, 10);
            UiButton(cx + 162, sy + 200, 36, 26, "-10", A_SHOPTIME, -10); UiButton(cx + 276, sy + 200, 36, 26, "+10", A_SHOPTIME, 10);
            UiButton(cx + 162, sy + 236, 36, 26, "-1", A_SUDDEN, -60); UiButton(cx + 276, sy + 236, 36, 26, "+1", A_SUDDEN, 60);
            UiButton(cx + 162, sy + 272, 36, 26, "-10", A_HULL_START, -10); UiButton(cx + 276, sy + 272, 36, 26, "+10", A_HULL_START, 10);
            UiButton(cx + 162, sy + 308, 36, 26, "-5", A_HULL_STEP, -5); UiButton(cx + 276, sy + 308, 36, 26, "+5", A_HULL_STEP, 5);
            UiButton(cx + 160, sy + 344, 34, 26, "-", A_AI_DIFF, -1); UiButton(cx + 278, sy + 344, 34, 26, "+", A_AI_DIFF, 1);
        }
        // (the draft's note: in the left column, above the address line - under the settings it ran into the
        // START GAME button once AI DIFFICULTY was added; not over a finished game's results)
        if (!results)
            pvpui::PrintWrapped(F_SMALL, x + 20, y + h - 122, 500,
                                st.set.draft ? "Draft: 3 random ships each. A stronger ship than the typical one starts with less scrap (1 per 2 points of value), a weaker one with more."
                                             : "No draft: everybody picks any ship in the hangar and starts with the same scrap.", C_DIM);

        // The last round.
        if (results)
        {
            int ry = y + h - 190;
            Text(F_TEXT, x + 20, ry, "ROUND " + std::to_string(st.round.number) + " IS OVER", C_GOOD);
            int n = 0;
            for (const pvp::OrgPairing &p : st.round.pairings) Text(F_TEXT, x + 34, ry + 24 + 20 * n++, ResultLine(st, p), C_TEXT);
        }

        // Ready / start / leave.
        int by = y + h - 56;
        std::string note = NoteNow(), why;
        if (results)
        {
            if (host) UiButton(x + w - 410, by, 224, 38, "BACK TO LOBBY", A_BACK_LOBBY, 0);
            else if (note.empty()) note = "Waiting for the host to open the lobby again.";
        }
        else if (host)
        {
            bool can = g_org.CanStart(&why);
            UiButton(x + w - 410, by, 224, 38, "START GAME", A_START, 0, can ? 0 : 2);
            if (!can && note.empty()) note = why == "waiting for players" ? "Waiting for players to join (others see this game under JOIN GAME; your address is in the line above)." : why;
        }
        else UiButton(x + w - 410, by, 224, 38, me.ready ? "READY (UNDO)" : "READY", A_READY, 0, me.ready ? 1 : 0);
        UiButton(x + w - 176, by, 156, 38, host ? "CLOSE GAME" : "LEAVE", A_LEAVE);
        if (!note.empty()) pvpui::PrintWrapped(F_SMALL, x + 20, by + 4, w - 450, note, g_org.Problem().empty() && (g_note.empty() || pvp::NowMs() - g_noteAt >= 12000) ? C_DIM : C_BAD);
        if (host)
        {
            std::string at;
            for (const std::string &a : pvp::UdpSocket::LocalAddresses()) at += (at.empty() ? "" : ", ") + a;
            Text(F_SMALL, x + 20, y + h - 78, "Your address for JOIN BY ADDRESS: " + (at.empty() ? std::string("(no network found)") : at) + "   port " + std::to_string(g_org.Port()), C_DIM);
        }
    }

    GL_Texture *ShipPicture(const std::string &ship)
    {
        static std::map<std::string, GL_Texture*> cache;
        auto it = cache.find(ship);
        if (it != cache.end()) return it->second;
        GL_Texture *tex = nullptr;
        ShipBlueprint *sb = G_->GetBlueprints()->GetShipBlueprint(ship, -1);
        if (sb && sb->blueprintName == ship && !sb->imgFile.empty()) tex = G_->GetResources()->GetImageId("ship/" + sb->imgFile + "_base.png");
        cache[ship] = tex;
        return tex;
    }

    void DrawDraft()
    {
        const OrgState &st = g_org.State();
        const OrgPlayer &me = g_org.Me();
        int x = 50, y = 30, w = 1180, h = 660;
        pvpui::Shade(0.6f);
        Frame(x, y, w, h, "SHIP DRAFT  -  " + std::string(me.pick < 0 ? "take one of your three ships" : "waiting for the others"));
        pvpui::PrintWrapped(F_SMALL, x + 22, y + 60, w - 44, "The host's starting scrap is " + std::to_string(st.set.scrap) + ". A typical ship is worth " + std::to_string(st.set.draftReference) + ": one worth more starts with 1 scrap less per 2 points, a cheaper one with more (at most 3/4 either way).", C_DIM);
        int hover = -1;
        for (size_t i = 0; i < me.offers.size() && i < 3; ++i)
        {
            const pvp::OrgOffer &o = me.offers[i];
            int cx = x + 22 + (int)i * 383, cy = y + 84, cw = 370, ch = 330;
            bool mine = me.pick == (int)i, gone = me.pick >= 0 && !mine;
            Point m = Mouse();
            bool over = m.x >= cx && m.x < cx + cw && m.y >= cy && m.y < cy + ch;
            pvpui::Slot(cx, cy, cw, ch, mine ? ColourOf(me.colour) : over && me.pick < 0 ? pvpui::Yellow() : gone ? GL_Color(C_DIM.r, C_DIM.g, C_DIM.b, 0.5f) : C_TEXT);
            if (GL_Texture *tex = ShipPicture(o.ship))
            {
                float sc = std::min(1.f, std::min((cw - 20) / (float)std::max(1, tex->width_), 190.f / (float)std::max(1, tex->height_)));
                float tw = tex->width_ * sc, th = tex->height_ * sc;
                CSurface::GL_BlitImage(tex, cx + (cw - tw) / 2.f, cy + 10 + (190.f - th) / 2.f, tw, th, 0.f, GL_Color(1.f, 1.f, 1.f, gone ? 0.3f : 1.f), false);
            }
            TextCentre(F_HEAD, cx + cw / 2, cy + 208, o.name, gone ? C_DIM : C_TEXT);
            TextCentre(F_SMALL, cx + cw / 2, cy + 232, o.ship, C_DIM);
            int scrap = pvp::OrgDraftScrap(st.set.scrap, o.value, st.set.draftReference, st.set.scrapFloor);
            TextCentre(F_TEXT, cx + cw / 2, cy + 252, "Value " + std::to_string(o.value) + "  ->  start with " + std::to_string(scrap) + " scrap", gone ? C_DIM : (scrap >= st.set.scrap ? C_GOOD : C_TEXT));
            if (me.pick < 0)
            {
                UiButton(cx + 14, cy + 282, 110, 36, "INFO", A_INFO, (int)i);
                UiButton(cx + 134, cy + 282, cw - 148, 36, "TAKE THIS SHIP", A_PICK, (int)i);
            }
            else if (mine) TextCentre(F_HEAD, cx + cw / 2, cy + 292, "YOUR SHIP", ColourOf(me.colour));
            if (over) hover = (int)i;
        }
        if (hover >= 0)
        {
            // The ship's description, as the hangar's ship list shows it (the blueprint's own text).
            const pvp::OrgOffer &o = me.offers[hover];
            ShipBlueprint *sb = G_->GetBlueprints()->GetShipBlueprint(o.ship, -1);
            std::string text = sb && sb->blueprintName == o.ship ? sb->desc.description.GetText() : std::string();
            if (text.empty()) text = "(this ship has no description)";
            pvpui::Slot(x + 22, y + 424, w - 44, 168, C_TEXT, 0.8f);
            Text(F_TEXT, x + 34, y + 434, o.name + "  -  " + (sb ? sb->name.GetText() : std::string()), C_TEXT);
            pvpui::PrintWrapped(F_SMALL, x + 34, y + 458, w - 68, text, C_TEXT);
            UiButton(x + w - 176, y + h - 54, 156, 36, g_org.IsHost() ? "CLOSE GAME" : "LEAVE", A_LEAVE);
            return;
        }
        // Everybody.
        int ly = y + 428, n = 0;
        Text(F_SMALL, x + 22, ly, "EVERYBODY'S DRAFT", C_DIM);
        for (int i = 0; i < pvp::ORG_MAX_PLAYERS; ++i)
        {
            const OrgPlayer &p = st.players[i];
            if (!p.present) continue;
            int ry = ly + 22 + n++ * 24;
            Swatch(x + 22, ry, 16, 16, p.colour);
            Text(F_TEXT, x + 46, ry, p.name, ColourOf(p.colour));
            std::string offered;
            for (size_t k = 0; k < p.offers.size(); ++k)
                offered += (k ? ",  " : "") + p.offers[k].name + " (" + std::to_string(pvp::OrgDraftScrap(st.set.scrap, p.offers[k].value, st.set.draftReference, st.set.scrapFloor)) + " scrap)";
            Text(F_SMALL, x + 222, ry + 2, Fit(F_SMALL, offered, 640), C_DIM); // ("choosing..." at +880 was drawn over a long list: 2026-12-06)
            Text(F_TEXT, x + 880, ry, p.pick >= 0 ? "took " + p.offers[p.pick].name + ", " + std::to_string(p.scrap) + " scrap" : "choosing...", p.pick >= 0 ? C_GOOD : C_DIM);
        }
        UiButton(x + w - 176, y + h - 54, 156, 36, g_org.IsHost() ? "CLOSE GAME" : "LEAVE", A_LEAVE);
        std::string note = NoteNow();
        if (!note.empty()) Text(F_SMALL, x + 22, y + h - 44, note, C_BAD);
    }

    // INFO in the draft: FTL's own hangar on that ship - its rooms and systems, crew, weapons, drones and augments,
    // with the hangar's own tooltips. This panel (where the direct 1v1 lobby panel sits in the hangar) takes the
    // player back or takes the ship. START and switching ship are undone in TickPreview.
    void DrawPreview()
    {
        const OrgState &st = g_org.State();
        const OrgPlayer &me = g_org.Me();
        const pvp::OrgOffer &o = me.offers[g_preview];
        int scrap = pvp::OrgDraftScrap(st.set.scrap, o.value, st.set.draftReference, st.set.scrapFloor);
        // Bottom left, over the hangar's "Ship Victories" box (no use in a draft). It was along the top, between the
        // ship's name and the difficulty buttons, and covered the top rooms of a tall ship (Robert, 2026-12-06; seen on
        // the Geniocracy Management Cruiser) and cut a long ship name off under BACK. The right-hand column is where
        // the hangar puts its info box for whatever the mouse is on (a panel there covered half of it: build daf18ae).
        int x = 10, y = 362, w = 276, h = 118;
        pvpui::Plate(x, y, w, h, C_TEXT);
        Text(F_TEXT, x + 12, y + 8, "DRAFT " + std::to_string(g_preview + 1) + " of " + std::to_string(me.offers.size()), C_TEXT);
        Text(F_SMALL, x + 12, y + 32, Fit(F_SMALL, o.name, w - 24), C_TEXT);
        Text(F_SMALL, x + 12, y + 50, "value " + std::to_string(o.value) + " -> start with " + std::to_string(scrap) + " scrap", scrap >= st.set.scrap ? C_GOOD : C_TEXT);
        UiButton(x + 10, y + h - 50, 100, 40, "BACK", A_INFO_BACK);
        if (me.pick < 0) UiButton(x + 118, y + h - 50, w - 128, 40, "TAKE SHIP", A_PICK, g_preview);
    }

    void EndPreview(bool closeHangar)
    {
        if (g_preview < 0) return;
        g_preview = -1;
        CApp *app = App();
        if (closeHangar && app && app->menu.bOpen && app->menu.shipBuilder.bOpen) app->menu.shipBuilder.Close();
    }

    void TickPreview()
    {
        if (g_preview < 0) return;
        CApp *app = App();
        if (!Previewing() || !app || !app->menu.bOpen) { g_preview = -1; return; } // (the draft is over: StepRunStart takes the hangar from here)
        ShipBuilder &hangar = app->menu.shipBuilder;
        static uint64_t openedAt = 0;
        uint64_t now = pvp::NowMs();
        if (!hangar.bOpen)
        {
            // Not open yet (just asked for) or closed by the player (Esc): the second ends the preview.
            if (openedAt && now - openedAt > 400) { g_preview = -1; openedAt = 0; }
            else if (!openedAt) { openedAt = now; app->menu.OpenShipBuilder(); }
            return;
        }
        openedAt = now;
        // It is a look, not a choice: START does nothing, and the ship stays the one asked for.
        if (hangar.bDone) hangar.bDone = false;
        const std::string &want = g_org.Me().offers[g_preview].ship;
        if (hangar.currentShip && hangar.currentShip->myBlueprint.blueprintName != want && !hangar.shipSelect.bOpen)
        {
            int id = -1, variant = 0;
            if (ResolveShip(want, id, variant)) hangar.SwitchShip(id, variant);
            else { Say("This copy has no ship '" + want + "'."); EndPreview(true); }
        }
    }

    // Who a player's opponent is, as shown: a player, a ghost (a dead player's ship flown by the AI), or the AI.
    std::string OpponentLabel(const OrgState &st, const pvp::OrgPairing &p, int id)
    {
        int o = st.OpponentOf(id);
        if (o >= 0) return st.players[o].name;
        if (p.ghost != pvp::ORG_NOBODY && p.ghost < pvp::ORG_MAX_PLAYERS) return st.players[p.ghost].name + " (ghost)";
        return "AI";
    }
    const char *KindName(pvp::OrgRoundKind k)
    {
        switch (k)
        {
        case pvp::OrgRoundKind::AI: return "AI fights";
        case pvp::OrgRoundKind::PvP: return "player fights";
        case pvp::OrgRoundKind::Tournament: return "the tournament";
        default: return "shop";
        }
    }
    std::string Clock(int ms)
    {
        int s = std::max(0, (ms + 999) / 1000);
        char b[16];
        snprintf(b, sizeof(b), "%d:%02d", s / 60, s % 60);
        return b;
    }
    // The table everybody sees between fights and at the end: place, name, meta HP, wins / losses, scrap,
    // and this round's fight.
    void DrawStandings(int x, int y, int w, bool final)
    {
        const OrgState &st = g_org.State();
        std::vector<int> order = pvp::OrgStandings(st);
        Text(F_SMALL, x, y, "#", C_DIM); Text(F_SMALL, x + 30, y, "PLAYER", C_DIM); Text(F_SMALL, x + 200, y, "SHIP", C_DIM);
        Text(F_SMALL, x + 400, y, "META HP", C_DIM); Text(F_SMALL, x + 480, y, "W / L", C_DIM); Text(F_SMALL, x + 540, y, "SCRAP", C_DIM);
        if (!final) Text(F_SMALL, x + 600, y, "THIS ROUND", C_DIM);
        pvpui::Divider(x - 6, y + 15, w);
        int row = 0;
        for (int id : order)
        {
            const OrgPlayer &p = st.players[id];
            int ry = y + 24 + row * 26;
            ++row;
            // (this copy's own line: FTL's yellow, faint)
            if (id == g_org.MyId()) CSurface::GL_DrawRect((float)(x - 6), (float)(ry - 5), (float)w, 24.f, GL_Color(pvpui::Yellow().r, pvpui::Yellow().g, pvpui::Yellow().b, 0.14f));
            Text(F_TEXT, x, ry, std::to_string(p.place ? p.place : row), p.eliminated ? C_DIM : C_TEXT);
            Swatch(x + 30, ry, 14, 14, p.colour);
            Text(F_TEXT, x + 52, ry, p.name + (p.connected ? "" : "  (line down)"), p.eliminated ? C_DIM : ColourOf(p.colour));
            std::string ship = p.ship;
            for (const pvp::OrgOffer &o : p.offers) if (o.ship == p.ship) ship = o.name;
            if (ship.size() > 26) ship = ship.substr(0, 24) + "..";  // (the next column starts 200 px on)
            Text(F_SMALL, x + 200, ry + 2, ship, C_DIM);
            Text(F_TEXT, x + 400, ry, p.eliminated ? std::string("OUT") : std::to_string(p.metaHp) + (p.lastDamage ? "  (-" + std::to_string(p.lastDamage) + ")" : std::string()), p.eliminated ? C_BAD : C_TEXT);
            Text(F_TEXT, x + 480, ry, std::to_string(p.wins) + " / " + std::to_string(p.losses), C_TEXT);
            Text(F_TEXT, x + 540, ry, std::to_string(p.scrap), C_TEXT);
            if (final || p.eliminated) continue;
            const pvp::OrgPairing *pr = st.PairingOf(id);
            std::string what = "-";
            GL_Color c = C_DIM;
            if (pr)
            {
                std::string vs = "v " + OpponentLabel(st, *pr, id);
                bool tour = st.round.kind == pvp::OrgRoundKind::Tournament;
                bool turn = !tour || (st.round.current < st.round.pairings.size() && &st.round.pairings[st.round.current] == pr);
                if (tour && pr->b == pvp::ORG_NOBODY && pr->ghost == pvp::ORG_NOBODY) what = pr->done || st.round.fighting ? "sits the tournament out" : "in the shop";
                else if (!st.round.fighting) what = vs + ": in the shop";
                else if (!pr->done && !turn) what = vs + ": waiting for its turn";
                else if (!pr->done && st.round.betting) what = vs + ": next - betting";
                else if (!pr->done) what = vs + ": fighting";
                else if (pr->winner == (uint8_t)id) { what = vs + ": WON"; c = C_GOOD; }
                else if (pr->winner == pvp::ORG_NOBODY) what = vs + ": no winner";
                else { what = vs + ": lost"; c = C_BAD; }
            }
            Text(F_SMALL, x + 600, ry + 2, what, c);
            if (st.round.fighting && pr && !pr->done && PvpSpectateCanWatch(id) && (pr->b == pvp::ORG_NOBODY || pr->a == id)) UiButton(x + w - 86, ry - 4, 72, 22, "WATCH", A_WATCH, id);
        }
    }

    // The menu screen while a round is on: for a player between runs, and for an eliminated one.
    void DrawRound()
    {
        const OrgState &st = g_org.State();
        const OrgPlayer &me = g_org.Me();
        // (left of the main menu's column: its HANGAR entry takes a player back into its run)
        int x = 24, y = 56, w = 800, h = 430;
        pvpui::Window(x, y, w, h);
        Text(F_HEAD, x + 20, y + 16, st.gameName + "  -  round " + pvp::OrgRoundLabel(st, " of ") + ": " + KindName(st.round.kind), C_TEXT);
        if (st.round.msLeft >= 0)
            TextRight(F_HEAD, x + w - 20, y + 16, (st.round.fighting ? (st.round.msLeft > 0 ? "sudden death in " : "SUDDEN DEATH") : "shop closes ") + (st.round.fighting && st.round.msLeft <= 0 ? std::string() : Clock(st.round.msLeft)), C_TEXT);
        pvpui::Divider(x + 18, y + 38, w - 36);
        std::string line = me.eliminated ? "You are out of meta HP: you watch the rest of the game. (Watching a fight live comes in the next build.)"
                         : !me.ship.empty() ? (g_runRound == RoundKey() ? "Your run was started. HANGAR takes you back into it with the same ship." : "Starting your ship...")
                         : "HANGAR opens the hangar: pick your ship and press START to go to the shop (" + std::to_string(me.scrap) + " scrap).";
        pvpui::PrintWrapped(F_SMALL, x + 20, y + 48, w - 40, line, me.eliminated ? C_BAD : C_DIM);
        DrawStandings(x + 26, y + 84, w - 40, false);
        UiButton(x + w - 156, y + h - 46, 138, 30, g_org.IsHost() ? "CLOSE GAME" : "LEAVE GAME", A_LEAVE);
    }

    // The end of the game: the winner, everybody's place; the host takes everybody back to the lobby.
    void DrawOver()
    {
        const OrgState &st = g_org.State();
        int x = 170, y = 56, w = 940, h = 480;
        pvpui::Shade(0.6f);
        pvpui::Window(x, y, w, h);
        TextCentre(F_SMALL, x + w / 2, y + 16, "GAME OVER  -  " + st.gameName + "  -  " + std::to_string(st.round.number) + " rounds played", C_DIM);
        if (st.winner != pvp::ORG_NOBODY && st.players[st.winner].present)
        {
            // (the winner in FTL's title lettering, in the winner's colour)
            const OrgPlayer &wp = st.players[st.winner];
            pvpui::PrintTitle(x + w / 2, y + 38, 1.f, wp.name + " WINS", ColourOf(wp.colour));
            int standing = 0;
            for (int i = 0; i < pvp::ORG_MAX_PLAYERS; ++i) if (st.players[i].present && !st.players[i].eliminated) ++standing;
            std::string how = standing <= 1 ? "Last one standing" : "Top of the table after the last round";
            TextCentre(F_TEXT, x + w / 2, y + 88, st.winner == g_org.MyId() ? how + ": that's you." : how + " - meta HP left: " + std::to_string(wp.metaHp), C_TEXT);
        }
        else pvpui::PrintTitle(x + w / 2, y + 38, 1.f, "NO WINNER", C_TEXT);
        DrawStandings(x + 26, y + 126, w - 40, true);
        if (g_org.IsHost()) UiButton(x + 20, y + h - 48, 190, 32, "BACK TO LOBBY", A_BACK_LOBBY);
        else Text(F_SMALL, x + 20, y + h - 38, "The host can take everybody back to the lobby for a rematch.", C_DIM);
        UiButton(x + w - 158, y + h - 48, 138, 32, g_org.IsHost() ? "CLOSE GAME" : "LEAVE GAME", A_LEAVE);
    }

    // The tournament's betting: before each fight everybody else has betSeconds to put scrap on one of the two.
    int g_betAmount = 20;
    void DrawBetting()
    {
        const OrgState &st = g_org.State();
        if (!g_org.InGame() || st.phase != OrgPhase::Playing || st.round.kind != pvp::OrgRoundKind::Tournament || !st.round.fighting || st.round.current >= st.round.pairings.size()) return;
        const pvp::OrgPairing &f = st.round.pairings[st.round.current];
        const OrgPlayer &me = g_org.Me();
        int myId = g_org.MyId();
        bool fighter = myId == f.a || myId == f.b || (f.ghostStands && myId == f.ghost);
        int total = 0;
        for (const pvp::OrgPairing &p : st.round.pairings) if (p.b != pvp::ORG_NOBODY || p.ghost != pvp::ORG_NOBODY) ++total; // (a fight against a ghost counts; a bye does not)
        int number = 0;
        for (size_t i = 0; i <= st.round.current && i < st.round.pairings.size(); ++i) if (st.round.pairings[i].b != pvp::ORG_NOBODY || st.round.pairings[i].ghost != pvp::ORG_NOBODY) ++number;
        if (!st.round.betting) return;
        int w = 580, h = 262, x = 640 - w / 2, y = 140;
        pvpui::Window(x, y, w, h);
        TextCentre(F_HEAD, 640, y + 16, "TOURNAMENT  -  fight " + std::to_string(number) + " of " + std::to_string(total) + "  -  bets close in " + Clock(st.round.msLeft), C_TEXT);
        pvpui::Divider(x + 18, y + 38, w - 36);
        int sideB = f.b != pvp::ORG_NOBODY ? (int)f.b : (int)f.ghost;
        std::string nameB = f.b != pvp::ORG_NOBODY ? st.players[f.b].name : f.ghost != pvp::ORG_NOBODY ? "GHOST of " + st.players[f.ghost].name : std::string("?");
        TextCentre(F_BIG, 640, y + 48, st.players[f.a].name + "   v   " + nameB, C_TEXT);
        // Who bet what.
        std::string bets;
        long long pool = 0;
        for (int i = 0; i < pvp::ORG_MAX_PLAYERS; ++i)
        {
            const OrgPlayer &p = st.players[i];
            if (!p.present || p.betOn == pvp::ORG_NOBODY || p.betAmount <= 0) continue;
            pool += p.betAmount;
            bets += (bets.empty() ? "" : ",  ") + p.name + " " + std::to_string(p.betAmount) + " on " + (p.betOn == f.ghost && f.b == pvp::ORG_NOBODY ? "the ghost" : st.players[p.betOn].name);
        }
        pvpui::PrintWrapped(F_SMALL, x + 20, y + 84, w - 40, bets.empty() ? std::string("No bets yet.") : "Pool " + std::to_string(pool) + " scrap:  " + bets, C_DIM);
        if (fighter) { TextCentre(F_TEXT, 640, y + h - 46, "It's your fight: no betting on it. Get ready!", C_GOOD); return; }
        if (me.eliminated) { TextCentre(F_TEXT, 640, y + h - 46, "You are out of the game: you watch.", C_DIM); return; }
        g_betAmount = std::max(0, std::min(g_betAmount, std::max(0, me.scrap)));
        Text(F_TEXT, x + 20, y + 142, "Your bet: " + std::to_string(g_betAmount) + " of " + std::to_string(me.scrap) + " scrap", C_TEXT); // ("(you have 100)" ran into the -10 button)
        UiButton(x + 306, y + 136, 46, 26, "-10", A_BET_AMOUNT, -10);
        UiButton(x + 356, y + 136, 46, 26, "+10", A_BET_AMOUNT, 10);
        UiButton(x + 406, y + 136, 46, 26, "+50", A_BET_AMOUNT, 50);
        UiButton(x + 456, y + 136, 104, 26, "ALL IN", A_BET_AMOUNT, 100000);
        UiButton(x + 20, y + 176, 264, 32, "BET ON " + st.players[f.a].name, A_BET, f.a, me.betOn == f.a ? 1 : 0);
        if (sideB >= 0 && sideB < pvp::ORG_MAX_PLAYERS) UiButton(x + w - 284, y + 176, 264, 32, "BET ON " + nameB, A_BET, sideB, me.betOn == sideB ? 1 : 0);
        if (me.betOn != pvp::ORG_NOBODY) UiButton(x + w / 2 - 80, y + 218, 160, 28, "TAKE BET BACK", A_BET, -1);
        else TextCentre(F_SMALL, 640, y + 226, "Winning bets share the pool. If nobody backed the winner, every bet comes back.", C_DIM);
    }

    std::string SuddenDeathText()
    {
        const pvp::OrgPairing *mine = g_org.State().PairingOf(g_org.MyId());
        if (!FightClockOn() || (mine && mine->done)) return std::string();
        int level = SuddenDeathLevel();
        if (level == 0) return "sudden death in " + Clock((int)((SuddenDeathStart() - g_clock.secs) * 1000.0));
        // (how fast the battery fires now: the x2 / x4 alone didn't say what it meant - Robert, 2026-12-06)
        double every = std::max(0.25, 8.0 / (double)(1 << std::min(level - 1, 5)));
        char b[48];
        snprintf(b, sizeof(b), every >= 1.0 ? "%.0f s" : "%.2g s", every);
        return "SUDDEN DEATH x" + std::to_string(1 << std::min(level - 1, 5)) + " (battery every " + b + ")";
    }
    // The warning a minute before, and the start: a banner across the middle of the screen for a few seconds.
    void DrawSuddenDeathBanner()
    {
        if (!FightClockOn()) return;
        const pvp::OrgPairing *mine = g_org.State().PairingOf(g_org.MyId());
        if (mine && mine->done) return;
        double t = g_clock.secs, start = SuddenDeathStart();
        std::string text;
        if (t >= start - 60.0 && t < start - 55.0) text = "SUDDEN DEATH IN 1:00";
        else if (t >= start && t < start + 4.0) text = "SUDDEN DEATH - the battery fires at both ships, faster every minute";
        else if (t >= start + 60.0 && fmod(t - start, 60.0) < 3.0) text = "SUDDEN DEATH x" + std::to_string(1 << std::min(SuddenDeathLevel() - 1, 5));
        if (text.empty()) return;
        // (a plate with FTL's warning red for its edge)
        pvpui::Plate(240, 298, 800, 46, C_BAD);
        TextCentre(F_HEAD, 640, 314, text, C_BAD);
    }

    // A ghost fight: the enemy is a player's ship flown by the AI - its name, and that it is a ghost.
    void DrawGhostTag()
    {
        const OrgState &st = g_org.State();
        if (!PvpArenaAiFighting() || st.phase != OrgPhase::Playing) return;
        const pvp::OrgPairing *p = st.PairingOf(g_org.MyId());
        if (!p || p->ghost == pvp::ORG_NOBODY || p->ghost >= pvp::ORG_MAX_PLAYERS) return;
        const OrgPlayer &g = st.players[p->ghost];
        // One line at the top of the enemy window, under FTL's hull and shield bars, see-through like a player's
        // name tag (the top-right corner, where it was, is the window's own since the window is measured to the
        // ship - Robert's screenshot, 2026-12-06).
        std::string text = "GHOST of " + g.name + (p->ghostStands ? " (fighting for them: their line is down)" : g.eliminated ? " (eliminated)" : "");
        CommandGui *gui = G_->GetCApp() ? G_->GetCApp()->gui : nullptr;
        if (!gui) return;
        CombatControl &cc = gui->combatControl;
        Point box = cc.GetHostileBoxSize();
        int cx = cc.position.x + cc.boxPosition.x + box.x / 2, y = cc.position.y + cc.boxPosition.y + 84;
        int tw = freetype::easy_measureWidth(13, text);
        GL_Color c = ColourOf(g.colour);
        pvpui::Slot(cx - tw / 2 - 9, y - 4, tw + 18, 24, GL_Color(c.r, c.g, c.b, 0.7f), 0.55f);
        CSurface::GL_SetColor(c);
        freetype::easy_printCenter(13, (float)cx, (float)y, text);
        CSurface::GL_SetColor(COLOR_WHITE);
    }

    // What this round's fight is for us, in a few words (the shop's strip: "UP NEXT: ...").
    std::string UpNext(const OrgState &st)
    {
        int me = g_org.MyId();
        int hull = PvpOrgFightHullPercent();
        std::string h = hull < 100 ? ", hull " + std::to_string(hull) + "%" : std::string(", full hull");
        std::string sector = " (sector " + std::to_string((int)st.round.aiLevel + 1) + ")";
        if (st.round.kind == pvp::OrgRoundKind::AI) return "an AI ship" + sector + h;
        if (st.round.kind == pvp::OrgRoundKind::Tournament) return "TOURNAMENT" + h;
        const pvp::OrgPairing *p = st.PairingOf(me);
        if (!p) return "watching" + h;
        int o = st.OpponentOf(me);
        if (o >= 0) return st.players[o].name + h;
        return OpponentLabel(st, *p, me) == "AI" ? "an AI ship" + sector + h : "the ghost of " + st.players[p->ghost].name + h;
    }
    // The rounds of the game as a row of small boxes (like TFT's stage track): AI, P (players), T (the tournament);
    // played ones dim, this one lit, the rest plain. Centred on cx.
    void DrawRoundTrack(int cx, int y)
    {
        const OrgState &st = g_org.State();
        // (until one is left: no last round - the 10 rounds from 2 before this one)
        int from = 1, n = std::max(1, (int)st.set.rounds), bw = 30, gap = 4;
        if (st.set.lastStanding) { from = std::max(1, (int)st.round.number - 2); n = 10; }
        if (n > 16) { bw = 22; gap = 2; }
        int total = n * bw + (n - 1) * gap, x0 = cx - total / 2;
        for (int r = from; r < from + n; ++r)
        {
            pvp::OrgRoundKind k = pvp::OrgKindOfRound((uint32_t)r, st.set);
            const char *lab = k == pvp::OrgRoundKind::AI ? "AI" : k == pvp::OrgRoundKind::Tournament ? "T" : "P";
            int bx = x0 + (r - from) * (bw + gap);
            bool now = r == (int)st.round.number, past = r < (int)st.round.number;
            GL_Color edge = now ? pvpui::Yellow() : past ? GL_Color(C_DIM.r, C_DIM.g, C_DIM.b, 0.6f) : k == pvp::OrgRoundKind::AI ? C_TEXT : C_BAD;
            pvpui::Slot(bx, y, bw, 20, edge, now ? 0.75f : 0.55f);
            TextCentre(F_SMALL, bx + bw / 2, y + 4, lab, past ? C_DIM : now ? pvpui::Yellow() : C_TEXT);
        }
        CSurface::GL_SetColor(COLOR_WHITE);
    }

    // In a run: a strip at the top of the screen with the round, the clock and how the other fights stand.
    void DrawRunStrip()
    {
        DrawGhostTag();
        DrawSuddenDeathBanner();
        const OrgState &st = g_org.State();
        const bool shop = PvpLobbyShopping();
        // (in the shop under FTL's top bar - at y 2 it hid the scrap count - and right of the scrap count, whose
        // "+N for ..." lines go below it)
        const int w = shop ? 600 : 560, x = shop ? 515 : 640 - w / 2, y = shop ? 76 : 2;
        if (st.phase == OrgPhase::Playing && !st.round.fighting && st.round.msLeft >= 0)
        {
            // Between rounds (the shop): the time left at the top, what comes next; everybody READY starts it sooner.
            int ready = 0, all = 0;
            for (int i = 0; i < pvp::ORG_MAX_PLAYERS; ++i)
                if (st.players[i].present && !st.players[i].eliminated) { ++all; if (PvpLobbyPlayerReady(i)) ++ready; }
            std::string t = "Round " + pvp::OrgRoundLabel(st, "/") + "   SHOP " + Clock(st.round.msLeft) +
                            "   -   UP NEXT: " + UpNext(st) + "   -   ready " + std::to_string(ready) + "/" + std::to_string(all);
            // Not over the store or the ship's screens: the strip sat on their tabs (BUY / SELL, the page arrows;
            // Robert, 2026-12-06). The shop panel on the left has the round and the time meanwhile.
            WorldManager *world = G_->GetWorld();
            CommandGui *gui = world ? world->commandGui : nullptr;
            if (gui && (gui->storeScreens.bOpen || gui->shipScreens.bOpen)) return;
            Strip(x, y, w, t);
            UiButton(x + w + 6, y, 30, 26, "?", A_HELP);
            DrawRoundTrack(x + w / 2, y + 30);
            return;
        }
        if (st.phase != OrgPhase::Playing || !st.round.fighting) return;
        if (PvpSpectateWatching()) return; // (the watching bar takes this place: PvpSpectate.cpp)
        if (st.round.kind == pvp::OrgRoundKind::Tournament)
        {
            std::string t = "Round " + pvp::OrgRoundLabel(st, "/") + "   THE TOURNAMENT   ";
            if (st.round.current < st.round.pairings.size())
            {
                const pvp::OrgPairing &f = st.round.pairings[st.round.current];
                t += st.players[f.a].name + " v " + OpponentLabel(st, f, f.a) + "   " + (st.round.betting ? "betting: " + Clock(st.round.msLeft) : SuddenDeathText());
            }
            Strip(x, y, w, t);
            return;
        }
        int done = 0, all = 0;
        for (const pvp::OrgPairing &p : st.round.pairings) { ++all; if (p.done) ++done; }
        const pvp::OrgPairing *mine = st.PairingOf(g_org.MyId());
        std::string t = "Round " + pvp::OrgRoundLabel(st, "/") + "   " + SuddenDeathText();
        if (mine && mine->done) t += "   -   your fight is over: waiting for " + std::to_string(all - done) + " more";
        else t += "   -   fights done " + std::to_string(done) + " of " + std::to_string(all);
        Strip(x, y, w, t);
        // Our fight is over: the others can be watched.
        if (mine && mine->done && !PvpSpectateWatching())
            for (const pvp::OrgPairing &p : st.round.pairings)
                if (!p.done && PvpSpectateCanWatch(p.a)) { UiButton(x + w + 6, y, 136, 26, "WATCH A FIGHT", A_WATCH, p.a); break; }
    }

    // ------------------------------------------------------------ what the buttons do

    void StopEdit()
    {
        if (g_edit == 1 && g_org.InGame()) g_org.SetName(g_name);
        g_edit = 0;
    }

    bool DoAct(int act, int arg, std::string &err)
    {
        const OrgState &st = g_org.State();
        switch (act)
        {
        case A_HOST: return DoHost(err);
        case A_JOIN_OPEN: OpenJoin(); return true;
        case A_JOIN_BACK: g_joinOpen = false; StopList(); g_org.ClearProblem(); return true;
        case A_JOIN_GAME:
        {
            if (!g_list || arg < 0 || arg >= (int)g_list->Games().size()) { err = "no such game in the list"; return false; }
            const pvp::GameAd g = g_list->Games()[arg];
            return DoJoin(g.address + ":" + std::to_string(g.port), err);
        }
        case A_JOIN_ADDR: return DoJoin(g_address, err);
        case A_EDIT_NAME: if (g_edit == 1) StopEdit(); else { StopEdit(); g_edit = 1; } return true;
        case A_EDIT_ADDR: if (g_edit == 2) StopEdit(); else { StopEdit(); g_edit = 2; } return true;
        case A_COLOUR: g_org.SetColour((uint8_t)arg); return true;
        case A_READY: g_org.SetReady(!g_org.Me().ready); return true;
        case A_START:
        {
            if (!g_org.CanStart(&err)) return false;
            std::vector<pvp::OrgOffer> pool;
            if (st.set.draft) pool = DraftPool();
            Note("org: starting the game; " + std::to_string(pool.size()) + " ships in the draft pool");
            return g_org.Start(pool, 0, &err);
        }
        case A_LEAVE: DoLeave(g_org.IsHost() ? "the host closed the game" : "left"); g_joinOpen = false; StopList(); return true;
        case A_KICK: if (!g_org.Kick(arg, "")) { err = "nobody to kick in that slot"; return false; } return true;
        case A_SLOTS: case A_ROUNDS: case A_SCRAP: case A_DRAFT: case A_META: case A_SHOPTIME: case A_SUDDEN: case A_HULL_START: case A_HULL_STEP: case A_AI_DIFF:
        {
            pvp::OrgSettings s = st.set;
            if (act == A_AI_DIFF) s.aiDifficulty = (uint8_t)std::max(0, std::min((int)pvp::ORG_AI_HARD, (int)s.aiDifficulty + arg));
            if (act == A_HULL_START) s.hullStart = (uint8_t)std::max(10, std::min(100, (int)s.hullStart + arg));
            if (act == A_HULL_STEP) s.hullStep = (uint8_t)std::max(0, std::min(50, (int)s.hullStep + arg));
            if (act == A_META) s.metaHp = std::max(10, std::min(1000, s.metaHp + arg));
            if (act == A_SHOPTIME) s.shopSeconds = (uint16_t)std::max(10, std::min(600, (int)s.shopSeconds + arg));
            if (act == A_SUDDEN) s.fightSeconds = (uint16_t)std::max(60, std::min(1800, (int)s.fightSeconds + arg));
            if (act == A_SLOTS) s.slots = (uint8_t)std::max(2, std::min(pvp::ORG_MAX_PLAYERS, (int)s.slots + arg));
            // (rounds 1 - 12, and above 12: until one player is left - the default since 2026-12-16)
            if (act == A_ROUNDS)
            {
                if (s.lastStanding) { if (arg < 0) { s.lastStanding = 0; s.rounds = 12; } }
                else if (arg > 0 && s.rounds >= 12) s.lastStanding = 1;
                else s.rounds = (uint16_t)std::max(1, std::min(12, (int)s.rounds + arg));
            }
            if (act == A_SCRAP) s.scrap = std::max(0, std::min(2000, s.scrap + arg));
            if (act == A_DRAFT) s.draft = s.draft ? 0 : 3;
            if (!g_org.SetSettings(s, &err)) return false;
            g_hostSet = g_org.State().set;
            return true;
        }
        case A_PICK: if (!g_org.PickShip(arg, &err)) return false; EndPreview(true); return true;
        case A_INFO:
            if (st.phase != OrgPhase::Draft || arg < 0 || arg >= (int)g_org.Me().offers.size()) { err = "not one of the ships offered"; return false; }
            g_preview = arg;
            Note("org: draft: looking at " + g_org.Me().offers[arg].ship + " in the hangar");
            return true;
        case A_INFO_BACK: EndPreview(true); return true;
        case A_BACK_LOBBY: if (!g_org.BackToLobby()) { err = "only the host, after the game"; return false; } return true;
        case A_BET_AMOUNT: g_betAmount = std::max(0, std::min(std::max(0, g_org.Me().scrap), arg >= 100000 ? g_org.Me().scrap : g_betAmount + arg)); return true;
        case A_BET:
            if (arg < 0) return g_org.PlaceBet(-1, 0, &err);
            if (g_betAmount <= 0) { err = "set an amount first"; return false; }
            return g_org.PlaceBet(arg, g_betAmount, &err);
        case A_WATCH:
            if (!PvpSpectateCanWatch(arg)) { err = "that fight isn't on (or it's yours)"; return false; }
            PvpSpectateWatch(arg);
            return true;
        case A_HELP: g_help = !g_help; return true;
        case A_HANGAR:
        {
            // The menu's HANGAR entry (it stands where FTL's NEW GAME did, which a PvP run does not show): FTL's
            // hangar, opened as NEW GAME opens it when there is no saved run (MainMenu::MouseClick 0x4c688a ->
            // ShipBuilder::Open) - the call StepRunStart makes for a drafted ship.
            CApp *app = App();
            if (!app || !app->menu.bOpen || app->menu.shipBuilder.bOpen) { err = "not in the main menu"; return false; }
            app->menu.OpenShipBuilder();
            return true;
        }
        }
        return false;
    }
}

// ============================================================ entry points

pvp::Organiser &PvpOrg() { return g_org; }

void PvpOrgStart(const pvp::Config &cfg)
{
    g_cfg = cfg;
    g_on = cfg.mode != pvp::Config::Mode::Off;
    g_name = cfg.playerName;
    g_hostSet = pvp::OrgSettings();
    g_hostSet.slots = (uint8_t)cfg.lobbySlots;
    g_hostSet.rounds = (uint16_t)cfg.lobbyRounds;
    g_hostSet.scrap = cfg.startScrap;
    g_hostSet.scrapFloor = cfg.scrapFloor;
    g_hostSet.draft = (uint8_t)cfg.draftShips;
    g_org.log = [](const std::string &s) { PvpGetSession().Note(s); };
}

void PvpOrgStop()
{
    g_org.Leave("game closed");
    StopList();
}

void PvpOrgTick()
{
    if (!g_on) return;
    g_org.Tick();
    std::vector<uint8_t> frame;
    int from = -1;
    while (g_org.PopLobby(frame, from)) PvpLobbyHandle(frame, from);
    if (g_list && (g_joinOpen && !g_org.InGame())) g_list->Poll();
    if (g_org.InGame() && g_joinOpen) { g_joinOpen = false; StopList(); }
    if (g_org.InGame() && g_name.empty() && g_edit != 1) g_name = g_org.Me().name; // (the name the organiser gave us)
    TickPreview();
    TickRound();
    PvpSpectateTick();
}

namespace
{
    // Every player's meta HP, stacked down the left side under the crew list (Robert, 2026-12-04: "like all the
    // auto chess games - names, the health bar below"): each player's name above its bar; you in your colour, the
    // player you are facing now in red, the eliminated greyed. No title. Clicking a player whose fight is on (and
    // may be watched) watches it: such a row lights up under the mouse like a button. In the shop, in fights and
    // while watching; the AI has no meta HP, so no bar.
    // Drawn as one of FTL's small boxes (a plate with cut corners), the bars as FTL's hull bar is: a dark slot
    // with a light edge, green, then yellow, then red as it empties.
    std::string SystemName(int type)
    {
        std::string n = ShipSystem::SystemIdToName(type);
        if (n == "pilot") n = "piloting"; else if (n == "mind") n = "mind control"; else if (n == "clonebay") n = "clone bay";
        if (!n.empty()) n[0] = (char)toupper((unsigned char)n[0]);
        return n;
    }
    std::string Join(const std::vector<std::string> &v)
    {
        std::string s;
        for (const std::string &x : v) s += (s.empty() ? "" : ", ") + x;
        return s;
    }
    // Hover a name in the players list: who they are at a glance - meta HP, record, streak, their ship and what is on
    // it, what last round did to them (Robert, 2026-12-06: "like TFT ... see who's on a winning streak ... their
    // loadout at a glance; the real detail: click in and spectate"). x / w: the list's; ry: the row's top.
    void DrawPlayerCard(int id, int lx, int lw, int ry, bool leftOfList, bool canWatch)
    {
        const OrgState &st = g_org.State();
        const OrgPlayer &p = st.players[id];
        const int W = 310, inset = 12, textW = W - 2 * inset;
        PvpLoadoutInfo info;
        bool have = PvpLobbyLoadoutInfo(p.loadout, info);
        struct Line { int font; std::string text; GL_Color col; int h; };
        std::vector<Line> lines;
        auto add = [&](int font, const std::string &t, GL_Color c) {
            if (t.empty()) return;
            int h = (int)std::ceil(freetype::easy_measurePrintLines(font, 0.f, 0.f, textW, t).y) + 3;
            lines.push_back(Line{ font, t, c, std::max(h, 14) });
        };
        std::string record = "Meta HP " + std::to_string(std::max(0, (int)p.metaHp)) + " / " + std::to_string(st.set.metaHp) + "     " +
                             std::to_string(p.wins) + " won, " + std::to_string(p.losses) + " lost";
        add(F_SMALL, p.eliminated ? "OUT - place " + std::to_string(p.place) : record, p.eliminated ? C_BAD : C_TEXT);
        if (p.winStreak >= 2) add(F_SMALL, "On a winning streak: " + std::to_string(p.winStreak) + " in a row", C_GOOD);
        else if (p.lossStreak >= 2) add(F_SMALL, "On a losing streak: " + std::to_string(p.lossStreak) + " in a row", C_BAD);
        ShipBlueprint *sb = p.ship.empty() ? nullptr : G_->GetBlueprints()->GetShipBlueprint(p.ship, -1);
        GL_Texture *tex = p.ship.empty() ? nullptr : ShipPicture(p.ship);
        std::string shipName = sb && sb->blueprintName == p.ship ? sb->desc.title.GetText() : p.ship;
        std::vector<Line> after;
        std::swap(lines, after); // (the lines under the picture)
        add(F_TEXT, shipName, C_TEXT);
        if (have)
        {
            add(F_SMALL, "Weapons: " + (info.weapons.empty() ? std::string("none") : Join(info.weapons)), C_TEXT);
            if (!info.drones.empty()) add(F_SMALL, "Drones: " + Join(info.drones), C_TEXT);
            std::vector<std::string> sys;
            for (const auto &s : info.systems) sys.push_back(SystemName(s.first) + " " + std::to_string(s.second));
            add(F_SMALL, "Systems: " + Join(sys), C_DIM);
            if (!info.augments.empty()) add(F_SMALL, "Augments: " + Join(info.augments), C_DIM);
            add(F_SMALL, "Crew " + std::to_string(info.crew) + "     Reactor " + std::to_string(info.reactor), C_DIM);
        }
        else add(F_SMALL, "(no loadout yet)", C_DIM);
        if (p.lastDamage > 0) add(F_SMALL, "Last round: -" + std::to_string(p.lastDamage) + " meta HP", C_BAD);
        else if (p.lastIncome > 0) add(F_SMALL, "Last round: +" + std::to_string(p.lastIncome) + " scrap", C_GOOD);
        if (canWatch) add(F_SMALL, "Click to watch their fight", pvpui::Yellow());
        std::swap(lines, after);
        const int PIC = tex ? 110 : 0;
        int h = 10 + 24;
        for (const Line &l : lines) h += l.h;
        h += PIC + 6;
        for (const Line &l : after) h += l.h;
        h += 6;
        int x = leftOfList ? lx - W - 12 : lx + lw + 12;
        int y = std::max(30, std::min(ry - 10, 712 - h));
        pvpui::Plate(x, y, W, h, ColourOf(p.colour));
        int cy = y + 8;
        Text(F_HEAD, x + inset, cy, p.name, ColourOf(p.colour));
        cy += 24;
        for (const Line &l : lines) { pvpui::PrintWrapped(l.font, x + inset, cy, textW, l.text, l.col); cy += l.h; }
        if (tex)
        {
            float sc = std::min(1.f, std::min((float)textW / (float)std::max(1, tex->width_), (float)PIC / (float)std::max(1, tex->height_)));
            float tw = tex->width_ * sc, th = tex->height_ * sc;
            CSurface::GL_BlitImage(tex, x + (W - tw) / 2.f, cy + 2 + (PIC - th) / 2.f, tw, th, 0.f, GL_Color(1.f, 1.f, 1.f, p.eliminated ? 0.35f : 1.f), false);
            cy += PIC + 6;
        }
        for (const Line &l : after) { pvpui::PrintWrapped(l.font, x + inset, cy, textW, l.text, l.col); cy += l.h; }
        CSurface::GL_SetColor(COLOR_WHITE);
    }

    // ---- The scrap count (FTL's, top left): hover it for how income works; what each round paid pops up under it.
    const int SCRAP_X = 384, SCRAP_Y = 8, SCRAP_W = 124, SCRAP_H = 40;
    struct Pop { std::string text; GL_Color col; };
    std::vector<Pop> g_pops;
    uint64_t g_popsAt = 0;
    uint16_t g_popsRound = 0;
    int g_betSeen = 0;
    bool InRunOfOurs()
    {
        CApp *app = App();
        return g_org.InGame() && g_org.State().phase == OrgPhase::Playing && app && !app->menu.bOpen && app->gui && !PvpSpectateWatching() && G_->GetShipManager(0);
    }
    void UpdatePops()
    {
        const OrgPlayer &me = g_org.Me();
        uint64_t now = pvp::NowMs();
        // A round's pay: shown once this round's shop is on the screen (the round screen is over it before).
        if (me.incRound != 0 && me.incRound != g_popsRound && PvpLobbyShopping())
        {
            g_popsRound = me.incRound;
            g_pops.clear();
            auto add = [&](int32_t n, const std::string &why) { if (n > 0) g_pops.push_back(Pop{ "+" + std::to_string(n) + "  " + why, C_GOOD }); };
            add(me.incBase, "round income");
            add(me.incWin, "win");
            if (me.incStreak > 0) add(me.incStreak, me.winStreak >= 2 ? "win streak (" + std::to_string(me.winStreak) + ")" : "loss streak (" + std::to_string(me.lossStreak) + ")");
            add(me.incPrize, "tournament win");
            add(me.incInterest, "interest");
            if (me.lastDamage > 0) g_pops.push_back(Pop{ "-" + std::to_string(me.lastDamage) + "  meta HP", C_BAD });
            g_popsAt = now;
        }
        // A bet paid out (the tournament): at once.
        if (me.betResult != g_betSeen)
        {
            g_betSeen = me.betResult;
            if (me.betResult != 0)
            {
                if (now - g_popsAt > 8000) g_pops.clear();
                g_pops.push_back(Pop{ (me.betResult > 0 ? "+" : "") + std::to_string(me.betResult) + "  bet " + (me.betResult > 0 ? "won" : "lost"), me.betResult > 0 ? C_GOOD : C_BAD });
                g_popsAt = now;
            }
        }
    }
    void DrawScrapInfo()
    {
        if (!InRunOfOurs()) return;
        UpdatePops();
        const OrgState &st = g_org.State();
        const OrgPlayer &me = g_org.Me();
        Point m = Mouse();
        bool hover = m.x >= SCRAP_X && m.x < SCRAP_X + SCRAP_W && m.y >= SCRAP_Y && m.y < SCRAP_Y + SCRAP_H;
        uint64_t age = pvp::NowMs() - g_popsAt;
        if (!hover && !g_pops.empty() && age < 8000)
        {
            // Below the resource counts, left of where the store opens (and right of the toggle button) (under the scrap count itself they lay over
            // the store's BUY / SELL tabs - the store opens with the shop).
            const int px = 150, py = 100;
            float a = age < 6500 ? 1.f : 1.f - (float)(age - 6500) / 1500.f;
            int pw = 0;
            for (const Pop &pp : g_pops) pw = std::max(pw, (int)freetype::easy_measureWidth(F_TEXT, pp.text));
            pw = std::min(176, pw + 20);
            int h = 8 + (int)g_pops.size() * 18;
            pvpui::Plate(px, py, pw, h, GL_Color(C_GOOD.r, C_GOOD.g, C_GOOD.b, a));
            for (size_t i = 0; i < g_pops.size(); ++i)
            {
                GL_Color c = g_pops[i].col; c.a = a;
                Text(F_TEXT, px + 10, py + 4 + (int)i * 18, g_pops[i].text, c);
            }
        }
        if (!hover) return;
        // The box: every way scrap comes in, with this player's own figures.
        int scrapNow = G_->GetShipManager(0)->currentScrap;
        const pvp::OrgSettings &s = st.set;
        std::vector<std::pair<std::string, GL_Color>> l;
        l.push_back({ "After every round you get:", C_TEXT });
        l.push_back({ "+" + std::to_string(s.incomeBase) + "   for the round", C_GOOD });
        l.push_back({ "+" + std::to_string(s.incomeWin) + "   for a win", C_GOOD });
        l.push_back({ "+10 / +20 / +30   for a 2nd / 3rd / 4th+ win in a row - or loss in a row", C_GOOD });
        if (s.interestPer > 0)
            l.push_back({ "+1 for every " + std::to_string(s.interestPer) + " scrap you keep, up to +" + std::to_string(s.interestMax) + "   (keeping " +
                          std::to_string(scrapNow) + " now: +" + std::to_string(pvp::OrgInterest(s, scrapNow)) + ")", C_GOOD });
        l.push_back({ "+" + std::to_string(s.incomeWin) + "   more for winning a tournament fight", C_GOOD });
        if (me.winStreak >= 1) l.push_back({ "You've won " + std::to_string(me.winStreak) + " in a row: another win pays +" + std::to_string(pvp::OrgStreakBonus(me.winStreak + 1)) + " streak bonus", C_TEXT });
        else if (me.lossStreak >= 1) l.push_back({ "You've lost " + std::to_string(me.lossStreak) + " in a row: another loss pays +" + std::to_string(pvp::OrgStreakBonus(me.lossStreak + 1)) + " streak bonus", C_TEXT });
        if (me.incRound != 0)
        {
            std::string t = "Round " + std::to_string(me.incRound) + " paid +" + std::to_string(me.lastIncome) + ":";
            auto part = [&](int32_t n, const char *w) { if (n > 0) t += " " + std::string(w) + " " + std::to_string(n) + ","; };
            part(me.incBase, "round"); part(me.incWin, "win"); part(me.incStreak, "streak"); part(me.incPrize, "tournament"); part(me.incInterest, "interest");
            if (t.back() == ',') t.pop_back();
            l.push_back({ t, C_DIM });
        }
        const int W = 430, inset = 12, textW = W - 2 * inset;
        int h = 8 + 26;
        std::vector<int> hs;
        for (const auto &x : l) { hs.push_back(std::max(16, (int)std::ceil(freetype::easy_measurePrintLines(F_SMALL, 0.f, 0.f, textW, x.first).y) + 4)); h += hs.back(); }
        h += 6;
        int x = SCRAP_X, y = SCRAP_Y + SCRAP_H + 44; // (below FTL's own "Current scrap total" box, which is at the mouse)
        pvpui::Plate(x, y, W, h, C_TEXT);
        Text(F_HEAD, x + inset, y + 8, "SCRAP AND INCOME", C_TEXT);
        int cy = y + 34;
        for (size_t i = 0; i < l.size(); ++i) { pvpui::PrintWrapped(F_SMALL, x + inset, cy, textW, l[i].first, l[i].second); cy += hs[i]; }
        CSurface::GL_SetColor(COLOR_WHITE);
    }

    // The ? page: how the organised game works, with this game's own figures.
    void DrawHelp()
    {
        if (!g_help) return;
        if (!g_org.InGame()) { g_help = false; return; }
        const pvp::OrgSettings &s = g_org.State().set;
        pvpui::Shade();
        const int x = 190, y = 60, w = 900, h = 600;
        Frame(x, y, w, h, "HOW THE PVP GAME WORKS");
        int hullTo = std::min(100, (int)s.hullStart + (int)s.hullStep * 6);
        std::string every = s.tournamentEvery ? "every " + std::to_string(s.tournamentEvery) + "th round" : "never (off)";
        struct Sec { const char *head; std::string body; };
        std::vector<Sec> secs = {
            { "ROUNDS", (s.lastStanding ? std::string("Until one player is left. ") : std::to_string(s.rounds) + " rounds. ") + "Each starts with a shop (" + std::to_string(s.shopSeconds) + " s; everybody READY starts it sooner), then a fight. " +
                        std::string("AI rounds: everybody against an AI ship, full hull - ") + pvp::OrgAiDifficultyName(s.aiDifficulty) + ": its sector goes " +
                        (s.aiDifficulty == pvp::ORG_AI_EASY ? "1 1 1 2 2 2 3 ... up to 4. " : s.aiDifficulty == pvp::ORG_AI_HARD ? "1 2 3 4 5 ... up to 8. " : "1 1 2 2 3 3 4 ... up to 4. ") +
                        "Player rounds (P): you against another player - or a ghost, a copy of a player's ship "
                        "flown by the AI, when the number is odd. The tournament (T, " + every + "): everybody fights everybody once, one fight at a time; the others watch and bet on it. No ghosts in it." },
            { "HULL", "In player fights both ships start with " + std::to_string(s.hullStart) + "% of their hull, " + std::to_string(s.hullStep) +
                      "% more each player round after (" + std::to_string(hullTo) + "% by the 7th), never over 100%. Ships hit harder later, so hull grows too." },
            { "META HP", "Everybody starts with " + std::to_string(s.metaHp) + ". A lost fight costs meta HP: more in later rounds, more against a player, more the better the winner's "
                         "ship came out of it. At 0 you are out. An AI can't finish you (it leaves 1); a player or a ghost can. The tournament costs none." },
            { "SCRAP", "After every round: +" + std::to_string(s.incomeBase) + ", +" + std::to_string(s.incomeWin) + " for a win, +10 / +20 / +30 for a 2nd / 3rd / 4th+ win or loss in a row, " +
                       (s.interestPer ? "+1 for every " + std::to_string(s.interestPer) + " scrap you keep (up to +" + std::to_string(s.interestMax) + "), " : std::string()) +
                       "+" + std::to_string(s.incomeWin) + " more for a tournament win, and bets. Hover your scrap for your own figures." },
            { "SHOP", "Your own stock each round (REROLL for a new one). Systems, weapons, drones, augments, crew; SHIP for upgrades and the reactor. Your ship comes back whole "
                      "every round, with what you bought." },
            { "SUDDEN DEATH", "After " + std::to_string(s.fightSeconds / 60) + " min of a fight the battery fires at both ships - every shot hits, both ships alike - and twice as "
                              "often every minute, until one is gone." },
            { "WATCHING", "Your fight is over: hover a name on the right for their ship, click it to watch their fight. Esc stops watching." },
        };
        int cy = y + 70;
        for (const Sec &sec : secs)
        {
            Text(F_TEXT, x + 30, cy, sec.head, pvpui::Yellow());
            int bh = (int)std::ceil(freetype::easy_measurePrintLines(F_SMALL, 0.f, 0.f, w - 220, sec.body).y);
            pvpui::PrintWrapped(F_SMALL, x + 180, cy + 2, w - 220, sec.body, C_TEXT);
            cy += std::max(22, bh + 12);
        }
        UiButton(x + w / 2 - 60, y + h - 52, 120, 36, "CLOSE", A_HELP);
        CSurface::GL_SetColor(COLOR_WHITE);
    }

    void DrawMetaStack()
    {
        const OrgState &st = g_org.State();
        if (!g_org.InGame() || st.phase != OrgPhase::Playing) return;
        CApp *app = App();
        if (!app || app->menu.bOpen || !app->gui) return;
        // Below the crew list (and its two buttons), whatever its length; never into the bottom bar.
        int crewBottom = 0;
        for (CrewBox *cb : app->gui->crewControl.crewBoxes) if (cb) crewBottom = std::max(crewBottom, cb->box.y + cb->box.h);
        std::vector<int> ids;
        for (int i = 0; i < pvp::ORG_MAX_PLAYERS; ++i) if (st.players[i].present) ids.push_back(i);
        std::stable_sort(ids.begin(), ids.end(), [&st](int a, int b) {
            if (st.players[a].eliminated != st.players[b].eliminated) return !st.players[a].eliminated;
            return st.players[a].metaHp > st.players[b].metaHp;
        });
        const int W = 150, ROW = 28;
        int h = (int)ids.size() * ROW + 8;
        int x = 8, y = std::max(crewBottom + 54, 300);
        if (y + h > 588) y = std::max(120, 588 - h);
        // In the shop the left is the shop panel's: the stack goes to the right edge (the store window is in the middle).
        if (PvpLobbyShopping()) { x = 1280 - W - 10; y = 104; }
        // Not while the store or the ship's screens are open: at the right edge from y 104, with 3 players or more
        // it lay over FTL's box describing the system under the mouse (from y 170) - "tooltips sometimes don't show
        // for systems in upgrades" (Robert, 2026-12-06, a 4-player game).
        if (PvpLobbyShopping() && (app->gui->storeScreens.bOpen || app->gui->shipScreens.bOpen)) return;
        pvpui::Plate(x - 4, y, W + 8, h, GL_Color(C_DIM.r, C_DIM.g, C_DIM.b, 1.f));
        // (watching another fight: that fight's two are marked - the watched player as "you", the other in red)
        int me = PvpSpectateWatching() ? PvpSpectateTarget() : g_org.MyId(), opp = st.OpponentOf(me);
        const pvp::OrgPairing *pair = st.PairingOf(me);
        int ghost = pair && pair->b == pvp::ORG_NOBODY ? pair->ghost : -1;
        int metaMax = std::max(1, (int)st.set.metaHp);
        int hoverId = -1, hoverY = 0;
        bool hoverWatch = false;
        Point mouse = Mouse();
        for (size_t k = 0; k < ids.size(); ++k)
        {
            int id = ids[k];
            const OrgPlayer &p = st.players[id];
            int ry = y + 5 + (int)k * ROW;
            if (mouse.x >= x && mouse.x < x + W && mouse.y >= ry - 1 && mouse.y < ry - 1 + ROW - 2) { hoverId = id; hoverY = ry; }
            bool facing = st.round.fighting && (id == opp || id == ghost);
            // (a click on a player whose fight is on, not ours: watch it)
            bool canWatch = id != g_org.MyId() && id != me && !p.eliminated && PvpSpectateCanWatch(id);
            int hot = canWatch ? pvpui::Hot(x, ry - 1, W, ROW - 2) : 0;
            int dy = hot == 2 ? 1 : 0;
            if (hot) CSurface::GL_DrawRect((float)x, (float)(ry - 1 + dy), (float)W, (float)(ROW - 2), GL_Color(pvpui::Yellow().r, pvpui::Yellow().g, pvpui::Yellow().b, hot == 2 ? 0.32f : 0.2f));
            else if (id == me) CSurface::GL_DrawRect((float)x, (float)ry - 1.f, (float)W, (float)ROW - 2.f, ColourOf(p.colour, 0.22f));
            GL_Color mark = facing ? C_BAD : id == me ? ColourOf(p.colour) : C_TEXT;
            if (facing) CSurface::GL_DrawRectOutline(x, ry - 1, W, ROW - 2, C_BAD, 2.f);
            GL_Color nameCol = p.eliminated ? C_DIM : mark;
            std::string name = p.name.size() > 14 ? p.name.substr(0, 13) + "." : p.name;
            Text(F_SMALL, x + 5, ry + 1 + dy, name + (facing && id == ghost ? "  (ghost)" : ""), nameCol);
            TextRight(F_SMALL, x + W - 5, ry + 1 + dy, p.eliminated ? std::string("OUT") : std::to_string(std::max(0, (int)p.metaHp)), p.eliminated ? C_BAD : C_TEXT);
            float frac = p.eliminated ? 0.f : std::max(0.f, std::min(1.f, (float)p.metaHp / (float)metaMax));
            GL_Color bar = frac > 0.5f ? C_GOOD : frac > 0.25f ? pvpui::Yellow() : C_BAD;
            pvpui::Bar(x + 4, ry + 15 + dy, W - 8, 8, frac, bar, p.eliminated ? GL_Color(C_DIM.r, C_DIM.g, C_DIM.b, 0.6f) : hot ? pvpui::Yellow() : id == me || facing ? mark : C_TEXT);
            if (canWatch) { Btn b = { x, ry - 1, W, ROW - 2, A_WATCH, id, "" }; g_btns.push_back(b); }
            if (id == hoverId) hoverWatch = canWatch;
        }
        if (hoverId >= 0) DrawPlayerCard(hoverId, x, W, hoverY, PvpLobbyShopping(), hoverWatch);
        CSurface::GL_SetColor(COLOR_WHITE);
    }

    // VICTORY / DEFEAT over the fight that has ended, and how many fights are still on: one of FTL's windows with
    // the word in FTL's title lettering (the outlined font of its buttons), green or red.
    void DrawFightEnd()
    {
        if (!g_org.InGame() || !g_overAt || !InArenaFight() || App()->menu.bOpen) return;
        if (g_overKey != PvpArenaFightNo() || PvpSpectateWatching()) return; // (watching another fight: not our banner over it)
        const OrgState &st = g_org.State();
        std::string big = g_overResult == 1 ? "VICTORY" : g_overResult == 2 ? "BOTH SHIPS LOST" : "DEFEAT";
        GL_Color col = g_overResult == 1 ? C_GOOD : C_BAD;
        pvpui::Window(420, 108, 440, 128);
        if (g_overResult == 2) pvpui::PrintTitle(640, 138, 1.f, big, col); // (too long for twice the size)
        else pvpui::PrintTitle(640, 120, 2.f, big, col);
        int left = 0;
        if (st.phase == OrgPhase::Playing && st.round.fighting)
            for (const pvp::OrgPairing &p : st.round.pairings) if (!p.done) ++left;
        std::string small = left > 0 ? "waiting for " + std::to_string(left) + (left == 1 ? " more fight" : " more fights") : std::string("the round is over");
        TextCentre(F_TEXT, 640, 204, small, C_TEXT);
        CSurface::GL_SetColor(COLOR_WHITE);
    }
}

void PvpOrgRender()
{
    g_btns.clear();
    if (!G_ || !App()) return;
    Scr s = Screen();
    if (s != S_JOIN && s != S_LOBBY && g_edit) StopEdit();
    switch (s)
    {
    case S_CHOICE: DrawChoice(); break;
    case S_JOIN: DrawJoin(); break;
    case S_LOBBY: DrawLobby(); break;
    case S_DRAFT: DrawDraft(); break;
    case S_ROUND: DrawRound(); break;
    case S_PREVIEW: DrawPreview(); break;
    case S_OVER: DrawOver(); break;
    default:
        if (g_org.InGame() && !App()->menu.bOpen) DrawRunStrip();
        DrawMetaStack();
        DrawFightEnd();
        DrawScrapInfo();
        break;
    }
    // FTL's main menu in a PvP run: our entries of it (HOST GAME, JOIN GAME, HANGAR) are clicked like our buttons.
    if (s == S_CHOICE || s == S_ROUND || s == S_NONE) MenuButtons();
    CSurface::GL_SetColor(COLOR_WHITE);
    PvpSpectateRender(); // (over all of it)
    if (s == S_NONE || s == S_ROUND) DrawBetting(); // (over the picture too: betting happens while the last fight's end is shown)
    if (g_help) { g_btns.clear(); DrawHelp(); } // (over everything: only its CLOSE is a button while it is open)
    CSurface::GL_SetColor(COLOR_WHITE);
}

bool PvpOrgMouseDown(int x, int y)
{
    // The ? page is open: a click anywhere closes it (and nothing under it gets the click).
    if (g_help) { g_help = false; return true; }
    // The betting panel's buttons are drawn over the spectator's picture: they come first.
    for (size_t i = g_btns.size(); i-- > 0;)
    {
        const Btn b = g_btns[i];
        if ((b.act != A_BET && b.act != A_BET_AMOUNT) || x < b.x || x >= b.x + b.w || y < b.y || y >= b.y + b.h) continue;
        std::string err;
        if (!DoAct(b.act, b.arg, err) && !err.empty()) Say(err);
        return true;
    }
    // Watching: a click on another player's bar switches to that fight (the stack is drawn over the watched fight).
    if (PvpSpectateWatching())
        for (size_t i = g_btns.size(); i-- > 0;)
        {
            const Btn b = g_btns[i];
            if (b.act != A_WATCH || x < b.x || x >= b.x + b.w || y < b.y || y >= b.y + b.h) continue;
            std::string err;
            if (!DoAct(b.act, b.arg, err) && !err.empty()) Say(err);
            return true;
        }
    if (PvpSpectateMouseDown(x, y)) return true;
    Scr s = Screen();
    if (s == S_NONE)
    {
        // In a run: the strip's own button (WATCH).
        for (size_t i = g_btns.size(); i-- > 0;)
        {
            const Btn b = g_btns[i];
            if (x < b.x || x >= b.x + b.w || y < b.y || y >= b.y + b.h) continue;
            std::string err;
            if (!DoAct(b.act, b.arg, err) && !err.empty()) Say(err);
            return true;
        }
        return false;
    }
    bool modal = s == S_JOIN || s == S_LOBBY || s == S_DRAFT || s == S_OVER || (s == S_ROUND && g_org.Me().eliminated);
    for (size_t i = g_btns.size(); i-- > 0;)
    {
        const Btn b = g_btns[i];
        if (x < b.x || x >= b.x + b.w || y < b.y || y >= b.y + b.h) continue;
        if (b.act != A_EDIT_NAME && b.act != A_EDIT_ADDR) StopEdit();
        std::string err;
        if (!DoAct(b.act, b.arg, err) && !err.empty()) Say(err);
        return true;
    }
    StopEdit();
    if (s == S_PREVIEW)
    {
        // A look, not a choice: the hangar's START is not pressed (TAKE SHIP is how a ship is taken).
        CApp *app = App();
        const Globals::Rect &r = app->menu.shipBuilder.startButton.hitbox;
        if (x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h) { Say("START is off while you look at a draft ship: TAKE SHIP or BACK."); return true; }
        if (x >= 10 && x < 286 && y >= 362 && y < 480) return true; // (our panel: the Ship Victories box under it gets nothing)
    }
    return modal; // (a screen of ours covers the menu: FTL's buttons under it get nothing)
}

bool PvpOrgKeyDown(int key, bool shift)
{
    if (g_help && (key == SDLK_ESCAPE || key == SDLK_RETURN || key == SDLK_SPACE)) { g_help = false; return true; }
    if (PvpSpectateKeyDown(key)) return true;
    if (!g_edit && Screen() == S_PREVIEW && (key == 13 || key == 271)) return true; // (Enter must not start a run from the preview)
    if (!g_edit) return false;
    std::string &t = g_edit == 1 ? g_name : g_address;
    size_t max = g_edit == 1 ? 16 : 40;
    if (key == 13 || key == 271 || key == 27)
    {
        int was = g_edit;
        StopEdit();
        if (was == 2 && key != 27) { std::string err; if (!DoJoin(g_address, err) && !err.empty()) Say(err); }
        return true;
    }
    if (key == 8) { if (!t.empty()) t.pop_back(); return true; }
    if (key >= 256 && key <= 265) key = '0' + (key - 256); // the number pad
    if (key == 266) key = '.';
    if (key >= 32 && key < 127 && t.size() < max)
    {
        char c = (char)key;
        if (shift && c >= 'a' && c <= 'z') c = (char)(c - 32);
        if (shift && c == ';') c = ':';
        if (g_edit == 2 && !((c >= '0' && c <= '9') || c == '.' || c == ':')) return true;
        t += c;
    }
    return true; // while a field is being typed no key reaches the game
}

int PvpOrgRunWithShip(const std::string &ship, bool restart) { return RunWithShip(ship, restart); }

// The hull this round's fights have, in % of each ship's own (100 outside a round of player fights).
int PvpOrgFightHullPercent()
{
    if (!g_org.InGame()) return 100;
    const OrgState &st = g_org.State();
    if (st.phase != OrgPhase::Playing || st.round.number == 0) return 100;
    return pvp::OrgFightHullPercent(st.round.number, st.set);
}
void PvpOrgLeaveRunToMenu() { LeaveRunToMenu(); }

bool PvpOrgShipColour(int localShip, float &r, float &g, float &b)
{
    if (!g_org.InGame()) return false;
    const OrgState &st = g_org.State();
    if (st.phase != OrgPhase::Playing && st.phase != OrgPhase::Results) return false;
    int shown = PvpSpectateWatching() ? PvpSpectateTarget() : g_org.MyId(); // (spectating: the watched player's ship is ours on screen)
    int id = localShip == 0 ? shown : st.OpponentOf(shown);
    if (id < 0 || !st.players[id].present) return false;
    const pvp::OrgColour &c = pvp::ORG_PALETTE[st.players[id].colour & 7];
    r = c.r / 255.f; g = c.g / 255.f; b = c.b / 255.f;
    return true;
}

// ============================================================ the crew's outline in the owner's colour
//
// FTL draws a crew member in two parts (CrewAnimation::OnRender, FTLGame.exe
// 0x46c7f0): first the "colour strip" - the glow round the sprite - tinted
// with one of four colours the function keeps for itself, then the sprite and
// its layers. Which colour (0x46cbd0 on): not the player's crew: COLOR_RED
// (0x46cf64; in colourblind mode COLOR_CB_BLUE, 0x46cbf2); the player's crew:
// COLOR_YELLOW when not selected (0x46d021), COLOR_GREEN when selected or
// under the mouse (0x46cfd4 / 0x46d050). They are GL_Colors in 0 - 255.
//
// In a fight of an organised game the red and the yellow are swapped for the
// owner's colour for the length of that one call: a crew member has the same
// outline on its owner's screen and on the opponent's, aboard either ship.
// The green of a selected crew member stays (it says "selected", not whose).
// An AI enemy's crew is never touched: PvpOrgShipColour answers only in a
// fight between two players.
//
// The three colours are found through the function's own instructions (each
// is a `movss xmm3, [address]`, F3 0F 10 1D + the address); if the bytes
// there are anything else (another FTL build) nothing is changed.
namespace
{
    float *g_tintRed = nullptr, *g_tintYellow = nullptr, *g_tintBlue = nullptr;
    int g_tintState = 0; // 0 not looked yet, 1 found, -1 not this build
    int g_tintCalls = 0;

    void FindTintColours()
    {
        g_tintState = -1;
#ifdef _WIN32
        uint8_t *base = (uint8_t*)GetModuleHandleA(nullptr);
        if (!base) return;
        static const uint32_t at[3] = { 0x6cf78, 0x6d03d, 0x6cc06 }; // COLOR_RED, COLOR_YELLOW, COLOR_CB_BLUE
        float *found[3] = { nullptr, nullptr, nullptr };
        for (int i = 0; i < 3; ++i)
        {
            const uint8_t *ins = base + at[i];
            if (ins[0] != 0xF3 || ins[1] != 0x0F || ins[2] != 0x10 || ins[3] != 0x1D) return;
            std::memcpy(&found[i], ins + 4, sizeof(float*));
            if (!found[i]) return;
            for (int k = 0; k < 4; ++k) if (!(found[i][k] >= 0.f && found[i][k] <= 255.f)) return;
        }
        if (!(found[0][0] > found[0][1] && found[0][0] > found[0][2])) return; // (red is not red)
        g_tintRed = found[0]; g_tintYellow = found[1]; g_tintBlue = found[2];
        g_tintState = 1;
#endif
        char buf[200];
        if (g_tintState == 1)
            std::snprintf(buf, sizeof(buf), "org: crew outline colours found (FTL's red %.0f,%.0f,%.0f yellow %.0f,%.0f,%.0f)", g_tintRed[0], g_tintRed[1], g_tintRed[2], g_tintYellow[0], g_tintYellow[1], g_tintYellow[2]);
        else std::snprintf(buf, sizeof(buf), "org: crew outline colours NOT found in this FTL build - crew keep FTL's red / yellow outline");
        PvpGetSession().Note(buf);
    }
}

HOOK_METHOD_PRIORITY(CrewAnimation, OnRender, -900, (float scale, int selectedState, bool outlineOnly) -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CrewAnimation::OnRender -> Begin (PvpOrgGame.cpp)\n")
    float r = 0.f, g = 0.f, b = 0.f;
    if (bDrone || !g_org.InGame() || !PvpArenaFighting() || !PvpOrgShipColour(iShipId == 0 ? 0 : 1, r, g, b)) return super(scale, selectedState, outlineOnly);
    if (g_tintState == 0) FindTintColours();
    if (g_tintState != 1) return super(scale, selectedState, outlineOnly);
    float keep[9];
    float *cols[3] = { g_tintRed, g_tintYellow, g_tintBlue };
    for (int i = 0; i < 3; ++i)
    {
        std::memcpy(keep + i * 3, cols[i], 3 * sizeof(float));
        cols[i][0] = r * 255.f; cols[i][1] = g * 255.f; cols[i][2] = b * 255.f;
    }
    ++g_tintCalls;
    super(scale, selectedState, outlineOnly);
    for (int i = 0; i < 3; ++i) std::memcpy(cols[i], keep + i * 3, 3 * sizeof(float));
}

// ============================================================ FTL's main menu in a PvP run
//
// Robert, 2026-12-04: "the menu should be redone and look like it should be there" - HOST GAME, JOIN GAME, OPTIONS,
// QUIT, "only relevant things", in place of FTL's whole menu with a box of ours in the corner.
//
// FTL's menu is a list of Button objects (MainMenu::buttons, filled once by MainMenu's constructor): OnRender
// (FTLGame.exe 0x4bfff8) draws the list, MouseMove (0x4c4e3c) moves the mouse over the list, and MouseClick
// (0x4c65e9 ...) acts on a button that is active and has the mouse on it. So an entry that is not in the list is
// neither drawn nor ever under the mouse: it cannot be clicked. In a PvP run the list is made, every frame, of
//
//   nothing of ours connected     HOST GAME, JOIN GAME, OPTIONS, QUIT
//   a round, between runs         HANGAR, OPTIONS, QUIT    (HANGAR: FTL's hangar, where NEW GAME led)
//   a direct 1v1 link is up       HANGAR, OPTIONS, QUIT    (the older modes: mode=auto / host / join)
//   a screen of ours is up        nothing (the join list, the lobby, the draft, the end, an eliminated player's
//                                 round screen: they take every click, as before)
//
// OPTIONS and QUIT are FTL's own buttons, untouched but for where they stand. HOST GAME, JOIN GAME and HANGAR are
// FTL Button objects too, so FTL's own loop puts the mouse on them (the same hover, the same cursor), but FTL
// has no picture for them: Button::OnRender is ours for these three and draws the word in FTL's menu lettering
// (pvpui::MenuWord). A click on one goes the way of all our buttons (PvpOrgRender lists them, PvpOrgMouseDown
// acts): what HOST / JOIN did in the corner box.
//
// The entries stand in FTL's own column: right-aligned at x 1200 (MainMenu::UpdateButtonLanguage, 0x4be5c7:
// x = 1200 - the picture's width), 58 px apart (MainMenu::Open: y 275, 333 ... 623), the hit box 2 px inside
// the picture top and bottom (0x4be5f8). OPTIONS keeps FTL's own place (y 507); QUIT moves up one, under it.

namespace
{
    void MenuLayout(MainMenu &menu)
    {
        for (int i = 0; i < MB_COUNT; ++i)
            if (!g_menuBtn[i])
            {
                g_menuBtn[i] = new struct Button(); // (kept for the life of the game, as the menu's own)
                g_menuBtn[i]->bActive = true;
            }
        std::vector<struct Button*> want;
        if (!menu.shipBuilder.bOpen)
        {
            switch (Screen())
            {
            case S_CHOICE: want = { g_menuBtn[MB_HOST], g_menuBtn[MB_JOIN], &menu.optionsButton, &menu.quitButton }; break;
            case S_ROUND: if (!g_org.Me().eliminated) want = { g_menuBtn[MB_HANGAR], &menu.optionsButton, &menu.quitButton }; break;
            case S_NONE: want = { g_menuBtn[MB_HANGAR], &menu.optionsButton, &menu.quitButton }; break;
            default: break;
            }
        }
        else want = menu.buttons; // (the hangar is drawn instead of the menu: nothing to arrange)
        int y = 565 - 58 * ((int)want.size() - 1);
        if (!menu.shipBuilder.bOpen)
            for (struct Button *b : want)
            {
                int ours = -1;
                for (int i = 0; i < MB_COUNT; ++i) if (b == g_menuBtn[i]) ours = i;
                if (ours >= 0)
                {
                    int w = pvpui::MenuWordWidth(MENU_WORD[ours]);
                    // right edge of the letters at 1167, as Multiverse's own entries (the picture's margin is 6 px)
                    b->position = Point(1173 - w, y);
                    b->hitbox.x = 1173 - w; b->hitbox.y = y + 2; b->hitbox.w = w; b->hitbox.h = 58;
                }
                else if (b->position.y != y) b->SetLocation(Point(b->position.x, y)); // (GenericButton::SetLocation moves the hit box with it)
                y += 58;
            }
        // An entry that is not shown has no mouse on it (MainMenu::MouseClick looks at bHover alone).
        struct Button *all[] = { &menu.continueButton, &menu.startButton, &menu.helpButton, &menu.statButton, &menu.optionsButton, &menu.creditsButton, &menu.quitButton,
                                 &menu.itbButton, g_menuBtn[MB_HOST], g_menuBtn[MB_JOIN], g_menuBtn[MB_HANGAR] };
        for (struct Button *b : all)
            if (std::find(want.begin(), want.end(), b) == want.end()) b->bHover = false;
        if (menu.buttons != want)
        {
            // (never more entries than FTL's own list held: the list's memory stays the game's)
            menu.buttons.clear();
            for (struct Button *b : want) menu.buttons.push_back(b);
        }
    }
}

HOOK_METHOD(MainMenu, OnRender, () -> void)
{
    LOG_HOOK("HOOK_METHOD -> MainMenu::OnRender -> Begin (PvpOrgGame.cpp)\n")
    if (g_on && bOpen) MenuLayout(*this);
    super();
}

// (the mouse moves between frames: the list is right before FTL's own handlers use it)
HOOK_METHOD(MainMenu, MouseMove, (int x, int y) -> void)
{
    LOG_HOOK("HOOK_METHOD -> MainMenu::MouseMove -> Begin (PvpOrgGame.cpp)\n")
    if (g_on && bOpen) MenuLayout(*this);
    super(x, y);
}

HOOK_METHOD(MainMenu, MouseClick, (int x, int y) -> void)
{
    LOG_HOOK("HOOK_METHOD -> MainMenu::MouseClick -> Begin (PvpOrgGame.cpp)\n")
    if (g_on && bOpen) MenuLayout(*this);
    super(x, y);
}

HOOK_METHOD(Button, OnRender, () -> void)
{
    LOG_HOOK("HOOK_METHOD -> Button::OnRender -> Begin (PvpOrgGame.cpp)\n")
    for (int i = 0; i < MB_COUNT; ++i)
        if (this == g_menuBtn[i])
        {
            // FTL's three pictures of a menu button: off, on, under the mouse (Button::OnRender, 0x573cf1). Pressed
            // in for the moment of the click, as all our buttons.
            // (bHover is FTL's own: MainMenu::MouseMove, which stops while one of FTL's screens is over the menu)
            int d = bActive && bHover && pvpui::Hot(hitbox.x, hitbox.y, hitbox.w, hitbox.h) == 2 ? 1 : 0;
            pvpui::MenuWord(MENU_WORD[i], position.x + d, position.y + d, !bActive ? 0 : bHover ? 2 : 1);
            return;
        }
    super();
}

// ============================================================ test interface

void PvpOrgTestState(pvp::JOut &j)
{
    const OrgState &st = g_org.State();
    j.Obj();
    j.K("on").B(g_on).K("role").S(g_org.IsHost() ? "host" : (g_org.GetRole() == pvp::Organiser::Role::Client ? "client" : "none"));
    j.K("in_game").B(g_org.InGame()).K("joining").B(g_org.Joining()).K("my_id").I(g_org.MyId()).K("screen").S(ScreenName(Screen()));
    j.K("problem").S(g_org.Problem()).K("note").S(g_note).K("name_field").S(g_name).K("address_field").S(g_address).K("editing").I(g_edit);
    j.K("preview").I(g_preview).K("draft_pool").I(g_org.IsHost() || g_preview >= 0 ? (long long)AllShips().size() : -1);
    j.K("lobby_port").I(g_cfg.LobbyPort()).K("org_protocol").I(pvp::ORG_PROTOCOL_VERSION).K("ping_ms").I(g_org.PingMs());
    j.K("fight_link").Obj();
    j.K("started").B(g_linkStarted).K("listen_port").I(Net().ListenPort()).K("ready").B(Net().IsReady()).K("host").B(Net().IsReady() && Net().IsHost()).K("peer").S(Net().PeerAddress());
    j.EndObj();
    j.K("crew_tint").Obj();
    j.K("state").S(g_tintState == 1 ? "found" : (g_tintState < 0 ? "not found" : "not looked yet")).K("calls").I(g_tintCalls);
    {
        float r = 0.f, g = 0.f, b = 0.f;
        j.K("ship_colours").Arr();
        for (int ship = 0; ship < 2; ++ship)
        {
            j.Obj();
            bool have = PvpOrgShipColour(ship, r, g, b);
            j.K("ship").S(ship ? "opponent" : "own").K("have").B(have);
            if (have) j.K("r").I((int)(r * 255.f + 0.5f)).K("g").I((int)(g * 255.f + 0.5f)).K("b").I((int)(b * 255.f + 0.5f));
            j.EndObj();
        }
        j.EndArr();
    }
    j.EndObj();
    j.K("local_addresses").Arr();
    for (const std::string &a : pvp::UdpSocket::LocalAddresses()) j.S(a);
    j.EndArr();
    j.K("list").Obj();
    j.K("open").B(g_list != nullptr).K("problem").S(g_list ? g_list->Problem() : std::string());
    j.K("asked").Arr();
    if (g_list) for (const std::string &a : g_list->Asked()) j.S(a);
    j.EndArr();
    j.K("games").Arr();
    if (g_list)
        for (const pvp::GameAd &g : g_list->Games())
        {
            j.Obj();
            j.K("name").S(g.name).K("host").S(g.hostName).K("address").S(g.address).K("port").I(g.port).K("players").I(g.players).K("slots").I(g.slots).K("phase").S(pvp::OrgPhaseName(g.phase));
            j.K("pvp_version").S(g.pvpVersion).K("protocol").I(g.protocol).K("game_id").I(g.gameId).K("source").S(g.source);
            j.EndObj();
        }
    j.EndArr();
    j.EndObj();
    j.K("buttons").Arr();
    for (const Btn &b : g_btns) { j.Obj(); j.K("label").S(b.label).K("x").I(b.x + b.w / 2).K("y").I(b.y + b.h / 2); j.EndObj(); }
    j.EndArr();
    if (g_org.InGame())
    {
        j.K("game").Obj();
        j.K("id").I(st.gameId).K("name").S(st.gameName).K("phase").S(pvp::OrgPhaseName(st.phase)).K("draft_no").I(st.draftNo);
        j.K("settings").Obj();
        j.K("slots").I(st.set.slots).K("rounds").I(st.set.rounds).K("scrap").I(st.set.scrap).K("scrap_floor").I(st.set.scrapFloor).K("draft").I(st.set.draft).K("draft_reference").I(st.set.draftReference);
        j.K("meta_hp").I(st.set.metaHp).K("shop_seconds").I(st.set.shopSeconds).K("reroll_cost").I(st.set.rerollCost);
        j.K("interest_per").I(st.set.interestPer).K("interest_max").I(st.set.interestMax).K("help_open").B(g_help);
        j.K("ai_difficulty").S(pvp::OrgAiDifficultyName(st.set.aiDifficulty)).K("last_standing").B(st.set.lastStanding != 0).K("hull_start").I(st.set.hullStart).K("hull_step").I(st.set.hullStep).K("fight_hull_percent").I(PvpOrgFightHullPercent());
        j.K("fight_seconds").I(st.set.fightSeconds).K("tournament_every").I(st.set.tournamentEvery).K("income_base").I(st.set.incomeBase).K("income_win").I(st.set.incomeWin);
        j.EndObj();
        j.K("winner").I(st.winner == pvp::ORG_NOBODY ? -1 : (int)st.winner);
        std::string why;
        j.K("can_start").B(g_org.CanStart(&why)).K("cannot_start_why").S(why);
        j.K("players").Obj();
        for (int i = 0; i < pvp::ORG_MAX_PLAYERS; ++i)
        {
            const OrgPlayer &p = st.players[i];
            if (!p.present) continue;
            j.K(std::to_string(i)).Obj();
            j.K("name").S(p.name).K("colour").I(p.colour).K("colour_name").S(pvp::ORG_PALETTE[p.colour & 7].name).K("ready").B(p.ready).K("connected").B(p.connected);
            j.K("ship").S(p.ship).K("ship_value").I(p.shipValue).K("scrap").I(p.scrap).K("pick").I(p.pick);
            j.K("offers").Arr();
            for (const pvp::OrgOffer &o : p.offers) { j.Obj(); j.K("ship").S(o.ship).K("name").S(o.name).K("value").I(o.value); j.EndObj(); }
            j.EndArr();
            j.K("wins").I(p.wins).K("losses").I(p.losses).K("win_streak").I(p.winStreak).K("loss_streak").I(p.lossStreak).K("meta_hp").I(p.metaHp).K("eliminated").B(p.eliminated);
            j.K("loadout_bytes").I((long long)p.loadout.size()).K("place").I(p.place).K("missiles").I(p.missiles).K("drone_parts").I(p.droneParts);
            j.K("last_damage").I(p.lastDamage).K("last_income").I(p.lastIncome).K("inc_base").I(p.incBase).K("inc_win").I(p.incWin).K("inc_streak").I(p.incStreak).K("inc_prize").I(p.incPrize).K("inc_interest").I(p.incInterest).K("inc_round").I(p.incRound).K("bet_on").I(p.betOn == pvp::ORG_NOBODY ? -1 : p.betOn).K("bet_amount").I(p.betAmount).K("bet_result").I(p.betResult);
            j.EndObj();
        }
        j.EndObj();
        j.K("round").Obj();
        j.K("number").I(st.round.number).K("kind").I((int)st.round.kind).K("kind_name").S(KindName(st.round.kind)).K("fighting").B(st.round.fighting).K("ms_left").I(st.round.msLeft).K("ai_level").I(st.round.aiLevel);
        j.K("ai_fight").B(PvpArenaAiFighting()).K("current").I(st.round.current == pvp::ORG_NOBODY ? -1 : st.round.current).K("betting").B(st.round.betting);
        j.K("spectate");
        PvpSpectateTestState(j);
        j.K("pairings").Arr();
        for (const pvp::OrgPairing &p : st.round.pairings)
        {
            j.Obj();
            j.K("a").I(p.a).K("b").I(p.b == pvp::ORG_NOBODY ? -1 : p.b).K("host").I(p.host == pvp::ORG_NOBODY ? -1 : p.host).K("host_addr").S(g_org.FightAddress(p)).K("host_port").I(p.hostPort);
            j.K("done").B(p.done).K("winner").I(p.winner == pvp::ORG_NOBODY ? -1 : p.winner == pvp::ORG_AI ? -2 : p.winner); // (-2: the AI)
            j.EndObj();
        }
        j.EndArr();
        j.EndObj();
        j.EndObj();
    }
    j.EndObj();
}

void PvpOrgTestAct(const pvp::JVal &req, pvp::JOut &j, std::string &err)
{
    std::string op = req.StrOr("op", "");
    j.K("op").S(op);
    // Every op goes through what the screen's own button does (DoAct).
    if (op == "host") DoAct(A_HOST, 0, err);
    else if (op == "list") DoAct(A_JOIN_OPEN, 0, err);
    else if (op == "list_close") DoAct(A_JOIN_BACK, 0, err);
    else if (op == "join")
    {
        // address= (the JOIN BY ADDRESS box) or game= (the n-th row of the list)
        if (req.Has("game")) DoAct(A_JOIN_GAME, req.IntOr("game", 0), err);
        else { g_address = req.StrOr("address", "127.0.0.1"); DoAct(A_JOIN_ADDR, 0, err); }
    }
    else if (op == "leave") DoAct(A_LEAVE, 0, err);
    else if (op == "name") { g_name = req.StrOr("name", ""); g_edit = 1; StopEdit(); }
    else if (op == "colour") DoAct(A_COLOUR, req.IntOr("colour", 0), err);
    else if (op == "ready") { if (g_org.Me().ready != req.BoolOr("on", true)) DoAct(A_READY, 0, err); }
    else if (op == "kick") DoAct(A_KICK, req.IntOr("player", -1), err);
    else if (op == "settings")
    {
        const pvp::OrgSettings &s = g_org.State().set;
        if (req.Has("slots")) DoAct(A_SLOTS, req.IntOr("slots", s.slots) - s.slots, err);
        if (err.empty() && req.Has("rounds")) DoAct(A_ROUNDS, req.IntOr("rounds", s.rounds) - s.rounds, err);
        if (err.empty() && req.Has("scrap")) DoAct(A_SCRAP, req.IntOr("scrap", s.scrap) - s.scrap, err);
        if (err.empty() && req.Has("draft") && (req.IntOr("draft", 3) != 0) != (s.draft != 0)) DoAct(A_DRAFT, 0, err);
        // (no buttons for these yet: the test interface sets them directly)
        if (err.empty() && (req.Has("shop_seconds") || req.Has("fight_seconds") || req.Has("meta_hp") || req.Has("tournament_every") || req.Has("hull_start") || req.Has("hull_step") || req.Has("interest_per") || req.Has("interest_max") || req.Has("ai_difficulty") || req.Has("last_standing")))
        {
            pvp::OrgSettings n = g_org.State().set;
            n.aiDifficulty = (uint8_t)std::max(0, std::min((int)pvp::ORG_AI_HARD, req.IntOr("ai_difficulty", n.aiDifficulty)));
            n.lastStanding = (uint8_t)(req.IntOr("last_standing", n.lastStanding) ? 1 : 0);
            n.interestPer = (uint8_t)std::max(0, std::min(100, req.IntOr("interest_per", n.interestPer)));
            n.interestMax = (uint8_t)std::max(0, std::min(100, req.IntOr("interest_max", n.interestMax)));
            n.hullStart = (uint8_t)std::max(10, std::min(100, req.IntOr("hull_start", n.hullStart)));
            n.hullStep = (uint8_t)std::max(0, std::min(50, req.IntOr("hull_step", n.hullStep)));
            n.shopSeconds = (uint16_t)std::max(3, std::min(600, req.IntOr("shop_seconds", n.shopSeconds)));
            n.fightSeconds = (uint16_t)std::max(10, std::min(1800, req.IntOr("fight_seconds", n.fightSeconds)));
            n.metaHp = std::max(1, std::min(1000, req.IntOr("meta_hp", n.metaHp)));
            n.tournamentEvery = (uint8_t)std::max(0, std::min(20, req.IntOr("tournament_every", n.tournamentEvery)));
            if (!g_org.SetSettings(n, &err)) {}
            g_hostSet = g_org.State().set;
        }
    }
    else if (op == "end_fight")
    {
        // Ends this copy's fight the way the game would see it: "win" takes the enemy's hull to 0, "lose" ours.
        std::string how = req.StrOr("how", "win");
        ShipManager *ship = G_->GetShipManager(how == "lose" ? 0 : 1);
        if (!ship || (!PvpArenaAiFighting() && !PvpArenaFighting())) err = "not in a fight";
        else { ship->ship.hullIntegrity.first = 0; j.K("ended").S(how); }
    }
    else if (op == "start") DoAct(A_START, 0, err);
    else if (op == "pick") DoAct(A_PICK, req.IntOr("index", 0), err);
    else if (op == "info") DoAct(A_INFO, req.IntOr("index", 0), err);
    else if (op == "info_back") DoAct(A_INFO_BACK, 0, err);
    else if (op == "back") DoAct(A_BACK_LOBBY, 0, err);
    else if (op == "cut") g_org.DebugCutLine();
    else if (op == "bet") { g_betAmount = req.IntOr("amount", 20); DoAct(A_BET, req.IntOr("on", -1), err); }
    else if (op == "watch") { int t = req.IntOr("player", -1); if (t < 0) PvpSpectateWatch(-1); else DoAct(A_WATCH, t, err); }
    else if (op == "ship_values") { PvpOrgTestShipValues(req, j, err); return; } // (the same as cmd ship_values, for a test MCP that only has `act`)
    else err = "org: unknown op '" + op + "' (host, list, list_close, join, leave, name, colour, ready, kick, settings, start, pick, back, cut)";
    if (err.empty()) j.K("screen").S(ScreenName(Screen())).K("in_game").B(g_org.InGame()).K("phase").S(pvp::OrgPhaseName(g_org.State().phase));
}

// cmd ship_values: what every ship the hangar offers is worth, with the parts
// of the sum. format=csv gives one text (the table kept as pvp/ship_values.csv).
void PvpOrgTestShipValues(const pvp::JVal &req, pvp::JOut &j, std::string &err)
{
    (void)err;
    const std::vector<ShipRow> &rows = AllShips();
    std::string only = req.StrOr("ship", "");
    j.K("count").I((long long)rows.size()).K("hull_base").I(pvp::SHIP_VALUE_HULL_BASE).K("hull_point").I(pvp::SHIP_VALUE_HULL_POINT);
    if (req.StrOr("format", "csv") == "csv" && only.empty())
    {
        std::string csv = "ship,class,name,value,weapons,drones,augments,systems,reactor,crew,hull,consumables,n_weapons,n_drones,n_augments,n_crew,reactor_bars,hull_points,missiles,drone_parts,capped_prices,correction\n";
        auto clean = [](std::string s) { for (char &c : s) if (c == ',' || c == '\n' || c == '\r' || c == '"') c = ' '; return s; };
        for (const ShipRow &r : rows)
        {
            char buf[400];
            std::snprintf(buf, sizeof(buf), "%s,%s,%s,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d\n", r.ship.c_str(), clean(r.cls).c_str(), clean(r.name).c_str(), r.v.Total(), r.v.weapons, r.v.drones, r.v.augments, r.v.systems,
                          r.v.reactor, r.v.crew, r.v.hull, r.v.consumables, (int)r.in.weaponCosts.size(), (int)r.in.droneCosts.size(), (int)r.in.augmentCosts.size(), (int)r.in.crewCosts.size(), (int)r.in.reactorBarCosts.size(),
                          r.in.hull, r.in.missiles, r.in.droneParts, r.v.capped, r.v.correction);
            csv += buf;
        }
        j.K("csv").S(csv);
        return;
    }
    j.K("ships").Arr();
    for (const ShipRow &r : rows)
    {
        if (!only.empty() && r.ship != only) continue;
        j.Obj();
        j.K("ship").S(r.ship).K("class").S(r.cls).K("name").S(r.name).K("value").I(r.v.Total());
        j.K("weapons").I(r.v.weapons).K("drones").I(r.v.drones).K("augments").I(r.v.augments).K("systems").I(r.v.systems).K("reactor").I(r.v.reactor).K("crew").I(r.v.crew).K("hull").I(r.v.hull).K("consumables").I(r.v.consumables).K("correction").I(r.v.correction);
        if (!only.empty())
        {
            j.K("capped_prices").I(r.v.capped);
            j.K("systems_detail").Arr();
            for (const pvp::ShipValueSystem &s : r.in.systems)
            {
                j.Obj();
                j.K("name").S(s.name).K("level").I(s.level).K("buy").I(s.buyCost).K("sold_at").I(s.soldAtLevel);
                j.K("upgrades").Arr(); for (int c : s.upgradeCosts) j.I(c); j.EndArr();
                j.EndObj();
            }
            j.EndArr();
            j.K("weapon_costs").Arr(); for (int c : r.in.weaponCosts) j.I(c); j.EndArr();
            j.K("drone_costs").Arr(); for (int c : r.in.droneCosts) j.I(c); j.EndArr();
            j.K("augment_costs").Arr(); for (int c : r.in.augmentCosts) j.I(c); j.EndArr();
            j.K("crew_costs").Arr(); for (int c : r.in.crewCosts) j.I(c); j.EndArr();
            j.K("reactor_bars").I((long long)r.in.reactorBarCosts.size()).K("hull_points").I(r.in.hull).K("missiles").I(r.in.missiles).K("drone_parts").I(r.in.droneParts).K("fuel").I(r.in.fuel);
        }
        j.EndObj();
    }
    j.EndArr();
}
