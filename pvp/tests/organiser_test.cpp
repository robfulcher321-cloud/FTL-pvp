// The organiser (PvpOrganiser.cpp) without the game: four copies in one
// process over localhost - lobby, colours, settings, kick, the draft, the
// balanced scrap, pairings, fight links made the way the organiser says,
// results. Also the ship value formula and the game list.
// Build: see pvp/tests/run.sh
#include "features/pvp/PvpOrganiser.h"
#include "features/pvp/PvpSession.h"
#include "features/pvp/PvpShipValue.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <set>
#include <thread>

using namespace pvp;

static int failures = 0;
#define CHECK(cond, msg) do { if (!(cond)) { std::printf("  FAIL: %s\n", msg); ++failures; } else std::printf("  ok: %s\n", msg); } while (0)

static const uint16_t PORT = 27316;

static bool Run(std::vector<Organiser *> orgs, int ms, const std::function<bool()> &done, std::vector<Session *> sessions = {}, GameList *list = nullptr)
{
    for (int t = 0; t < ms; t += 3)
    {
        for (Organiser *o : orgs) o->Tick();
        for (Session *s : sessions) s->Tick();
        if (list) list->Poll();
        if (done()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
    return false;
}

static Organiser::Identity Who(const char *name, uint8_t colour, const HelloInfo &h)
{
    Organiser::Identity id;
    id.hello = h;
    id.name = name;
    id.wantColour = colour;
    return id;
}

static void TestColours()
{
    std::printf("colours\n");
    bool apart = true, notRed = true;
    for (int i = 0; i < ORG_MAX_PLAYERS; ++i)
    {
        auto dist = [](const OrgColour &a, const OrgColour &b) { int dr = a.r - b.r, dg = a.g - b.g, db = a.b - b.b; return dr * dr + dg * dg + db * db; };
        for (int k = i + 1; k < ORG_MAX_PLAYERS; ++k) if (dist(ORG_PALETTE[i], ORG_PALETTE[k]) < 90 * 90) apart = false;
        if (dist(ORG_PALETTE[i], ORG_AI_RED) < 100 * 100) notRed = false;
    }
    CHECK(apart, "the eight colours are apart from each other (RGB distance >= 90)");
    CHECK(notRed, "none of them is near the AI's red (RGB distance >= 100)");
    CHECK(OrgAssignColour(0, 3) == 3, "a free colour that was asked for is given");
    CHECK(OrgAssignColour(1u << 3, 3) == 0, "a taken colour: the first free one instead");
    CHECK(OrgAssignColour(0x0F, 2) == 4, "four taken: the fifth");
    uint8_t mask = 0;
    std::set<int> got;
    for (int i = 0; i < 8; ++i) { uint8_t c = OrgAssignColour(mask, 0); mask |= (uint8_t)(1u << c); got.insert(c); }
    CHECK(got.size() == 8, "eight players asking for the same colour get eight different ones");
}

static void TestDraftMaths()
{
    std::printf("draft, scrap, pairings\n");
    std::vector<std::vector<int>> d = OrgDraftDeal(340, 8, 3, 12345);
    std::set<int> all;
    bool three = d.size() == 8;
    for (const auto &v : d) { if (v.size() != 3) three = false; for (int i : v) all.insert(i); }
    CHECK(three && all.size() == 24, "340 ships, 8 players: three each, no ship offered twice");
    CHECK(OrgDraftDeal(340, 8, 3, 12345) == d && OrgDraftDeal(340, 8, 3, 12346) != d, "the same seed deals the same, another seed deals differently");
    d = OrgDraftDeal(5, 4, 3, 7);
    bool own = d.size() == 4;
    for (const auto &v : d) { std::set<int> s(v.begin(), v.end()); if (v.size() != 3 || s.size() != 3) own = false; }
    CHECK(own, "5 ships, 4 players: still three different ships per player");
    d = OrgDraftDeal(2, 2, 3, 7);
    CHECK(d[0].size() == 2 && d[1].size() == 2, "2 ships: two each (never the same ship twice in an offer)");

    CHECK(OrgDraftScrap(150, 1170, 1170, 30) == 150, "a ship worth the reference: the host's figure");
    CHECK(OrgDraftScrap(150, 1270, 1170, 30) == 100, "100 over the reference: 50 less (1 scrap per 2 points)");
    CHECK(OrgDraftScrap(150, 1070, 1170, 30) == 200, "100 under: 50 more");
    CHECK(OrgDraftScrap(150, 1271, 1170, 30) == 100 && OrgDraftScrap(150, 1069, 1170, 30) == 200, "half points round towards the reference");
    CHECK(OrgDraftScrap(150, 7485, 1170, 30) == 37 && OrgDraftScrap(150, 1400, 1170, 30) == 37 && OrgDraftScrap(150, 1390, 1170, 30) == 40, "far over: the difference is limited to 3/4 of the host's figure (113)");
    CHECK(OrgDraftScrap(150, 700, 1170, 30) == 263, "far under: at most 3/4 more");
    CHECK(OrgDraftScrap(40, 1400, 1170, 30) == 30, "the floor still holds");
    {
        std::vector<OrgOffer> pool;
        for (int v : { 900, 7485, 1000, 1200, 1100 }) { OrgOffer o; o.value = v; pool.push_back(o); }
        CHECK(OrgDraftReference(pool) == 1100, "the reference is the median of the whole pool (an extreme ship does not move it)");
        OrgOffer o; o.value = 1150; pool.push_back(o);
        CHECK(OrgDraftReference(pool) == 1125 && OrgDraftReference({}) == 0, "an even pool: between the two middle values; an empty pool: 0");
    }

    uint8_t met[ORG_MAX_PLAYERS][ORG_MAX_PLAYERS] = {};
    std::vector<OrgPairing> p = OrgMakePairings({ 0, 1, 2, 3 }, met, 99);
    std::set<int> seen;
    bool hostsOk = true;
    for (const OrgPairing &x : p) { seen.insert(x.a); seen.insert(x.b); if (x.host != x.a || x.a > x.b) hostsOk = false; }
    CHECK(p.size() == 2 && seen.size() == 4, "four players: two pairs, everybody once");
    CHECK(hostsOk, "the lower id of a pair hosts its fight (so the organiser, id 0, hosts its own)");
    p = OrgMakePairings({ 0, 1, 2 }, met, 99);
    CHECK(p.size() == 2 && p[1].b == ORG_NOBODY, "three players: one pair and one player without an opponent");
    p = OrgMakePairings({ 0, 1, 2, 3, 4, 5, 6, 7 }, met, 5);
    CHECK(p.size() == 4, "eight players: four pairs");
    // Having met, the same two are not paired again while others are open.
    std::set<std::pair<int, int>> had;
    bool fresh = true;
    for (int round = 0; round < 3; ++round)
    {
        p = OrgMakePairings({ 0, 1, 2, 3 }, met, 1000 + round);
        for (const OrgPairing &x : p)
        {
            if (!had.insert(std::make_pair((int)x.a, (int)x.b)).second) fresh = false;
            ++met[x.a][x.b]; ++met[x.b][x.a];
        }
    }
    CHECK(fresh && had.size() == 6, "four players, three rounds: every player meets every other once");
}

static void TestShipValue()
{
    std::printf("ship value\n");
    // The Kestrel A at vanilla prices: Burst Laser II 80 + Artemis 38; shields 2 (sold at 2), engines 2
    // (sold at 1, level 2 costs 10), weapons 3 (sold at 1: 40 + 25), medbay / oxygen / pilot / sensors / doors 1;
    // 8 reactor bars (5 x 30 + 3 x 20), 3 humans at 45, hull 30, 8 missiles, 16 fuel.
    ShipValueInput in;
    in.weaponCosts = { 80, 38 };
    in.crewCosts = { 45, 45, 45 };
    auto sys = [](const char *n, int buy, int sold, int level, std::vector<int> up) { ShipValueSystem s; s.name = n; s.buyCost = buy; s.soldAtLevel = sold; s.level = level; s.upgradeCosts = up; return s; };
    in.systems = { sys("shields", 125, 2, 2, { 100, 20, 30 }), sys("engines", 0, 1, 2, { 10, 15, 30 }), sys("weapons", 0, 1, 3, { 40, 25, 35 }), sys("medbay", 50, 1, 1, { 35, 45 }),
                   sys("oxygen", 0, 1, 1, { 25, 50 }), sys("pilot", 0, 1, 1, { 20, 50 }), sys("sensors", 40, 1, 1, { 25, 40 }), sys("doors", 60, 1, 1, { 35, 50 }), sys("cloaking", 150, 1, 0, { 30, 50 }) };
    in.reactorBarCosts = { 30, 30, 30, 30, 30, 20, 20, 20 };
    in.hull = 30; in.missiles = 8; in.fuel = 16;
    ShipValue v = ComputeShipValue(in);
    CHECK(v.weapons == 118 && v.crew == 135, "weapons and crew at their blueprint cost");
    CHECK(v.systems == 125 + 10 + 65 + 50 + 40 + 60, "systems: buy price + the levels above the level they are sold at; a system it has not (level 0) counts nothing");
    CHECK(v.reactor == 210, "reactor: every bar at its price");
    CHECK(v.hull == 0 && v.consumables == 8 * 6 + 16 * 3, "hull 30 is the baseline; missiles and fuel at the item price");
    CHECK(v.Total() == 118 + 135 + 350 + 210 + 96, "the total is the sum of the parts");
    in.hull = 40;
    CHECK(ComputeShipValue(in).hull == 10 * SHIP_VALUE_HULL_POINT, "ten hull above the baseline counts");
    in.hull = 20;
    CHECK(ComputeShipValue(in).hull == -10 * SHIP_VALUE_HULL_POINT, "ten below takes off");
    // What a store never sells carries a marker price (999, 9999, 2147483647): counted as one very expensive item.
    ShipValueInput m;
    m.crewCosts = { 45, 999, 2147483647 };
    m.systems = { sys("cloaking", 170, 1, 3, { 30, 9999 }) };
    ShipValue mv = ComputeShipValue(m);
    CHECK(mv.crew == 45 + 2 * SHIP_VALUE_PRICE_CAP && mv.systems == 170 + 30 + SHIP_VALUE_PRICE_CAP && mv.capped == 3, "marker prices are capped (and counted)");
    // Augments for a run, not a fight, count 0; combat ones count; a few weak starts get a little off.
    CHECK(!ShipValueAugmentCounts("SCRAP_COLLECTOR") && !ShipValueAugmentCounts("CRATE_SCRAP_HUGE") && !ShipValueAugmentCounts("ADV_SCANNERS"), "run augments do not count");
    CHECK(ShipValueAugmentCounts("LOCKED_ENERGY_SHIELD") && ShipValueAugmentCounts("EX_AUTO_COOLDOWN") && ShipValueAugmentCounts(""), "fight augments count");
    CHECK(ShipValueCorrection("ELITE_SHIP_REBEL_2") == -150 && ShipValueCorrection("PLAYER_SHIP_CULTIVATOR_3") == -100 && ShipValueCorrection("PLAYER_SHIP_KESTREL") == 0, "the correction table");
    ShipValue cv; cv.weapons = 120; cv.correction = -150;
    CHECK(cv.Total() == 0, "a correction never makes a value negative");
    cv.weapons = 500;
    CHECK(cv.Total() == 350, "the correction is part of the total");
}

static HelloInfo MakeHello(uint64_t data = 0xABCDEF)
{
    HelloInfo h;
    h.hyperspaceVersion = "1.23.2 test";
    h.dataKind = 2; h.dataHash = data; h.dataFiles = 10; h.otherHash = 1;
    return h;
}

static void TestStateRoundTrip()
{
    std::printf("state on the wire\n");
    OrgState s;
    s.gameId = 77; s.gameName = "Rob's game"; s.phase = OrgPhase::Playing; s.draftNo = 2;
    s.set.slots = 6; s.set.rounds = 12; s.set.scrap = 200; s.set.scrapFloor = 40; s.set.shopSeconds = 50; s.set.rerollCost = 20; s.set.metaHp = 80; s.set.draftReference = 1170;
    s.round.number = 3; s.round.kind = OrgRoundKind::Tournament; s.round.msLeft = 41000;
    OrgPairing p; p.a = 0; p.b = 5; p.host = 0; p.hostAddr = "10.1.2.3"; p.hostPort = 27015; p.winner = 5; p.done = true;
    s.round.pairings.push_back(p);
    OrgPlayer &pl = s.players[5];
    pl.present = pl.connected = pl.ready = true; pl.name = "Five"; pl.colour = 6; pl.pick = 1; pl.ship = "PLAYER_SHIP_HARD"; pl.shipValue = 812; pl.scrap = 133;
    OrgOffer o; o.ship = "PLAYER_SHIP_HARD"; o.name = "The Kestrel"; o.value = 812; pl.offers.push_back(o);
    pl.metaHp = 55; pl.wins = 3; pl.losses = 1; pl.winStreak = 2; pl.lossStreak = 0; pl.shopSeed = 4242; pl.rerolls = 2; pl.loadout = { 1, 2, 3, 0, 255 }; pl.eliminated = true;
    s.met[0][5] = s.met[5][0] = 2;
    Writer w((MsgType)OrgMsg::State);
    OrgWriteState(w, s);
    Reader r(w.Data());
    r.U8();
    OrgState t;
    CHECK(OrgReadState(r, t) && r.Left() == 0, "a state is read back whole");
    const OrgPlayer &q = t.players[5];
    CHECK(t.gameId == 77 && t.gameName == "Rob's game" && t.phase == OrgPhase::Playing && t.set.slots == 6 && t.set.rounds == 12 && t.set.scrap == 200 && t.set.scrapFloor == 40 && t.set.draftReference == 1170, "game and settings");
    CHECK(t.round.number == 3 && t.round.kind == OrgRoundKind::Tournament && t.round.msLeft == 41000 && t.round.pairings.size() == 1 && t.round.pairings[0].hostAddr == "10.1.2.3" && t.round.pairings[0].winner == 5 && t.round.pairings[0].done,
          "round: number, kind, countdown, pairings with fight host and result");
    CHECK(q.present && q.name == "Five" && q.colour == 6 && q.pick == 1 && q.ship == "PLAYER_SHIP_HARD" && q.shipValue == 812 && q.scrap == 133 && q.offers.size() == 1 && q.offers[0].name == "The Kestrel", "player: name, colour, draft, scrap");
    CHECK(q.metaHp == 55 && q.wins == 3 && q.winStreak == 2 && q.shopSeed == 4242 && q.rerolls == 2 && q.eliminated && q.loadout.size() == 5 && q.loadout[4] == 255 && t.met[5][0] == 2 && t.set.shopSeconds == 50 && t.set.rerollCost == 20 && t.set.metaHp == 80,
          "what the later stages need travels too: meta HP, streaks, elimination, shop seed, rerolls, loadout, shop time, who met whom");
    CHECK(!t.players[1].present && t.OpponentOf(5) == 0 && t.OpponentOf(2) == -1, "absent players stay absent; a pairing gives the opponent");
}

static std::vector<OrgOffer> Pool(int n)
{
    std::vector<OrgOffer> pool;
    for (int i = 0; i < n; ++i) { OrgOffer o; o.ship = "SHIP_" + std::to_string(i); o.name = "Ship " + std::to_string(i); o.value = 400 + i * 10; pool.push_back(o); }
    return pool;
}

static void TestGame()
{
    std::printf("a game of four\n");
    std::vector<std::string> lines;
    Organiser host, b, c, d, e;
    host.log = [&lines](const std::string &s) { lines.push_back(s); };
    HelloInfo hello = MakeHello();
    OrgSettings set;
    set.slots = 4;
    CHECK(host.Host(PORT, Who("Rob", 0, hello), set, ""), "host: a game with four slots");
    CHECK(host.InGame() && host.MyId() == 0 && host.State().gameName == "Rob's game" && host.State().players[0].colour == 0, "the host is player 0, the game is named after it");

    // The list of games (asked on localhost here).
    LanGameList list(PORT);
    CHECK(list.Start(), "the game list starts");
    bool found = Run({ &host }, 3000, [&list]() { return !list.Games().empty(); }, {}, &list);
    CHECK(found && list.Games()[0].name == "Rob's game" && list.Games()[0].port == PORT && list.Games()[0].players == 1 && list.Games()[0].slots == 4 && list.Games()[0].gameId == host.State().gameId,
          "the game shows in the list: name, port, 1 of 4 players");
    std::string addr = found ? list.Games()[0].address : "127.0.0.1";

    CHECK(b.Join(addr, PORT, Who("Ann", 0, hello)), "player 2 joins from the list entry");
    CHECK(c.Join("127.0.0.1", PORT, Who("Rob", 5, hello)), "player 3 joins by address (same name as the host)");
    CHECK(d.Join("127.0.0.1", PORT, Who("Dee", 5, hello)), "player 4 joins");
    std::vector<Organiser *> all = { &host, &b, &c, &d };
    bool in = Run(all, 3000, [&]() { return b.InGame() && c.InGame() && d.InGame() && b.State().Count() == 4 && c.State().Count() == 4 && d.State().Count() == 4; });
    CHECK(in, "all three are in and see four players");
    const OrgState &hs = host.State();
    std::set<int> colours;
    for (const OrgPlayer &p : hs.players) if (p.present) colours.insert(p.colour);
    CHECK(colours.size() == 4, "four players, four different colours");
    CHECK(hs.players[b.MyId()].colour != 0 && hs.players[c.MyId()].colour == 5 && hs.players[d.MyId()].colour != 5, "a colour that was asked for and is free is given; a taken one is replaced");
    CHECK(hs.players[c.MyId()].name == "Rob 2", "a name somebody has gets a number");
    Run(all, 3000, [&]() { return !list.Games().empty() && list.Games()[0].players == 4; }, {}, &list);
    CHECK(!list.Games().empty() && list.Games()[0].players == 4, "the list shows 4 of 4");

    // A fifth player: full. One with other game data: refused with the reason.
    e.Join("127.0.0.1", PORT, Who("Eve", 1, hello));
    Run({ &host, &e }, 3000, [&]() { return !e.Problem().empty(); });
    CHECK(e.GetRole() == Organiser::Role::None && e.Problem() == "the game is full", "a fifth player is told the game is full");
    OrgSettings six = host.State().set;
    six.slots = 6;
    CHECK(host.SetSettings(six), "the host opens two more slots");
    e.Join("127.0.0.1", PORT, Who("Eve", 1, MakeHello(0x999)));
    Run({ &host, &e }, 3000, [&]() { return !e.Problem().empty(); });
    CHECK(e.Problem().find("installed mods differ") != std::string::npos, "a player with other mods is refused with that reason");
    e.Join("127.0.0.1", PORT, Who("Eve", 1, hello));
    Run({ &host, &b, &c, &d, &e }, 3000, [&]() { return e.InGame() && host.State().Count() == 5; });
    CHECK(e.InGame() && e.MyId() == 4, "with a free slot it gets in (player 4)");

    // Name, colour, ready.
    d.SetColour(hs.players[b.MyId()].colour);
    d.SetName("Deedee");
    b.SetColour(7);
    Run({ &host, &b, &c, &d, &e }, 1500, [&]() { return hs.players[d.MyId()].name == "Deedee" && hs.players[b.MyId()].colour == 7 && b.Me().colour == 7; });
    colours.clear();
    for (const OrgPlayer &p : hs.players) if (p.present) colours.insert(p.colour);
    CHECK(hs.players[d.MyId()].name == "Deedee" && hs.players[b.MyId()].colour == 7 && colours.size() == 5, "a name and a colour can be changed; colours stay unique (asking for a taken one changes nothing)");
    std::string why;
    CHECK(!host.CanStart(&why) && why.find("waiting for") == 0, "no start while somebody is not ready");
    b.SetReady(true); c.SetReady(true); d.SetReady(true); e.SetReady(true);
    Run({ &host, &b, &c, &d, &e }, 1500, [&]() { return host.CanStart(); });
    CHECK(host.CanStart(), "everybody ready: the host can start");
    OrgSettings more = host.State().set;
    more.scrap = 200; more.rounds = 6;
    host.SetSettings(more);
    Run({ &host, &b, &c, &d, &e }, 1500, [&]() { return b.State().set.scrap == 200 && !b.Me().ready; });
    CHECK(b.State().set.scrap == 200 && b.State().set.rounds == 6 && !b.Me().ready && !host.CanStart(), "a changed setting reaches everybody and takes their READY back");
    CHECK(!b.SetSettings(more) && !b.Kick(2, "") && !b.Start(Pool(20), 1), "a player who is not the host cannot change settings, kick or start");

    // Kick.
    CHECK(host.Kick(e.MyId(), ""), "the host kicks player 4");
    Run({ &host, &b, &c, &d, &e }, 1500, [&]() { return !e.Problem().empty() && b.State().Count() == 4; });
    CHECK(e.GetRole() == Organiser::Role::None && e.Problem().find("removed you") != std::string::npos && b.State().Count() == 4, "it is out, with the reason, and the others see four players");

    // Start: the draft.
    b.SetReady(true); c.SetReady(true); d.SetReady(true);
    Run(all, 1500, [&]() { return host.CanStart(); });
    std::vector<OrgOffer> pool = Pool(20);
    CHECK(host.Start(pool, 4242), "the host starts the game");
    Run(all, 1500, [&]() { return d.State().phase == OrgPhase::Draft && d.Me().offers.size() == 3 && b.Me().offers.size() == 3 && c.Me().offers.size() == 3; });
    std::set<std::string> offered;
    for (const OrgPlayer &p : d.State().players) if (p.present) for (const OrgOffer &o : p.offers) offered.insert(o.ship);
    CHECK(d.State().phase == OrgPhase::Draft && offered.size() == 12, "everybody is offered three ships, twelve different ones, and everybody sees all offers");
    Organiser late;
    late.Join("127.0.0.1", PORT, Who("Late", 1, hello));
    Run({ &host, &late }, 3000, [&]() { return !late.Problem().empty(); });
    CHECK(late.Problem() == "the game has already started", "nobody new gets in once the game has started");
    CHECK(!b.PickShip(7), "a pick outside the offer is not taken");
    // Everybody takes a different place of their offer.
    host.PickShip(0); b.PickShip(1); c.PickShip(2);
    Run(all, 1500, [&]() { return d.State().players[c.MyId()].pick == 2; });
    CHECK(d.State().phase == OrgPhase::Draft && d.State().players[0].pick == 0 && d.State().players[b.MyId()].pick == 1, "picks are seen by everybody; the draft waits for the last player");
    int32_t ref = OrgDraftReference(pool);
    CHECK(d.State().set.draftReference == ref && ref == 495, "the pool's median value (495) is in the settings on every copy");
    auto expect = [&](const OrgPlayer &p) { return OrgDraftScrap(200, p.offers[p.pick].value, ref, 30); };
    d.PickShip(1);
    Run(all, 2000, [&]() { return d.State().phase == OrgPhase::Playing && b.State().phase == OrgPhase::Playing && c.State().phase == OrgPhase::Playing; });
    CHECK(d.State().phase == OrgPhase::Playing && d.State().round.number == 1, "the last pick starts round 1");
    {
        const OrgRound &r1 = d.State().round;
        bool solo = r1.pairings.size() == 4;
        for (const OrgPairing &p : r1.pairings) if (p.b != ORG_NOBODY) solo = false;
        CHECK(r1.kind == OrgRoundKind::AI && solo && r1.aiLevel == 0 && !r1.fighting && r1.msLeft > 40000, "round 1: everybody against an AI of its own, the weakest level, the shop's countdown running");
    }
    bool scrapOk = true, different = false;
    for (int i = 0; i < 4; ++i)
    {
        const OrgPlayer &p = d.State().players[i];
        if (p.scrap != expect(p) || p.ship != p.offers[p.pick].ship || p.shipValue != p.offers[p.pick].value) scrapOk = false;
        if (p.scrap != 200) different = true;
    }
    CHECK(scrapOk && different, "everybody's starting scrap = 200 - (their ship's value - the pool's median), on every copy: it depends on the ship alone");

    // Round 1's AI fights: GO, then everybody reports (two win, two lose; one has used missiles).
    host.FightsStarted({ { 0, 150 }, { b.MyId(), 90 }, { c.MyId(), 60 }, { d.MyId(), 200 } });
    Run(all, 1500, [&]() { return d.State().round.fighting; });
    CHECK(d.State().round.fighting && d.State().players[b.MyId()].scrap == 90 && d.State().round.msLeft > 200000, "GO: the fights are on, each player's scrap is what it kept, the fight limit counts down");
    host.ReportResult(1, 0, 8, 2);
    b.ReportResult(1, b.MyId(), 3, 0);
    c.ReportResult(1, ORG_AI, 0, 0, 1000); // (the AI was untouched: a stomp)
    Run(all, 1500, [&]() { return host.State().round.pairings[2].done; });
    CHECK(host.State().phase == OrgPhase::Playing && host.State().round.number == 1 && host.State().players[b.MyId()].missiles == 3, "three of four AI fights reported: the round waits; the missiles left are kept");
    d.ReportResult(1, ORG_AI, 4, 4);
    Run(all, 2000, [&]() { return d.State().round.number == 2; });
    {
        const OrgState &s2 = d.State();
        const OrgPlayer &w = s2.players[0], &l = s2.players[c.MyId()];
        CHECK(s2.round.number == 2 && s2.round.kind == OrgRoundKind::PvP && s2.phase == OrgPhase::Playing && !s2.round.fighting,
              "every AI fight reported: round 2 (players against each other) begins with its shop");
        CHECK(w.metaHp == 100 && w.wins == 1 && w.scrap == 150 + 60 + 10 && l.metaHp == 100 - 14 && l.losses == 1 && l.scrap == 60 + 40 + 6 && l.lastDamage == 14 && l.lastIncome == 46,
              "a win: no damage, base + win scrap + interest (150 kept: +10, the most); a loss to the AI by a stomp: 1.4 x the round's 10 meta HP, base scrap + interest (60 kept: +6)");
        CHECK(w.incBase == 40 && w.incWin == 20 && w.incStreak == 0 && w.incPrize == 0 && w.incInterest == 10 && w.incRound == 1 &&
              l.incBase == 40 && l.incWin == 0 && l.incInterest == 6 && l.incRound == 1, "the income reaches everybody by reason, with its round");
    }
    // The pairings and the fight links the organiser asks for.
    const OrgRound &rd = d.State().round;
    std::set<int> paired;
    for (const OrgPairing &p : rd.pairings) { paired.insert(p.a); paired.insert(p.b); }
    CHECK(rd.pairings.size() == 2 && paired.size() == 4 && rd.pairings[0].host == rd.pairings[0].a, "two pairs of the four, each with a fight host");
    // Each pair makes its link: the fight host listens (two of them on one PC: the second takes the next port), tells the organiser, the guest is told where.
    std::ofstream("org_data.bin") << "same data for everybody";
    Organiser *org[4] = { &host, &b, &c, &d };
    Session sess[4];
    std::vector<Session *> sp;
    for (int i = 0; i < 4; ++i)
    {
        Config cfg;
        cfg.mode = Config::Mode::Lobby;
        cfg.port = 27320;
        cfg.lobbyPort = PORT;
        cfg.dataFile = "org_data.bin";
        cfg.logFile = "org_test_log.txt";
        sess[i].Start(cfg, "1.23.2 test");
        sp.push_back(&sess[i]);
    }
    Run(all, 3000, [&]() { for (Session &s : sess) if (!s.Hashed()) return false; return true; }, sp);
    CHECK(sess[0].GetPhase() == Session::Phase::Idle && sess[3].GetPhase() == Session::Phase::Idle, "mode=lobby: a session reads the game data and then waits (no link)");
    bool started[4] = {};
    auto drive = [&]() {
        for (int i = 0; i < 4; ++i)
        {
            Organiser &o = *org[i];
            const OrgPairing *p = o.State().PairingOf(o.MyId());
            if (!p || p->b == ORG_NOBODY) continue;
            int opp = o.State().OpponentOf(o.MyId());
            if (p->host == o.MyId())
            {
                if (!started[i]) { started[i] = true; sess[i].StartLink(true, "", 27320, 8, o.State().gameId, o.MyId(), opp); }
                if (sess[i].ListenPort() && p->hostPort != sess[i].ListenPort()) o.ReportListening(o.State().round.number, sess[i].ListenPort());
            }
            else if (!started[i] && p->hostPort)
            {
                started[i] = true;
                sess[i].StartLink(false, o.FightAddress(*p), p->hostPort, 1, o.State().gameId, o.MyId(), opp);
            }
        }
        for (Session &s : sess) if (!s.IsReady()) return false;
        return true;
    };
    bool linked = Run(all, 8000, drive, sp);
    CHECK(linked, "both pairs have their fight link up (two fight hosts on one PC, two ports)");
    bool roles = true, ports = true;
    std::set<int> listenPorts;
    for (int i = 0; i < 4; ++i)
    {
        const OrgPairing *p = org[i]->State().PairingOf(org[i]->MyId());
        if (!p) { roles = false; continue; }
        if (sess[i].IsHost() != (p->host == org[i]->MyId())) roles = false;
        if (sess[i].IsHost()) listenPorts.insert(sess[i].ListenPort());
        if (p->hostPort == 0) ports = false;
    }
    CHECK(roles, "in each pair the player the organiser named hosts the fight");
    CHECK(ports && listenPorts.size() == 2 && !listenPorts.count(PORT), "the two fights listen on two different ports, neither the organiser's");
    // A link only joins the pair it is for.
    {
        Session stray;
        Config cfg;
        cfg.mode = Config::Mode::Lobby; cfg.port = 27320; cfg.lobbyPort = PORT; cfg.dataFile = "org_data.bin"; cfg.logFile = "org_test_log.txt";
        stray.Start(cfg, "1.23.2 test");
        Run({}, 2000, [&]() { return stray.Hashed(); }, { &stray });
        // (the fight hosts are busy with their opponents; a third copy that calls the organiser's own game with a wrong id is what the handshake stops)
        HelloInfo mineH = sess[0].Mine(), other = sess[0].Mine();
        other.orgGame = mineH.orgGame + 2;
        CHECK(CheckCompatible(mineH, other) == "the other player is in a different game", "a fight link's handshake refuses a player of another game");
        other.orgGame = 0;
        CHECK(!CheckCompatible(mineH, other).empty(), "... and a copy that is in no game");
        stray.Stop("test");
    }

    // Results.
    const OrgPairing p0 = host.State().round.pairings[0], p1 = host.State().round.pairings[1];
    OrgState before = host.State();
    host.FightsStarted({});
    org[p0.a]->ReportResult(2, p0.a);
    org[p0.b]->ReportResult(2, p0.a); // (both fighters report; the same winner)
    Run(all, 1500, [&]() { return d.State().round.pairings[0].done; }, sp);
    CHECK(d.State().round.pairings[0].done && d.State().round.pairings[0].winner == p0.a && d.State().phase == OrgPhase::Playing && d.State().round.number == 2, "a fight's result reaches everybody; the round waits for the other fight");
    org[p1.b]->ReportResult(2, ORG_BOTH, 6, 2, 500, 9, 4); // (both ships went down together: both lose; the opponent's leftovers too)
    Run(all, 1500, [&]() { return d.State().round.number == 3; }, sp);
    {
        int rep = p1.b, opp = p1.a;
        CHECK(host.State().players[rep].missiles == 6 && host.State().players[rep].droneParts == 2 &&
              host.State().players[opp].missiles == 9 && host.State().players[opp].droneParts == 4,
              "a fight's report carries both fighters' missiles and drone parts left (the other fighter's copy may never report)");
    }
    const OrgState &ds = d.State();
    CHECK(ds.round.number == 3 && ds.players[p0.a].wins == before.players[p0.a].wins + 1 && ds.players[p0.b].losses == before.players[p0.b].losses + 1 &&
          ds.players[p0.b].metaHp == before.players[p0.b].metaHp - OrgLossDamage(2, OrgRoundKind::PvP),
          "both fights reported: the round is over, wins / losses counted once per fight, the loser loses meta HP; round 3 begins");
    CHECK(ds.players[p1.a].losses == before.players[p1.a].losses + 1 && ds.players[p1.b].losses == before.players[p1.b].losses + 1 &&
          ds.players[p1.a].metaHp < before.players[p1.a].metaHp && ds.players[p1.b].metaHp < before.players[p1.b].metaHp, "both ships down together: both lose, both lose meta HP");

    // A player whose line to the organiser drops in a running game keeps its place and comes back.
    for (Session &s : sess) s.Park("test over");
    CHECK(sess[1].GetPhase() == Session::Phase::Idle && sess[1].ListenPort() == 0, "after the fights the links are closed again");
    int cid = c.MyId();
    c.DebugCutLine();
    Run(all, 4000, [&]() { return !host.State().players[cid].connected; });
    bool keptPlace = host.State().players[cid].present && !host.State().players[cid].connected;
    Run(all, 6000, [&]() { return host.State().players[cid].connected && c.State().phase == OrgPhase::Playing; });
    CHECK(keptPlace && host.State().players[cid].connected && c.MyId() == cid, "a dropped line in a running game: the place is kept and the player gets it back");

    // Back to the lobby; then the host leaves.
    CHECK(host.BackToLobby(), "the host takes everybody back to the lobby");
    Run(all, 1500, [&]() { return d.State().phase == OrgPhase::Lobby; });
    CHECK(d.State().phase == OrgPhase::Lobby && d.State().Count() == 4 && d.Me().offers.empty() && !d.Me().ready, "everybody is back in the lobby, un-ready, the draft forgotten");
    // The shop's messages ride the organiser link both ways.
    std::vector<uint8_t> shop = { 22, 1, 2, 3 }, got;
    int from = -1;
    b.SendLobby(shop);
    Run(all, 1000, [&]() { return host.PopLobby(got, from); });
    CHECK(got == shop && from == b.MyId(), "a player's shop message reaches the organiser with who sent it");
    got.clear();
    host.SendLobby(shop, d.MyId());
    bool dGot = Run(all, 1000, [&]() { return d.PopLobby(got, from); });
    std::vector<uint8_t> none;
    CHECK(dGot && got == shop && !b.PopLobby(none, from), "the organiser's message to one player reaches that player only");
    host.Leave("test over");
    Run(all, 2000, [&]() { return !b.InGame() && !c.InGame() && !d.InGame(); });
    CHECK(!b.InGame() && b.Problem().find("the host closed the game") == 0, "the host leaves: everybody is told the game is closed");
    list.Stop();
    bool logged = false;
    for (const std::string &l : lines) if (l.find("draft: player 0") != std::string::npos && l.find("starting scrap") != std::string::npos) logged = true;
    CHECK(logged, "the organiser's log says what each player was offered, took and starts with");
}

static void TestTwoPlayers()
{
    std::printf("a game of two, no draft\n");
    Organiser host, guest;
    HelloInfo hello = MakeHello();
    OrgSettings set;
    set.slots = 2; set.draft = 0; set.scrap = 120;
    host.Host(PORT + 2, Who("A", 0, hello), set, "duel");
    guest.Join("127.0.0.1", PORT + 2, Who("B", 0, hello));
    std::vector<Organiser *> both = { &host, &guest };
    Run(both, 3000, [&]() { return guest.InGame() && guest.State().Count() == 2; });
    guest.SetReady(true);
    Run(both, 1500, [&]() { return host.CanStart(); });
    CHECK(host.Start({}, 1), "two players, draft off: start");
    Run(both, 1500, [&]() { return guest.State().phase == OrgPhase::Playing; });
    const OrgState &s = guest.State();
    CHECK(s.phase == OrgPhase::Playing && s.round.kind == OrgRoundKind::AI && s.round.pairings.size() == 2, "straight to round 1: each against an AI");
    CHECK(s.players[0].scrap == 120 && s.players[1].scrap == 120, "no draft: both start with the host's scrap figure");
    host.ReportResult(1, 0);
    guest.ReportResult(1, 1);
    Run(both, 1500, [&]() { return guest.State().round.number == 2; });
    const OrgState &s2 = guest.State();
    CHECK(s2.round.kind == OrgRoundKind::PvP && s2.round.pairings.size() == 1 && s2.round.pairings[0].a == 0 && s2.round.pairings[0].b == 1 && s2.round.pairings[0].host == 0, "round 2: player 0 against player 1, the organiser hosts the fight");
    // The guest leaves in the lobby of a later game: its slot is free again.
    host.BackToLobby();
    Run(both, 1500, [&]() { return guest.State().phase == OrgPhase::Lobby; });
    guest.Leave("bye");
    Run(both, 1500, [&]() { return host.State().Count() == 1; });
    CHECK(host.State().Count() == 1 && !host.State().players[1].present, "a player who leaves the lobby frees its slot");
}

static void TestRoundMaths()
{
    std::printf("the round loop's numbers\n");
    OrgSettings set;
    std::string kinds;
    for (uint32_t r = 1; r <= 10; ++r) kinds += "PAST"[(int)OrgKindOfRound(r, set)];
    CHECK(kinds == "APAPTPAPAT", "rounds: AI, PvP, AI, PvP, tournament, ... (every 5th the tournament, since 2026-12-16)");
    CHECK(set.lastStanding == 1, "the game goes on until one player is left, by default");
    set.tournamentEvery = 0;
    CHECK(OrgKindOfRound(4, set) == OrgRoundKind::PvP, "no tournament: AI and PvP alternate");
    set = OrgSettings();
    CHECK(OrgLossDamage(1, OrgRoundKind::AI) == 10 && OrgLossDamage(2, OrgRoundKind::PvP) == 21 && OrgLossDamage(4, OrgRoundKind::Tournament) == 0 &&
          OrgLossDamage(7, OrgRoundKind::AI) > OrgLossDamage(1, OrgRoundKind::AI), "damage: more later, more against a player, none in the tournament");
    CHECK(OrgIncome(set, true, 1, 0) == 60 && OrgIncome(set, false, 0, 1) == 40 && OrgIncome(set, true, 2, 0) == 70 && OrgIncome(set, false, 0, 3) == 60 && OrgIncome(set, true, 9, 0) == 90,
          "scrap: 40 base, +20 a win, streaks of 2 / 3 / 4+ give +10 / +20 / +30");
    {
        OrgIncomeParts a = OrgIncomeFor(set, true, 3, 0, true, 47);
        OrgIncomeParts n = OrgIncomeFor(set, false, 0, 5, false, 500, true);
        CHECK(a.base == 40 && a.win == 20 && a.streak == 20 && a.prize == 20 && a.interest == 4 && a.Total() == 104 && n.Total() == 40 + 10 && n.streak == 0,
              "by reason: a 3rd tournament win in a row with 47 kept = 40 + 20 + 20 streak + 20 prize + 4 interest; no result: base + interest (capped at 10)");
        OrgSettings off = set; off.interestPer = 0;
        CHECK(OrgInterest(off, 500) == 0 && OrgInterest(set, 9) == 0 && OrgInterest(set, 99) == 9, "interest: 1 per 10 kept, none below 10, none when off");
    }
    CHECK(OrgAiRounds(8, set) == 3 && OrgAiRounds(1, set) == 1, "8 rounds have 3 AI rounds (the 5th is the tournament)");
    {
        std::vector<OrgPairing> rr = OrgRoundRobin({ 0, 1, 2 }, 7);
        std::set<std::pair<int, int>> pairs;
        for (const OrgPairing &p : rr) pairs.insert(std::make_pair(std::min(p.a, p.b), std::max(p.a, p.b)));
        bool hosts = true;
        for (const OrgPairing &p : rr) if (p.host != p.a && p.host != p.b) hosts = false;
        CHECK(rr.size() == 3 && pairs.size() == 3 && hosts, "round-robin of 3: 3 fights, every pair once, one of the two hosts");
        std::vector<OrgPairing> r4 = OrgRoundRobin({ 0, 1, 2, 3, 4 }, 9);
        bool apart = true;
        for (size_t i = 1; i < r4.size(); ++i)
            if (r4[i].a == r4[i - 1].a || r4[i].a == r4[i - 1].b || r4[i].b == r4[i - 1].a || r4[i].b == r4[i - 1].b) apart = false;
        CHECK(r4.size() == 10 && apart, "round-robin of 5: 10 fights, nobody twice in a row (with 3 or 4 players it cannot be helped)");
    }
    {
        auto levels = [&](uint8_t d) { OrgSettings s2 = set; s2.aiDifficulty = d; std::string v; for (int k = 1; k <= 10; ++k) v += std::to_string(OrgAiLevel(k, s2)); return v; };
        CHECK(set.aiDifficulty == ORG_AI_MEDIUM, "AI difficulty: medium by default");
        CHECK(levels(ORG_AI_MEDIUM) == "0011223333", "AI medium: two AI rounds each of sectors 1, 2, 3, then sector 4 for good (the rule until now)");
        CHECK(levels(ORG_AI_EASY) == "0001112223", "AI easy: three AI rounds each of sectors 1, 2, 3, then sector 4");
        CHECK(levels(ORG_AI_HARD) == "0123456777", "AI hard: a sector a round, up to sector 8");
        OrgState a; a.set = set; a.set.aiDifficulty = ORG_AI_HARD; Writer w((MsgType)OrgMsg::State); OrgWriteState(w, a);
        OrgState b; Reader r(w.Data()); r.U8(); CHECK(OrgReadState(r, b) && b.set.aiDifficulty == ORG_AI_HARD, "AI difficulty travels with the state");
    }
    OrgState st;
    for (int i = 0; i < 4; ++i) { st.players[i].present = true; st.players[i].metaHp = 50; }
    st.players[1].metaHp = 80; st.players[2].eliminated = true; st.players[2].place = 4; st.players[3].wins = 3;
    std::vector<int> order = OrgStandings(st);
    CHECK(order.size() == 4 && order[0] == 1 && order[1] == 3 && order[2] == 0 && order[3] == 2, "standings: meta HP, then wins; the eliminated last");
    auto net = [](const std::vector<std::pair<int, int32_t>> &v, int who) { for (const auto &x : v) if (x.first == who) return x.second; return (int32_t)-999; };
    std::vector<OrgStake> st3 = { { 2, 0, 30 }, { 3, 1, 10 }, { 4, 0, 10 } };
    auto r = OrgSettleBets(st3, 0);
    CHECK(net(r, 2) == 7 && net(r, 3) == -10 && net(r, 4) == 2, "bets: the pool (50) goes to those who backed the winner, by their stakes (37 and 12, rounded down)");
    r = OrgSettleBets(st3, 5);
    CHECK(net(r, 2) == 0 && net(r, 3) == 0 && net(r, 4) == 0, "nobody backed the winner: every stake back");
    r = OrgSettleBets(st3, -1);
    CHECK(net(r, 2) == 0 && net(r, 3) == 0, "no winner: every stake back");
    CHECK(OrgScaledDamage(20, 0) == 12 && OrgScaledDamage(20, 500) == 20 && OrgScaledDamage(20, 1000) == 28, "damage by how one-sided: 0.6x a narrow loss, 1x middling, 1.4x a stomp");
    // Ghosts.
    OrgState gs;
    for (int i = 0; i < 5; ++i) { gs.players[i].present = true; gs.players[i].ship = "S"; gs.players[i].loadout = { 1 }; }
    CHECK(OrgPickGhost(gs, 0, 7) != ORG_NOBODY && OrgPickGhost(gs, 0, 7) != 0, "nobody out yet: the ghost is another player still in");
    gs.players[3].eliminated = true; gs.players[3].place = 5;
    gs.players[4].eliminated = true; gs.players[4].place = 4;
    CHECK(OrgPickGhost(gs, 0, 7) == 4, "the ghost is the player eliminated last (4th place, out after 5th)");
    gs.players[4].loadout.clear();
    CHECK(OrgPickGhost(gs, 0, 7) == 3, "... one with a ship to copy");
    OrgState none;
    none.players[0].present = true;
    CHECK(OrgPickGhost(none, 0, 1) == ORG_NOBODY, "no ship to copy: no ghost (an ordinary AI fight)");
}

// A whole game of three to its end: the loop runs the rounds, the losers lose meta HP, somebody is
// eliminated, the last round crowns the winner.
static void TestWholeGame()
{
    std::printf("a whole game of three\n");
    Organiser host, b, c;
    HelloInfo hello = MakeHello();
    OrgSettings set;
    set.slots = 3; set.draft = 0; set.rounds = 6; set.metaHp = 60; set.betSeconds = 3; set.tournamentEvery = 4; set.lastStanding = 0;
    host.Host(PORT + 4, Who("A", 0, hello), set, "loop");
    b.Join("127.0.0.1", PORT + 4, Who("B", 1, hello));
    c.Join("127.0.0.1", PORT + 4, Who("C", 2, hello));
    std::vector<Organiser *> all = { &host, &b, &c };
    Organiser *byId[3] = { &host, nullptr, nullptr };
    Run(all, 3000, [&]() { return b.InGame() && c.InGame() && host.State().Count() == 3; });
    byId[b.MyId()] = &b; byId[c.MyId()] = &c;
    b.SetReady(true); c.SetReady(true);
    Run(all, 1500, [&]() { return host.CanStart(); });
    host.Start({}, 7);
    // Player 2 loses every fight; in a PvP pair the lower id wins.
    std::string kinds;
    uint32_t last = 0;
    for (int guard = 0; guard < 200 && host.State().phase == OrgPhase::Playing; ++guard)
    {
        Run(all, 1500, [&]() { return c.State().round.number == host.State().round.number && b.State().round.number == host.State().round.number; });
        const OrgState s = host.State();
        if (s.round.number != last) { last = s.round.number; kinds += "PAST"[(int)s.round.kind]; host.FightsStarted({}); }
        if (s.round.kind == OrgRoundKind::Tournament && s.round.betting)
        {
            // The round-robin: the one not in this fight bets on it (the lower id: the one this test lets win).
            const OrgPairing &f = s.round.pairings[s.round.current];
            for (int out = 0; out < 3; ++out)
                if (out != f.a && out != f.b && !s.players[out].eliminated && s.players[out].scrap >= 20)
                {
                    std::string why;
                    bool ok = byId[out]->PlaceBet(std::min(f.a, f.b), 20, &why);
                    Run(all, 1500, [&]() { return host.State().players[out].betAmount == 20; });
                    CHECK(ok && host.State().players[out].betAmount == 20 && host.State().players[out].betOn == std::min(f.a, f.b), "the tournament: a player out of the fight bets on it");
                    std::string why2;
                    CHECK(!host.PlaceBet(f.a, 5, &why2) || (f.a != 0 && f.b != 0), "a fighter can't bet on its own fight");
                }
            Run(all, 5000, [&]() { return !host.State().round.betting; });
            continue;
        }
        for (size_t pi = 0; pi < s.round.pairings.size(); ++pi)
        {
            const OrgPairing &p = s.round.pairings[pi];
            if (p.done || (s.round.kind == OrgRoundKind::Tournament && pi != s.round.current)) continue;
            uint8_t w = p.b == ORG_NOBODY ? (p.a == 2 ? ORG_AI : p.a) : std::min(p.a, p.b);
            if (p.b != ORG_NOBODY && (p.a == 2 || p.b == 2)) w = p.a == 2 ? p.b : p.a;
            byId[p.a]->ReportResult(s.round.number, w);
        }
        Run(all, 1500, [&]() { return host.State().round.number != s.round.number || host.State().phase != OrgPhase::Playing; });
        if (s.round.kind == OrgRoundKind::AI)
        {
            bool aiKilled = false, floored = false;
            for (int i = 0; i < 3; ++i)
            {
                if (host.State().players[i].eliminated && !s.players[i].eliminated) aiKilled = true;
                if (host.State().players[i].metaHp == 1 && s.players[i].metaHp - OrgLossDamage(s.round.number, OrgRoundKind::AI) < 1) floored = true;
            }
            CHECK(!aiKilled, ("round " + std::to_string(s.round.number) + ": a loss to the AI eliminates nobody").c_str());
            if (floored) CHECK(true, "a loss to the AI that would have finished a player leaves it at 1 meta HP");
        }
    }
    Run(all, 1500, [&]() { return b.State().phase == OrgPhase::Over && c.State().phase == OrgPhase::Over; });
    const OrgState &e = c.State();
    CHECK(e.phase == OrgPhase::Over, "the game ends");
    CHECK(e.players[2].eliminated && e.players[2].place == 3 && e.players[2].metaHp <= 0, "the player who lost everything was eliminated, third");
    CHECK(e.winner != ORG_NOBODY && e.players[e.winner].place == 1 && !e.players[e.winner].eliminated, "a winner is crowned, first place");
    bool kept = !kinds.empty() && kinds.size() <= 6 && kinds[0] == 'A';
    CHECK(kept, ("rounds played: " + kinds).c_str());
    // Spectating: b watches c; c's pictures reach b (from the first key picture on), nobody else.
    {
        int cid = c.MyId(), bid = b.MyId();
        b.Watch(cid);
        Run(all, 1500, [&]() { return host.State().players[bid].watching == cid && c.Watched(cid); });
        CHECK(host.State().players[bid].watching == cid && c.Watched(cid) && !b.Watched(bid), "b watches c: everybody knows, so c's copy knows to send pictures");
        std::vector<uint8_t> delta = { 9, 9 }, key = { 1, 2, 3, 4 }, got;
        int from = -1;
        c.SendPicture(delta, false); // (before any key picture: no use to b)
        c.SendPicture(key, true);
        c.SendPicture(delta, false);
        std::vector<std::vector<uint8_t>> seen;
        std::vector<bool> keys;
        bool isKey = false;
        Run(all, 1500, [&]() { while (b.PopPicture(from, got, isKey)) { seen.push_back(got); keys.push_back(isKey); } return seen.size() >= 2; });
        std::vector<uint8_t> none;
        int f2 = -1;
        CHECK(seen.size() == 2 && seen[0] == key && seen[1] == delta && from == cid && !host.PopPicture(f2, none), "c's pictures reach b, starting at the key picture; not the organiser, who doesn't watch");
        CHECK(keys.size() == 2 && keys[0] && !keys[1], "b is told which picture is whole (it replaces the picture) and which is a difference");
        b.Watch(-1);
        Run(all, 1500, [&]() { return host.State().players[bid].watching == ORG_NOBODY; });
        CHECK(!c.Watched(cid), "b stops watching: c stops being watched");
    }
    CHECK(host.BackToLobby(), "from the end of the game back to the lobby");
    Run(all, 1500, [&]() { return c.State().phase == OrgPhase::Lobby; });
    CHECK(c.State().phase == OrgPhase::Lobby && c.State().Count() == 3, "everybody is back in the lobby for a rematch");
    host.Leave("test over");
    Run(all, 1000, [&]() { return !b.InGame(); });
}

int main()
{
    TestRoundMaths();
    TestColours();
    TestDraftMaths();
    TestShipValue();
    TestStateRoundTrip();
    TestGame();
    TestTwoPlayers();
    TestWholeGame();
    std::printf(failures ? "\n%d FAILED\n" : "\nall organiser tests passed\n", failures);
    return failures ? 1 : 0;
}
