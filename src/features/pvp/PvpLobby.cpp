// FTL PvP - the lobby before a fight (protocol 23).
//
//   lobby   both connected, in the main menu or FTL's hangar: each player has
//           a name, the host sets the starting scrap, everyone sees everyone's
//           name / ship / stage live.
//   ship    FTL's own hangar (ShipBuilder), Hyperspace's custom ships included.
//           START begins the run as before.
//   shop    at the start beacon, before the opponent's ship is put up: the scrap
//           is set to the host's figure and a store opens. The store is
//           Hyperspace's custom store (CustomStore.cpp) with a definition made
//           here instead of read from hyperspace.xml: every system the ship can
//           still take, and the host's random pick of weapons, drones, augments
//           and crew from the blueprints FTL itself would stock (rarity > 0).
//           System levels and the reactor are FTL's own upgrade screen.
//   ready   both press READY; the host has checked what each player says its
//           ship is against the scrap, the stock and the prices (Audit), and
//           says GO. From there the fight starts exactly as it did before
//           (ArenaShip -> the opponent's copy is built -> Loadout).
//
// WHAT IS WHOSE. A player's ship before the fight exists only on that
// player's copy, so purchases are made there, through FTL's own store and
// upgrade code (which checks scrap, slots and prerequisites the way it does
// in a normal run). The host does not perform them; it CHECKS them: after
// every change a player sends what its ship now is, and the host works out
// what that must have cost from its own blueprints and the stock it made. A
// ship that cannot be explained is refused, and a refused player cannot be
// ready. The final ship reaches the other copy the way it always has
// (Loadout, crew roster in Intent / frames).
//
// BUILT FOR MORE THAN TWO. Everything here is kept per player id and per
// round: Player records in a table (id 0 = the host), settings and stock with
// a round number, GO with a list of pairings. Today there are two players,
// one pairing and the stock is made once per round; see DESIGN.md for what a
// 4-8 player mode with repeated shop rounds would add.

#include "Global.h"
#include "Colors.h"
#include "CustomStore.h"
#include "CustomShipSelect.h"
#include "CustomUpgrades.h"
#include "CustomAugments.h"
#include "ShipUnlocks.h"
#include "features/pvp/PvpGame.h"
#include "features/pvp/PvpSpectate.h"
#include "features/pvp/PvpLobby.h"
#include "features/pvp/PvpOrgGame.h"
#include "features/pvp/PvpUi.h"
#include "features/pvp/net/PvpTestJson.h"
#include <algorithm>
#include <cmath>
#include <map>
#include <functional>
#include <set>

using pvp::MsgType;

namespace
{
    const int MAX_PLAYERS = 8;
    const char *const STORE_ID = "PVP_SHOP";

    enum Stage : uint8_t { ST_MENU = 0, ST_HANGAR = 1, ST_SHOP = 2, ST_FIGHT = 3 };
    const char *StageName(int s) { static const char *n[] = { "menu", "hangar", "shop", "fight" }; return s >= 0 && s < 4 ? n[s] : "?"; }

    // What a ship is made of, as far as the shop can change it.
    struct Snapshot
    {
        int scrap = 0, reactor = 0, hull = 0, fuel = 0, missiles = 0, droneParts = 0;
        std::vector<std::pair<int, int>> systems; // type, level
        std::vector<std::string> weapons, drones; // equipped, by slot
        std::vector<std::string> cargo;           // weapons and drones in the hold
        std::map<std::string, int> augments;
        std::vector<std::string> crew;            // species, sorted
        // How each crew member looks and is called (protocol 28): every round is a new run of the drafted ship, so
        // without this the crew came back with new names and new random looks (play-test 2026-12-03). Sorted by
        // species, then name. Not part of the shop's checks.
        struct Look { std::string species, name; bool male = true; std::vector<uint8_t> colours; };
        std::vector<Look> looks;

        void Write(pvp::Writer &w) const
        {
            w.I32(scrap).I32(reactor).I32(hull).I32(fuel).I32(missiles).I32(droneParts);
            w.U8((uint8_t)std::min<size_t>(systems.size(), 60));
            for (size_t i = 0; i < systems.size() && i < 60; ++i) w.U8((uint8_t)systems[i].first).U8((uint8_t)systems[i].second);
            const std::vector<std::string> *lists[4] = { &weapons, &drones, &cargo, &crew };
            for (const auto *l : lists)
            {
                w.U8((uint8_t)std::min<size_t>(l->size(), 60));
                for (size_t i = 0; i < l->size() && i < 60; ++i) w.Str((*l)[i]);
            }
            w.U8((uint8_t)std::min<size_t>(augments.size(), 200));
            size_t k = 0;
            for (const auto &a : augments) { if (k++ >= 200) break; w.Str(a.first).U8((uint8_t)std::max(0, std::min(255, a.second))); }
            w.U8((uint8_t)std::min<size_t>(looks.size(), 60));
            for (size_t i = 0; i < looks.size() && i < 60; ++i)
            {
                const Look &l = looks[i];
                w.Str(l.species).Str(l.name).U8(l.male ? 1 : 0).U8((uint8_t)std::min<size_t>(l.colours.size(), 16));
                for (size_t c = 0; c < l.colours.size() && c < 16; ++c) w.U8(l.colours[c]);
            }
        }
        void Read(pvp::Reader &r)
        {
            *this = Snapshot();
            scrap = r.I32(); reactor = r.I32(); hull = r.I32(); fuel = r.I32(); missiles = r.I32(); droneParts = r.I32();
            systems.resize(std::min<int>(r.U8(), 60));
            for (auto &s : systems) { s.first = r.U8(); s.second = r.U8(); }
            std::vector<std::string> *lists[4] = { &weapons, &drones, &cargo, &crew };
            for (auto *l : lists) { l->resize(std::min<int>(r.U8(), 60)); for (auto &s : *l) s = r.Str(); }
            for (int i = 0, n = r.U8(); i < n && r.Ok(); ++i) { std::string a = r.Str(); augments[a] = r.U8(); }
            looks.resize(std::min<int>(r.U8(), 60));
            for (Look &l : looks)
            {
                l.species = r.Str(); l.name = r.Str(); l.male = r.U8() != 0;
                l.colours.resize(std::min<int>(r.U8(), 16));
                for (uint8_t &c : l.colours) c = r.U8();
            }
        }
        std::string Key() const
        {
            pvp::Writer w(MsgType::LobbyPlayer);
            Write(w);
            return std::string(w.Data().begin(), w.Data().end());
        }
        // For the log and the test interface: one line.
        std::string Text() const
        {
            std::string t = "scrap " + std::to_string(scrap) + ", reactor " + std::to_string(reactor) + ", missiles " + std::to_string(missiles) + ", drone parts " + std::to_string(droneParts) + ", systems";
            for (const auto &s : systems) t += " " + std::to_string(s.first) + ":" + std::to_string(s.second);
            t += ", weapons";
            for (const auto &s : weapons) t += " " + (s.empty() ? std::string("-") : s);
            t += ", drones";
            for (const auto &s : drones) t += " " + (s.empty() ? std::string("-") : s);
            t += ", cargo";
            for (const auto &s : cargo) t += " " + s;
            t += ", augments";
            for (const auto &a : augments) t += " " + a.first + "x" + std::to_string(a.second);
            t += ", crew";
            for (const auto &s : crew) t += " " + s;
            return t;
        }
    };

    struct Player
    {
        bool present = false;
        std::string name, ship;
        uint8_t stage = ST_MENU;
        bool ready = false;
        uint32_t round = 0;       // the round its shop / ready belong to
        bool hasBase = false, hasNow = false;
        Snapshot base, now;       // the ship as the run began / as it is
        // The host's verdict on `now` (0 none yet, 1 ok, 2 refused), told to everyone.
        uint8_t audit = 0;
        std::string auditWhy;
        int spent = 0, accounted = 0;
    };

    // One thing the shop sells besides systems. cat: 0 weapon, 1 drone, 2 augment, 3 crew.
    struct StockItem { uint8_t cat = 0; std::string bp; int price = 0; };
    struct Stock
    {
        uint32_t round = 0;
        bool have = false;
        std::vector<StockItem> items;
        int missiles = 0, missilePrice = 0, droneParts = 0, dronePartPrice = 0;
        uint8_t rerolls = 0; // how often this round's shop was rerolled (organised games)
        void Write(pvp::Writer &w) const
        {
            w.U32(round).U16((uint16_t)items.size());
            for (const StockItem &i : items) w.U8(i.cat).Str(i.bp).I32(i.price);
            w.I32(missiles).I32(missilePrice).I32(droneParts).I32(dronePartPrice).U8(rerolls);
        }
        void Read(pvp::Reader &r)
        {
            *this = Stock();
            round = r.U32();
            items.resize(std::min<int>(r.U16(), 400));
            for (StockItem &i : items) { i.cat = r.U8(); i.bp = r.Str(); i.price = r.I32(); }
            missiles = r.I32(); missilePrice = r.I32(); droneParts = r.I32(); dronePartPrice = r.I32();
            rerolls = r.U8();
            have = r.Ok();
        }
        std::string Text() const
        {
            static const char *cats[] = { "weapons", "drones", "augments", "crew" };
            std::string t;
            for (int c = 0; c < 4; ++c)
            {
                t += std::string(c ? "; " : "") + cats[c] + ":";
                for (const StockItem &i : items) if (i.cat == c) t += " " + i.bp + "(" + std::to_string(i.price) + ")";
            }
            t += "; missiles " + std::to_string(missiles) + " at " + std::to_string(missilePrice) + "; drone parts " + std::to_string(droneParts) + " at " + std::to_string(dronePartPrice);
            return t;
        }
    };

    struct RoundSettings
    {
        bool lobbyOn = true;     // the host's lobby= setting
        uint32_t round = 1;
        int scrap = 150;
        uint8_t stockMode = 0;   // 0 the same stock for every player, 1 a stock of its own per player
        uint32_t seed = 0;
    };

    // ---- this copy
    pvp::Config g_cfg;
    RoundSettings g_set;
    bool g_haveSettings = false;        // guest: the host's have arrived on this connection
    Player g_players[MAX_PLAYERS];
    Stock g_stock[MAX_PLAYERS];         // host: per player; guest: only its own slot is filled
    std::string g_lastSentTo[MAX_PLAYERS]; // host (organised games): what each player was last sent
    std::string g_myName;
    bool g_ready = false;
    bool g_readyPending = false, g_readySettled = false; // READY pressed, waiting for the ship to stop changing
    uint64_t g_readyPendingAt = 0;
    bool g_shopPending = false, g_shopOpen = false, g_released = true, g_skipShop = false, g_skipThisRun = false;
    uint64_t g_runStartedAt = 0;
    std::string g_runShip;
    uint32_t g_shopRound = 0;
    int g_rerollsSeen = 0;              // the rerolls of this shop already paid for and shown
    int g_inspect = -1;                 // the player whose ship the shop's OTHER SHIPS window shows (organised games)
    Snapshot g_base;
    bool g_hasBase = false;
    int g_appliedScrap = 0;
    uint32_t g_conn = 0;
    std::string g_lastSentRecord, g_lastSentSettings;
    uint64_t g_lastSentAt = 0;
    std::string g_note;                 // one line under the panel (why READY was refused, ...)
    uint64_t g_noteAt = 0;
    bool g_editingName = false;
    uint32_t g_goRound = 0;             // the last round GO was given for
    int g_testBuys = 0;
    std::vector<std::string> g_resourceNames; // the store's resource boxes, in their order ("missiles", "drones")

    pvp::Session &Net() { return PvpGetSession(); }
    // TWO WAYS A SHOP IS RUN (0.14):
    //  * a direct 1v1 link (mode=auto / host / join / relay / steam in pvp_config.txt): the fight link's host
    //    is the shop's host, the players are 0 (host) and 1 (guest), the messages go over the fight link;
    //  * an organised game (Host game / Join game, PvpOrganiser.h): the organiser is the shop's host for every
    //    player, ids are the organiser's, the messages go over the organiser link, each player has a scrap
    //    account of its own (the draft's balanced scrap), and the opponent is whoever the round's pairing says.
    pvp::Organiser &Org() { return PvpOrg(); }
    bool OrgMode() { return Org().InGame(); }
    bool LinkUp() { return OrgMode() ? true : Net().IsReady(); }
    bool IsHost() { return OrgMode() ? Org().IsHost() : Net().IsHost(); }
    int MyId() { return OrgMode() ? std::max(0, Org().MyId()) : (Net().IsHost() ? 0 : 1); }
    // -1: nobody (an organised round in which this player has no opponent).
    int OtherId() { return OrgMode() ? Org().State().OpponentOf(Org().MyId()) : (Net().IsHost() ? 1 : 0); }
    bool Active()
    {
        if (OrgMode()) return Org().State().phase == pvp::OrgPhase::Playing || Org().State().phase == pvp::OrgPhase::Results;
        return Net().IsReady() && g_set.lobbyOn;
    }
    const Player &Opp() { static const Player nobody; int o = OtherId(); return o >= 0 && o < MAX_PLAYERS ? g_players[o] : nobody; }
    // A player's scrap for this round's shop.
    int BudgetOf(int id) { return OrgMode() && id >= 0 && id < MAX_PLAYERS && Org().State().players[id].present ? Org().State().players[id].scrap : g_set.scrap; }
    // What tells a new game / round / connection apart from the one before.
    // The shop round of an organised game: a number of its own per draft and round, known to every copy from the organiser's state.
    uint32_t OrgRoundNo() { return Org().State().draftNo * 1000u + Org().State().round.number; }
    // Before a game's FIRST fight there is no shop, only FTL's upgrade screen (system levels, reactor); the shop
    // comes after every fight from then on (Robert, 2026-12-03). The 1v1 modes keep their start shop.
    bool UpgradeOnly(uint32_t round) { return OrgMode() && round % 1000u == 1u; }
    // Never 0 (no link yet), and different for every round: "| 1" made rounds 1 and 2 (3 and 4, ...) the same
    // number (the game id is odd), so the host never started round 2's shop.
    uint32_t LinkNo() { return OrgMode() ? (Org().State().gameId * 31u + OrgRoundNo()) * 2u + 1u : Net().ConnectionNo(); }
    void SendUp(const std::vector<uint8_t> &frame) { if (OrgMode()) { if (!Org().IsHost()) Org().SendLobby(frame); } else Net().SendGame(frame); }
    void HostSend(int to, const std::vector<uint8_t> &frame) { if (OrgMode()) Org().SendLobby(frame, to); else Net().SendGame(frame); }

    CApp *App() { return G_ ? G_->GetCApp() : nullptr; }
    CommandGui *Gui()
    {
        CApp *app = App();
        WorldManager *world = G_ ? G_->GetWorld() : nullptr;
        if (!app || !world || app->menu.bOpen || !world->bStartedGame || !world->playerShip || !app->gui) return nullptr;
        return app->gui->shipComplete ? app->gui : nullptr;
    }

    void Note(const std::string &s) { Net().Note("lobby: " + s); }
    void Say(const std::string &s) { g_note = s; g_noteAt = pvp::NowMs(); }

    std::string CleanName(const std::string &in)
    {
        std::string out;
        for (char c : in) if ((unsigned char)c >= 32 && (unsigned char)c < 127 && out.size() < 16) out += c;
        while (!out.empty() && out.back() == ' ') out.pop_back();
        size_t a = 0;
        while (a < out.size() && out[a] == ' ') ++a;
        return out.substr(a);
    }
    std::string ShownName(int id)
    {
        if (id < 0 || id >= MAX_PLAYERS) return "-";
        if (OrgMode() && Org().State().players[id].present) return Org().State().players[id].name; // (the organiser's list has the names)
        const Player &p = g_players[id];
        if (!p.name.empty()) return p.name;
        return id == 0 ? "Host" : "Player " + std::to_string(id + 1);
    }

    // ------------------------------------------------------------ the ship as it is

    Snapshot TakeSnapshot(ShipManager *me, CommandGui *gui)
    {
        Snapshot s;
        s.scrap = me->currentScrap;
        PowerManager *pm = PowerManager::GetPowerManager(0);
        s.reactor = pm ? pm->currentPower.second : 0;
        s.hull = me->ship.hullIntegrity.first;
        s.fuel = me->fuel_count;
        s.missiles = me->GetMissileCount();
        s.droneParts = me->GetDroneCount();
        for (ShipSystem *sys : me->vSystemList) if (sys) s.systems.push_back(std::make_pair(sys->iSystemType, sys->healthState.second));
        if (me->weaponSystem)
            for (ProjectileFactory *w : me->weaponSystem->weapons) s.weapons.push_back(w && w->blueprint ? w->blueprint->name : std::string());
        if (me->droneSystem)
            for (Drone *d : me->droneSystem->drones) s.drones.push_back(d && d->blueprint ? d->blueprint->name : std::string());
        if (gui) s.cargo = gui->equipScreen.GetCargoHold();
        std::sort(s.cargo.begin(), s.cargo.end());
        if (ShipInfo *info = G_->GetShipInfo(0)) s.augments = info->augList;
        for (CrewMember *c : me->vCrewList)
            if (c && c->iShipId == 0 && !c->IsDrone() && !c->bDead)
            {
                s.crew.push_back(c->species);
                Snapshot::Look l;
                l.species = c->species;
                l.name = c->blueprint.crewName.data;
                l.male = c->blueprint.male;
                for (int ch : c->blueprint.colorChoices) l.colours.push_back((uint8_t)std::max(0, std::min(255, ch)));
                s.looks.push_back(l);
            }
        std::sort(s.crew.begin(), s.crew.end());
        std::sort(s.looks.begin(), s.looks.end(), [](const Snapshot::Look &a, const Snapshot::Look &b) { return a.species != b.species ? a.species < b.species : a.name < b.name; });
        return s;
    }

    // The crew of `ship` (its own, not drones) take the names and looks a loadout recorded, species by species.
    // A ship's crew made exactly the snapshot's: its own crew are kept where the snapshot has them, the missing are
    // added, the rest dismissed. Some ships start with random crew (Multiverse's crewCount class="LIST_CREW_..." - the
    // Brood, Militia, Prototype cruisers ...), new in every run and on every copy of the ship; they were kept on top
    // of the snapshot's (2026-12-16, a 3-copy test: the Brood came back with 12 of its 10 crew and FTL's "over
    // capacity - dismiss a crew member" screen opened in the middle of the tournament). The first ones of a species
    // are kept: those ApplyLooks names.
    int SetCrewTo(ShipManager *ship, const Snapshot &want, int &removed, std::string &removedText)
    {
        std::map<std::string, int> wantCount;
        for (const std::string &race : want.crew) ++wantCount[race];
        std::vector<CrewMember*> extra;
        for (CrewMember *c : ship->vCrewList)
        {
            if (!c || c->iShipId != ship->iShipId || c->IsDrone() || c->bDead) continue;
            if (wantCount[c->species] > 0) { --wantCount[c->species]; continue; }
            extra.push_back(c);
        }
        removed = 0;
        removedText.clear();
        for (CrewMember *c : extra) { removedText += (removedText.empty() ? "" : " ") + c->species; c->Kill(true); ++removed; } // (as FTL's dismiss: no clone)
        int added = 0;
        for (const auto &kv : wantCount)
            for (int k = 0; k < kv.second; ++k)
                if (ship->AddCrewMemberFromString("", kv.first, false, -1, true, std::rand() % 2 == 0)) ++added;
        return added;
    }

    int ApplyLooks(ShipManager *ship, const Snapshot &want)
    {
        if (!ship) return 0;
        std::vector<bool> used(want.looks.size(), false);
        int n = 0;
        for (CrewMember *c : ship->vCrewList)
        {
            if (!c || c->iShipId != ship->iShipId || c->IsDrone() || c->bDead) continue;
            for (size_t i = 0; i < want.looks.size(); ++i)
            {
                const Snapshot::Look &l = want.looks[i];
                if (used[i] || l.species != c->species) continue;
                used[i] = true;
                if (!l.name.empty() && l.name != c->blueprint.crewName.data)
                {
                    TextString ts;
                    ts.data = l.name;
                    ts.isLiteral = true;
                    c->SetName(&ts, true);
                }
                if (l.male != c->blueprint.male) c->SetSex(l.male);
                CrewBlueprint &bp = c->blueprint;
                if (!l.colours.empty() && l.colours.size() == bp.colorLayers.size() && c->crewAnim)
                {
                    bool ok = true;
                    for (size_t k = 0; k < l.colours.size(); ++k) ok = ok && l.colours[k] < bp.colorLayers[k].size();
                    if (ok)
                    {
                        bp.colorChoices.assign(l.colours.begin(), l.colours.end());
                        c->crewAnim->layerColors.clear();
                        for (size_t k = 0; k < bp.colorLayers.size(); ++k) c->crewAnim->layerColors.push_back(bp.colorLayers[k][bp.colorChoices[k]]);
                    }
                }
                ++n;
                break;
            }
        }
        return n;
    }

    // ------------------------------------------------------------ the stock (host)

    struct Rng
    {
        uint32_t s;
        explicit Rng(uint32_t seed) : s(seed ? seed : 0x9E3779B9u) {}
        uint32_t Next() { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }
    };

    // `count` different blueprints out of FTL's own store pool (rarity > 0, the
    // rule BlueprintManager::RandomItems uses), commoner ones more likely.
    template <class T>
    void PickFrom(std::map<std::string, T> &all, int count, uint8_t cat, Rng &rng, std::vector<StockItem> &out)
    {
        struct Cand { const std::string *name; int price, weight; };
        std::vector<Cand> pool;
        for (auto &kv : all) // (a std::map: the same order on every copy)
        {
            const Description &d = kv.second.desc;
            if (d.rarity <= 0 || d.cost <= 0) continue;
            Cand c;
            c.name = &kv.first; c.price = d.cost; c.weight = std::max(1, 6 - d.rarity);
            pool.push_back(c);
        }
        for (int n = 0; n < count && !pool.empty(); ++n)
        {
            int total = 0;
            for (const Cand &c : pool) total += c.weight;
            int roll = (int)(rng.Next() % (uint32_t)total), at = 0;
            size_t pick = 0;
            for (size_t i = 0; i < pool.size(); ++i) { at += pool[i].weight; if (roll < at) { pick = i; break; } }
            StockItem it;
            it.cat = cat; it.bp = *pool[pick].name; it.price = pool[pick].price;
            out.push_back(it);
            pool.erase(pool.begin() + (long)pick);
        }
    }

    Stock MakeStock(uint32_t round, uint32_t seed)
    {
        Stock st;
        st.round = round;
        BlueprintManager *bm = G_->GetBlueprints();
        Rng rng(seed);
        for (int i = 0; i < 8; ++i) rng.Next();
        int counts[4] = { g_cfg.shopWeapons, g_cfg.shopDrones, g_cfg.shopAugments, g_cfg.shopCrew };
        if (OrgMode())
        {
            // An organised game's shop (Robert, 2026-12-03): some of everything, in a different mix every time -
            // at least 2 weapons, 1 drone, 1 augment and 1 crew member, the rest of the shop_items (12) each a
            // weapon 40 % of the time, a drone, an augment or crew 20 % each. On average about 5 weapons and 2 - 3
            // of each other kind; sometimes 3 crew and only 2 weapons.
            static const int minimum[4] = { 2, 1, 1, 1 }, weight[4] = { 40, 20, 20, 20 };
            for (int c = 0; c < 4; ++c) counts[c] = minimum[c];
            for (int k = 5; k < g_cfg.shopItems; ++k)
            {
                int roll = (int)(rng.Next() % 100u), c = 0;
                for (int at = weight[0]; roll >= at && c < 3; at += weight[++c]) {}
                ++counts[c];
            }
        }
        PickFrom(bm->weaponBlueprints, counts[0], 0, rng, st.items);
        PickFrom(bm->droneBlueprints, counts[1], 1, rng, st.items);
        PickFrom(bm->augmentBlueprints, counts[2], 2, rng, st.items);
        PickFrom(bm->crewBlueprints, counts[3], 3, rng, st.items);
        st.missiles = g_cfg.shopMissiles;
        st.droneParts = g_cfg.shopDroneParts;
        ItemBlueprint *mi = bm->GetItemBlueprint("missiles"), *dr = bm->GetItemBlueprint("drones");
        st.missilePrice = mi && mi->desc.cost > 0 ? mi->desc.cost : 6;
        st.dronePartPrice = dr && dr->desc.cost > 0 ? dr->desc.cost : 8;
        st.have = true;
        return st;
    }

    // The reroll (organised games): a new random stock for one player's shop, for a fee that doubles with each
    // reroll in the same shop (the settings' rerollCost: 20, 40, 80 ...; back to 20 next round). Everything a
    // player was offered this round stays buyable as far as the host's check goes (what was bought before a
    // reroll was bought from the stock then), and the fees count as spent.
    std::vector<StockItem> g_offered[MAX_PLAYERS];
    uint8_t g_rerolls[MAX_PLAYERS] = {};
    int RerollFee(int done) { int base = OrgMode() ? std::max(0, Org().State().set.rerollCost) : 20; return base << std::min(done, 10); }
    int RerollFees(int n) { int t = 0; for (int k = 0; k < n; ++k) t += RerollFee(k); return t; }

    void HostNewRound(uint32_t round)
    {
        g_set.round = round;
        // The organised game: always a stock of its own for each player (Robert, 2026-12-06: "our shops are
        // identical, it should be random between us"; the friends' configs say shop_stock=shared from the old
        // example, so the setting only counts for a 1v1 lobby game).
        if (OrgMode()) g_set.stockMode = 1;
        uint32_t base = g_cfg.shopSeed ? (uint32_t)g_cfg.shopSeed : (uint32_t)(pvp::NowMs() * 2654435761u) ^ (uint32_t)std::rand();
        g_set.seed = base + round * 7919u;
        for (int id = 0; id < MAX_PLAYERS; ++id)
        {
            g_stock[id] = MakeStock(round, g_set.stockMode == 1 ? g_set.seed + (uint32_t)id * 104729u : g_set.seed);
            if (UpgradeOnly(round))
            {
                // Upgrades only: nothing for sale, not even missiles or drone parts.
                g_stock[id].items.clear();
                g_stock[id].missiles = 0;
                g_stock[id].droneParts = 0;
            }
            g_offered[id] = g_stock[id].items;
            g_rerolls[id] = 0;
        }
        if (UpgradeOnly(round)) Note("host: round " + std::to_string(round) + " is the game's first: upgrades only, no shop");
        Note("host: round " + std::to_string(round) + " - starting scrap " + std::to_string(g_set.scrap) + ", stock seed " + std::to_string(g_set.seed) +
             (g_set.stockMode == 1 ? " (a stock of its own per player)" : " (the same stock for every player)"));
        Note("host: stock: " + g_stock[0].Text());
        if (g_set.stockMode == 1)
            for (int id = 1; id < MAX_PLAYERS; ++id)
                if (!OrgMode() ? id == 1 : Org().State().players[id].present) Note("host: stock of player " + std::to_string(id) + ": " + g_stock[id].Text());
    }

    void HostReroll(int id, uint32_t round)
    {
        if (!OrgMode() || id < 0 || id >= MAX_PLAYERS || round != g_set.round || UpgradeOnly(round) || g_goRound == g_set.round) return;
        const Player &p = g_players[id];
        int fee = RerollFee(g_rerolls[id]);
        // (what the player's ship had at its last word: enough scrap left for the fee)
        if (p.hasNow && p.now.scrap < fee) { Note("host: player " + std::to_string(id) + " can't pay the " + std::to_string(fee) + " scrap reroll (has " + std::to_string(p.now.scrap) + ")"); return; }
        uint8_t n = ++g_rerolls[id];
        uint32_t seed = (g_set.stockMode == 1 ? g_set.seed + (uint32_t)id * 104729u : g_set.seed) + (uint32_t)n * 2246822519u + (uint32_t)id * 7u;
        g_stock[id] = MakeStock(round, seed);
        g_stock[id].rerolls = n;
        g_offered[id].insert(g_offered[id].end(), g_stock[id].items.begin(), g_stock[id].items.end());
        Note("host: player " + std::to_string(id) + " '" + ShownName(id) + "' rerolled its shop (" + std::to_string(n) + (n == 1 ? " time, " : " times, ") + std::to_string(fee) + " scrap): " + g_stock[id].Text());
        g_lastSentTo[id].clear();
    }

    // ------------------------------------------------------------ the host's check

    int ReactorStepCost(const std::string &ship, int level)
    {
        // CustomReactor.cpp, ReactorButton::OnClick: the price of the bar after `level`.
        const CustomShipDefinition &def = CustomShipSelect::GetInstance()->GetDefinition(ship);
        const std::vector<int> &prices = def.reactorPrices;
        int col = level / 5 + 1;
        if (col >= 0 && col < (int)prices.size() && prices[col] >= 0) return prices[col];
        return (prices.empty() ? 15 : prices[0]) + (col - 1) * def.reactorPriceIncrement;
    }

    void Add(std::map<std::string, int> &m, const std::vector<std::string> &v) { for (const std::string &s : v) if (!s.empty()) ++m[s]; }

    // MV's toggle menu (Multiverse 5.5.1, events_special_storage.xml: an event that removes one item and gives
    // another): two modes of one piece of equipment - a drone's Defend / Boarder, a weapon's two settings. Swapping
    // one for the other in the shop is not a purchase (the host's check below). Read out of the MV data (110 pairs).
    const char *const TOGGLE_PAIRS[][2] = {
        { "A55_BATTLE", "A55_BOARDER" },
        { "A55_BOARDER", "A55_BATTLE" },
        { "AMPHI_COMBAT", "AMPHI_DEFENSE" },
        { "AMPHI_DEFENSE", "AMPHI_COMBAT" },
        { "ASSAULT_PARTICLE", "ASSAULT_PIERCE" },
        { "ASSAULT_PIERCE", "ASSAULT_PARTICLE" },
        { "ATOMR_BOARDER", "ATOMR_DEFEND" },
        { "ATOMR_DEFEND", "ATOMR_BOARDER" },
        { "ATOM_BOARDER", "ATOM_DEFEND" },
        { "ATOM_DEFEND", "ATOM_BOARDER" },
        { "BATTLETOG2_BOARDER", "BATTLETOG2_DEFEND" },
        { "BATTLETOG2_DEFEND", "BATTLETOG2_BOARDER" },
        { "BATTLETOG_BOARDER", "BATTLETOG_DEFEND" },
        { "BATTLETOG_DEFEND", "BATTLETOG_BOARDER" },
        { "BUTLER_BOARDER", "BUTLER_DEFENSE" },
        { "BUTLER_DEFENSE", "BUTLER_BOARDER" },
        { "COMBAT_1_BEAM", "COMBAT_1_LASER" },
        { "COMBAT_1_LASER", "COMBAT_1_BEAM" },
        { "COMBAT_2_BEAM", "COMBAT_2_LASER" },
        { "COMBAT_2_LASER", "COMBAT_2_BEAM" },
        { "COMBAT_CONSERVATIVE_BEAM", "COMBAT_CONSERVATIVE_LASER" },
        { "COMBAT_CONSERVATIVE_LASER", "COMBAT_CONSERVATIVE_BEAM" },
        { "DEFENSE_TRINITY_DRONE", "DEFENSE_TRINITY_MISSILE" },
        { "DEFENSE_TRINITY_DRONE", "DEFENSE_TRINITY_PROJECTILE" },
        { "DEFENSE_TRINITY_MISSILE", "DEFENSE_TRINITY_DRONE" },
        { "DEFENSE_TRINITY_MISSILE", "DEFENSE_TRINITY_PROJECTILE" },
        { "DEFENSE_TRINITY_PROJECTILE", "DEFENSE_TRINITY_DRONE" },
        { "DEFENSE_TRINITY_PROJECTILE", "DEFENSE_TRINITY_MISSILE" },
        { "DOCTOR_BOARDER", "DOCTOR_DEFENSE" },
        { "DOCTOR_DEFENSE", "DOCTOR_BOARDER" },
        { "ENERGY_1_AMP2", "ENERGY_1_AMP3" },
        { "ENERGY_1_AMP2", "ENERGY_1_AMP4" },
        { "ENERGY_1_AMP3", "ENERGY_1_AMP2" },
        { "ENERGY_1_AMP3", "ENERGY_1_AMP4" },
        { "ENERGY_1_AMP4", "ENERGY_1_AMP2" },
        { "ENERGY_1_AMP4", "ENERGY_1_AMP3" },
        { "FLAK_1_AMP2", "FLAK_1_AMP3" },
        { "FLAK_1_AMP2", "FLAK_1_AMP4" },
        { "FLAK_1_AMP3", "FLAK_1_AMP2" },
        { "FLAK_1_AMP3", "FLAK_1_AMP4" },
        { "FLAK_1_AMP4", "FLAK_1_AMP2" },
        { "FLAK_1_AMP4", "FLAK_1_AMP3" },
        { "FOCUS_1_AMP2", "FOCUS_1_AMP3" },
        { "FOCUS_1_AMP2", "FOCUS_1_AMP4" },
        { "FOCUS_1_AMP3", "FOCUS_1_AMP2" },
        { "FOCUS_1_AMP3", "FOCUS_1_AMP4" },
        { "FOCUS_1_AMP4", "FOCUS_1_AMP2" },
        { "FOCUS_1_AMP4", "FOCUS_1_AMP3" },
        { "FOREMAN_BATTLE", "FOREMAN_BOARDER" },
        { "FOREMAN_BATTLE_CHAOS", "FOREMAN_BOARDER_CHAOS" },
        { "FOREMAN_BOARDER", "FOREMAN_BATTLE" },
        { "FOREMAN_BOARDER_CHAOS", "FOREMAN_BATTLE_CHAOS" },
        { "GANA_BATTLE", "GANA_BOARDER" },
        { "GANA_BOARDER", "GANA_BATTLE" },
        { "GRAZIER_BATTLE", "GRAZIER_BOARDER" },
        { "GRAZIER_BOARDER", "GRAZIER_BATTLE" },
        { "GUARDIAN_1_DRONE", "GUARDIAN_1_MISSILE" },
        { "GUARDIAN_1_MISSILE", "GUARDIAN_1_DRONE" },
        { "GUARDIAN_2_DRONE", "GUARDIAN_2_MISSILE" },
        { "GUARDIAN_2_MISSILE", "GUARDIAN_2_DRONE" },
        { "HELLRAISER_FIRE", "HELLRAISER_HULL" },
        { "HELLRAISER_FIRE_PLAYER", "HELLRAISER_HULL_PLAYER" },
        { "HELLRAISER_HULL", "HELLRAISER_FIRE" },
        { "HELLRAISER_HULL_PLAYER", "HELLRAISER_FIRE_PLAYER" },
        { "HOLODRONE_BATTLE", "HOLODRONE_BOARDER" },
        { "HOLODRONE_BATTLE_CHAOS", "HOLODRONE_BOARDER_CHAOS" },
        { "HOLODRONE_BOARDER", "HOLODRONE_BATTLE" },
        { "HOLODRONE_BOARDER_CHAOS", "HOLODRONE_BATTLE_CHAOS" },
        { "ION_1_AMP2", "ION_1_AMP3" },
        { "ION_1_AMP2", "ION_1_AMP4" },
        { "ION_1_AMP3", "ION_1_AMP2" },
        { "ION_1_AMP3", "ION_1_AMP4" },
        { "ION_1_AMP4", "ION_1_AMP2" },
        { "ION_1_AMP4", "ION_1_AMP3" },
        { "LOOT_AUG_1_AMP2", "LOOT_AUG_1_AMP3" },
        { "LOOT_AUG_1_AMP2", "LOOT_AUG_1_AMP4" },
        { "LOOT_AUG_1_AMP3", "LOOT_AUG_1_AMP2" },
        { "LOOT_AUG_1_AMP3", "LOOT_AUG_1_AMP4" },
        { "LOOT_AUG_1_AMP4", "LOOT_AUG_1_AMP2" },
        { "LOOT_AUG_1_AMP4", "LOOT_AUG_1_AMP3" },
        { "LOOT_AUTO_1_BEAM", "LOOT_AUTO_1_LASER" },
        { "LOOT_AUTO_1_LASER", "LOOT_AUTO_1_BEAM" },
        { "LOOT_ESTATE_1_COMBAT", "LOOT_ESTATE_1_DEFENSE" },
        { "LOOT_ESTATE_1_DEFENSE", "LOOT_ESTATE_1_COMBAT" },
        { "LOOT_SEPARATIST_1_BOARDER", "LOOT_SEPARATIST_1_DEFEND" },
        { "LOOT_SEPARATIST_1_DEFEND", "LOOT_SEPARATIST_1_BOARDER" },
        { "PEST_DEBUFF", "PEST_RAD" },
        { "PEST_RAD", "PEST_DEBUFF" },
        { "RECON_BOARDER", "RECON_DEFENSE" },
        { "RECON_DEFENSE", "RECON_BOARDER" },
        { "ROOMBA_BOARDER", "ROOMBA_DEFEND" },
        { "ROOMBA_DEFEND", "ROOMBA_BOARDER" },
        { "SCANNER_BAIT", "SCANNER_RECON" },
        { "SCANNER_RECON", "SCANNER_BAIT" },
        { "SHOTGUN_TOGGLE_FIRE", "SHOTGUN_TOGGLE_ION" },
        { "SHOTGUN_TOGGLE_FIRE", "SHOTGUN_TOGGLE_TOXIC" },
        { "SHOTGUN_TOGGLE_ION", "SHOTGUN_TOGGLE_FIRE" },
        { "SHOTGUN_TOGGLE_ION", "SHOTGUN_TOGGLE_TOXIC" },
        { "SHOTGUN_TOGGLE_TOXIC", "SHOTGUN_TOGGLE_FIRE" },
        { "SHOTGUN_TOGGLE_TOXIC", "SHOTGUN_TOGGLE_ION" },
        { "SPORE_AIR_BUFF", "SPORE_AIR_TOXIC" },
        { "SPORE_AIR_TOXIC", "SPORE_AIR_BUFF" },
        { "SURGEON_BATTLE", "SURGEON_BOARDER" },
        { "SURGEON_BATTLE_CHAOS", "SURGEON_BOARDER_CHAOS" },
        { "SURGEON_BOARDER", "SURGEON_BATTLE" },
        { "SURGEON_BOARDER_CHAOS", "SURGEON_BATTLE_CHAOS" },
        { "YINYANG_BATTLE", "YINYANG_BOARDER" },
        { "YINYANG_BATTLE_CHAOS", "YINYANG_BOARDER_CHAOS" },
        { "YINYANG_BOARDER", "YINYANG_BATTLE" },
        { "YINYANG_BOARDER_CHAOS", "YINYANG_BATTLE_CHAOS" },
    };
    // Which toggle family a blueprint belongs to ("" = none): every blueprint reachable from it by toggling.
    const std::string &ToggleFamily(const std::string &bp)
    {
        static std::map<std::string, std::string> family;
        if (family.empty())
        {
            std::map<std::string, std::string> parent;
            std::function<std::string(const std::string &)> root = [&](const std::string &x) -> std::string {
                auto it = parent.find(x);
                if (it == parent.end() || it->second == x) return x;
                return it->second = root(it->second);
            };
            for (const auto &pr : TOGGLE_PAIRS)
            {
                std::string a = pr[0], b = pr[1];
                if (!parent.count(a)) parent[a] = a;
                if (!parent.count(b)) parent[b] = b;
                std::string ra = root(a), rb = root(b);
                if (ra != rb) parent[ra] = rb;
            }
            for (const auto &kv : parent) family[kv.first] = root(kv.first);
        }
        static const std::string none;
        auto it = family.find(bp);
        return it == family.end() ? none : it->second;
    }
    // Take toggle swaps out of a before / after count: one less of A and one more of B, both of one family, is the
    // same item in another mode.
    void CancelToggleSwaps(std::map<std::string, int> &have, std::map<std::string, int> &had)
    {
        for (auto &n : have)
        {
            const std::string &fam = ToggleFamily(n.first);
            if (fam.empty()) continue;
            int extra = n.second - (had.count(n.first) ? had[n.first] : 0);
            for (auto &o : had)
            {
                if (extra <= 0) break;
                if (o.first == n.first || ToggleFamily(o.first) != fam) continue;
                int fewer = o.second - (have.count(o.first) ? have[o.first] : 0);
                int k = std::min(extra, fewer);
                if (k <= 0) continue;
                n.second -= k; o.second -= k; extra -= k;
            }
        }
    }

    // What `now` must have cost, starting from `base`, with this stock: the
    // host's own blueprints and prices. Fills p.audit / auditWhy / spent / accounted.
    void Audit(int id)
    {
        Player &p = g_players[id];
        // Once the round's fights are on, the shop is over: the verdict given at GO stands. (After GO the host's
        // figure for a player is the scrap it has LEFT, so checking again "refused" every player - play-test
        // 2026-12-03, a false "the host REFUSED our ship" after every GO.)
        if (OrgMode() && Org().State().round.fighting && p.audit != 0) return;
        p.audit = 0; p.auditWhy.clear(); p.spent = 0; p.accounted = 0;
        if (!p.hasBase || !p.hasNow || p.round != g_set.round) return;
        const Snapshot &b = p.base, &n = p.now;
        const Stock &st = g_stock[id];
        BlueprintManager *bm = G_->GetBlueprints();
        std::string why;
        long cost = 0;
        auto refuse = [&why](const std::string &w) { if (why.empty()) why = w; };

        ShipBlueprint *sb = bm->GetShipBlueprint(p.ship, -1);
        bool knownShip = sb && sb->blueprintName == p.ship;
        if (!knownShip) refuse("the host has no ship blueprint '" + p.ship + "'");
        if (OrgMode() && !Org().State().players[id].ship.empty() && Org().State().players[id].ship != p.ship)
            refuse("plays the " + p.ship + ", not the ship it took in the draft (" + Org().State().players[id].ship + ")");
        const int budget = BudgetOf(id);

        // Systems: a new one must be one this ship has a room for; levels cost what the system's blueprint says.
        std::map<int, int> baseLevel;
        for (const auto &s : b.systems) baseLevel[s.first] = s.second;
        bool boughtDrones = false;
        for (const auto &s : n.systems)
        {
            int type = s.first, level = s.second, from;
            std::string name = ShipSystem::SystemIdToName(type);
            SystemBlueprint *sys = bm->GetSystemBlueprint(name);
            auto bi = baseLevel.find(type);
            if (bi != baseLevel.end()) from = bi->second;
            else
            {
                if (!sys) { refuse("system " + std::to_string(type) + " has no blueprint on the host"); continue; }
                // A bought system comes at its blueprint's starting level (FTL's drone control: 2), or the ship's own figure if that is higher.
                int start = std::max(1, sys->startPower);
                if (knownShip)
                {
                    auto ti = sb->systemInfo.find(type);
                    if (ti == sb->systemInfo.end() || ti->second.location.empty()) { refuse("the " + p.ship + " has no room for the " + name + " system"); continue; }
                    start = std::max(start, ti->second.powerLevel);
                }
                if (UpgradeOnly(g_set.round)) { refuse("a new " + name + " system before the first fight (upgrades only, the shop opens after it)"); continue; }
                from = std::min(start, level);
                cost += sys->desc.cost;
                if (type == 4) boughtDrones = true;
            }
            if (level < from) { refuse("the " + name + " system is at level " + std::to_string(level) + ", below the " + std::to_string(from) + " it started with"); continue; }
            for (int l = from; l < level; ++l)
            {
                if (!sys || l - 1 < 0 || l - 1 >= (int)sys->upgradeCosts.size()) { refuse("the " + name + " system is at level " + std::to_string(level) + ", more than its blueprint has"); break; }
                cost += sys->upgradeCosts[l - 1];
            }
        }
        for (const auto &s : b.systems)
        {
            bool still = false;
            for (const auto &t : n.systems) if (t.first == s.first) still = true;
            if (!still) refuse("the " + ShipSystem::SystemIdToName(s.first) + " system the ship started with is gone");
        }
        // Reactor.
        if (n.reactor < b.reactor) refuse("the reactor is smaller than it started");
        if (knownShip)
        {
            for (int l = b.reactor; l < n.reactor; ++l) cost += ReactorStepCost(p.ship, l);
            if (n.reactor > b.reactor && n.reactor > CustomShipSelect::GetInstance()->GetDefinition(p.ship).maxReactorLevel)
                refuse("the reactor is at " + std::to_string(n.reactor) + ", above this ship's limit");
        }
        // Weapons and drones (in a slot or in the hold), augments, crew: more of something than the ship
        // started with must come out of the stock, at the stock's price; less of something was sold (half price back).
        std::map<std::string, int> have[4], had[4], stockLeft[4], price[4];
        Add(have[0], n.weapons); Add(have[1], n.drones); Add(had[0], b.weapons); Add(had[1], b.drones);
        for (const std::string &c : n.cargo) ++have[bm->droneBlueprints.count(c) && !bm->weaponBlueprints.count(c) ? 1 : 0][c];
        for (const std::string &c : b.cargo) ++had[bm->droneBlueprints.count(c) && !bm->weaponBlueprints.count(c) ? 1 : 0][c];
        have[2] = n.augments; had[2] = b.augments;
        Add(have[3], n.crew); Add(had[3], b.crew);
        for (int c = 0; c < 3; ++c) CancelToggleSwaps(have[c], had[c]); // (MV's toggle menu: another mode, not a purchase)
        for (const StockItem &i : (OrgMode() ? g_offered[id] : st.items)) if (i.cat < 4) { ++stockLeft[i.cat][i.bp]; price[i.cat][i.bp] = i.price; }
        cost += RerollFees(g_rerolls[id]); // (the shop's rerolls, paid from the same scrap)
        static const char *what[4] = { "weapon", "drone", "augment", "crew member" };
        for (int c = 0; c < 4; ++c)
        {
            // A new drone system comes with one drone of FTL's choosing (SystemStoreBox: its price
            // includes half that drone's). Which of the new drones it is nobody says: one that is not
            // in the stock if there is one, otherwise the dearest of them (the mildest reading).
            std::string freeDrone;
            if (c == 1 && boughtDrones)
            {
                int best = -1;
                for (const auto &kv : have[c])
                {
                    int extra = kv.second - (had[c].count(kv.first) ? had[c][kv.first] : 0);
                    if (extra <= 0) continue;
                    int inStock = stockLeft[c].count(kv.first) ? stockLeft[c][kv.first] : 0;
                    if (!ToggleFamily(kv.first).empty()) // (bought, then toggled to its other mode: still the stock's)
                        for (const auto &sl : stockLeft[c])
                            if (sl.first != kv.first && ToggleFamily(sl.first) == ToggleFamily(kv.first)) inStock += sl.second;
                    int score = extra > inStock ? 1000000 : (price[c].count(kv.first) ? price[c][kv.first] : 0);
                    if (score > best) { best = score; freeDrone = kv.first; }
                }
            }
            for (const auto &kv : have[c])
            {
                int extra = kv.second - (had[c].count(kv.first) ? had[c][kv.first] : 0);
                for (int k = 0; k < extra; ++k)
                {
                    if (c == 1 && !freeDrone.empty() && kv.first == freeDrone)
                    {
                        freeDrone.clear();
                        if (bm->droneBlueprints.count(kv.first)) cost += bm->droneBlueprints[kv.first].desc.cost / 2;
                    }
                    else if (stockLeft[c][kv.first] > 0) { --stockLeft[c][kv.first]; cost += price[c][kv.first]; }
                    else if (c < 3 && !ToggleFamily(kv.first).empty() && [&] {
                        // Bought this round and toggled to its other mode before the fight: the stock's item.
                        for (auto &sl : stockLeft[c])
                            if (sl.second > 0 && ToggleFamily(sl.first) == ToggleFamily(kv.first)) { --sl.second; cost += price[c][sl.first]; return true; }
                        return false;
                    }()) {}
                    else refuse(std::string("the ") + what[c] + " " + kv.first + " is not in this round's stock" + (price[c].count(kv.first) ? " that often" : ""));
                }
            }
            if (c == 3) continue; // a dismissed crew member pays nothing back
            for (const auto &kv : had[c])
            {
                int fewer = kv.second - (have[c].count(kv.first) ? have[c][kv.first] : 0);
                if (fewer <= 0) continue;
                int worth = 0;
                if (c == 0 && bm->weaponBlueprints.count(kv.first)) worth = bm->weaponBlueprints[kv.first].desc.cost;
                if (c == 1 && bm->droneBlueprints.count(kv.first)) worth = bm->droneBlueprints[kv.first].desc.cost;
                if (c == 2 && bm->augmentBlueprints.count(kv.first)) worth = bm->augmentBlueprints[kv.first].desc.cost;
                cost -= (long)fewer * ((worth + 1) / 2);
            }
        }
        if (knownShip)
        {
            int nw = 0, nd = 0;
            for (const std::string &w : n.weapons) if (!w.empty()) ++nw;
            for (const std::string &d : n.drones) if (!d.empty()) ++nd;
            if (nw > sb->weaponSlots) refuse(std::to_string(nw) + " weapons in " + std::to_string(sb->weaponSlots) + " slots");
            if (nd > sb->droneSlots) refuse(std::to_string(nd) + " drones in " + std::to_string(sb->droneSlots) + " slots");
        }
        // Missiles and drone parts.
        if (n.missiles > b.missiles)
        {
            if (n.missiles - b.missiles > st.missiles) refuse("more missiles than the shop had");
            cost += (long)(n.missiles - b.missiles) * st.missilePrice;
        }
        if (n.droneParts > b.droneParts)
        {
            if (n.droneParts - b.droneParts > st.droneParts) refuse("more drone parts than the shop had");
            cost += (long)(n.droneParts - b.droneParts) * st.dronePartPrice;
        }
        // The scrap.
        p.spent = budget - n.scrap;
        p.accounted = (int)cost;
        if (n.scrap < 0) refuse("the scrap is below zero");
        if (b.scrap != budget) refuse("started the shop with " + std::to_string(b.scrap) + " scrap, the host's figure is " + std::to_string(budget));
        if (p.spent < p.accounted)
            refuse("has " + std::to_string(n.scrap) + " scrap left, but what was added to the ship costs " + std::to_string(p.accounted) + " of the " + std::to_string(budget));
        p.audit = why.empty() ? 1 : 2;
        p.auditWhy = why;
    }

    // ------------------------------------------------------------ messages

    void WritePlayer(pvp::Writer &w, int id, const Player &p)
    {
        w.U8((uint8_t)id).Str(p.name).Str(p.ship).U8(p.stage).U8(p.ready ? 1 : 0).U32(p.round);
        w.U8(p.hasBase ? 1 : 0);
        if (p.hasBase) p.base.Write(w);
        w.U8(p.hasNow ? 1 : 0);
        if (p.hasNow) p.now.Write(w);
        w.U8(p.audit).Str(p.auditWhy).I32(p.spent).I32(p.accounted);
    }

    std::vector<uint8_t> SettingsMsg(int forPlayer)
    {
        pvp::Writer w(MsgType::LobbySettings);
        w.U8((uint8_t)forPlayer).U8(g_set.lobbyOn ? 1 : 0).U32(g_set.round).I32(BudgetOf(forPlayer)).U8(g_set.stockMode).U32(g_set.seed).U32(g_goRound);
        return w.Data();
    }

    void SendMine(bool force)
    {
        if (!LinkUp()) return;
        Player &me = g_players[MyId()];
        pvp::Writer w(MsgType::LobbyPlayer);
        WritePlayer(w, MyId(), me);
        std::string key(w.Data().begin(), w.Data().end());
        uint64_t now = pvp::NowMs();
        if (!force && key == g_lastSentRecord && now - g_lastSentAt < 3000) return;
        if (key != g_lastSentRecord)
            Note(std::string(IsHost() ? "host" : "guest") + ": player " + std::to_string(MyId()) + " '" + ShownName(MyId()) + "' ship " + (me.ship.empty() ? "-" : me.ship) + " stage " + StageName(me.stage) +
                 (me.ready ? " READY" : "") + " round " + std::to_string(me.round));
        g_lastSentRecord = key;
        g_lastSentAt = now;
        SendUp(w.Data());
    }

    // Host: its settings, the stock and what it knows of every player, to the guest.
    void HostSendAll(bool force)
    {
        if (!IsHost() || !LinkUp()) return;
        if (OrgMode())
        {
            // An organised game: to every player its own settings (its id, ITS scrap), its stock, and
            // everybody's record with the organiser's verdict (the organiser's own record included).
            for (int to = 1; to < MAX_PLAYERS; ++to)
            {
                if (!Org().State().players[to].present) { g_lastSentTo[to].clear(); continue; }
                std::vector<uint8_t> st = SettingsMsg(to);
                std::string key(st.begin(), st.end());
                std::vector<std::vector<uint8_t>> records;
                for (int id = 0; id < MAX_PLAYERS; ++id)
                    if (g_players[id].present) { pvp::Writer w(MsgType::LobbyPlayer); WritePlayer(w, id, g_players[id]); key.append(w.Data().begin(), w.Data().end()); records.push_back(w.Data()); }
                key += "|" + std::to_string(g_stock[to].round);
                if (!force && key == g_lastSentTo[to]) continue;
                g_lastSentTo[to] = key;
                HostSend(to, st);
                pvp::Writer sw(MsgType::ShopStock);
                sw.U8((uint8_t)to);
                g_stock[to].Write(sw);
                HostSend(to, sw.Data());
                for (const auto &rec : records) HostSend(to, rec);
            }
            return;
        }
        std::vector<uint8_t> s = SettingsMsg(OtherId());
        std::string key(s.begin(), s.end());
        for (int id = 0; id < MAX_PLAYERS; ++id)
            if (g_players[id].present && id != MyId()) { pvp::Writer w(MsgType::LobbyPlayer); WritePlayer(w, id, g_players[id]); key.append(w.Data().begin(), w.Data().end()); }
        key += "|" + std::to_string(g_stock[OtherId()].round);
        if (!force && key == g_lastSentSettings) return;
        g_lastSentSettings = key;
        Net().SendGame(s);
        pvp::Writer st(MsgType::ShopStock);
        st.U8((uint8_t)OtherId());
        g_stock[OtherId()].Write(st);
        Net().SendGame(st.Data());
        // What the host made of each other player's ship goes back to them (and, with more players, to everyone).
        for (int id = 0; id < MAX_PLAYERS; ++id)
            if (g_players[id].present && id != MyId())
            {
                pvp::Writer w(MsgType::LobbyPlayer);
                WritePlayer(w, id, g_players[id]);
                Net().SendGame(w.Data());
            }
    }

    void CloseShopWindows(CommandGui *gui)
    {
        if (!gui) return;
        if (gui->storeScreens.bOpen) gui->storeScreens.Close();
        if (gui->shipScreens.bOpen) gui->shipScreens.Close();
    }

    void RememberSetup(ShipManager *me); // (below, with the shop)

    // GO for a round: the fight starts the way it always did.
    uint32_t g_goHeard = 0; // a GO that came before this copy's shop for that round had opened (the run was still loading)
    void Go(uint32_t round, const char *who)
    {
        if (!g_released && round != g_shopRound) { g_goHeard = round; return; }
        if (g_released || round != g_shopRound) return;
        CloseShopWindows(Gui());
        g_released = true;
        g_shopOpen = false;
        g_inspect = -1;
        g_shopPending = false;
        g_ready = false; g_readyPending = false;
        g_players[MyId()].ready = false;
        g_players[MyId()].stage = ST_FIGHT;
        Note(std::string(who) + ": GO for round " + std::to_string(round) + " - final ship: " + g_players[MyId()].now.Text());
        if (OrgMode()) RememberSetup(G_->GetShipManager(0));
        PvpArenaAnnounceShip();
    }

    void HostCheckGo()
    {
        if (!IsHost() || !Active()) return;
        if (OrgMode())
        {
            // An organised game: GO for everybody still in it once all of them are ready and checked, or when the
            // shop's countdown (the organiser's) reaches 0 - then whoever isn't ready fights with the ship it has.
            const pvp::OrgState &os = Org().State();
            if (os.phase != pvp::OrgPhase::Playing || os.round.fighting || g_goRound == g_set.round) return;
            bool timeUp = os.round.msLeft == 0, allReady = true;
            int players = 0;
            for (int id = 0; id < MAX_PLAYERS; ++id)
            {
                const pvp::OrgPlayer &op = os.players[id];
                if (!op.present || op.eliminated) continue;
                ++players;
                const Player &p = g_players[id];
                if (!p.present || p.stage != ST_SHOP || !p.ready || p.round != g_set.round || p.audit != 1) allReady = false;
            }
            if (!players || (!allReady && !timeUp)) return;
            uint32_t round = g_set.round;
            g_goRound = round;
            pvp::Writer w(MsgType::LobbyGo);
            w.U32(round).U8((uint8_t)os.round.pairings.size());
            std::string text;
            std::vector<std::pair<int, int32_t>> scrapLeft;
            for (const pvp::OrgPairing &pr : os.round.pairings)
            {
                w.U8(pr.a).U8(pr.b);
                text += (text.empty() ? "" : ", ") + std::to_string(pr.a) + (pr.b == pvp::ORG_NOBODY ? std::string(" v AI") : " v " + std::to_string(pr.b));
            }
            for (int id = 0; id < MAX_PLAYERS; ++id)
            {
                const pvp::OrgPlayer &op = os.players[id];
                if (!op.present || op.eliminated) continue;
                const Player &p = g_players[id];
                bool checked = p.present && p.round == g_set.round && p.audit == 1 && p.hasNow;
                // The ship the organiser accepted: the next round puts it back, others inspect it. One that was not
                // checked (time up while refused or still loading) keeps the loadout it had and its scrap.
                if (checked)
                {
                    std::string key = p.now.Key();
                    Org().SetLoadout(id, std::vector<uint8_t>(key.begin(), key.end()));
                }
                scrapLeft.push_back(std::make_pair(id, checked ? BudgetOf(id) - p.spent : BudgetOf(id)));
                Note("host: player " + std::to_string(id) + " '" + ShownName(id) + "' " + (checked ? "spent " + std::to_string(p.spent) + " of " + std::to_string(BudgetOf(id)) + "; final ship: " + p.now.Text()
                                                                                                    : std::string("was not checked when the time ran out: keeps its scrap and last loadout")));
            }
            HostSend(-1, w.Data());
            Note(std::string("host: ") + (allReady ? "everybody ready and checked" : "the shop's time is up") + " - GO for round " + std::to_string(round) + " (" + text + ")");
            Org().FightsStarted(scrapLeft);
            if (!Org().Me().eliminated) Go(round, "host");
            HostSendAll(true);
            return;
        }
        if (g_released) return;
        const Player &a = g_players[0], &b = g_players[1];
        if (!a.present || !b.present) return;
        for (const Player *p : { &a, &b })
            if (p->stage != ST_SHOP || !p->ready || p->round != g_set.round || p->audit != 1) return;
        uint32_t round = g_set.round;
        g_goRound = round;
        pvp::Writer w(MsgType::LobbyGo);
        w.U32(round).U8(1).U8(0).U8(1); // one pairing: player 0 against player 1
        Net().SendGame(w.Data());
        Note("host: both ready and checked - GO for round " + std::to_string(round) + " (pairing 0 v 1). Player 0 spent " + std::to_string(a.spent) + " (accounted " + std::to_string(a.accounted) +
             "), player 1 spent " + std::to_string(b.spent) + " (accounted " + std::to_string(b.accounted) + ")");
        Note("host: player 1 final ship: " + b.now.Text());
        Go(round, "host");
        HostNewRound(round + 1);
        for (Player &p : g_players) { p.ready = false; p.audit = 0; p.auditWhy.clear(); }
        HostSendAll(true);
    }

    // ------------------------------------------------------------ the shop on this copy

    // The store: Hyperspace's custom store with a definition made here.
    bool OpenStore(CommandGui *gui, ShipManager *me, const Stock &st)
    {
        StoreDefinition def = StoreDefinition();
        def.hullRepair = HullRepair();
        def.hullRepair.visible = false;
        // Three boxes make a section and two sections a page (StoreComplete::OnInit). `evenSections`
        // spreads a category over an even number of sections, so the next category starts a page.
        auto addCategory = [&def](CategoryType type, const std::string &title, const std::vector<std::pair<std::string, int>> &all, bool evenSections) {
            std::vector<std::pair<std::string, int>> items = all;
            size_t sections = (items.size() + 2) / 3;
            if (evenSections && sections % 2 == 1 && items.size() >= 2)
            {
                // e.g. 7 systems: 3 + 3 + 1 would be three sections; 2 + 2 + 2 + 1 is four.
                ++sections;
                std::vector<std::pair<std::string, int>> spread;
                size_t per = (items.size() + sections - 1) / sections, k = 0;
                for (size_t sct = 0; sct < sections; ++sct)
                    for (size_t n = 0; n < 3; ++n) spread.push_back(n < per && k < items.size() ? items[k++] : std::make_pair(std::string(), 0));
                items = spread; // (empty names are holes: left out of the section below)
            }
            for (size_t at = 0; at < items.size(); at += 3)
            {
                if (items[at].first.empty()) continue;
                StoreCategory cat = StoreCategory();
                cat.categoryType = type;
                cat.categoryStock = -1;
                cat.chance = 100;
                cat.groupChance = 0;
                cat.allowDuplicates = true;
                size_t pages = (items.size() + 2) / 3;
                cat.customTitle = pages > 1 ? title + " " + std::to_string(at / 3 + 1) + "/" + std::to_string(pages) : title;
                for (size_t k = at; k < at + 3 && k < items.size(); ++k)
                {
                    if (items[k].first.empty()) continue;
                    StoreItem it = StoreItem();
                    it.blueprint = items[k].first;
                    it.price = ItemPrice();
                    it.price.price = items[k].second;
                    it.stock = 1;
                    it.individualCurrency = Currency::SCRAP;
                    it.bundleChance = 0.f;
                    it.bundlePriceIncrease = 0.f;
                    cat.items.push_back(it);
                }
                def.categories[-1].push_back(cat);
            }
        };
        // Every system this ship has a room for and hasn't got.
        std::vector<std::pair<std::string, int>> systems, items[4];
        std::string sysLog;
        for (const auto &kv : me->myBlueprint.systemInfo)
        {
            int type = kv.first;
            if (type == 11 || kv.second.location.empty() || me->HasSystem(type)) continue; // (11 = artillery: part of a ship, never sold)
            std::string name = ShipSystem::SystemIdToName(type);
            if (name.empty() || !G_->GetBlueprints()->GetSystemBlueprint(name)) continue;
            systems.push_back(std::make_pair(name, -1)); // -1: FTL's own price for it
            sysLog += " " + name;
        }
        for (const StockItem &i : st.items) if (i.cat < 4) items[i.cat].push_back(std::make_pair(i.bp, i.price));
        addCategory(CategoryType::SYSTEMS, "SYSTEMS", systems, true);
        // (an organised game's small, mixed shop: kinds share pages, about three of them in all)
        bool own = !OrgMode();
        addCategory(CategoryType::WEAPONS, "WEAPONS", items[0], own);
        addCategory(CategoryType::DRONES, "DRONES", items[1], own);
        addCategory(CategoryType::AUGMENTS, "AUGMENTS", items[2], own);
        addCategory(CategoryType::CREW, "CREW", items[3], own);
        g_resourceNames.clear();
        auto addResource = [&def](const char *type, int count, int price) {
            if (count <= 0) return;
            g_resourceNames.push_back(type);
            ResourceItem r = ResourceItem();
            r.type = type;
            r.minMaxCount = std::make_pair(count, count);
            r.price = ItemPrice();
            r.price.price = price;
            def.resources.push_back(r);
        };
        addResource("missiles", st.missiles, st.missilePrice);
        addResource("drones", st.droneParts, st.dronePartPrice);

        CustomStore::instance->RegisterStoreDefinition(STORE_ID, def);
        CustomStore::instance->forceCustomStore = STORE_ID;
        Store *store = gui->CreateNewStore(0);
        CustomStore::instance->forceCustomStore = "";
        bool custom = store && STORE_EX(store)->isCustomStore;
        Note(std::string("shop: store opened (") + (custom ? "Hyperspace custom store" : "NOT a custom store") + ") for round " + std::to_string(st.round) + "; systems on offer:" + (sysLog.empty() ? " none" : sysLog));
        Note("shop: stock: " + st.Text());
        return custom;
    }

    // An organised game's later rounds: every round is a new run of the drafted ship, so the ship the organiser
    // accepted at the last GO is put back on it - systems and levels, reactor, weapons, drones, the hold,
    // augments, crew - with the missiles and drone parts it had left after its fight (no free refill: Robert,
    // 2026-12-03). Hull, system damage and crew health are new: the reset between fights.
    void RestoreShip(CommandGui *gui, ShipManager *me)
    {
        const pvp::OrgPlayer &op = Org().Me();
        if (op.loadout.empty()) return;
        std::vector<uint8_t> bytes(op.loadout.begin(), op.loadout.end());
        pvp::Reader r(bytes);
        if (r.Type() != MsgType::LobbyPlayer) r.Fail(); // (a loadout is Snapshot::Key(): its message type, then the snapshot)
        Snapshot want;
        want.Read(r);
        if (!r.Ok()) { Note("restore: the organiser's loadout for us is unreadable - the ship stays as the blueprint has it"); return; }
        BlueprintManager *bm = G_->GetBlueprints();
        std::string log = "restore: round " + std::to_string(g_shopRound % 1000u) + ":";
        // Systems and their levels.
        bool added = false;
        for (const auto &sl : want.systems)
        {
            int type = sl.first, level = sl.second;
            if (!me->HasSystem(type))
            {
                int room = me->AddSystem(type);
                added = true;
                log += " +system " + std::to_string(type) + (me->HasSystem(type) ? "" : " (FAILED, room " + std::to_string(room) + ")");
            }
            ShipSystem *sys = me->GetSystem(type);
            if (sys && level > sys->healthState.second && level <= 16) sys->UpgradeSystem(level - sys->healthState.second);
        }
        if (added) gui->sysControl.CreateSystemBoxes();
        if (PowerManager *pm = PowerManager::GetPowerManager(0)) if (want.reactor > pm->currentPower.second) pm->currentPower.second = want.reactor;
        // Weapons and drones by slot.
        if (me->weaponSystem)
        {
            for (int slot = (int)me->weaponSystem->weapons.size() - 1; slot >= 0; --slot) me->weaponSystem->RemoveWeapon(slot);
            for (size_t i = 0; i < want.weapons.size() && (int)i < me->weaponSystem->slot_count; ++i)
                if (!want.weapons[i].empty()) if (WeaponBlueprint *bp = bm->GetWeaponBlueprint(want.weapons[i])) me->AddWeapon(bp, (int)i);
        }
        if (me->droneSystem)
        {
            for (int slot = (int)me->droneSystem->drones.size() - 1; slot >= 0; --slot) me->RemoveDrone(slot);
            for (size_t i = 0; i < want.drones.size() && (int)i < me->droneSystem->slot_count; ++i)
                if (!want.drones[i].empty()) if (DroneBlueprint *bp = bm->GetDroneBlueprint(want.drones[i])) me->AddDrone(bp, (int)i);
        }
        std::vector<std::string> hold = gui->equipScreen.GetCargoHold();
        for (const std::string &c : want.cargo)
        {
            auto it = std::find(hold.begin(), hold.end(), c);
            if (it != hold.end()) { hold.erase(it); continue; }
            gui->equipScreen.AddToCargo(c);
        }
        // Augments.
        if (ShipInfo *info = G_->GetShipInfo(0))
            if (info->augList != want.augments) { info->augList = want.augments; CustomAugmentManager::GetInstance()->UpdateAugments(0); }
        // Crew: exactly the accepted ship's. The new run's own crew are kept where the accepted ship has them, those
        // bought in earlier shops are added, and the rest go: some ships start with random crew (Multiverse's
        // crewCount class="LIST_CREW_..." - the Brood, Militia, Prototype cruisers ...), new for every run, which were
        // kept on top of the accepted crew (2026-12-16, a 3-copy test: the Brood came back with 12 of its 10 crew
        // and FTL's "over capacity - dismiss a crew member" screen opened in the middle of the tournament).
        int crewRemoved = 0;
        std::string removedText;
        int crewAdded = SetCrewTo(me, want, crewRemoved, removedText);
        if (crewRemoved) log += " " + std::to_string(crewRemoved) + " crew of the new run's own not on the accepted ship dismissed (" + removedText + ");";
        int looked = ApplyLooks(me, want);
        log += " " + std::to_string(looked) + " crew given their names and looks;";
        // What the last fight left of missiles and drone parts.
        int missiles = op.missiles >= 0 ? op.missiles : want.missiles, parts = op.droneParts >= 0 ? op.droneParts : want.droneParts;
        if (missiles != me->GetMissileCount()) me->ModifyMissileCount(missiles - me->GetMissileCount());
        if (parts != me->GetDroneCount()) me->ModifyDroneCount(parts - me->GetDroneCount());
        Snapshot now = TakeSnapshot(me, gui);
        Note(log + " " + std::to_string(crewAdded) + " crew added; missiles " + std::to_string(missiles) + ", drone parts " + std::to_string(parts) + " (after the last fight); the ship is now: " + now.Text());
    }

    // How the player set the ship up for its fights (Robert, 2026-12-16: "energy allocations and crew saved
    // positions reset every round"): every round is a new run of the drafted ship, so FTL starts it with its own
    // default power and stations. Remembered on this copy at GO (the ship as the player had it), put back after the
    // round's restore. Only this copy's own ship: nothing of it goes over the network.
    struct Setup
    {
        bool have = false;
        std::vector<std::pair<int, int>> power;      // system type -> power, in the ship's system order
        std::vector<bool> weaponsOn, dronesOn;       // by slot
        struct Station { std::string species, name; int room = -1, slot = -1; };
        std::vector<Station> stations;
    } g_setup;

    void RememberSetup(ShipManager *me)
    {
        if (!me) return;
        Setup su;
        for (ShipSystem *sys : me->vSystemList)
            if (sys && sys->iSystemType != 3 && sys->iSystemType != 4) su.power.push_back(std::make_pair(sys->iSystemType, sys->powerState.first));
        if (me->weaponSystem) for (ProjectileFactory *w : me->weaponSystem->weapons) su.weaponsOn.push_back(w && w->powered);
        if (me->droneSystem) for (Drone *d : me->droneSystem->drones) su.dronesOn.push_back(d && d->powered);
        for (CrewMember *c : me->vCrewList)
        {
            if (!c || c->bDead || c->iShipId != 0 || c->savedPosition.roomId < 0) continue;
            Setup::Station st;
            st.species = c->species; st.name = c->blueprint.crewName.data; st.room = c->savedPosition.roomId; st.slot = c->savedPosition.slotId;
            su.stations.push_back(st);
        }
        su.have = true;
        g_setup = su;
        Note("setup remembered: " + std::to_string(su.power.size()) + " systems' power, " + std::to_string(su.weaponsOn.size()) + " weapons, " +
             std::to_string(su.dronesOn.size()) + " drones, " + std::to_string(su.stations.size()) + " crew stations");
    }

    void ApplySetup(ShipManager *me)
    {
        if (!me || !g_setup.have) return;
        int moved = 0;
        // Weapons and drones off first, systems down: the reactor's bars are free for what is wanted.
        if (me->weaponSystem)
            for (size_t i = 0; i < me->weaponSystem->weapons.size(); ++i)
            {
                ProjectileFactory *w = me->weaponSystem->weapons[i];
                if (w && w->powered && !(i < g_setup.weaponsOn.size() && g_setup.weaponsOn[i])) me->DePowerWeapon(w, true);
            }
        if (me->droneSystem)
            for (size_t i = 0; i < me->droneSystem->drones.size(); ++i)
            {
                Drone *d = me->droneSystem->drones[i];
                if (d && d->powered && !(i < g_setup.dronesOn.size() && g_setup.dronesOn[i])) me->DePowerDrone(d, true);
            }
        std::map<int, int> seen;
        auto wanted = [&](ShipSystem *sys) -> int {
            int nth = seen[sys->iSystemType]++;
            for (const auto &pw : g_setup.power) if (pw.first == sys->iSystemType && nth-- == 0) return pw.second;
            return -1;
        };
        std::vector<std::pair<ShipSystem *, int>> want;
        for (ShipSystem *sys : me->vSystemList)
            if (sys && sys->iSystemType != 3 && sys->iSystemType != 4) want.push_back(std::make_pair(sys, wanted(sys)));
        for (auto &w : want)
        {
            if (w.second < 0) continue;
            bool first = me->GetSystem(w.first->iSystemType) == w.first;
            for (int g = 0; g < 16 && w.first->powerState.first > w.second; ++g)
                if (!(first ? me->ForceDecreaseSystemPower(w.first->iSystemType) : w.first->DecreasePower(true))) break;
        }
        if (me->weaponSystem)
            for (size_t i = 0; i < me->weaponSystem->weapons.size(); ++i)
            {
                ProjectileFactory *w = me->weaponSystem->weapons[i];
                if (w && !w->powered && i < g_setup.weaponsOn.size() && g_setup.weaponsOn[i]) me->PowerWeapon(w, true, false);
            }
        if (me->droneSystem)
            for (size_t i = 0; i < me->droneSystem->drones.size(); ++i)
            {
                Drone *d = me->droneSystem->drones[i];
                if (d && !d->powered && i < g_setup.dronesOn.size() && g_setup.dronesOn[i]) me->PowerDrone(d, -1, true, false);
            }
        for (auto &w : want)
        {
            if (w.second < 0) continue;
            bool first = me->GetSystem(w.first->iSystemType) == w.first;
            for (int g = 0; g < 16 && w.first->powerState.first < w.second; ++g)
                if (!(first ? me->IncreaseSystemPower(w.first->iSystemType) : w.first->IncreasePower(1, false))) break;
        }
        // Crew to their saved stations (and saved there again, for FTL's "return to stations").
        std::vector<bool> used(g_setup.stations.size(), false);
        for (CrewMember *c : me->vCrewList)
        {
            if (!c || c->bDead || c->iShipId != 0) continue;
            for (size_t i = 0; i < g_setup.stations.size(); ++i)
            {
                const Setup::Station &st = g_setup.stations[i];
                if (used[i] || st.species != c->species || st.name != c->blueprint.crewName.data) continue;
                used[i] = true;
                if (st.room >= 0 && st.room < (int)me->ship.vRoomList.size() && c->MoveToRoom(st.room, st.slot, true))
                {
                    c->savedPosition = c->currentSlot;
                    ++moved;
                }
                break;
            }
        }
        Note("setup put back: power as at the last GO, " + std::to_string(moved) + " of " + std::to_string(g_setup.stations.size()) + " crew to their saved stations");
    }

    void ShopBegin(CommandGui *gui, ShipManager *me)
    {
        g_shopPending = false;
        g_shopOpen = true;
        g_shopRound = g_set.round;
        g_rerollsSeen = 0;
        g_inspect = -1;
        g_ready = false; g_readyPending = false;
        if (OrgMode() && g_shopRound % 1000u > 1u) { RestoreShip(gui, me); ApplySetup(me); }
        // The host's scrap figure, for both.
        int was = me->currentScrap;
        me->ModifyScrapCount(g_set.scrap - was, false);
        g_appliedScrap = g_set.scrap;
        g_base = TakeSnapshot(me, gui);
        g_hasBase = true;
        Player &p = g_players[MyId()];
        p.base = g_base; p.hasBase = true; p.now = g_base; p.hasNow = true; p.round = g_shopRound; p.ready = false;
        Note("shop: round " + std::to_string(g_shopRound) + " begins with " + std::to_string(g_set.scrap) + " scrap (the run's own was " + std::to_string(was) + "); ship " + g_runShip + ": " + g_base.Text());
        if (UpgradeOnly(g_shopRound))
        {
            // No store: FTL's upgrade screen on its systems tab.
            Note("shop: round " + std::to_string(g_shopRound) + " is the first fight: upgrades only (the shop opens after it)");
            if (gui->storeScreens.bOpen) gui->storeScreens.Close();
            gui->shipScreens.SetTab(0);
            gui->shipScreens.Open();
        }
        else OpenStore(gui, me, g_stock[MyId()]);

    }

    bool WindowsOpen(CommandGui *gui) { return gui && (gui->storeScreens.bOpen || gui->shipScreens.bOpen); }

    void SetReady(bool on)
    {
        CommandGui *gui = Gui();
        if (!g_shopOpen || !gui) { Say("READY is for the shop: pick a ship in the hangar and press START first."); return; }
        if (on && !g_readySettled)
        {
            // Closing the windows first: FTL takes pending upgrades when the ship screen closes (Upgrades::Close,
            // FTLGame.exe 0x531340) - but the systems change a frame or two later. READY is only sent once the
            // ship has stopped changing (the shop's tick, below): at the play-test of 2026-12-03 READY went with
            // the ship as it was before the upgrades, the host started the round with that, and the 110 scrap
            // the upgrades cost was gone.
            CloseShopWindows(gui);
            g_readyPending = true;
            g_readyPendingAt = pvp::NowMs();
            Note("shop: READY pressed - sent once the ship has settled");
            return;
        }
        g_readySettled = false;
        if (!on) g_readyPending = false;
        if (on) { ShipManager *me = G_->GetShipManager(0); if (me) { Player &p = g_players[MyId()]; p.now = TakeSnapshot(me, gui); p.hasNow = true; } }
        if (g_ready != on) Note(std::string("shop: ") + (on ? "READY" : "ready taken back"));
        g_ready = on;
        g_players[MyId()].ready = on;
        if (IsHost()) Audit(MyId());
        SendMine(true);
    }

    // ------------------------------------------------------------ the panel

    struct Btn { int x = 0, y = 0, w = 0, h = 0; bool shown = false; bool Hit(int px, int py) const { return shown && px >= x && px < x + w && py >= y && py < y + h; } };
    Btn g_btnName, g_btnMinus, g_btnPlus, g_btnMinus10, g_btnPlus10, g_btnReady, g_btnShop, g_btnReroll, g_btnInspect, g_btnInsPrev, g_btnInsNext, g_btnInsClose;

    // Drawn with FTL's own look (PvpUi.h): FTL's window frame for the panel and the OTHER SHIPS window, FTL's
    // button colours and button font, its off-white / grey / green / red for the text.
    void DrawButton(Btn &b, int x, int y, int w, int h, const std::string &label, bool lit);

    // INSPECT (organised games): another player's ship as the organiser last accepted it (at its last GO) - its
    // systems, reactor, weapons, drones, augments, crew. Cycles through the other players.
    void NextInspect(int dir)
    {
        if (!OrgMode()) { g_inspect = -1; return; }
        const pvp::OrgState &st = Org().State();
        int start = g_inspect < 0 ? (dir > 0 ? -1 : MAX_PLAYERS) : g_inspect;
        for (int k = 1; k <= MAX_PLAYERS; ++k)
        {
            int id = ((start + dir * k) % MAX_PLAYERS + MAX_PLAYERS) % MAX_PLAYERS;
            if (id != MyId() && st.players[id].present && !st.players[id].ship.empty()) { g_inspect = id; return; }
        }
        g_inspect = -1;
    }
    std::string Title(const std::string &kind, const std::string &name)
    {
        BlueprintManager *bm = G_->GetBlueprints();
        if (kind == "w") { auto it = bm->weaponBlueprints.find(name); if (it != bm->weaponBlueprints.end()) return it->second.desc.title.GetText(); }
        if (kind == "d") { auto it = bm->droneBlueprints.find(name); if (it != bm->droneBlueprints.end()) return it->second.desc.title.GetText(); }
        if (kind == "a") { auto it = bm->augmentBlueprints.find(name); if (it != bm->augmentBlueprints.end()) return it->second.desc.title.GetText(); }
        if (kind == "c") { auto it = bm->crewBlueprints.find(name); if (it != bm->crewBlueprints.end()) return it->second.desc.title.GetText(); }
        return name;
    }
    void DrawInspect()
    {
        if (g_inspect < 0 || !OrgMode()) return;
        const pvp::OrgState &st = Org().State();
        if (g_inspect >= MAX_PLAYERS || !st.players[g_inspect].present) { g_inspect = -1; return; }
        const pvp::OrgPlayer &p = st.players[g_inspect];
        GL_Color text = pvpui::White(), dim = pvpui::Dim();
        int x = 336, y = 96, w = 580, h = 520;
        pvpui::Window(x, y, w, h);
        ShipBlueprint *sb = G_->GetBlueprints()->GetShipBlueprint(p.ship, -1);
        std::string shipName = sb && sb->blueprintName == p.ship ? sb->name.GetText() : p.ship;
        CSurface::GL_SetColor(text);
        freetype::easy_print(pvpui::F_HEAD, (float)(x + 18), (float)(y + 16), p.name + "  -  " + shipName);
        CSurface::GL_SetColor(dim);
        freetype::easy_print(10, (float)(x + 18), (float)(y + 38), "Meta HP " + std::to_string(p.metaHp) + "   Wins " + std::to_string(p.wins) + "   Losses " + std::to_string(p.losses) + "   Scrap " + std::to_string(p.scrap) +
                                                                     (p.eliminated ? "   ELIMINATED" : ""));
        DrawButton(g_btnInsPrev, x + w - 264, y + 12, 74, 26, "< PREV", false);
        DrawButton(g_btnInsNext, x + w - 186, y + 12, 74, 26, "NEXT >", false);
        DrawButton(g_btnInsClose, x + w - 108, y + 12, 90, 26, "CLOSE", false);
        pvpui::Divider(x + 16, y + 56, w - 32);
        if (p.loadout.empty())
        {
            CSurface::GL_SetColor(dim);
            freetype::easy_printAutoNewlines(11, (float)(x + 18), (float)(y + 72), w - 36, "No finished shop yet: this is shown from the first fight on, as the ship was when its fights began.");
            CSurface::GL_SetColor(COLOR_WHITE);
            return;
        }
        std::vector<uint8_t> bytes(p.loadout.begin(), p.loadout.end());
        pvp::Reader r(bytes);
        if (r.Type() != MsgType::LobbyPlayer) r.Fail(); // (a loadout is Snapshot::Key(): its message type, then the snapshot)
        Snapshot sn;
        sn.Read(r);
        if (!r.Ok()) { g_inspect = -1; return; }
        int col1 = x + 18, col2 = x + 300, ly = y + 68;
        auto head = [&](int cx, int &cy, const std::string &t) { CSurface::GL_SetColor(dim); freetype::easy_print(10, (float)cx, (float)cy, t); cy += 16; };
        auto line = [&](int cx, int &cy, const std::string &t) { CSurface::GL_SetColor(text); freetype::easy_print(11, (float)cx, (float)cy, t); cy += 15; };
        int y1 = ly, y2 = ly;
        head(col1, y1, "SYSTEMS  (reactor " + std::to_string(sn.reactor) + ")");
        for (const auto &sl : sn.systems) line(col1, y1, ShipSystem::SystemIdToName(sl.first) + "  " + std::to_string(sl.second));
        y1 += 8;
        head(col1, y1, "CREW");
        std::map<std::string, int> crew;
        for (const std::string &c : sn.crew) ++crew[c];
        for (const auto &c : crew) line(col1, y1, (c.second > 1 ? std::to_string(c.second) + " x " : std::string()) + Title("c", c.first));
        head(col2, y2, "WEAPONS");
        for (const std::string &wpn : sn.weapons) if (!wpn.empty()) line(col2, y2, Title("w", wpn));
        y2 += 8;
        head(col2, y2, "DRONES");
        for (const std::string &d : sn.drones) if (!d.empty()) line(col2, y2, Title("d", d));
        y2 += 8;
        head(col2, y2, "AUGMENTS");
        for (const auto &a : sn.augments)
            if (a.first.compare(0, 7, "HIDDEN ") != 0) // (the mods' bookkeeping augments, invisible in the game too)
                line(col2, y2, (a.second > 1 ? std::to_string(a.second) + " x " : std::string()) + Title("a", a.first));
        y2 += 8;
        head(col2, y2, "MISSILES " + std::to_string(sn.missiles) + "   DRONE PARTS " + std::to_string(sn.droneParts));
        CSurface::GL_SetColor(dim);
        freetype::easy_print(9, (float)(x + 18), (float)(y + h - 24), "As the organiser accepted it when its last fights began.");
        CSurface::GL_SetColor(COLOR_WHITE);
    }
    // A button as FTL's TextButton looks: yellow under the mouse, pressed in on the click; `lit` = it is on (green).
    void DrawButton(Btn &b, int x, int y, int w, int h, const std::string &label, bool lit)
    {
        b.x = x; b.y = y; b.w = w; b.h = h; b.shown = true;
        pvpui::Button(x, y, w, h, label, lit ? 1 : 0);
    }

    std::string PlayerLine(int id, bool brief)
    {
        const Player &p = g_players[id];
        if (!p.present) return "(not here yet)";
        std::string t = ShownName(id) + "  -  ";
        if (p.stage == ST_MENU) t += "in the menu";
        else if (p.stage == ST_HANGAR) t += "choosing a ship: " + p.ship;
        else if (p.stage == ST_SHOP) t += (brief ? std::string() : p.ship + "  -  ") + (p.ready ? "READY" : "shopping") + (p.hasNow ? ", " + std::to_string(p.now.scrap) + " scrap left" : "");
        else t += (brief ? std::string() : p.ship + "  -  ") + "in the fight";
        return t;
    }

    void DrawPanel()
    {
        for (Btn *b : { &g_btnName, &g_btnMinus, &g_btnPlus, &g_btnMinus10, &g_btnPlus10, &g_btnReady, &g_btnShop, &g_btnReroll, &g_btnInspect, &g_btnInsPrev, &g_btnInsNext, &g_btnInsClose }) b->shown = false;
        if (!Active()) return;
        CApp *app = App();
        if (!app) return;
        const Player &me = g_players[MyId()];
        GL_Color text = pvpui::White(), dim = pvpui::Dim(), good = pvpui::Green(), bad = pvpui::Red();
        bool noteOn = !g_note.empty() && pvp::NowMs() - g_noteAt < 12000;

        if (app->menu.bOpen)
        {
            // Main menu / hangar: names, ships, the host's scrap. (In FTL's hangar the left and the
            // bottom are its own controls; the panel sits over the hangar floor on the right.)
            if (OrgMode()) return; // an organised game has its own screens in the menu (PvpOrgGame.cpp)
            bool hangar = app->menu.shipBuilder.bOpen;
            if (hangar && app->menu.shipBuilder.shipSelect.bOpen) return; // FTL's ship list fills the screen
            // One of FTL's windows. In the menu: at the left, level with the menu's column (HANGAR / OPTIONS / QUIT
            // at the right: PvpOrgGame.cpp MenuLayout).
            int x = hangar ? 834 : 40, y = hangar ? 290 : 250, w = 440, h = 168;
            pvpui::Window(x, y, w, h);
            CSurface::GL_SetColor(text);
            freetype::easy_print(pvpui::F_HEAD, (float)(x + 16), (float)(y + 14), "PVP LOBBY  -  round " + std::to_string(g_set.round));
            CSurface::GL_SetColor(dim);
            freetype::easy_print(10, (float)(x + 16), (float)(y + 46), "YOUR NAME");
            // (a text box: FTL's yellow edge and a blinking cursor while it is typed in)
            g_btnName.x = x + 96; g_btnName.y = y + 38; g_btnName.w = 190; g_btnName.h = 24; g_btnName.shown = true;
            pvpui::Field(g_btnName.x, g_btnName.y, g_btnName.w, g_btnName.h, g_editingName ? g_myName : ShownName(MyId()), "click to type", g_editingName);
            CSurface::GL_SetColor(dim);
            freetype::easy_print(10, (float)(x + 294), (float)(y + 46), g_editingName ? "Enter = done" : "click to change");
            CSurface::GL_SetColor(text);
            freetype::easy_print(10, (float)(x + 16), (float)(y + 70), "You:  " + PlayerLine(MyId(), false));
            freetype::easy_print(10, (float)(x + 16), (float)(y + 86), "Opponent:  " + (OtherId() < 0 ? std::string("-") : PlayerLine(OtherId(), false)));
            CSurface::GL_SetColor(dim);
            freetype::easy_print(10, (float)(x + 16), (float)(y + 114), "STARTING SCRAP");
            CSurface::GL_SetColor(text);
            freetype::easy_printCenter(pvpui::F_HEAD, (float)(x + 242), (float)(y + 112), std::to_string(g_set.scrap));
            if (IsHost())
            {
                DrawButton(g_btnMinus10, x + 130, y + 107, 40, 24, "-50", false);
                DrawButton(g_btnMinus, x + 174, y + 107, 40, 24, "-10", false);
                DrawButton(g_btnPlus, x + 272, y + 107, 40, 24, "+10", false);
                DrawButton(g_btnPlus10, x + 316, y + 107, 40, 24, "+50", false);
            }
            else
            {
                CSurface::GL_SetColor(dim);
                freetype::easy_print(10, (float)(x + 276), (float)(y + 114), "(the host sets it)");
            }
            CSurface::GL_SetColor(noteOn ? bad : dim);
            freetype::easy_print(10, (float)(x + 16), (float)(y + 142),
                                 noteOn ? g_note : (me.stage == ST_HANGAR ? "Pick your ship and press START to go to the shop." : "HANGAR opens the hangar: pick your ship there."));
            CSurface::GL_SetColor(COLOR_WHITE);
            return;
        }
        if (!g_shopOpen || !Gui()) return;

        // The shop: READY, the opponent, the host's verdict.
        // In the column LEFT of FTL's store window, under the crew list. The
        // column right of the store is where FTL shows what the mouse is on:
        // the item's info box (Store / InfoBox: from about x 930, y 150, down
        // to y 610 with a weapon's tip under it) and, in the SHIP screen, the
        // system's upgrade table. Until 0.11.0 this panel sat there (x 928,
        // y 96) and covered the top of every info box (Robert). Everything is
        // drawn in FTL's own 1280 x 720 frame, which FTL scales to the window
        // as a whole, so the two can't meet at another resolution either.
        // One of FTL's windows (its glow reaches 7 px outside these numbers; the text keeps 14 px inside them).
        int x = 10, y = 296, w = 316, h = OrgMode() ? 272 : 234;
        pvpui::Window(x, y, w, h);
        y += 4; // (the frame's edge is thicker than the old box's: everything inside sits a little lower)
        CSurface::GL_SetColor(text);
        const bool upgradeOnly = UpgradeOnly(g_shopRound);
        if (OrgMode())
        {
            // An organised game: the round, what comes, meta HP, the shop's countdown.
            const pvp::OrgState &os = Org().State();
            const pvp::OrgPlayer &om = Org().Me();
            std::string title = (upgradeOnly ? "UPGRADES  -  round " : "SHOP  -  round ") + pvp::OrgRoundLabel(os, " of ");
            freetype::easy_print(pvpui::F_HEAD, (float)(x + 14), (float)(y + 8), title);
            if (os.round.msLeft >= 0 && !os.round.fighting)
            {
                int secs = (os.round.msLeft + 999) / 1000;
                CSurface::GL_SetColor(secs <= 10 ? bad : text);
                freetype::easy_printRightAlign(pvpui::F_HEAD, (float)(x + w - 14), (float)(y + 8), std::to_string(secs) + " s");
                CSurface::GL_SetColor(text);
            }
            std::string next = os.round.kind == pvp::OrgRoundKind::Tournament ? "Next: the tournament (no meta HP lost)"
                             : OtherId() < 0 ? "Next: a fight against an AI ship"
                             : "Next: you against " + ShownName(OtherId());
            freetype::easy_printAutoNewlines(10, (float)(x + 14), (float)(y + 34), w - 28, next);
            freetype::easy_printAutoNewlines(10, (float)(x + 14), (float)(y + 68), w - 28, "Meta HP " + std::to_string(om.metaHp) + "   Wins " + std::to_string(om.wins) + "   Losses " + std::to_string(om.losses) +
                                             (om.lastIncome > 0 ? "   (+" + std::to_string(om.lastIncome) + " scrap last round)" : std::string()));
        }
        else
        {
            freetype::easy_print(pvpui::F_HEAD, (float)(x + 14), (float)(y + 8), (upgradeOnly ? "UPGRADES  -  round " : "PVP SHOP  -  round ") + std::to_string(g_shopRound % 1000u));
            freetype::easy_printAutoNewlines(10, (float)(x + 14), (float)(y + 34), w - 28, "You:  " + PlayerLine(MyId(), true));
            freetype::easy_printAutoNewlines(10, (float)(x + 14), (float)(y + 68), w - 28, OtherId() < 0 ? std::string("No opponent this round.") : "Opponent:  " + PlayerLine(OtherId(), true));
        }
        if (me.audit == 2) { CSurface::GL_SetColor(bad); freetype::easy_printAutoNewlines(10, (float)(x + 14), (float)(y + 104), w - 28, "The host refused this ship: " + me.auditWhy); }
        else if (me.audit == 1) { CSurface::GL_SetColor(good); freetype::easy_printAutoNewlines(10, (float)(x + 14), (float)(y + 104), w - 28, "Host checked: " + std::to_string(me.spent) + " of " + std::to_string(g_set.scrap) + " scrap spent" /* (one line: the longer text ran into the next) */); }
        else { CSurface::GL_SetColor(dim); freetype::easy_print(10, (float)(x + 14), (float)(y + 104), "Starting scrap: " + std::to_string(g_set.scrap)); }
        CSurface::GL_SetColor(dim);
        if (me.audit != 2)
            freetype::easy_printAutoNewlines(10, (float)(x + 14), (float)(y + 126), w - 28, noteOn ? g_note : upgradeOnly
                ? "No shop before the first fight: upgrade system levels and the reactor. The shop opens after every fight."
                : "STORE: systems, weapons, drones, augments, crew. SHIP: system levels and the reactor.");
        // (OPEN SHOP needs ~140 px in the buttons' big font; at 118 it fell back to the small one, next to a big READY)
        DrawButton(g_btnShop, x + 14, y + 190, 146, 30, upgradeOnly ? "UPGRADES" : "OPEN SHOP", false);
        DrawButton(g_btnReady, x + 166, y + 190, 136, 30, g_ready ? "READY (UNDO)" : g_readyPending ? "READY..." : "READY", g_ready || g_readyPending);
        if (OrgMode())
        {
            // A look at the other players' ships. (REROLL is in the store window itself: DrawStoreReroll.)
            DrawButton(g_btnInspect, x + 14, y + 228, 150, 28, "OTHER SHIPS", g_inspect >= 0);
        }
        DrawInspect();
        CSurface::GL_SetColor(COLOR_WHITE);
    }

    // The players' names over their ships, in the fight: where and what.
    struct NameTag { int ship; std::string name; int x, y; };
    std::vector<NameTag> NameTags()
    {
        std::vector<NameTag> tags;
        if (!PvpArenaFighting()) return tags;
        CommandGui *gui = Gui();
        ShipManager *me = G_->GetShipManager(0), *them = G_->GetShipManager(1);
        if (!gui || !me || !them) return tags;
        // Our ship: over the top of its hull picture.
        const ImageDesc &img = me->ship.shipImage;
        float vx = 0.f, vy = 0.f, sc = 1.f; // (scale to fit: PvpArena.cpp)
        PvpArenaView(0, vx, vy, sc);
        int mx = gui->shipPosition.x + (int)(sc * (img.x + img.w / 2));
        int my = std::max(112, gui->shipPosition.y + (int)(sc * img.y) - 22);
        mx = std::max(150, std::min(560, mx));
        // The opponent's: at the top of its window, under FTL's hull and shield bars.
        CombatControl &cc = gui->combatControl;
        Point box = cc.GetHostileBoxSize();
        int tx = cc.position.x + cc.boxPosition.x + box.x / 2;
        const ImageDesc &timg = them->ship.shipImage;
        int ty = std::max(cc.position.y + cc.boxPosition.y + 84, cc.position.y + cc.targetPosition.y + (int)(sc * timg.y) - 22);
        std::string mine = PvpLobbyNameOf(0), theirs = PvpLobbyNameOf(1);
        if (!mine.empty()) { NameTag t = { 0, mine, mx, my }; tags.push_back(t); }
        if (!theirs.empty()) { NameTag t = { 1, theirs, tx, ty }; tags.push_back(t); }
        return tags;
    }

    void DrawNameTags()
    {
        for (const NameTag &t : NameTags())
        {
            int tw = freetype::easy_measureWidth(13, t.name);
            // An organised game: each player's own colour, the same on every screen. A direct 1v1: FTL's green / red.
            GL_Color c = t.ship ? pvpui::Red() : pvpui::Green();
            float r = 0.f, g = 0.f, b = 0.f;
            if (PvpOrgShipColour(t.ship, r, g, b)) c = GL_Color(r, g, b, 1.f);
            // (a see-through tag with a thin edge in the player's colour: the ship under it stays visible)
            pvpui::Slot(t.x - tw / 2 - 9, t.y - 4, tw + 18, 24, GL_Color(c.r, c.g, c.b, 0.7f), 0.55f);
            CSurface::GL_SetColor(c);
            freetype::easy_printCenter(13, (float)t.x, (float)t.y, t.name);
        }
        CSurface::GL_SetColor(COLOR_WHITE);
    }

    void ChangeScrap(int delta)
    {
        if (!IsHost() || OrgMode()) return; // (an organised game: the lobby's setting, before the game starts)
        for (const Player &p : g_players)
            if (p.present && p.stage >= ST_SHOP && p.round == g_set.round) { Say("The scrap is fixed once somebody is in the shop."); return; }
        int v = std::max(0, std::min(2000, g_set.scrap + delta));
        if (v == g_set.scrap) return;
        g_set.scrap = v;
        Note("host: starting scrap set to " + std::to_string(v));
        HostSendAll(true);
    }

    void SetName(const std::string &name)
    {
        std::string n = CleanName(name);
        if (n == g_players[MyId()].name) return;
        g_myName = n;
        g_players[MyId()].name = n;
        Note("name set to '" + n + "'");
        SendMine(true);
    }
}

// ============================================================ every ship in the hangar
//
// A PvP fight is not a run of the campaign: while this copy is connected to an
// opponent, FTL's hangar offers every ship and layout, whatever this player's
// profile has unlocked (a friend with a fresh save would have next to nothing
// to pick). It is a VIEW: the two questions the hangar asks -
// ScoreKeeper::GetShipUnlocked (FTL's ten ships x three layouts) and Hyperspace's
// CustomShipUnlocks::GetCustomShipUnlocked (custom ships) - are answered "yes"
// while the hangar is open in a connected session, and only then. Nothing is
// unlocked: ScoreKeeper::unlocked, customUnlockedShips and the profile file are
// never written by this, and the two places that award the "all ships"
// achievement ask the real state (GetCustomShipReallyUnlocked). all_ships=0 in
// pvp_config.txt switches it off.
namespace
{
    bool g_allShips = true;      // the all_ships setting (the test interface can switch it)
    bool g_testFreshSave = false; // test interface only: the hangar is shown a save with nothing unlocked
    bool HangarOpenInSession()
    {
        if (!LinkUp()) return false;
        CApp *app = App();
        return app && app->menu.bOpen && app->menu.shipBuilder.bOpen;
    }
    // 1 every ship, -1 a fresh save (test), 0 the player's own unlocks.
    int HangarView()
    {
        if (!HangarOpenInSession()) return 0;
        if (g_allShips) return 1;
        return g_testFreshSave ? -1 : 0;
    }
    bool ViewAllShips() { return HangarView() > 0; }
}

// Lowest priority = outermost: asked before Hyperspace's own hooks on it.
HOOK_METHOD_PRIORITY(ScoreKeeper, GetShipUnlocked, -1000, (int shipId, int shipVariant) -> bool)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> ScoreKeeper::GetShipUnlocked -> Begin (PvpLobby.cpp)\n")
    int view = HangarView();
    if (view > 0) return true;
    if (view < 0 && shipId < 100) return shipId == 0 && shipVariant == 0; // (custom ships: Hyperspace's hook below asks CustomShipUnlocks)
    return super(shipId, shipVariant);
}

// ============================================================ entry points

void PvpLobbyStart(const pvp::Config &cfg)
{
    g_cfg = cfg;
    g_set.lobbyOn = cfg.lobby;
    g_set.scrap = cfg.startScrap;
    g_set.stockMode = cfg.shopPerPlayer ? 1 : 0;
    g_myName = CleanName(cfg.playerName);
    g_allShips = cfg.allShips;
    CustomShipUnlocks::hangarView = &HangarView;
}

std::string PvpLobbyNameOf(int localShip)
{
    if (!LinkUp() && !PvpArenaFighting()) return std::string();
    int id = localShip == 0 ? MyId() : OtherId();
    // (spectating: the ships on screen are the watched player's and its opponent's)
    if (OrgMode() && PvpSpectateWatching()) { int w = PvpSpectateTarget(); id = localShip == 0 ? w : Org().State().OpponentOf(w); }
    if (id < 0) return std::string();
    if (OrgMode()) return Org().State().players[id].present ? Org().State().players[id].name : std::string();
    if (!g_players[id].present && id != MyId()) return std::string();
    return ShownName(id);
}

bool PvpLobbyShopping() { return !g_released; }
bool PvpLobbyPlayerReady(int id) { return id >= 0 && id < MAX_PLAYERS && g_players[id].present && g_players[id].ready && g_players[id].round == g_set.round; }

bool PvpLobbyApplyLoadout(ShipManager *ship, const std::vector<uint8_t> &loadout, std::string &log)
{
    if (!ship || loadout.empty()) return false;
    std::vector<uint8_t> bytes(loadout.begin(), loadout.end());
    pvp::Reader r(bytes);
    if (r.Type() != MsgType::LobbyPlayer) r.Fail(); // (a loadout is Snapshot::Key(): its message type, then the snapshot)
    Snapshot want;
    want.Read(r);
    if (!r.Ok()) return false;
    int id = ship->iShipId;
    BlueprintManager *bm = G_->GetBlueprints();
    for (const auto &sl : want.systems)
    {
        if (!ship->HasSystem(sl.first)) ship->AddSystem(sl.first);
        ShipSystem *sys = ship->GetSystem(sl.first);
        if (sys && sl.second > sys->healthState.second && sl.second <= 16) sys->UpgradeSystem(sl.second - sys->healthState.second);
    }
    if (PowerManager *pm = PowerManager::GetPowerManager(id)) if (want.reactor > pm->currentPower.second) pm->currentPower.second = want.reactor;
    if (ship->weaponSystem)
    {
        for (int slot = (int)ship->weaponSystem->weapons.size() - 1; slot >= 0; --slot) ship->weaponSystem->RemoveWeapon(slot);
        for (size_t i = 0; i < want.weapons.size() && (int)i < ship->weaponSystem->slot_count; ++i)
            if (!want.weapons[i].empty()) if (WeaponBlueprint *bp = bm->GetWeaponBlueprint(want.weapons[i])) ship->AddWeapon(bp, (int)i);
    }
    if (ship->droneSystem)
    {
        for (int slot = (int)ship->droneSystem->drones.size() - 1; slot >= 0; --slot) ship->RemoveDrone(slot);
        for (size_t i = 0; i < want.drones.size() && (int)i < ship->droneSystem->slot_count; ++i)
            if (!want.drones[i].empty()) if (DroneBlueprint *bp = bm->GetDroneBlueprint(want.drones[i])) ship->AddDrone(bp, (int)i);
    }
    if (ShipInfo *info = G_->GetShipInfo(id))
        if (info->augList != want.augments) { info->augList = want.augments; CustomAugmentManager::GetInstance()->UpdateAugments(id); }
    int removed = 0;
    std::string removedText;
    int added = SetCrewTo(ship, want, removed, removedText);
    if (want.missiles != ship->GetMissileCount()) ship->ModifyMissileCount(want.missiles - ship->GetMissileCount());
    if (want.droneParts != ship->GetDroneCount()) ship->ModifyDroneCount(want.droneParts - ship->GetDroneCount());
    int looked = ApplyLooks(ship, want);
    log = want.Text() + " (" + std::to_string(added) + " crew added, " + (removed ? std::to_string(removed) + " of the blueprint's own dismissed (" + removedText + "), " : std::string()) + std::to_string(looked) + " given their names and looks)";
    return true;
}

bool PvpLobbyLoadoutInfo(const std::vector<uint8_t> &loadout, PvpLoadoutInfo &out)
{
    out = PvpLoadoutInfo();
    if (loadout.empty()) return false;
    std::vector<uint8_t> bytes(loadout.begin(), loadout.end());
    pvp::Reader r(bytes);
    if (r.Type() != MsgType::LobbyPlayer) r.Fail();
    Snapshot s;
    s.Read(r);
    if (!r.Ok()) return false;
    for (const std::string &w : s.weapons) if (!w.empty()) out.weapons.push_back(Title("w", w));
    for (const std::string &d : s.drones) if (!d.empty()) out.drones.push_back(Title("d", d));
    for (const auto &a : s.augments) if (a.first.rfind("HIDDEN ", 0) != 0) out.augments.push_back(Title("a", a.first)); // (MV's hidden markers aren't augments to show)
    out.systems = s.systems;
    out.crew = (int)s.crew.size();
    out.reactor = s.reactor;
    return true;
}

std::string PvpLobbyStatus()
{
    if (g_released) return std::string();
    const Player &o = Opp();
    if (g_shopPending) return "Shop: opening...";
    if (OtherId() < 0) return "Shop: you have no opponent this round";
    if (g_ready) return o.ready ? "Shop: both ready - starting..." : "Shop: READY - waiting for " + ShownName(OtherId());
    return "Shop: buy what you want, then press READY";
}

void PvpLobbyTestSkipShop(bool skip) { g_skipShop = skip; }
// The tournament: this copy watched the fights before its own and starts its run again - the round's GO was
// given while it watched, so the new run's shop (which puts the checked ship back) goes straight on to the fight.
void PvpLobbyGoOnceShopOpens() { g_goHeard = g_set.round; Note("the round's GO came while we watched: straight to the fight once the run is back"); }

bool PvpLobbyRunStarted(const std::string &ship)
{
    g_runShip = ship;
    g_runStartedAt = pvp::NowMs();
    g_shopOpen = false;
    g_ready = false; g_readyPending = false;
    g_hasBase = false;
    g_skipThisRun = g_skipShop;
    Player &p = g_players[MyId()];
    p.ship = ship; p.ready = false; p.hasBase = false; p.hasNow = false; p.audit = 0; p.auditWhy.clear();
    if (!Active() || g_skipThisRun)
    {
        g_released = true;
        g_shopPending = false;
        if (Active()) Note("run started with " + ship + " - no shop for this run (test shortcut): straight to the fight");
        return false;
    }
    g_released = false;
    g_shopPending = true;
    Note("run started with " + ship + " - the shop comes first");
    return true;
}

void PvpLobbyArenaLeft()
{
    if (!g_released || g_shopOpen || g_shopPending) Note("left the run - shop closed");
    if (g_shopOpen)
    {
        // Leaving a run with the store window still open (Esc > hangar in the shop) and starting another crashed the
        // game within a second of the new run (test PC, 2026-12-03, every time). Closing the window here through
        // FTL's own Close crashed at once (build 9856320): by now its store is gone. So only the two "open" flags
        // are taken down - nothing of the window is called.
        CApp *app = App();
        if (app && app->gui && (app->gui->storeScreens.bOpen || app->gui->shipScreens.bOpen))
        {
            app->gui->storeScreens.bOpen = false;
            app->gui->shipScreens.bOpen = false;
            Note("shop: the store / ship window was open when the run was left - marked closed");
        }
    }
    g_released = true;
    g_shopPending = false;
    g_shopOpen = false;
    g_ready = false; g_readyPending = false;
    g_hasBase = false;
    Player &p = g_players[MyId()];
    p.ready = false; p.hasBase = false; p.hasNow = false; p.audit = 0;
}

// A new connection or, in an organised game, a new round: who is who may have changed, and the other side knows nothing yet.
static void CheckNewLink()
{
    if (LinkNo() == g_conn) return;
    g_conn = LinkNo();
    Player &me = g_players[MyId()];
    if (OrgMode())
    {
        // Ids are the organiser's (the last game's may have been others), so every record starts again, our own
        // included. Stock and settings carry the round's number (OrgRoundNo): what the organiser sent for THIS
        // round a moment before its state arrived is kept; another game's is not.
        static uint32_t lastGame = 0;
        bool newGame = lastGame != Org().State().gameId;
        lastGame = Org().State().gameId;
        for (int id = 0; id < MAX_PLAYERS; ++id)
        {
            g_players[id] = Player();
            g_lastSentTo[id].clear();
            if (newGame && !IsHost()) g_stock[id] = Stock();
        }
        if (newGame) g_haveSettings = false;
        g_set.lobbyOn = true;
        if (IsHost()) HostNewRound(OrgRoundNo());
    }
    else if (!Net().Resumed())
    {
        for (int id = 0; id < MAX_PLAYERS; ++id) if (id != MyId()) g_players[id] = Player();
        if (IsHost())
        {
            g_set.lobbyOn = g_cfg.lobby;
            HostNewRound(g_set.round);
        }
    }
    me.present = true;
    me.name = g_myName;
    g_lastSentRecord.clear();
    g_lastSentSettings.clear();
}

bool PvpLobbyHandle(const std::vector<uint8_t> &frame, int from)
{
    if (frame.empty()) return false;
    if (OrgMode() && Active()) CheckNewLink();
    pvp::Reader r(frame);
    MsgType type = r.Type();
    if (type == MsgType::LobbyPlayer)
    {
        int id = r.U8();
        Player p;
        p.present = true;
        p.name = CleanName(r.Str()); p.ship = r.Str(); p.stage = r.U8(); p.ready = r.U8() != 0; p.round = r.U32();
        p.hasBase = r.U8() != 0;
        if (p.hasBase) p.base.Read(r);
        p.hasNow = r.U8() != 0;
        if (p.hasNow) p.now.Read(r);
        p.audit = r.U8(); p.auditWhy = r.Str(); p.spent = r.I32(); p.accounted = r.I32();
        if (!r.Ok() || id < 0 || id >= MAX_PLAYERS) { Note("malformed LobbyPlayer"); return true; }
        if (IsHost())
        {
            if (id != (OrgMode() ? from : OtherId())) return true; // a player speaks for itself only
            Player &was = g_players[id];
            bool changed = !was.present || was.name != p.name || was.ship != p.ship || was.stage != p.stage || was.ready != p.ready || was.round != p.round ||
                           was.hasNow != p.hasNow || (p.hasNow && was.now.Key() != p.now.Key());
            g_players[id] = p;
            Audit(id); // the verdict is the host's, whatever the message said
            if (changed)
            {
                const Player &q = g_players[id];
                Note("host: player " + std::to_string(id) + " '" + ShownName(id) + "' ship " + (q.ship.empty() ? "-" : q.ship) + " stage " + StageName(q.stage) + (q.ready ? " READY" : "") + " round " + std::to_string(q.round) +
                     (q.hasNow ? " scrap " + std::to_string(q.now.scrap) : "") +
                     (q.audit == 1 ? " - checked ok (spent " + std::to_string(q.spent) + ", accounted " + std::to_string(q.accounted) + ")" : (q.audit == 2 ? " - REFUSED: " + q.auditWhy : "")));
            }
        }
        else
        {
            if (id == MyId())
            {
                // The host's verdict on our ship.
                Player &me = g_players[id];
                if (p.hasNow && me.hasNow && p.now.Key() == me.now.Key() && p.round == me.round)
                {
                    if (me.audit != p.audit || me.auditWhy != p.auditWhy)
                        Note("guest: the host " + std::string(p.audit == 1 ? "checked our ship: ok (spent " + std::to_string(p.spent) + " scrap" +
                             (p.spent > p.accounted ? "; " + std::to_string(p.accounted) + " of it on what the host has seen so far - the rest comes with the next update)" : ", all of it accounted for)")
                             : (p.audit == 2 ? "REFUSED our ship: " + p.auditWhy : "has no verdict yet")));
                    me.audit = p.audit; me.auditWhy = p.auditWhy; me.spent = p.spent; me.accounted = p.accounted;
                    if (p.audit == 2 && g_ready) { g_ready = false; me.ready = false; Say("The host refused this ship: " + p.auditWhy); }
                }
            }
            else g_players[id] = p;
        }
        return true;
    }
    if (type == MsgType::LobbySettings)
    {
        r.U8(); // (our player id: with two players it follows from who hosts)
        RoundSettings s;
        s.lobbyOn = r.U8() != 0; s.round = r.U32(); s.scrap = r.I32(); s.stockMode = r.U8(); s.seed = r.U32();
        uint32_t goRound = r.U32();
        if (!r.Ok() || IsHost()) return true;
        if (!g_haveSettings || s.round != g_set.round || s.scrap != g_set.scrap || s.lobbyOn != g_set.lobbyOn)
            Note("guest: the host's settings: lobby " + std::string(s.lobbyOn ? "on" : "off") + ", round " + std::to_string(s.round) + ", starting scrap " + std::to_string(s.scrap) + ", stock seed " + std::to_string(s.seed));
        g_set = s;
        g_haveSettings = true;
        (void)goRound;
        return true;
    }
    if (type == MsgType::ShopStock)
    {
        int id = r.U8();
        Stock st;
        st.Read(r);
        if (!r.Ok() || IsHost() || id != MyId()) return true;
        if (!g_stock[id].have || g_stock[id].round != st.round) Note("guest: the host's stock for round " + std::to_string(st.round) + ": " + st.Text());
        g_stock[id] = st;
        return true;
    }
    if (type == MsgType::LobbyReroll)
    {
        uint32_t round = r.U32();
        if (r.Ok() && IsHost() && OrgMode()) HostReroll(from, round);
        return true;
    }
    if (type == MsgType::LobbyGo)
    {
        uint32_t round = r.U32();
        if (!r.Ok() || IsHost()) return true;
        if (OrgMode() && Org().Me().eliminated) return true; // (out of the game: a spectator)
        Go(round, "guest"); // (no opponent this round: an AI fight - PvpArena.cpp puts the AI ship up)
        return true;
    }
    return false;
}

void PvpLobbyTick()
{
    if (OrgMode() && !Active()) { g_conn = 0; return; } // (an organised game's lobby and draft: PvpOrgGame.cpp)
    if (!LinkUp())
    {
        g_haveSettings = false;
        g_conn = 0;
        return;
    }
    CApp *app = App();
    if (!app) return;
    Player &me = g_players[MyId()];
    CheckNewLink();
    if (!g_set.lobbyOn && !IsHost() && !g_haveSettings) g_set.lobbyOn = g_cfg.lobby;
    if (OrgMode() && IsHost()) g_set.scrap = BudgetOf(MyId()); // (each player has its own figure; this copy's panel and shop use its own)

    // Where this player is.
    CommandGui *gui = Gui();
    ShipManager *ship = gui ? G_->GetShipManager(0) : nullptr;
    if (app->menu.bOpen)
    {
        ShipBuilder &hangar = app->menu.shipBuilder;
        me.stage = hangar.bOpen ? ST_HANGAR : ST_MENU;
        me.ship = hangar.bOpen && hangar.currentShip ? hangar.currentShip->myBlueprint.blueprintName : std::string();
        me.ready = false;
    }
    else if (PvpArenaFighting() || (g_released && gui)) me.stage = ST_FIGHT;
    else if (gui) me.stage = ST_SHOP;
    me.name = g_myName;
    me.ready = g_ready;

    if (!g_released && gui && ship)
    {
        if (g_shopPending)
        {
            // Once the start beacon's text is gone (PvpArenaTick closes it) and the stock for this round is here.
            bool haveStock = g_stock[MyId()].have && g_stock[MyId()].round == g_set.round && (IsHost() || g_haveSettings) && (!OrgMode() || g_set.round == OrgRoundNo());
            if (pvp::NowMs() - g_runStartedAt > 700 && !gui->choiceBox.bOpen && haveStock) ShopBegin(gui, ship);
        }
        else if (g_shopOpen && OrgMode() && g_goHeard == g_shopRound)
        {
            // GO came while this run was still loading (the shop's time ran out): straight into the fight.
            g_goHeard = 0;
            Go(g_shopRound, "late");
        }
        else if (g_shopOpen)
        {
            // A reroll the host made for us: pay its fee here and show the new stock.
            const Stock &mine = g_stock[MyId()];
            if (OrgMode() && mine.have && mine.round == g_shopRound && mine.rerolls > g_rerollsSeen)
            {
                int fee = 0;
                for (int k = g_rerollsSeen; k < mine.rerolls; ++k) fee += RerollFee(k);
                ship->ModifyScrapCount(-fee, false);
                g_rerollsSeen = mine.rerolls;
                bool wasOpen = gui->storeScreens.bOpen;
                if (wasOpen) gui->storeScreens.Close();
                OpenStore(gui, ship, mine);
                if (!wasOpen && gui->storeScreens.bOpen) gui->storeScreens.Close();
                Say("Rerolled: a new shop (" + std::to_string(fee) + " scrap). Next reroll: " + std::to_string(RerollFee(g_rerollsSeen)) + " scrap.");
                Note("shop: rerolled (" + std::to_string(g_rerollsSeen) + "), paid " + std::to_string(fee) + ": " + mine.Text());
            }
            if (g_set.scrap != g_appliedScrap)
            {
                // The host changed the figure in the moment we entered: follow it.
                ship->ModifyScrapCount(g_set.scrap - g_appliedScrap, false);
                g_base.scrap += g_set.scrap - g_appliedScrap;
                me.base = g_base;
                g_appliedScrap = g_set.scrap;
            }
            Snapshot now = TakeSnapshot(ship, gui);
            if (!me.hasNow || now.Key() != me.now.Key())
            {
                if (g_readyPending) g_readyPendingAt = pvp::NowMs(); // (still changing: wait on)
                bool wasReady = g_ready;
                me.now = now; me.hasNow = true;
                me.audit = 0; me.auditWhy.clear();
                if (wasReady) { g_ready = false; me.ready = false; Say("Your ship changed: press READY again."); }
                Note("shop: ship now: " + now.Text());
            }
            // FTL pauses for a store window and leaves its PAUSED banner up when the window closes
            // (the arena lets nobody pause): nothing runs in the shop anyway, so no banner.
            if (!WindowsOpen(gui) && !gui->choiceBox.bOpen && (gui->bPaused || gui->bAutoPaused)) { gui->bPaused = false; gui->bAutoPaused = false; }
            if (g_ready && WindowsOpen(gui)) { g_ready = false; me.ready = false; Say("Ready taken back: a shop window was opened."); Note("shop: ready taken back (a window was opened)"); }
            if (g_readyPending && WindowsOpen(gui)) { g_readyPending = false; Note("shop: READY not sent (a window was opened)"); }
            if (g_readyPending && pvp::NowMs() - g_readyPendingAt >= 300) { g_readyPending = false; g_readySettled = true; SetReady(true); }
            // The shop's time is nearly up with a window open: close it now, so what was bought or upgraded in it is
            // on the ship (and in our record) before the host starts the round - not lost with the scrap it cost.
            if (OrgMode() && WindowsOpen(gui) && Org().State().round.msLeft > 0 && Org().State().round.msLeft <= 2000 && !Org().State().round.fighting)
            {
                CloseShopWindows(gui);
                Note("shop: time nearly up - shop windows closed so the purchases count");
            }
        }
    }
    if (IsHost())
    {
        // (only when something changed: the check walks the blueprints)
        static std::string lastKey;
        std::string key = std::to_string(g_set.round) + "|" + std::to_string(g_set.scrap) + "|" + std::to_string(me.round) + (me.hasBase ? me.base.Key() : std::string()) + "|" + (me.hasNow ? me.now.Key() : std::string());
        if (key != lastKey || me.audit == 0) { lastKey = key; Audit(MyId()); }
        if (OrgMode())
        {
            // The scrap accounts are the organiser's: a changed one means every verdict is looked at again.
            static std::string lastBudgets;
            std::string b;
            for (int id = 0; id < MAX_PLAYERS; ++id) b += std::to_string(BudgetOf(id)) + ",";
            if (b != lastBudgets) { lastBudgets = b; for (int id = 0; id < MAX_PLAYERS; ++id) if (g_players[id].present) Audit(id); }
        }
    }
    SendMine(false);
    if (IsHost())
    {
        // (an organised game: everything again every two seconds - a message that crossed a round's start is not missed for long)
        static uint64_t lastAll = 0;
        bool again = OrgMode() && pvp::NowMs() - lastAll > 2000;
        if (again) lastAll = pvp::NowMs();
        HostSendAll(again);
        HostCheckGo();
    }
}

namespace
{
    void DoReroll()
    {
        ShipManager *me = G_->GetShipManager(0);
        int fee = RerollFee(g_rerollsSeen);
        if (g_released || !g_shopOpen || UpgradeOnly(g_shopRound)) return;
        if (!me || me->currentScrap < fee) { Say("A reroll costs " + std::to_string(fee) + " scrap."); return; }
        if (g_ready) { g_ready = false; g_players[MyId()].ready = false; }
        g_readyPending = false;
        if (IsHost()) HostReroll(MyId(), g_shopRound);
        else { pvp::Writer w(MsgType::LobbyReroll); w.U32(g_shopRound); SendUp(w.Data()); }
        Note("shop: reroll asked for (" + std::to_string(fee) + " scrap)");
    }

    // REROLL inside the store window (Robert, 2026-12-04: "in the actual shop, not a separate window"):
    // to the left of the store's own exit button, the same height.
    void DrawStoreReroll()
    {
        CommandGui *gui = Gui();
        if (!OrgMode() || !g_shopOpen || !gui || !gui->storeScreens.bOpen || UpgradeOnly(g_shopRound) || gui->storeScreens.windows.empty()) return;
        if (gui->storeScreens.currentTab != 0) return; // (the BUY page only)
        // Left of the window's CLOSE button (TabbedWindow::doneButton), on the same line.
        const Globals::Rect &ex = gui->storeScreens.doneButton.hitbox;
        if (ex.w <= 0 || ex.h <= 0) return;
        int h = ex.h > 20 && ex.h < 60 ? ex.h : 32;
        DrawButton(g_btnReroll, ex.x - 206, ex.y, 196, h, "REROLL  (" + std::to_string(RerollFee(g_rerollsSeen)) + " scrap)", false);
    }
}

void PvpLobbyRender()
{
    if (!G_ || !App()) return;
    DrawPanel();
    DrawStoreReroll();
    DrawNameTags();
}

bool PvpLobbyMouseDown(int x, int y)
{
    if (!Active()) return false;
    if (g_editingName && !g_btnName.Hit(x, y)) { g_editingName = false; SetName(g_myName); }
    if (g_btnName.Hit(x, y)) { g_editingName = !g_editingName; if (!g_editingName) SetName(g_myName); return true; }
    if (g_btnMinus.Hit(x, y)) { ChangeScrap(-10); return true; }
    if (g_btnPlus.Hit(x, y)) { ChangeScrap(10); return true; }
    if (g_btnMinus10.Hit(x, y)) { ChangeScrap(-50); return true; }
    if (g_btnPlus10.Hit(x, y)) { ChangeScrap(50); return true; }
    if (g_btnReady.Hit(x, y)) { SetReady(!g_ready); return true; }
    if (g_btnInsClose.Hit(x, y)) { g_inspect = -1; return true; }
    if (g_btnInsPrev.Hit(x, y)) { NextInspect(-1); return true; }
    if (g_btnInsNext.Hit(x, y)) { NextInspect(1); return true; }
    if (g_btnInspect.Hit(x, y)) { if (g_inspect >= 0) g_inspect = -1; else NextInspect(1); return true; }
    if (g_inspect >= 0 && x >= 336 && x < 336 + 580 && y >= 96 && y < 96 + 520) return true; // (the window covers the store)
    if (g_btnReroll.Hit(x, y)) { DoReroll(); return true; }
    if (g_btnShop.Hit(x, y))
    {
        CommandGui *gui = Gui();
        if (gui && g_shopOpen && UpgradeOnly(g_shopRound)) { if (!gui->shipScreens.bOpen) { gui->shipScreens.SetTab(0); gui->shipScreens.Open(); } }
        else if (gui && g_shopOpen && !gui->storeScreens.bOpen) { if (gui->shipScreens.bOpen) gui->shipScreens.Close(); gui->storeScreens.Open(); }
        return true;
    }
    return false;
}

bool PvpLobbyKeyDown(int key, bool shift)
{
    if (!g_editingName) return false;
    if (key == 13 || key == 271 || key == 27) { g_editingName = false; SetName(g_myName); return true; }
    if (key == 8) { if (!g_myName.empty()) g_myName.pop_back(); return true; }
    if (key >= 32 && key < 127 && g_myName.size() < 16)
    {
        char c = (char)key;
        if (shift && c >= 'a' && c <= 'z') c = (char)(c - 32);
        g_myName += c;
    }
    return true; // while the name is being typed no key reaches the game
}

// ============================================================ test interface

namespace
{
    void WriteSnapshot(pvp::JOut &j, const Snapshot &s)
    {
        j.Obj();
        j.K("scrap").I(s.scrap).K("reactor").I(s.reactor).K("hull").I(s.hull).K("fuel").I(s.fuel).K("missiles").I(s.missiles).K("drone_parts").I(s.droneParts);
        j.K("systems").Obj();
        for (const auto &x : s.systems) j.K(ShipSystem::SystemIdToName(x.first)).I(x.second);
        j.EndObj();
        j.K("system_levels").Obj(); // by FTL's system number, as state.ships[].systems[].type
        for (const auto &x : s.systems) j.K(std::to_string(x.first)).I(x.second);
        j.EndObj();
        const std::pair<const char*, const std::vector<std::string>*> lists[4] = { { "weapons", &s.weapons }, { "drones", &s.drones }, { "cargo", &s.cargo }, { "crew", &s.crew } };
        for (const auto &l : lists) { j.K(l.first).Arr(); for (const std::string &v : *l.second) j.S(v); j.EndArr(); }
        j.K("augments").Obj();
        for (const auto &a : s.augments) j.K(a.first).I(a.second);
        j.EndObj();
        j.EndObj();
    }

    // The boxes of the store that is open on this copy, in the order of its pages.
    struct ShopBox { StoreBox *box; int page; std::string kind, name; };
    std::vector<ShopBox> ShopBoxes(CommandGui *gui, StoreComplete **out = nullptr)
    {
        std::vector<ShopBox> v;
        if (out) *out = nullptr;
        if (!gui || gui->storeScreens.windows.empty()) return v;
        Store *store = (Store*)gui->storeScreens.windows[0];
        if (!store || !STORE_EX(store)->isCustomStore || !STORE_EX(store)->customStore) return v;
        StoreComplete *sc = STORE_EX(store)->customStore;
        if (out) *out = sc;
        static const char *kinds[] = { "weapon", "drone", "augment", "crew", "system" };
        const std::vector<StorePage> &pages = sc->GetPages();
        for (size_t pg = 0; pg < pages.size(); ++pg)
            for (const StoreSection &sec : pages[pg].sections)
                for (const auto &group : sec.storeBoxes)
                    for (CustomStoreBox *cb : group)
                    {
                        if (!cb || !cb->orig) continue;
                        ShopBox b;
                        b.box = cb->orig; b.page = (int)pg; b.kind = kinds[(int)sec.category];
                        if (sec.category == CategoryType::CREW) b.name = ((CrewStoreBox*)cb->orig)->blueprint.name;
                        else if (cb->orig->pBlueprint) b.name = cb->orig->pBlueprint->name;
                        v.push_back(b);
                    }
        const std::vector<ItemStoreBox*> &res = sc->GetResourceBoxes();
        for (ItemStoreBox *const &ib : res)
            if (ib)
            {
                ShopBox b; b.box = ib; b.page = -1; b.kind = "resource";
                size_t k = (size_t)(&ib - &res[0]);
                b.name = k < g_resourceNames.size() ? g_resourceNames[k] : "item";
                v.push_back(b);
            }
        return v;
    }
}

void PvpLobbyTestState(pvp::JOut &j)
{
    j.Obj();
    j.K("on").B(g_set.lobbyOn).K("active").B(Active()).K("my_id").I(MyId()).K("round").I(g_set.round).K("scrap").I(g_set.scrap);
    j.K("stock_mode").S(g_set.stockMode == 1 ? "per_player" : "shared").K("seed").I(g_set.seed);
    j.K("shopping").B(!g_released).K("shop_open").B(g_shopOpen).K("shop_round").I(g_shopRound).K("upgrade_only").B(g_shopOpen && UpgradeOnly(g_shopRound)).K("ready").B(g_ready).K("go_round").I(g_goRound);
    j.K("note").S(g_note).K("status").S(PvpLobbyStatus()).K("editing_name").B(g_editingName);
    {
        // What this player's profile REALLY has unlocked (what gets saved), next to what the hangar shows.
        j.K("unlocks").Obj();
        j.K("view_all").B(ViewAllShips()).K("all_ships_setting").B(g_allShips).K("test_fresh_save").B(g_testFreshSave);
        std::string vanilla;
        int vanillaOn = 0;
        if (ScoreKeeper *sk = G_->GetScoreKeeper())
            for (const auto &ship : sk->unlocked) { for (bool u : ship) { vanilla += u ? '1' : '0'; vanillaOn += u ? 1 : 0; } vanilla += ' '; }
        std::vector<std::string> custom = CustomShipUnlocks::instance->customUnlockedShips;
        std::sort(custom.begin(), custom.end());
        uint32_t crc = 0xFFFFFFFFu;
        crc = pvp::Crc32Update(crc, vanilla.data(), vanilla.size());
        for (const std::string &c : custom) { crc = pvp::Crc32Update(crc, c.data(), c.size()); crc = pvp::Crc32Update(crc, "|", 1); }
        char hex[16];
        snprintf(hex, sizeof(hex), "%08X", crc ^ 0xFFFFFFFFu);
        j.K("real_vanilla").S(vanilla).K("real_vanilla_count").I(vanillaOn).K("real_custom_count").I((long long)custom.size()).K("real_hash").S(hex);
        // The hangar's answers right now, for a few ships (true for all of them while view_all is on).
        int shownVanilla = 0, shownCustom = 0, customTotal = 0;
        if (ScoreKeeper *sk = G_->GetScoreKeeper())
            for (int ship = 0; ship < 10; ++ship) for (int v = 0; v < 3; ++v) shownVanilla += sk->GetShipUnlocked(ship, v) ? 1 : 0;
        CustomShipSelect *sel = CustomShipSelect::GetInstance();
        for (int i = 0; sel && i < (int)sel->customShipOrder.size(); ++i)
            if (ShipButtonDefinition *def = sel->GetOrderedShipButtonDefinition(i))
                for (int v = 0; v < 3; ++v)
                    if (def->VariantExists(v)) { ++customTotal; shownCustom += CustomShipUnlocks::instance->GetCustomShipUnlocked(def->name, v) ? 1 : 0; }
        j.K("hangar_shows_vanilla").I(shownVanilla).K("hangar_shows_custom").I(shownCustom).K("custom_layouts_total").I(customTotal);
        j.EndObj();
    }
    // The name tags this copy draws in the fight: host-numbered ship, the name, where on the screen.
    j.K("name_tags").Arr();
    for (const NameTag &t : NameTags())
    {
        int hostShip = Net().IsHost() ? t.ship : 1 - t.ship; // (the FIGHT's host numbers the ships)
        j.Obj();
        j.K("ship").I(hostShip).K("name").S(t.name).K("x").I(t.x).K("y").I(t.y).K("side").S(t.ship ? "opponent (right)" : "own (left)");
        j.EndObj();
    }
    j.EndArr();
    j.K("players").Obj();
    for (int id = 0; id < MAX_PLAYERS; ++id)
    {
        const Player &p = g_players[id];
        if (!p.present) continue;
        j.K(std::to_string(id)).Obj();
        j.K("name").S(ShownName(id)).K("ship").S(p.ship).K("stage").S(StageName(p.stage)).K("ready").B(p.ready).K("round").I(p.round);
        j.K("audit").S(p.audit == 1 ? "ok" : (p.audit == 2 ? "refused" : "none")).K("audit_why").S(p.auditWhy).K("spent").I(p.spent).K("accounted").I(p.accounted);
        if (p.hasBase) { j.K("base"); WriteSnapshot(j, p.base); }
        if (p.hasNow) { j.K("now"); WriteSnapshot(j, p.now); }
        j.EndObj();
    }
    j.EndObj();
    // The stock this copy has for its own player (the host also has everyone's).
    const Stock &st = g_stock[MyId()];
    j.K("stock").Obj();
    j.K("have").B(st.have).K("round").I(st.round).K("rerolls").I(st.rerolls).K("rerolls_paid").I(g_rerollsSeen).K("next_reroll_fee").I(RerollFee(g_rerollsSeen)).K("inspecting").I(g_inspect);
    j.K("items").Arr();
    static const char *cats[] = { "weapon", "drone", "augment", "crew" };
    for (const StockItem &i : st.items) { j.Obj(); j.K("kind").S(cats[i.cat & 3]).K("name").S(i.bp).K("price").I(i.price); j.EndObj(); }
    j.EndArr();
    j.K("missiles").I(st.missiles).K("missile_price").I(st.missilePrice).K("drone_parts").I(st.droneParts).K("drone_part_price").I(st.dronePartPrice);
    j.EndObj();
    // What the store window on this copy really offers (FTL's boxes).
    CommandGui *gui = Gui();
    j.K("store").Obj();
    if (gui && g_shopOpen)
    {
        StoreComplete *sc = nullptr;
        std::vector<ShopBox> boxes = ShopBoxes(gui, &sc);
        j.K("window_open").B(gui->storeScreens.bOpen).K("ship_screen_open").B(gui->shipScreens.bOpen).K("custom").B(sc != nullptr);
        if (sc) j.K("pages").I((long long)sc->GetPages().size()).K("page").I(sc->GetCurrentPage());
        j.K("boxes").Arr();
        for (const ShopBox &b : boxes)
        {
            j.Obj();
            j.K("kind").S(b.kind).K("name").S(b.name).K("page").I(b.page).K("price").I(b.box->desc.cost).K("count").I(b.box->count).K("can_buy").B(b.box->button.bActive);
            j.EndObj();
        }
        j.EndArr();
    }
    j.EndObj();
    j.EndObj();
}

void PvpLobbyTestAct(const pvp::JVal &req, pvp::JOut &j, std::string &err)
{
    std::string op = req.StrOr("op", "");
    CommandGui *gui = Gui();
    ShipManager *me = gui ? G_->GetShipManager(0) : nullptr;
    j.K("op").S(op);
    if (op == "name")
    {
        // (the name field's own path: the typed text, then Enter)
        g_myName = req.StrOr("name", "");
        SetName(g_myName);
        j.K("name").S(ShownName(MyId()));
    }
    else if (op == "scrap")
    {
        if (!IsHost()) { err = "only the host sets the starting scrap"; return; }
        int before = g_set.scrap;
        ChangeScrap(req.IntOr("value", g_set.scrap) - g_set.scrap);
        j.K("scrap").I(g_set.scrap).K("was").I(before).K("note").S(g_note);
    }
    else if (op == "reroll")
    {
        // As the REROLL button.
        // As the REROLL button in the store window (opened first if it isn't).
        CommandGui *gui = Gui();
        if (!OrgMode() || !g_shopOpen || UpgradeOnly(g_shopRound) || !gui) err = "no REROLL now (an organised game's shop after its first fight)";
        else
        {
            if (!gui->storeScreens.bOpen) { if (gui->shipScreens.bOpen) gui->shipScreens.Close(); gui->storeScreens.Open(); }
            DoReroll();
        }
        j.K("fee").I(RerollFee(g_rerollsSeen)).K("note").S(g_note);
    }
    else if (op == "inspect")
    {
        // As OTHER SHIPS / NEXT: the window on the next other player's ship (player= picks one).
        int want = req.IntOr("player", -2);
        if (want >= 0) g_inspect = want; else if (want == -1) g_inspect = -1; else NextInspect(1);
        j.K("inspecting").I(g_inspect);
    }
    else if (op == "ready")
    {
        SetReady(req.BoolOr("on", true));
        j.K("ready").B(g_ready).K("note").S(g_note);
    }
    else if (op == "open_shop" || op == "close_shop")
    {
        if (!gui || !g_shopOpen) { err = "not in the shop"; return; }
        if (op == "open_shop") { if (gui->shipScreens.bOpen) gui->shipScreens.Close(); if (!gui->storeScreens.bOpen) gui->storeScreens.Open(); }
        else CloseShopWindows(gui);
        j.K("window_open").B(gui->storeScreens.bOpen);
    }
    else if (op == "page")
    {
        StoreComplete *sc = nullptr;
        ShopBoxes(gui, &sc);
        if (!sc) { err = "no store on this copy"; return; }
        int want = req.IntOr("page", 0);
        for (int guard = 0; guard < 40 && sc->GetCurrentPage() != want; ++guard) sc->NextPage();
        j.K("page").I(sc->GetCurrentPage()).K("pages").I((long long)sc->GetPages().size());
    }
    else if (op == "buy")
    {
        // The store box's own click: StoreBox::MouseClick with the mouse on its button
        // (FTLGame.exe 0x506540: button active and hovered -> Activate -> enough scrap -> Purchase).
        if (!gui || !g_shopOpen || !me) { err = "not in the shop"; return; }
        std::string name = req.StrOr("name", ""), kind = req.StrOr("kind", "");
        std::vector<ShopBox> boxes = ShopBoxes(gui);
        ShopBox *found = nullptr;
        for (ShopBox &b : boxes)
            if (b.name == name && (kind.empty() || b.kind == kind) && b.box->count > 0) { found = &b; break; }
        if (found && found->page >= 0)
        {
            // Turn to its page, as the player would with the arrows; the store's own loop then switches the page's buttons on.
            StoreComplete *sc = nullptr;
            ShopBoxes(gui, &sc);
            if (!gui->storeScreens.bOpen) { if (gui->shipScreens.bOpen) gui->shipScreens.Close(); gui->storeScreens.Open(); }
            for (int guard = 0; sc && guard < 40 && sc->GetCurrentPage() != found->page; ++guard) sc->NextPage();
            if (sc) sc->OnLoop();
        }
        if (found && !found->box->button.bActive) found = nullptr;
        if (!found)
        {
            err = "the store has no box '" + name + "' that can be bought (boxes:";
            for (const ShopBox &b : boxes) err += " " + b.kind + ":" + b.name + (b.box->button.bActive ? "" : "[off]");
            err += ")";
            return;
        }
        int scrapBefore = me->currentScrap, n = std::max(1, req.IntOr("count", 1)), done = 0;
        for (int k = 0; k < n && found->box->button.bActive; ++k)
        {
            bool hover = found->box->button.bHover;
            found->box->button.bHover = true;
            found->box->MouseClick(found->box->button.position.x + 2, found->box->button.position.y + 2);
            if (found->box->RequiresConfirm()) found->box->Confirm(true);
            found->box->button.bHover = hover;
            ++done;
        }
        ++g_testBuys;
        j.K("kind").S(found->kind).K("name").S(name).K("price").I(found->box->desc.cost).K("clicks").I(done).K("scrap_before").I(scrapBefore).K("scrap_after").I(me->currentScrap);
    }
    else if (op == "upgrade" || op == "reactor")
    {
        // FTL's upgrade screen: the box's own click, then the screen is closed (which takes the upgrades).
        if (!gui || !g_shopOpen || !me) { err = "not in the shop"; return; }
        if (gui->storeScreens.bOpen) gui->storeScreens.Close();
        if (!gui->shipScreens.bOpen) { gui->shipScreens.SetTab(0); gui->shipScreens.Open(); }
        int scrapBefore = me->currentScrap, n = std::max(1, req.IntOr("count", 1));
        if (op == "reactor")
        {
            ReactorButton &rb = gui->upgradeScreen.reactorButton;
            bool hover = rb.bHover;
            for (int k = 0; k < n; ++k) { rb.bHover = true; rb.OnClick(); }
            rb.bHover = hover;
        }
        else
        {
            std::string sysName = req.StrOr("system", "");
            int type = ShipSystem::NameToSystemId(sysName);
            // (Hyperspace keeps the boxes in its own paged sets: CustomUpgrades.cpp)
            UpgradeBox *box = nullptr;
            std::string seen;
            std::vector<UpgradeBox*> all = gui->upgradeScreen.vUpgradeBoxes;
            for (const auto &page : CustomUpgrades::GetInstance()->GetSystemBoxes().GetBoxes()) all.insert(all.end(), page.begin(), page.end());
            for (const auto &page : CustomUpgrades::GetInstance()->GetSubSystemBoxes().GetBoxes()) all.insert(all.end(), page.begin(), page.end());
            for (UpgradeBox *b : all)
            {
                if (!b || !b->system) continue;
                seen += " " + ShipSystem::SystemIdToName(b->system->iSystemType);
                if (b->system->iSystemType == type) box = b;
            }
            if (!box) { gui->shipScreens.Close(); err = "the upgrade screen has no box for '" + sysName + "' (boxes:" + seen + ")"; return; }
            int levelBefore = box->system->healthState.second;
            for (int k = 0; k < n; ++k)
            {
                if (!box->currentButton) break;
                bool hover = box->currentButton->bHover;
                box->currentButton->bHover = true;
                box->MouseClick(box->currentButton->position.x + 2, box->currentButton->position.y + 2);
                if (box->currentButton) box->currentButton->bHover = hover;
            }
            ShipSystem *upSys = box->system;
            gui->shipScreens.Close();
            j.K("system").S(sysName).K("level_before").I(levelBefore).K("level_after").I(upSys->healthState.second);
        }
        if (gui->shipScreens.bOpen) gui->shipScreens.Close();
        j.K("scrap_before").I(scrapBefore).K("scrap_after").I(me->currentScrap);
    }
    else if (op == "ships_view")
    {
        // all=true|false: the all_ships setting for this copy, until it closes. fresh=true: with all=false the
        // hangar is shown a save with nothing unlocked (only what the hangar is TOLD; the profile is not touched).
        if (req.Has("all")) g_allShips = req.BoolOr("all", true);
        if (req.Has("fresh")) g_testFreshSave = req.BoolOr("fresh", false);
        j.K("all").B(g_allShips).K("fresh").B(g_testFreshSave).K("view").I(HangarView());
    }
    else err = "lobby: unknown op '" + op + "' (name, scrap, ready, open_shop, close_shop, page, buy, upgrade, reactor, ships_view)";
}
