// FTL PvP - the organiser (0.14). See PvpOrganiser.h.

#include "PvpOrganiser.h"

#include <algorithm>
#include <map>
#include <functional>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace pvp
{

// ---------------------------------------------------------------- colours

// Told apart at a glance on FTL's dark backgrounds, and none close to the red
// of an AI enemy's crew (pvp/tests/organiser_test.cpp checks the distances).
const OrgColour ORG_PALETTE[ORG_MAX_PLAYERS] = {
    { 70, 140, 255, "Blue" },
    { 60, 220, 90, "Green" },
    { 255, 240, 90, "Yellow" },
    { 255, 150, 30, "Orange" },
    { 180, 100, 255, "Purple" },
    { 50, 225, 225, "Cyan" },
    { 255, 120, 205, "Pink" },
    { 240, 240, 240, "White" },
};
const OrgColour ORG_AI_RED = { 235, 50, 40, "AI red" };

uint8_t OrgAssignColour(uint8_t usedMask, uint8_t wanted)
{
    if (wanted < ORG_MAX_PLAYERS && !(usedMask & (1u << wanted))) return wanted;
    for (uint8_t c = 0; c < ORG_MAX_PLAYERS; ++c)
        if (!(usedMask & (1u << c))) return c;
    return (uint8_t)(wanted % ORG_MAX_PLAYERS); // (more players than colours cannot happen: both are 8)
}

const char *OrgPhaseName(OrgPhase p)
{
    switch (p)
    {
    case OrgPhase::Lobby: return "lobby";
    case OrgPhase::Draft: return "draft";
    case OrgPhase::Playing: return "playing";
    case OrgPhase::Results: return "results";
    case OrgPhase::Over: return "over";
    }
    return "?";
}

// ---------------------------------------------------------------- state

const OrgPairing *OrgState::PairingOf(int id) const
{
    if (id < 0) return nullptr;
    if (round.kind == OrgRoundKind::Tournament)
    {
        // The round-robin tournament (2026-12-16): a player has a fight with each of the others. Its fight now is the
        // one that is on, else the next it has to fight, else its last one.
        if (round.current < round.pairings.size())
        {
            const OrgPairing &c = round.pairings[round.current];
            if (c.a == id || c.b == id) return &c;
        }
        const OrgPairing *last = nullptr;
        for (const OrgPairing &p : round.pairings)
        {
            if (p.a != id && p.b != id) continue;
            if (!p.done) return &p;
            last = &p;
        }
        return last;
    }
    for (const OrgPairing &p : round.pairings)
        if (p.a == id || p.b == id) return &p;
    return nullptr;
}

int OrgState::OpponentOf(int id) const
{
    const OrgPairing *p = PairingOf(id);
    if (!p || p->b == ORG_NOBODY) return -1;
    return p->a == id ? p->b : p->a;
}

static void WriteBytes(Writer &w, const std::vector<uint8_t> &b)
{
    w.Str(std::string(b.begin(), b.end()));
}

void OrgWriteState(Writer &w, const OrgState &s)
{
    w.U32(s.gameId).Str(s.gameName).U8((uint8_t)s.phase).U32(s.draftNo);
    w.U8(s.set.slots).U16(s.set.rounds).I32(s.set.scrap).I32(s.set.scrapFloor).U8(s.set.draft).I32(s.set.draftReference).I32(s.set.metaHp).U16(s.set.shopSeconds).I32(s.set.rerollCost);
    w.U16(s.set.fightSeconds).U8(s.set.tournamentEvery).I32(s.set.incomeBase).I32(s.set.incomeWin).U16(s.set.betSeconds).U8(s.set.hullStart).U8(s.set.hullStep).U8(s.set.interestPer).U8(s.set.interestMax).U8(s.set.aiDifficulty).U8(s.set.lastStanding).U8(s.winner);
    w.U32(s.round.number).U8((uint8_t)s.round.kind).I32(s.round.msLeft).U8(s.round.fighting ? 1 : 0).U8(s.round.aiLevel).U8(s.round.current).U8(s.round.betting ? 1 : 0).U8((uint8_t)s.round.pairings.size());
    for (const OrgPairing &p : s.round.pairings) w.U8(p.a).U8(p.b).U8(p.host).Str(p.hostAddr).U16(p.hostPort).U8(p.winner).U8(p.done ? 1 : 0).U8(p.ghost).U8(p.ghostStands ? 1 : 0).U16(p.stomp);
    uint8_t mask = 0;
    for (int i = 0; i < ORG_MAX_PLAYERS; ++i) if (s.players[i].present) mask |= (uint8_t)(1u << i);
    w.U8(mask);
    for (int i = 0; i < ORG_MAX_PLAYERS; ++i)
    {
        const OrgPlayer &p = s.players[i];
        if (!p.present) continue;
        w.Str(p.name).U8(p.colour).U8((uint8_t)((p.ready ? 1 : 0) | (p.connected ? 2 : 0) | (p.eliminated ? 4 : 0)));
        w.U8((uint8_t)p.offers.size());
        for (const OrgOffer &o : p.offers) w.Str(o.ship).Str(o.name).I32(o.value);
        w.U8((uint8_t)p.pick).Str(p.ship).I32(p.shipValue).I32(p.scrap);
        w.I32(p.metaHp).U16(p.wins).U16(p.losses).U16(p.winStreak).U16(p.lossStreak).U32(p.shopSeed).U16(p.rerolls);
        w.U8(p.place).I32(p.missiles).I32(p.droneParts).I32(p.lastDamage).I32(p.lastIncome).U8(p.watching).U8(p.betOn).I32(p.betAmount).I32(p.betResult);
        w.I32(p.incBase).I32(p.incWin).I32(p.incStreak).I32(p.incPrize).I32(p.incInterest).U16(p.incRound);
        WriteBytes(w, p.loadout);
    }
    for (int i = 0; i < ORG_MAX_PLAYERS; ++i)
        for (int k = i + 1; k < ORG_MAX_PLAYERS; ++k) w.U8(s.met[i][k]);
}

bool OrgReadState(Reader &r, OrgState &s)
{
    s = OrgState();
    s.gameId = r.U32(); s.gameName = r.Str(); s.phase = (OrgPhase)r.U8(); s.draftNo = r.U32();
    s.set.slots = r.U8(); s.set.rounds = r.U16(); s.set.scrap = r.I32(); s.set.scrapFloor = r.I32(); s.set.draft = r.U8(); s.set.draftReference = r.I32(); s.set.metaHp = r.I32(); s.set.shopSeconds = r.U16(); s.set.rerollCost = r.I32();
    s.set.fightSeconds = r.U16(); s.set.tournamentEvery = r.U8(); s.set.incomeBase = r.I32(); s.set.incomeWin = r.I32(); s.set.betSeconds = r.U16(); s.set.hullStart = r.U8(); s.set.hullStep = r.U8(); s.set.interestPer = r.U8(); s.set.interestMax = r.U8(); s.set.aiDifficulty = r.U8(); s.set.lastStanding = r.U8(); s.winner = r.U8();
    s.round.number = r.U32(); s.round.kind = (OrgRoundKind)r.U8(); s.round.msLeft = r.I32(); s.round.fighting = r.U8() != 0; s.round.aiLevel = r.U8(); s.round.current = r.U8(); s.round.betting = r.U8() != 0;
    int n = r.U8();
    for (int i = 0; i < n && r.Ok() && i < ORG_MAX_PLAYERS; ++i)
    {
        OrgPairing p;
        p.a = r.U8(); p.b = r.U8(); p.host = r.U8(); p.hostAddr = r.Str(); p.hostPort = r.U16(); p.winner = r.U8(); p.done = r.U8() != 0; p.ghost = r.U8(); p.ghostStands = r.U8() != 0; p.stomp = r.U16();
        s.round.pairings.push_back(p);
    }
    uint8_t mask = r.U8();
    for (int i = 0; i < ORG_MAX_PLAYERS && r.Ok(); ++i)
    {
        if (!(mask & (1u << i))) continue;
        OrgPlayer &p = s.players[i];
        p.present = true;
        p.name = r.Str(); p.colour = (uint8_t)(r.U8() % ORG_MAX_PLAYERS);
        uint8_t flags = r.U8();
        p.ready = (flags & 1) != 0; p.connected = (flags & 2) != 0; p.eliminated = (flags & 4) != 0;
        int offers = r.U8();
        for (int k = 0; k < offers && r.Ok() && k < 8; ++k) { OrgOffer o; o.ship = r.Str(); o.name = r.Str(); o.value = r.I32(); p.offers.push_back(o); }
        p.pick = (int8_t)r.U8(); p.ship = r.Str(); p.shipValue = r.I32(); p.scrap = r.I32();
        p.metaHp = r.I32(); p.wins = r.U16(); p.losses = r.U16(); p.winStreak = r.U16(); p.lossStreak = r.U16(); p.shopSeed = r.U32(); p.rerolls = r.U16();
        p.place = r.U8(); p.missiles = r.I32(); p.droneParts = r.I32(); p.lastDamage = r.I32(); p.lastIncome = r.I32(); p.watching = r.U8(); p.betOn = r.U8(); p.betAmount = r.I32(); p.betResult = r.I32();
        p.incBase = r.I32(); p.incWin = r.I32(); p.incStreak = r.I32(); p.incPrize = r.I32(); p.incInterest = r.I32(); p.incRound = r.U16();
        std::string lo = r.Str();
        p.loadout.assign(lo.begin(), lo.end());
    }
    for (int i = 0; i < ORG_MAX_PLAYERS; ++i)
        for (int k = i + 1; k < ORG_MAX_PLAYERS; ++k) s.met[i][k] = s.met[k][i] = r.U8();
    return r.Ok();
}

// ---------------------------------------------------------------- draft, scrap, pairings

namespace
{
    struct Rng
    {
        uint32_t s;
        explicit Rng(uint32_t seed) : s(seed ? seed : 0x9E3779B9u) { for (int i = 0; i < 8; ++i) Next(); }
        uint32_t Next() { s ^= s << 13; s ^= s >> 17; s ^= s << 5; return s; }
        int Below(int n) { return n > 0 ? (int)(Next() % (uint32_t)n) : 0; }
    };
    template <class T> void Shuffle(std::vector<T> &v, Rng &rng)
    {
        for (int i = (int)v.size() - 1; i > 0; --i) std::swap(v[i], v[rng.Below(i + 1)]);
    }
    bool Loopback(const std::string &a) { return a.compare(0, 4, "127.") == 0; }
}

std::vector<std::vector<int>> OrgDraftDeal(int poolSize, int players, int per, uint32_t seed)
{
    std::vector<std::vector<int>> out((size_t)std::max(0, players));
    if (poolSize <= 0 || per <= 0) return out;
    Rng rng(seed);
    std::vector<int> all;
    for (int i = 0; i < poolSize; ++i) all.push_back(i);
    Shuffle(all, rng);
    if (poolSize >= players * per)
    {
        // One shuffled deck dealt out: nobody is offered a ship somebody else is.
        for (int p = 0; p < players; ++p) out[p].assign(all.begin() + p * per, all.begin() + (p + 1) * per);
        return out;
    }
    // Too few ships for that: each player's offer has no ship twice, and the
    // deck is run through before a ship comes round again.
    size_t at = 0;
    for (int p = 0; p < players; ++p)
        for (int k = 0; k < per && k < poolSize; ++k)
        {
            for (int guard = 0; guard < poolSize; ++guard)
            {
                int c = all[at++ % all.size()];
                if (std::find(out[p].begin(), out[p].end(), c) == out[p].end()) { out[p].push_back(c); break; }
            }
        }
    return out;
}

int32_t OrgDraftScrap(int32_t setting, int32_t shipValue, int32_t reference, int32_t floor)
{
    // Never by more than three quarters of the host's figure either way: a value far out (forty crew, a
    // flagship) can neither empty nor flood the shop.
    long long limit = ((long long)setting * 3 + 2) / 4;
    long long diff = std::max(-limit, std::min(limit, ((long long)shipValue - reference) / ORG_VALUE_PER_SCRAP));
    return (int32_t)std::max<long long>(floor, (long long)setting - diff);
}

int32_t OrgDraftReference(const std::vector<OrgOffer> &pool)
{
    if (pool.empty()) return 0;
    std::vector<int32_t> v;
    for (const OrgOffer &o : pool) v.push_back(o.value);
    std::sort(v.begin(), v.end());
    size_t n = v.size();
    return n % 2 ? v[n / 2] : (int32_t)(((long long)v[n / 2 - 1] + v[n / 2] + 1) / 2);
}

int OrgFightHullPercent(uint32_t round, const OrgSettings &set)
{
    OrgRoundKind k = OrgKindOfRound(round, set);
    if (k != OrgRoundKind::PvP && k != OrgRoundKind::Tournament) return 100;
    int before = 0;
    for (uint32_t r = 1; r < round; ++r)
    {
        OrgRoundKind kr = OrgKindOfRound(r, set);
        if (kr == OrgRoundKind::PvP || kr == OrgRoundKind::Tournament) ++before;
    }
    return std::max(1, std::min(100, (int)set.hullStart + (int)set.hullStep * before));
}

OrgRoundKind OrgKindOfRound(uint32_t round, const OrgSettings &set)
{
    if (set.tournamentEvery > 1 && round > 1 && round % set.tournamentEvery == 0) return OrgRoundKind::Tournament;
    return round % 2 == 1 ? OrgRoundKind::AI : OrgRoundKind::PvP;
}

int32_t OrgLossDamage(uint32_t round, OrgRoundKind kind)
{
    if (kind == OrgRoundKind::Tournament || kind == OrgRoundKind::Shop) return 0;
    if (kind == OrgRoundKind::AI) return 8 + 2 * (int32_t)std::min<uint32_t>(round, 40);
    return 15 + 3 * (int32_t)std::min<uint32_t>(round, 40);
}

int32_t OrgScaledDamage(int32_t damage, int stompPermille)
{
    int s = std::max(0, std::min(1000, stompPermille));
    return (int32_t)(((long long)damage * (600 + 800 * s / 1000) + 500) / 1000);
}

int32_t OrgStreakBonus(int streak) { return streak >= 2 ? 10 * std::min(3, streak - 1) : 0; }

int32_t OrgIncome(const OrgSettings &set, bool won, int winStreak, int lossStreak)
{
    return std::max(0, set.incomeBase) + (won ? std::max(0, set.incomeWin) : 0) + OrgStreakBonus(won ? winStreak : lossStreak);
}

int32_t OrgInterest(const OrgSettings &set, int32_t kept)
{
    if (set.interestPer == 0 || kept <= 0) return 0;
    return std::min((int32_t)set.interestMax, kept / (int32_t)set.interestPer);
}

OrgIncomeParts OrgIncomeFor(const OrgSettings &set, bool won, int winStreak, int lossStreak, bool tournament, int32_t kept, bool noResult)
{
    OrgIncomeParts p;
    p.base = std::max(0, set.incomeBase);
    p.interest = OrgInterest(set, kept);
    if (noResult) return p;
    p.win = won ? std::max(0, set.incomeWin) : 0;
    p.streak = OrgStreakBonus(won ? winStreak : lossStreak);
    p.prize = won && tournament ? std::max(0, set.incomeWin) : 0; // (the tournament's prize: the win bonus twice)
    return p;
}

int OrgAiRounds(int rounds, const OrgSettings &set)
{
    int n = 0;
    for (int r = 1; r <= rounds; ++r) if (OrgKindOfRound((uint32_t)r, set) == OrgRoundKind::AI) ++n;
    return n;
}

std::string OrgRoundLabel(const OrgState &st, const char *of)
{
    return std::to_string(st.round.number) + (st.set.lastStanding ? std::string() : of + std::to_string(st.set.rounds));
}

const char *OrgAiDifficultyName(uint8_t d) { return d == ORG_AI_EASY ? "EASY" : d == ORG_AI_HARD ? "HARD" : "MEDIUM"; }

int OrgAiLevel(int k, const OrgSettings &set)
{
    // The host's AI difficulty (Robert, 2026-12-06): AI rounds per sector - easy 3, medium 2, hard 1. FTL's sector
    // levels count from 0 (level 0 = sector 1). Medium is the rule since 2026-12-04 (the AI was far too strong and
    // ramped up far too fast - 0, 1, 4, 7 over four rounds): half a sector per AI round, capped at sector 4; easy
    // has the same cap; hard goes up to FTL's last sector. The length of the game is no part of it.
    if (k <= 1) return 0;
    if (set.aiDifficulty == ORG_AI_HARD) return std::min(7, k - 1);
    int per = set.aiDifficulty == ORG_AI_EASY ? 3 : 2;
    return std::min(3, (k - 1) / per);
}

std::vector<std::pair<int, int32_t>> OrgSettleBets(const std::vector<OrgStake> &stakes, int winner)
{
    std::vector<std::pair<int, int32_t>> out;
    long long pool = 0, backed = 0;
    for (const OrgStake &k : stakes) { pool += std::max(0, k.amount); if (k.on == winner) backed += std::max(0, k.amount); }
    for (const OrgStake &k : stakes)
    {
        int32_t a = std::max(0, k.amount);
        if (winner < 0 || backed == 0) { out.push_back(std::make_pair(k.bettor, 0)); continue; } // (all stakes back)
        if (k.on == winner) out.push_back(std::make_pair(k.bettor, (int32_t)(pool * a / backed) - a));
        else out.push_back(std::make_pair(k.bettor, -a));
    }
    return out;
}

std::vector<int> OrgStandings(const OrgState &s)
{
    std::vector<int> alive, out;
    for (int i = 0; i < ORG_MAX_PLAYERS; ++i) if (s.players[i].present && !s.players[i].eliminated) alive.push_back(i);
    std::stable_sort(alive.begin(), alive.end(), [&s](int a, int b) {
        const OrgPlayer &x = s.players[a], &y = s.players[b];
        if (x.metaHp != y.metaHp) return x.metaHp > y.metaHp;
        if (x.wins != y.wins) return x.wins > y.wins;
        return x.losses < y.losses;
    });
    out = alive;
    std::vector<int> gone;
    for (int i = 0; i < ORG_MAX_PLAYERS; ++i) if (s.players[i].present && s.players[i].eliminated) gone.push_back(i);
    // The place an eliminated player was given (the last one out has the best place of them).
    std::stable_sort(gone.begin(), gone.end(), [&s](int a, int b) { return s.players[a].place < s.players[b].place; });
    out.insert(out.end(), gone.begin(), gone.end());
    return out;
}

uint8_t OrgPickGhost(const OrgState &s, int forPlayer, uint32_t seed)
{
    int best = -1;
    for (int i = 0; i < ORG_MAX_PLAYERS; ++i)
    {
        const OrgPlayer &p = s.players[i];
        if (!p.present || !p.eliminated || p.loadout.empty() || p.ship.empty() || i == forPlayer) continue;
        if (best < 0 || p.place < s.players[best].place) best = i; // (the last one out has the best place of the eliminated)
    }
    if (best >= 0) return (uint8_t)best;
    std::vector<int> alive;
    for (int i = 0; i < ORG_MAX_PLAYERS; ++i)
    {
        const OrgPlayer &p = s.players[i];
        if (p.present && !p.eliminated && i != forPlayer && !p.loadout.empty() && !p.ship.empty()) alive.push_back(i);
    }
    if (alive.empty()) return ORG_NOBODY;
    return (uint8_t)alive[seed % alive.size()];
}

namespace
{
    // One order of the round-robin's fights: greedy - the next fight is the one whose players fought least lately.
    std::vector<OrgPairing> RoundRobinOrder(std::vector<std::pair<int, int>> left, uint32_t seed, int &backToBack)
    {
        for (size_t i = left.size(); i > 1; --i)
        {
            seed = seed * 1103515245u + 12345u;
            std::swap(left[i - 1], left[(seed >> 8) % i]);
        }
        std::vector<OrgPairing> out;
        std::map<int, int> fought, hosted;
        int prevA = -1, prevB = -1;
        backToBack = 0;
        while (!left.empty())
        {
            size_t best = 0;
            int bestScore = 1 << 30;
            for (size_t i = 0; i < left.size(); ++i)
            {
                int a = left[i].first, b = left[i].second;
                int score = (fought[a] + fought[b]) * 10;
                if (a == prevA || a == prevB) score += 1000;
                if (b == prevA || b == prevB) score += 1000;
                if (score < bestScore) { bestScore = score; best = i; }
            }
            int a = left[best].first, b = left[best].second;
            if (a == prevA || a == prevB || b == prevA || b == prevB) ++backToBack;
            left.erase(left.begin() + (long)best);
            OrgPairing p;
            p.a = (uint8_t)a; p.b = (uint8_t)b;
            p.host = (uint8_t)(hosted[a] <= hosted[b] ? a : b); // (the one who has hosted fewer this round: its copy runs it)
            ++hosted[p.host]; ++fought[a]; ++fought[b];
            prevA = a; prevB = b;
            out.push_back(p);
        }
        return out;
    }
}

std::vector<OrgPairing> OrgRoundRobin(const std::vector<int> &ids, uint32_t seed)
{
    // Every pair once, in an order where nobody fights twice in a row if it can be helped (3 players: it can't
    // always be) - the best of a few hundred greedy orders, each from its own shuffle of the game's seed.
    std::vector<std::pair<int, int>> pairs;
    for (size_t i = 0; i < ids.size(); ++i)
        for (size_t j = i + 1; j < ids.size(); ++j) pairs.push_back(std::make_pair(ids[i], ids[j]));
    // First a search for an order with nobody twice in a row (exists from 4 players on), within a step budget.
    {
        std::vector<std::pair<int, int>> sh = pairs;
        uint32_t sd = seed;
        for (size_t i = sh.size(); i > 1; --i) { sd = sd * 1103515245u + 12345u; std::swap(sh[i - 1], sh[(sd >> 8) % i]); }
        std::vector<int> order;
        std::vector<bool> used(sh.size(), false);
        long budget = 200000;
        std::function<bool()> dfs = [&]() -> bool {
            if (order.size() == sh.size()) return true;
            if (--budget < 0) return false;
            for (size_t i = 0; i < sh.size(); ++i)
            {
                if (used[i]) continue;
                if (!order.empty())
                {
                    const auto &pv = sh[order.back()];
                    if (sh[i].first == pv.first || sh[i].first == pv.second || sh[i].second == pv.first || sh[i].second == pv.second) continue;
                }
                used[i] = true; order.push_back((int)i);
                if (dfs()) return true;
                used[i] = false; order.pop_back();
            }
            return false;
        };
        if (sh.size() > 1 && dfs())
        {
            std::vector<OrgPairing> out;
            std::map<int, int> hosted;
            for (int i : order)
            {
                OrgPairing p;
                p.a = (uint8_t)sh[i].first; p.b = (uint8_t)sh[i].second;
                p.host = (uint8_t)(hosted[p.a] <= hosted[p.b] ? p.a : p.b);
                ++hosted[p.host];
                out.push_back(p);
            }
            return out;
        }
    }
    std::vector<OrgPairing> best;
    int bestB2b = 1 << 30;
    for (uint32_t t = 0; t < 300 && bestB2b > 0; ++t)
    {
        int b2b = 0;
        std::vector<OrgPairing> o = RoundRobinOrder(pairs, seed + t * 2654435761u, b2b);
        if (b2b < bestB2b) { bestB2b = b2b; best = o; }
    }
    return best;
}

std::vector<OrgPairing> OrgMakePairings(const std::vector<int> &idsIn, const uint8_t met[ORG_MAX_PLAYERS][ORG_MAX_PLAYERS], uint32_t seed)
{
    std::vector<OrgPairing> best;
    long bestCost = -1;
    Rng rng(seed);
    for (int attempt = 0; attempt < 40; ++attempt)
    {
        std::vector<int> ids = idsIn;
        Shuffle(ids, rng);
        std::vector<OrgPairing> pairs;
        long cost = 0;
        for (size_t i = 0; i + 1 < ids.size(); i += 2)
        {
            OrgPairing p;
            p.a = (uint8_t)std::min(ids[i], ids[i + 1]);
            p.b = (uint8_t)std::max(ids[i], ids[i + 1]);
            p.host = p.a; // (the organiser is id 0, so it hosts whenever it is one of the two)
            cost += (long)met[p.a][p.b] * met[p.a][p.b];
            pairs.push_back(p);
        }
        if (ids.size() % 2 == 1) { OrgPairing p; p.a = (uint8_t)ids.back(); pairs.push_back(p); }
        if (bestCost < 0 || cost < bestCost) { bestCost = cost; best = pairs; }
        if (cost == 0) break;
    }
    return best;
}

// ---------------------------------------------------------------- finding games

namespace
{
    const uint32_t ASK_MAGIC = 0x51565046;    // "FPVQ"
    const uint32_t ANSWER_MAGIC = 0x41565046; // "FPVA"

    std::vector<uint8_t> Datagram(uint32_t magic)
    {
        std::vector<uint8_t> d;
        for (int i = 0; i < 4; ++i) d.push_back((uint8_t)(magic >> (8 * i)));
        d.push_back((uint8_t)ORG_PROTOCOL_VERSION);
        d.push_back((uint8_t)(ORG_PROTOCOL_VERSION >> 8));
        return d;
    }
    // A datagram as a Reader sees it: the first byte is skipped as the "type".
    bool IsDatagram(const std::vector<uint8_t> &d, uint32_t magic)
    {
        if (d.size() < 6) return false;
        uint32_t m = 0;
        for (int i = 0; i < 4; ++i) m |= (uint32_t)d[i] << (8 * i);
        return m == magic && (d[4] | (d[5] << 8)) == ORG_PROTOCOL_VERSION;
    }
}

bool LanGameList::Start()
{
    Stop();
    problem.clear();
    // A broadcast to 255.255.255.255 leaves by ONE network (Windows: the one
    // with the best metric, which is rarely the ZeroTier one). So: one socket
    // bound to each of this PC's addresses, each sending its own broadcast,
    // plus one unbound socket for the default network and this PC itself.
    std::vector<std::string> addrs = UdpSocket::LocalAddresses();
    addrs.insert(addrs.begin(), std::string());
    for (const std::string &a : addrs)
    {
        std::unique_ptr<UdpSocket> s(new UdpSocket());
        if (s->Open(0, a)) { socks.push_back(std::move(s)); sockAddr.push_back(a); }
        else if (a.empty()) problem = s->LastError();
    }
    if (socks.empty()) { if (problem.empty()) problem = "no network socket could be opened"; return false; }
    lastAsk = 0;
    return true;
}

void LanGameList::Stop()
{
    socks.clear();
    sockAddr.clear();
    games.clear();
    asked.clear();
}

void LanGameList::Ask()
{
    std::vector<uint8_t> q = Datagram(ASK_MAGIC);
    asked.clear();
    for (size_t i = 0; i < socks.size(); ++i)
    {
        std::vector<std::string> to;
        to.push_back("255.255.255.255");
        if (sockAddr[i].empty()) to.push_back("127.0.0.1"); // a game hosted by another copy on this PC
        else
        {
            // The network's own broadcast address, taking it for a /24 (the usual
            // home and ZeroTier size); 255.255.255.255 above covers the others.
            size_t dot = sockAddr[i].rfind('.');
            if (dot != std::string::npos) to.push_back(sockAddr[i].substr(0, dot) + ".255");
        }
        for (const std::string &t : to)
            if (socks[i]->SendTo(t, port, q)) asked.push_back((sockAddr[i].empty() ? std::string("any") : sockAddr[i]) + " -> " + t);
    }
}

void LanGameList::Poll()
{
    if (socks.empty()) return;
    uint64_t now = NowMs();
    if (!lastAsk || now - lastAsk >= 1000) { lastAsk = now; Ask(); }
    for (auto &s : socks)
    {
        std::vector<uint8_t> d;
        std::string ip;
        uint16_t fromPort = 0;
        while (s->Recv(d, ip, fromPort))
        {
            if (!IsDatagram(d, ANSWER_MAGIC)) continue;
            std::vector<uint8_t> body(d.begin() + 5, d.end()); // (Reader takes the first byte as a type)
            Reader r(body);
            r.U8();
            GameAd ad;
            ad.protocol = r.U16(); ad.pvpVersion = r.Str(); ad.gameId = r.U32(); ad.port = r.U16(); ad.name = r.Str(); ad.hostName = r.Str();
            ad.players = r.U8(); ad.slots = r.U8(); ad.phase = (OrgPhase)r.U8();
            if (!r.Ok()) continue;
            ad.address = ip;
            ad.seenMs = now;
            ad.source = "lan";
            bool known = false;
            for (GameAd &g : games)
                if (g.gameId == ad.gameId)
                {
                    // (the same game heard over two networks: keep the first address that answered, unless that was this PC's loopback)
                    std::string keep = g.address;
                    g = ad;
                    if (!Loopback(keep) || Loopback(ad.address)) g.address = keep;
                    known = true;
                }
            if (!known) games.push_back(ad);
        }
    }
    // A game that stopped answering is gone.
    games.erase(std::remove_if(games.begin(), games.end(), [now](const GameAd &g) { return now - g.seenMs > 4000; }), games.end());
}

// ---------------------------------------------------------------- the organiser

static const uint64_t ORG_PING_MS = 1000, ORG_SILENCE_MS = 12000, ORG_JOIN_MS = 8000, ORG_REJOIN_MS = 60000;

Organiser::Organiser() {}
Organiser::~Organiser() { Leave("shutdown"); }

void Organiser::Reset()
{
    peers.clear();
    listener.Close();
    announce.Close();
    link.Close();
    role = Role::None;
    myId = -1;
    state = OrgState();
    sentJoin = false;
    pingMs = -1;
    lobbyIn.clear();
    Changed();
}

bool Organiser::Host(uint16_t p, const Identity &id, const OrgSettings &set, const std::string &gameName)
{
    Leave("hosting a new game");
    problem.clear();
    if (!listener.Listen(p)) { problem = "can't host: " + listener.LastError(); Log(problem); return false; }
    if (!announce.Open(p)) Log("the game will not show in the list of games (" + announce.LastError() + "); it can still be joined by address");
    role = Role::Host;
    me = id;
    port = p;
    myId = 0;
    seed = (uint32_t)(NowMs() * 2654435761u) ^ (uint32_t)std::rand();
    state = OrgState();
    state.gameId = seed | 1u;
    state.set = set;
    state.set.slots = (uint8_t)std::max(2, std::min<int>(ORG_MAX_PLAYERS, set.slots));
    OrgPlayer &h = state.players[0];
    h.present = h.connected = true;
    h.name = id.name.empty() ? "Host" : id.name;
    h.colour = OrgAssignColour(0, id.wantColour);
    h.address = "127.0.0.1";
    state.gameName = gameName.empty() ? h.name + "'s game" : gameName;
    wantName = h.name; wantColour = h.colour; wantReady = false;
    Changed();
    Log("hosting game " + std::to_string(state.gameId) + " '" + state.gameName + "' on port " + std::to_string(p) + ", " + std::to_string(state.set.slots) + " slots, organiser protocol " + std::to_string(ORG_PROTOCOL_VERSION));
    return true;
}

bool Organiser::Join(const std::string &address, uint16_t p, const Identity &id)
{
    Leave("joining another game");
    problem.clear();
    if (!link.Connect(address, p) && link.GetState() == Transport::State::Failed) { problem = "can't join " + address + ": " + link.LastError(); Log(problem); return false; }
    role = Role::Client;
    me = id;
    hostAddress = address;
    port = p;
    myId = -1;
    sentJoin = false;
    since = heard = NowMs();
    wantName = id.name; wantColour = id.wantColour; wantReady = false;
    Changed();
    Log("joining the game at " + address + ":" + std::to_string(p));
    return true;
}

void Organiser::Leave(const std::string &why)
{
    if (role == Role::None) return;
    if (role == Role::Host)
    {
        for (auto &p : peers)
            if (p->link.GetState() == Transport::State::Connected)
            {
                p->link.SendFrame(Writer((MsgType)OrgMsg::Refuse).Str("the host closed the game (" + why + ")").Data());
                p->link.Poll();
            }
    }
    else if (link.GetState() == Transport::State::Connected)
    {
        link.SendFrame(Writer((MsgType)OrgMsg::Leave).Str(why).Data());
        link.Poll();
    }
    Log(std::string(role == Role::Host ? "game closed" : "left the game") + " (" + why + ")");
    Reset();
}

void Organiser::DebugCutLine()
{
    if (role == Role::Client) link.Close();
}

Organiser::Peer *Organiser::PeerOf(int id)
{
    for (auto &p : peers) if (p->id == id) return p.get();
    return nullptr;
}

uint8_t Organiser::UsedColours(int except) const
{
    uint8_t mask = 0;
    for (int i = 0; i < ORG_MAX_PLAYERS; ++i)
        if (i != except && state.players[i].present) mask |= (uint8_t)(1u << state.players[i].colour);
    return mask;
}

static std::string CleanOrgName(const std::string &in)
{
    std::string out;
    for (char c : in) if ((unsigned char)c >= 32 && (unsigned char)c < 127 && out.size() < 16) out += c;
    while (!out.empty() && out.back() == ' ') out.pop_back();
    size_t a = 0;
    while (a < out.size() && out[a] == ' ') ++a;
    return out.substr(a);
}

std::string Organiser::UniqueName(const std::string &wantIn, int except) const
{
    std::string want = CleanOrgName(wantIn);
    if (want.empty()) want = except == 0 ? "Host" : "Player " + std::to_string(except + 1);
    for (int n = 1; n < 20; ++n)
    {
        std::string name = n == 1 ? want : want.substr(0, 14) + " " + std::to_string(n);
        bool taken = false;
        for (int i = 0; i < ORG_MAX_PLAYERS; ++i)
            if (i != except && state.players[i].present && state.players[i].name == name) taken = true;
        if (!taken) return name;
    }
    return want;
}

void Organiser::Tick()
{
    uint64_t now = NowMs();
    if (role == Role::Host) TickHost(now);
    else if (role == Role::Client) TickClient(now);
}

// ---- host

void Organiser::AnswerQueries()
{
    if (!announce.IsOpen()) return;
    std::vector<uint8_t> d;
    std::string ip;
    uint16_t fromPort = 0;
    for (int guard = 0; guard < 32 && announce.Recv(d, ip, fromPort); ++guard)
    {
        if (!IsDatagram(d, ASK_MAGIC)) continue;
        std::vector<uint8_t> a = Datagram(ANSWER_MAGIC);
        Writer w((MsgType)0);
        w.U16(PROTOCOL_VERSION).Str(PVP_MOD_VERSION).U32(state.gameId).U16(port).Str(state.gameName).Str(state.players[0].name).U8((uint8_t)state.Count()).U8(state.set.slots).U8((uint8_t)state.phase);
        a.insert(a.end(), w.Data().begin() + 1, w.Data().end());
        announce.SendTo(ip, fromPort, a);
    }
}

void Organiser::HostSendState(Peer &p)
{
    if (p.id < 0) return;
    // The pairings as this player needs them: where its fight's host is reached FROM THERE.
    OrgState s = state;
    for (OrgPairing &pr : s.round.pairings)
    {
        if (pr.host == ORG_NOBODY || pr.host == 0) { pr.hostAddr.clear(); continue; } // (the organiser hosts: at the address this player joined)
        const std::string &a = state.players[pr.host].address;
        pr.hostAddr = (Loopback(a) && !Loopback(p.address)) ? std::string() : a; // (the fight host sits on the organiser's PC)
    }
    Writer w((MsgType)OrgMsg::State);
    w.U8((uint8_t)p.id);
    OrgWriteState(w, s);
    p.link.SendFrame(w.Data());
    p.sentRevision = revision;
}

void Organiser::HostDrop(Peer &p, const std::string &why)
{
    p.link.Close();
    p.closing = true;
    if (p.id < 0) return;
    OrgPlayer &pl = state.players[p.id];
    if (state.phase == OrgPhase::Lobby || state.phase == OrgPhase::Draft)
    {
        Log("player " + std::to_string(p.id) + " '" + pl.name + "' is out of the game (" + why + ")");
        pl = OrgPlayer();
        if (state.phase == OrgPhase::Draft)
        {
            // The draft goes on without it.
            bool all = state.Count() >= 2;
            for (const OrgPlayer &q : state.players) if (q.present && q.pick < 0) all = false;
            if (state.Count() < 2) { Log("fewer than two players left: back to the lobby"); BackToLobby(); }
            else if (all) HostBeginRound();
        }
    }
    else
    {
        // In a round its fight has a link of its own; it keeps its place and can come back.
        Log("player " + std::to_string(p.id) + " '" + pl.name + "' lost its line to the organiser (" + why + ") - its place is kept");
        pl.connected = false;
        Changed();
    }
    p.id = -1;
    Changed();
}

void Organiser::HostApplyMe(int id, const std::string &name, uint8_t colour, bool ready)
{
    OrgPlayer &pl = state.players[id];
    if (!pl.present) return;
    std::string n = UniqueName(name, id);
    uint8_t c = OrgAssignColour(UsedColours(id), colour < ORG_MAX_PLAYERS ? colour : pl.colour);
    if (state.phase != OrgPhase::Lobby) { n = pl.name; c = pl.colour; } // names and colours are fixed once the game runs
    bool r = state.phase == OrgPhase::Lobby ? ready : pl.ready;
    if (n == pl.name && c == pl.colour && r == pl.ready) return;
    if (n != pl.name || c != pl.colour) Log("player " + std::to_string(id) + " is '" + n + "', colour " + ORG_PALETTE[c].name);
    if (r != pl.ready) Log("player " + std::to_string(id) + " '" + n + "' " + (r ? "is READY" : "is not ready"));
    pl.name = n; pl.colour = c; pl.ready = r;
    Changed();
}

bool Organiser::HostPick(int id, uint32_t draftNo, int index, std::string *why)
{
    OrgPlayer &pl = state.players[id];
    if (state.phase != OrgPhase::Draft || draftNo != state.draftNo) { if (why) *why = "no draft is on"; return false; }
    if (!pl.present || index < 0 || index >= (int)pl.offers.size()) { if (why) *why = "not one of the ships offered"; return false; }
    if (pl.pick >= 0) { if (why) *why = "already picked"; return false; }
    pl.pick = (int8_t)index;
    pl.ship = pl.offers[index].ship;
    pl.shipValue = pl.offers[index].value;
    pl.scrap = OrgDraftScrap(state.set.scrap, pl.shipValue, state.set.draftReference, state.set.scrapFloor);
    std::string offered;
    for (const OrgOffer &o : pl.offers) offered += (offered.empty() ? "" : ", ") + o.ship + " " + std::to_string(o.value);
    Log("draft: player " + std::to_string(id) + " '" + pl.name + "' takes " + pl.ship + " (value " + std::to_string(pl.shipValue) + "; offered " + offered + ") -> starting scrap " + std::to_string(pl.scrap) +
        " (the host's figure is " + std::to_string(state.set.scrap) + ", the pool's median value " + std::to_string(state.set.draftReference) + ", floor " + std::to_string(state.set.scrapFloor) + ")");
    Changed();
    bool all = true;
    for (const OrgPlayer &q : state.players) if (q.present && q.pick < 0) all = false;
    if (all) HostBeginRound();
    return true;
}

void Organiser::HostBeginRound()
{
    std::vector<int> ids;
    for (int i = 0; i < ORG_MAX_PLAYERS; ++i)
        if (state.players[i].present && !state.players[i].eliminated) ids.push_back(i);
    state.round.number += 1;
    state.round.kind = OrgKindOfRound(state.round.number, state.set);
    state.round.fighting = false;
    state.round.aiLevel = 0;
    state.round.current = ORG_NOBODY;
    state.round.betting = false;
    for (OrgPlayer &pl : state.players) { pl.betOn = ORG_NOBODY; pl.betAmount = 0; pl.betResult = 0; }
    std::string text;
    if (state.round.kind == OrgRoundKind::AI)
    {
        // Everybody against an AI ship of its own, on its own copy: no fight link.
        state.round.pairings.clear();
        for (int id : ids) { OrgPairing p; p.a = (uint8_t)id; p.host = (uint8_t)id; state.round.pairings.push_back(p); }
        int k = 0;
        for (uint32_t r = 1; r <= state.round.number; ++r) if (OrgKindOfRound(r, state.set) == OrgRoundKind::AI) ++k;
        state.round.aiLevel = (uint8_t)OrgAiLevel(k, state.set);
        text = "everybody against the AI (sector level " + std::to_string(state.round.aiLevel) + ")";
    }
    else if (state.round.kind == OrgRoundKind::Tournament)
    {
        // The round-robin tournament (Robert, 2026-12-16): everybody fights everybody once, one fight after another,
        // everybody else betting on each - no ghosts. 3 players: 3 fights; 4: 6. (Fights without a shared player at
        // the same time - "waves" - would keep 5+ players' tournaments short; not yet.)
        state.round.pairings = OrgRoundRobin(ids, seed + state.round.number * 7919u);
        for (OrgPairing &p : state.round.pairings)
        {
            ++state.met[p.a][p.b]; ++state.met[p.b][p.a];
            p.hostAddr = p.host == 0 ? std::string() : state.players[p.host].address;
            text += (text.empty() ? "" : "; ") + std::to_string(p.a) + " v " + std::to_string(p.b);
        }
        if (text.empty()) text = "nobody to fight";
        int k = 0;
        for (uint32_t r = 1; r <= state.round.number; ++r) if (OrgKindOfRound(r, state.set) == OrgRoundKind::AI) ++k;
        state.round.aiLevel = (uint8_t)OrgAiLevel(std::max(1, k), state.set);
    }
    else
    {
        state.round.pairings = OrgMakePairings(ids, state.met, seed + state.round.number * 7919u);
        for (OrgPairing &p : state.round.pairings)
        {
            if (p.b == ORG_NOBODY)
            {
                p.ghost = OrgPickGhost(state, p.a, seed + state.round.number * 31u);
                text += (text.empty() ? "" : "; ") + std::string("player ") + std::to_string(p.a) +
                        (p.ghost != ORG_NOBODY ? " fights the GHOST of " + state.players[p.ghost].name + (state.players[p.ghost].eliminated ? " (eliminated)" : "")
                         : state.round.kind == OrgRoundKind::Tournament ? std::string(" sits this one out (no ship to make a ghost of)") : std::string(" has no opponent: an AI fight"));
                continue;
            }
            ++state.met[p.a][p.b]; ++state.met[p.b][p.a];
            p.hostAddr = p.host == 0 ? std::string() : state.players[p.host].address;
            text += (text.empty() ? "" : "; ") + std::to_string(p.a) + " v " + std::to_string(p.b) + " (player " + std::to_string(p.host) + " hosts the fight)";
        }
        // (an AI fight for a player without an opponent is at the level of the AI round before)
        int k = 0;
        for (uint32_t r = 1; r <= state.round.number; ++r) if (OrgKindOfRound(r, state.set) == OrgRoundKind::AI) ++k;
        state.round.aiLevel = (uint8_t)OrgAiLevel(std::max(1, k), state.set);
    }
    for (int i = 0; i < ORG_MAX_PLAYERS; ++i)
    {
        OrgPlayer &pl = state.players[i];
        if (!pl.present) continue;
        pl.shopSeed = seed + state.round.number * 104729u + (uint32_t)i * 15485863u;
        pl.rerolls = 0;
        pl.watching = ORG_NOBODY; // (the fights watched are over)
    }
    // The shop phase: shopSeconds to buy (the first round: to upgrade), then GO.
    state.round.msLeft = (int32_t)state.set.shopSeconds * 1000;
    phaseEndsAt = NowMs() + (uint64_t)state.round.msLeft;
    state.phase = OrgPhase::Playing;
    static const char *kinds[4] = { "PvP", "AI", "shop", "tournament" };
    Log("round " + OrgRoundLabel(state, " of ") + (state.set.lastStanding ? " (until one is left, " : " (") + kinds[(int)state.round.kind & 3] + "): " + text +
        "; the shop closes in " + std::to_string(state.set.shopSeconds) + " s");
    Changed();
}

void Organiser::FightsStarted(const std::vector<std::pair<int, int32_t>> &scrapLeft)
{
    if (role != Role::Host || state.phase != OrgPhase::Playing || state.round.fighting) return;
    std::string text;
    for (const auto &sl : scrapLeft)
    {
        if (sl.first < 0 || sl.first >= ORG_MAX_PLAYERS || !state.players[sl.first].present) continue;
        state.players[sl.first].scrap = std::max(0, sl.second);
        text += (text.empty() ? "" : ", ") + std::to_string(sl.first) + ": " + std::to_string(sl.second);
    }
    state.round.fighting = true;
    state.round.msLeft = (int32_t)state.set.fightSeconds * 1000;
    phaseEndsAt = NowMs() + (uint64_t)state.round.msLeft;
    Log("round " + std::to_string(state.round.number) + ": GO - " + (state.round.kind == OrgRoundKind::Tournament ? std::string("the tournament: its fights one after another") : "the fights are on (" + std::to_string(state.set.fightSeconds) + " s limit)") + "; scrap left " + text);
    Changed();
    // A player whose line is down at GO: its ghost fights for it (its opponent's copy flies it).
    if (state.round.kind != OrgRoundKind::AI)
        for (OrgPairing &p : state.round.pairings)
        {
            if (p.b == ORG_NOBODY || p.done) continue;
            bool aIn = state.players[p.a].connected, bIn = state.players[p.b].connected;
            if (aIn == bIn) continue;
            uint8_t gone = aIn ? p.b : p.a, here = aIn ? p.a : p.b;
            if (state.players[gone].loadout.empty() || state.players[gone].ship.empty()) continue; // (nothing to copy: the backstop settles it)
            p.a = here; p.b = ORG_NOBODY; p.host = here; p.hostAddr.clear(); p.hostPort = 0;
            p.ghost = gone; p.ghostStands = true;
            Log("round " + std::to_string(state.round.number) + ": player " + std::to_string(gone) + " '" + state.players[gone].name + "' has no line - its GHOST fights player " + std::to_string(here) + " for it");
            Changed();
        }
    if (state.round.kind == OrgRoundKind::Tournament)
    {
        // A player without an opponent and without a ghost to fight sits the tournament out (no AI fight in it).
        for (OrgPairing &p : state.round.pairings) if (p.b == ORG_NOBODY && p.ghost == ORG_NOBODY) { p.done = true; p.winner = ORG_NOBODY; }
        HostNextTournamentFight();
    }
}

// The tournament: the next fight that hasn't been fought - first the betting, then the fight; none left: the round is over.
void Organiser::HostNextTournamentFight()
{
    state.round.current = ORG_NOBODY;
    for (size_t i = 0; i < state.round.pairings.size(); ++i)
        if (!state.round.pairings[i].done) { state.round.current = (uint8_t)i; break; }
    if (state.round.current == ORG_NOBODY) { state.round.betting = false; HostEndRound(); return; }
    for (OrgPlayer &pl : state.players) { pl.betOn = ORG_NOBODY; pl.betAmount = 0; }
    const OrgPairing &p = state.round.pairings[state.round.current];
    state.round.betting = true;
    state.round.msLeft = (int32_t)state.set.betSeconds * 1000;
    phaseEndsAt = NowMs() + (uint64_t)state.round.msLeft;
    Log("tournament: fight " + std::to_string(state.round.current + 1) + " of " + std::to_string(state.round.pairings.size()) + ": " + state.players[p.a].name + " v " +
        (p.b != ORG_NOBODY ? state.players[p.b].name : p.ghost != ORG_NOBODY ? "the GHOST of " + state.players[p.ghost].name : std::string("nobody")) +
        " - " + std::to_string(state.set.betSeconds) + " s to bet");
    Changed();
}

bool Organiser::HostBet(int id, uint32_t round, int fight, int on, int32_t amount, std::string *why)
{
    auto no = [why](const char *w) { if (why) *why = w; return false; };
    if (id < 0 || id >= ORG_MAX_PLAYERS || !state.players[id].present) return no("no such player");
    if (state.phase != OrgPhase::Playing || state.round.kind != OrgRoundKind::Tournament || !state.round.betting || round != state.round.number || fight != state.round.current)
        return no("betting is closed");
    const OrgPairing &p = state.round.pairings[state.round.current];
    OrgPlayer &pl = state.players[id];
    if (pl.eliminated) return no("you are out of the game");
    if (id == p.a || id == p.b || (p.ghostStands && id == p.ghost)) return no("you can't bet on your own fight");
    if (amount <= 0)
    {
        if (pl.betOn != ORG_NOBODY) Log("tournament: player " + std::to_string(id) + " '" + pl.name + "' takes its bet back"); // (2026-12-15: bets vanished without a trace)
        pl.betOn = ORG_NOBODY; pl.betAmount = 0; Changed(); return true;
    }
    int other = p.b != ORG_NOBODY ? (int)p.b : (int)p.ghost;
    if (on != p.a || on < 0) { if (on != other || other == ORG_NOBODY) return no("bet on one of the two fighting"); }
    if (amount > pl.scrap) return no("you don't have that much scrap");
    pl.betOn = (uint8_t)on;
    pl.betAmount = amount;
    Log("tournament: player " + std::to_string(id) + " '" + pl.name + "' bets " + std::to_string(amount) + " scrap on " + state.players[on].name);
    Changed();
    return true;
}

bool Organiser::PlaceBet(int on, int32_t amount, std::string *why)
{
    if (!InGame()) { if (why) *why = "not in a game"; return false; }
    if (role == Role::Host) return HostBet(0, state.round.number, state.round.current, on, amount, why);
    link.SendFrame(Writer((MsgType)OrgMsg::Bet).U32(state.round.number).U8(state.round.current).U8((uint8_t)(on < 0 ? ORG_NOBODY : on)).I32(amount).Data());
    return true;
}

// The organiser's clock: the countdown everybody sees, and the backstop for a fight nobody reports.
void Organiser::HostTickRound(uint64_t now)
{
    if (state.phase != OrgPhase::Playing) return;
    int32_t left = phaseEndsAt > now ? (int32_t)(phaseEndsAt - now) : 0;
    // (sent once a second: the shown countdown, not a stream)
    if (left / 1000 != state.round.msLeft / 1000 || (left == 0) != (state.round.msLeft == 0)) { state.round.msLeft = left; Changed(); }
    if (!state.round.fighting) return; // (GO at 0 is the shop's: PvpLobby.cpp gives it)
    bool tournament = state.round.kind == OrgRoundKind::Tournament;
    if (tournament && state.round.betting)
    {
        if (left > 0) return;
        // Betting is over: the fight.
        state.round.betting = false;
        state.round.msLeft = (int32_t)state.set.fightSeconds * 1000;
        phaseEndsAt = now + (uint64_t)state.round.msLeft;
        std::string bets;
        for (int i = 0; i < ORG_MAX_PLAYERS; ++i)
            if (state.players[i].present && state.players[i].betOn != ORG_NOBODY) bets += (bets.empty() ? "" : ", ") + state.players[i].name + " " + std::to_string(state.players[i].betAmount) + " on " + state.players[state.players[i].betOn].name;
        Log("tournament: betting closed (" + (bets.empty() ? std::string("no bets") : bets) + ") - the fight begins");
        Changed();
        return;
    }
    // Thirty seconds past the limit a fight nobody reported is settled here: a player whose line is down loses,
    // otherwise nobody wins it.
    if (now < phaseEndsAt + 600000) return; // (sudden death ends a fight by itself; this is for a fight nobody reports)
    bool any = false;
    for (size_t pi = 0; pi < state.round.pairings.size(); ++pi)
    {
        OrgPairing &p = state.round.pairings[pi];
        if (p.done || (tournament && pi != state.round.current)) continue;
        bool aIn = state.players[p.a].connected, bIn = p.b == ORG_NOBODY || state.players[p.b].connected;
        uint8_t w = ORG_NOBODY;
        if (p.b == ORG_NOBODY) w = aIn ? ORG_NOBODY : ORG_AI;
        else if (aIn && !bIn) w = p.a;
        else if (bIn && !aIn) w = p.b;
        Log("round " + std::to_string(state.round.number) + ": fight of player " + std::to_string(p.a) + (p.b == ORG_NOBODY ? std::string(" against the AI") : " v " + std::to_string(p.b)) +
            " not reported 10 min into sudden death - settled: " + (w == ORG_NOBODY ? std::string("no winner") : w == ORG_AI ? std::string("the AI wins") : "player " + std::to_string(w) + " wins"));
        p.done = true;
        p.winner = w;
        any = true;
    }
    if (any && tournament) { SettleTournamentFight(); return; }
    if (any) HostEndRound();
}

void Organiser::HostEndRound()
{
    OrgRound &rd = state.round;
    for (OrgPlayer &pl : state.players) { pl.lastDamage = 0; pl.lastIncome = 0; pl.incBase = pl.incWin = pl.incStreak = pl.incPrize = pl.incInterest = 0; }
    if (rd.kind == OrgRoundKind::Tournament)
    {
        // The round-robin tournament: several fights each. The round's income once (base, interest on what was
        // kept), the win bonus and the tournament's prize for every fight won; wins, losses and streaks fight by
        // fight. No meta HP is lost in the tournament.
        for (int id = 0; id < ORG_MAX_PLAYERS; ++id)
        {
            OrgPlayer &pl = state.players[id];
            if (!pl.present) continue;
            int32_t kept = std::max(0, pl.scrap);
            OrgIncomeParts sum;
            bool any = false;
            for (const OrgPairing &p : rd.pairings)
            {
                uint8_t second = p.b != ORG_NOBODY ? p.b : (p.ghostStands ? p.ghost : ORG_NOBODY);
                if (p.a != id && second != id) continue;
                if (!any) { sum = OrgIncomeFor(state.set, false, 0, 0, true, kept, true); any = true; } // (base + interest, once)
                if (p.winner == ORG_NOBODY) continue;
                bool won = p.winner != ORG_BOTH && (p.winner == id || (id == second && p.b == ORG_NOBODY && p.winner == ORG_AI));
                if (won) { ++pl.wins; ++pl.winStreak; pl.lossStreak = 0; }
                else { ++pl.losses; ++pl.lossStreak; pl.winStreak = 0; }
                OrgIncomeParts f = OrgIncomeFor(state.set, won, pl.winStreak, pl.lossStreak, true, 0);
                sum.win += f.win; sum.prize += f.prize; sum.streak += f.streak;
            }
            if (!any) continue;
            pl.incBase = sum.base; pl.incWin = sum.win; pl.incStreak = sum.streak; pl.incPrize = sum.prize; pl.incInterest = sum.interest;
            pl.incRound = (uint16_t)rd.number;
            pl.lastIncome = sum.Total();
            pl.scrap += pl.lastIncome;
        }
    }
    else
    for (const OrgPairing &p : rd.pairings)
    {
        // (a ghost that stands in for a player: that player's result - a ghost win is reported as ORG_AI)
        uint8_t second = p.b != ORG_NOBODY ? p.b : (p.ghostStands ? p.ghost : ORG_NOBODY);
        for (uint8_t who : { p.a, second })
        {
            if (who == ORG_NOBODY) continue;
            OrgPlayer &pl = state.players[who];
            // (interest on what it kept: its scrap now, before this round's income - what was left at GO, and bets)
            int32_t kept = std::max(0, pl.scrap);
            auto pay = [&](const OrgIncomeParts &in) {
                pl.incBase = in.base; pl.incWin = in.win; pl.incStreak = in.streak; pl.incPrize = in.prize; pl.incInterest = in.interest;
                pl.incRound = (uint16_t)rd.number;
                pl.lastIncome = in.Total();
                pl.scrap += pl.lastIncome;
            };
            if (p.winner == ORG_NOBODY) { pay(OrgIncomeFor(state.set, false, 0, 0, false, kept, true)); continue; } // (no winner: base income, streaks untouched)
            bool won = p.winner != ORG_BOTH && (p.winner == who || (who == second && p.b == ORG_NOBODY && p.winner == ORG_AI));
            if (won) { ++pl.wins; ++pl.winStreak; pl.lossStreak = 0; }
            else { ++pl.losses; ++pl.lossStreak; pl.winStreak = 0; }
            pay(OrgIncomeFor(state.set, won, pl.winStreak, pl.lossStreak, rd.kind == OrgRoundKind::Tournament, kept));
            if (!won)
            {
                int32_t dmg = OrgScaledDamage(OrgLossDamage(rd.number, rd.kind), p.stomp);
                // A loss to an AI ship (an AI round, or a left-over player's AI fight with no ghost to copy) hurts the
                // same, but can't deal the final blow: it leaves at least 1 meta HP. A GHOST counts as a player and
                // can eliminate, as in TFT / Battlegrounds (Robert, 2026-12-03).
                bool toAi = p.b == ORG_NOBODY && who == p.a && p.ghost == ORG_NOBODY;
                int32_t hp = pl.metaHp - dmg;
                if (toAi && hp < 1) hp = std::min(pl.metaHp, (int32_t)1);
                pl.lastDamage = pl.metaHp - hp;
                pl.metaHp = hp;
            }
        }
    }
    // Elimination: everybody at 0 this round goes out together; they share the place below the players still in.
    std::vector<int> out;
    for (int i = 0; i < ORG_MAX_PLAYERS; ++i)
    {
        OrgPlayer &pl = state.players[i];
        if (pl.present && !pl.eliminated && pl.metaHp <= 0) out.push_back(i);
    }
    int alive = 0;
    for (const OrgPlayer &pl : state.players) if (pl.present && !pl.eliminated) ++alive;
    int stillIn = alive - (int)out.size();
    for (int id : out)
    {
        OrgPlayer &pl = state.players[id];
        pl.eliminated = true;
        pl.place = (uint8_t)(stillIn + 1);
        Log("round " + std::to_string(rd.number) + ": player " + std::to_string(id) + " '" + pl.name + "' is out of meta HP - eliminated, place " + std::to_string(pl.place));
    }
    std::string text;
    for (int i = 0; i < ORG_MAX_PLAYERS; ++i)
    {
        const OrgPlayer &pl = state.players[i];
        if (!pl.present) continue;
        text += (text.empty() ? "" : "; ") + std::to_string(i) + " '" + pl.name + "' HP " + std::to_string(pl.metaHp) + " (-" + std::to_string(pl.lastDamage) + "), scrap " +
                std::to_string(pl.scrap) + " (+" + std::to_string(pl.lastIncome) + ")" + (pl.eliminated ? " OUT" : "");
    }
    Log("round " + std::to_string(rd.number) + " is over: " + text);
    if (stillIn <= 1 || (!state.set.lastStanding && rd.number >= state.set.rounds) || rd.number >= 250)
    {
        std::vector<int> order = OrgStandings(state);
        int place = 0;
        for (int id : order)
        {
            ++place;
            if (!state.players[id].eliminated) state.players[id].place = (uint8_t)place;
        }
        state.winner = order.empty() ? ORG_NOBODY : (uint8_t)order[0];
        state.phase = OrgPhase::Over;
        rd.msLeft = -1;
        for (OrgPlayer &pl : state.players) pl.ready = false;
        Log(std::string("the game is over") + (stillIn <= 1 ? " (one player left)" : state.set.lastStanding ? std::string(" (250 rounds: the limit)") : " (all " + std::to_string(state.set.rounds) + " rounds played)") + ": " +
            (state.winner == ORG_NOBODY ? std::string("no winner") : "player " + std::to_string(state.winner) + " '" + state.players[state.winner].name + "' wins"));
        Changed();
        return;
    }
    HostBeginRound();
}

void Organiser::HostListening(int id, uint32_t round, uint16_t fightPort)
{
    if (round != state.round.number) return;
    for (OrgPairing &p : state.round.pairings)
        if (p.host == id && p.b != ORG_NOBODY && p.hostPort != fightPort)
        {
            p.hostPort = fightPort;
            Log("round " + std::to_string(round) + ": player " + std::to_string(id) + " hosts its fight on port " + std::to_string(fightPort));
            Changed();
        }
}

void Organiser::HostResult(int id, uint32_t round, uint8_t winner, int32_t missiles, int32_t droneParts, int stomp, int32_t oppMissiles, int32_t oppDroneParts)
{
    if (round != state.round.number || state.phase != OrgPhase::Playing) return;
    if (id >= 0 && id < ORG_MAX_PLAYERS && state.players[id].present && missiles >= 0)
    {
        // What the reporter has left after its fight: the reset to its loadout keeps these (no free refill).
        state.players[id].missiles = missiles;
        state.players[id].droneParts = std::max(0, droneParts);
    }
    bool tournament = state.round.kind == OrgRoundKind::Tournament;
    for (size_t pi = 0; pi < state.round.pairings.size(); ++pi)
    {
        OrgPairing &p = state.round.pairings[pi];
        if (p.a != id && p.b != id) continue;
        if (tournament && pi != state.round.current) continue; // (a player has several fights in it: only the one that is on)
        if (tournament && state.round.betting) return;
        bool ai = p.b == ORG_NOBODY;
        if (p.done) { if (p.winner != winner) Log("round " + std::to_string(round) + ": player " + std::to_string(id) + " reports winner " + std::to_string(winner) + ", but " + std::to_string(p.winner) + " is already recorded (the first report stands)"); return; }
        if (winner == ORG_BOTH && ai) winner = ORG_AI; // (both down against the AI: the player lost)
        if (ai ? (winner != p.a && winner != ORG_AI && winner != ORG_NOBODY) : (winner != p.a && winner != p.b && winner != ORG_NOBODY && winner != ORG_BOTH)) return;
        p.done = true;
        p.winner = winner;
        p.stomp = (uint16_t)std::max(0, std::min(1000, stomp));
        // What the opponent has left, as the reporter's copy saw it (both ships' stock is synced): the first report
        // closes the fight, and the other fighter's copy never reported - its missiles and drone parts stayed those
        // of an earlier round, and what it bought in this round's shop was lost (2026-12-16 test: Ann's 4 parts -> 0).
        int other = ai ? -1 : (p.a == id ? (int)p.b : (int)p.a);
        if (other >= 0 && other < ORG_MAX_PLAYERS && state.players[other].present && oppMissiles >= 0)
        {
            state.players[other].missiles = oppMissiles;
            state.players[other].droneParts = std::max(0, oppDroneParts);
        }
        Log("round " + std::to_string(round) + ": fight " + std::to_string(p.a) + (ai ? std::string(" v AI") : " v " + std::to_string(p.b)) + " - stomp " + std::to_string(p.stomp / 10) + "% - " +
            (winner == ORG_NOBODY ? std::string("no winner") : winner == ORG_BOTH ? std::string("both ships went down: both lose") : winner == ORG_AI ? std::string("the AI won") : "player " + std::to_string(winner) + " '" + state.players[winner].name + "' won") +
            " (reported by player " + std::to_string(id) + (missiles >= 0 ? ", who has " + std::to_string(missiles) + " missiles and " + std::to_string(droneParts) + " drone parts left" : std::string()) +
            (other >= 0 && oppMissiles >= 0 ? "; player " + std::to_string(other) + " has " + std::to_string(oppMissiles) + " and " + std::to_string(std::max(0, oppDroneParts)) : std::string()) + ")");
        Changed();
    }
    if (tournament)
    {
        if (state.round.current < state.round.pairings.size() && state.round.pairings[state.round.current].done) SettleTournamentFight();
        return;
    }
    bool all = true;
    for (const OrgPairing &p : state.round.pairings) if (!p.done) all = false;
    if (all) HostEndRound();
}

// The tournament fight that is on has a result: its bets are paid, then the next fight.
void Organiser::SettleTournamentFight()
{
    const OrgPairing &p = state.round.pairings[state.round.current];
    std::vector<OrgStake> stakes;
    for (int i = 0; i < ORG_MAX_PLAYERS; ++i)
        if (state.players[i].present && state.players[i].betOn != ORG_NOBODY && state.players[i].betAmount > 0)
            stakes.push_back(OrgStake{ i, state.players[i].betOn, std::min(state.players[i].betAmount, std::max(0, state.players[i].scrap)) });
    int winner = p.winner == ORG_AI && p.ghost != ORG_NOBODY ? (int)p.ghost : p.winner == ORG_NOBODY || p.winner == ORG_AI || p.winner == ORG_BOTH ? -1 : (int)p.winner;
    std::string text;
    for (const auto &r : OrgSettleBets(stakes, winner))
    {
        OrgPlayer &pl = state.players[r.first];
        pl.scrap += r.second;
        pl.betResult = r.second;
        text += (text.empty() ? "" : ", ") + pl.name + " " + (r.second >= 0 ? "+" : "") + std::to_string(r.second);
    }
    Log("tournament: fight " + std::to_string(state.round.current + 1) + " is over; bets paid: " + (text.empty() ? std::string("none") : text));
    Changed();
    HostNextTournamentFight();
}

void Organiser::HostHandle(Peer &p, const std::vector<uint8_t> &frame)
{
    Reader r(frame);
    OrgMsg type = (OrgMsg)r.U8();
    if (p.id < 0)
    {
        if (type != OrgMsg::Join) return;
        uint32_t magic = r.U32();
        uint16_t version = r.U16();
        HelloInfo theirs;
        bool ok = DecodeHello(r, theirs);
        std::string name = r.Str();
        uint8_t colour = r.U8();
        uint32_t rejoinGame = r.U32();
        int rejoinId = (int)r.U8() - 1;
        std::string reason;
        if (magic != ORG_MAGIC || !ok || !r.Ok()) reason = "the other program is not FTL PvP (or a much older build)";
        else if (version != ORG_PROTOCOL_VERSION) reason = "organiser protocol mismatch (the host has " + std::to_string(ORG_PROTOCOL_VERSION) + ", you " + std::to_string(version) + ") - everyone needs the same PvP build";
        else reason = CheckCompatible(me.hello, theirs);
        int id = -1;
        if (reason.empty())
        {
            if (rejoinGame == state.gameId && rejoinId > 0 && rejoinId < ORG_MAX_PLAYERS && state.players[rejoinId].present && !state.players[rejoinId].connected && !PeerOf(rejoinId))
                id = rejoinId; // back after a dropped line
            else if (state.phase != OrgPhase::Lobby) reason = "the game has already started";
            else
            {
                for (int i = 1; i < state.set.slots && i < ORG_MAX_PLAYERS && id < 0; ++i) if (!state.players[i].present) id = i;
                if (id < 0) reason = "the game is full";
            }
        }
        if (!reason.empty())
        {
            Log("refused " + p.address + " '" + name + "': " + reason);
            p.link.SendFrame(Writer((MsgType)OrgMsg::Refuse).Str(reason).Data());
            p.link.Poll();
            p.closing = true;
            return;
        }
        p.id = id;
        OrgPlayer &pl = state.players[id];
        bool back = pl.present;
        if (!back)
        {
            pl = OrgPlayer();
            pl.present = true;
            pl.name = UniqueName(name, id);
            pl.colour = OrgAssignColour(UsedColours(id), colour);
        }
        pl.connected = true;
        pl.address = p.address;
        Log(std::string(back ? "player " + std::to_string(id) + " '" + pl.name + "' is back" : "player " + std::to_string(id) + " '" + pl.name + "' joined") + " from " + p.address + ", colour " + ORG_PALETTE[pl.colour].name);
        p.link.SendFrame(Writer((MsgType)OrgMsg::Welcome).U8((uint8_t)id).U32(state.gameId).Data());
        Changed();
        return;
    }
    switch (type)
    {
    case OrgMsg::Me:
    {
        std::string name = r.Str();
        uint8_t colour = r.U8();
        bool ready = r.U8() != 0;
        if (r.Ok()) HostApplyMe(p.id, name, colour, ready);
        break;
    }
    case OrgMsg::Pick:
    {
        uint32_t draftNo = r.U32();
        int index = r.U8();
        if (r.Ok()) HostPick(p.id, draftNo, index, nullptr);
        break;
    }
    case OrgMsg::Listening:
    {
        uint32_t round = r.U32();
        uint16_t fp = r.U16();
        if (r.Ok()) HostListening(p.id, round, fp);
        break;
    }
    case OrgMsg::Result:
    {
        uint32_t round = r.U32();
        uint8_t winner = r.U8();
        int32_t missiles = r.I32(), droneParts = r.I32();
        int stomp = r.U16();
        int32_t oppMissiles = r.I32(), oppParts = r.I32();
        if (r.Ok()) HostResult(p.id, round, winner, missiles, droneParts, stomp, oppMissiles, oppParts);
        break;
    }
    case OrgMsg::Lobby:
    {
        LobbyMsg m;
        m.frame.assign(frame.begin() + 1, frame.end());
        m.from = p.id;
        if (lobbyIn.size() < 4000) lobbyIn.push_back(m);
        break;
    }
    case OrgMsg::Leave:
        HostDrop(p, "left: " + r.Str());
        break;
    case OrgMsg::Watch:
    {
        uint8_t t = r.U8();
        if (!r.Ok()) break;
        OrgPlayer &me = state.players[p.id];
        if (t != ORG_NOBODY && (t >= ORG_MAX_PLAYERS || !state.players[t].present || t == p.id)) t = ORG_NOBODY;
        if (me.watching != t) { me.watching = t; p.needKey = true; Log("player " + std::to_string(p.id) + (t == ORG_NOBODY ? std::string(" stops watching") : " watches player " + std::to_string(t) + "'s fight")); Changed(); }
        break;
    }
    case OrgMsg::Bet:
    {
        uint32_t round = r.U32();
        int fight = r.U8(), on = r.U8();
        int32_t amount = r.I32();
        std::string why;
        if (r.Ok() && !HostBet(p.id, round, fight, on == ORG_NOBODY ? -1 : on, amount, &why)) Log("player " + std::to_string(p.id) + "'s bet refused: " + why);
        break;
    }
    case OrgMsg::Picture:
    {
        bool key = r.U8() != 0;
        if (!r.Ok()) break;
        std::vector<uint8_t> payload(frame.begin() + 2, frame.end());
        HostPicture(p.id, payload, key);
        break;
    }
    case OrgMsg::Ping:
    {
        uint64_t t = r.U64();
        p.link.SendFrame(Writer((MsgType)OrgMsg::Pong).U64(t).Data());
        break;
    }
    default: break;
    }
}

void Organiser::TickHost(uint64_t now)
{
    HostTickRound(now);
    intptr_t s;
    std::string from;
    while (listener.Accept(s, from))
    {
        std::unique_ptr<Peer> p(new Peer());
        if (!p->link.Adopt(s, from)) continue;
        p->address = from;
        p->since = p->heard = now;
        peers.push_back(std::move(p));
    }
    AnswerQueries();
    for (auto &pp : peers)
    {
        Peer &p = *pp;
        if (p.closing) continue;
        p.link.Poll();
        std::vector<uint8_t> frame;
        while (!p.closing && p.link.PopFrame(frame))
        {
            p.heard = now;
            if (!frame.empty()) HostHandle(p, frame);
        }
        if (p.closing) continue;
        if (p.link.GetState() != Transport::State::Connected) { HostDrop(p, "connection lost"); continue; }
        if (p.id < 0 && now - p.since > ORG_JOIN_MS) { p.closing = true; continue; }
        if (p.id >= 0 && now - p.heard > ORG_SILENCE_MS) { HostDrop(p, "stopped responding"); continue; }
    }
    for (auto &pp : peers)
    {
        Peer &p = *pp;
        if (p.closing || p.id < 0) continue;
        if (p.sentRevision != revision) HostSendState(p);
        p.link.Poll();
    }
    for (size_t i = 0; i < peers.size();)
    {
        if (peers[i]->closing) { peers[i]->link.Poll(); peers.erase(peers.begin() + (long)i); }
        else ++i;
    }
}

// ---- client

void Organiser::ClientHandle(const std::vector<uint8_t> &frame)
{
    Reader r(frame);
    OrgMsg type = (OrgMsg)r.U8();
    switch (type)
    {
    case OrgMsg::Welcome:
    {
        int id = r.U8();
        uint32_t game = r.U32();
        if (!r.Ok() || id <= 0 || id >= ORG_MAX_PLAYERS) return;
        myId = id;
        state.gameId = game;
        Log("in game " + std::to_string(game) + " as player " + std::to_string(id));
        Changed();
        break;
    }
    case OrgMsg::Refuse:
    {
        std::string why = r.Str();
        Log("out of the game: " + why);
        Reset();
        problem = why;
        break;
    }
    case OrgMsg::State:
    {
        int id = r.U8();
        OrgState s;
        if (!OrgReadState(r, s)) { Log("malformed game state from the organiser"); return; }
        if (id != myId) return;
        if (s.phase != state.phase) Log("the game is now: " + std::string(OrgPhaseName(s.phase)));
        state = s;
        Changed();
        break;
    }
    case OrgMsg::Lobby:
    {
        LobbyMsg m;
        m.frame.assign(frame.begin() + 1, frame.end());
        m.from = 0;
        if (lobbyIn.size() < 4000) lobbyIn.push_back(m);
        break;
    }
    case OrgMsg::Pong:
    {
        uint64_t t = r.U64();
        if (r.Ok()) pingMs = (int)(NowMs() - t);
        break;
    }
    case OrgMsg::Picture:
    {
        int from = r.U8();
        bool key = r.U8() != 0;
        if (!r.Ok()) break;
        if (picturesNeedKey && !key) break;
        picturesNeedKey = false;
        LobbyMsg m;
        m.frame.assign(frame.begin() + 3, frame.end());
        m.from = from;
        m.key = key;
        if (picturesIn.size() >= PICTURES_KEPT) { picturesIn.clear(); picturesNeedKey = true; break; } // (not taken fast enough: start again at a key one)
        picturesIn.push_back(m);
        break;
    }
    default: break;
    }
}

// ---- spectating

void Organiser::Watch(int target)
{
    if (!InGame()) return;
    uint8_t t = target < 0 || target >= ORG_MAX_PLAYERS ? ORG_NOBODY : (uint8_t)target;
    picturesIn.clear();
    picturesNeedKey = true;
    if (role == Role::Host)
    {
        if (state.players[0].watching != t) { state.players[0].watching = t; Log(t == ORG_NOBODY ? std::string("player 0 stops watching") : "player 0 watches player " + std::to_string(t) + "'s fight"); Changed(); }
        return;
    }
    link.SendFrame(Writer((MsgType)OrgMsg::Watch).U8(t).Data());
}

bool Organiser::Watched(int id) const
{
    for (const OrgPlayer &p : state.players) if (p.present && p.watching == id && p.connected) return true;
    if (role == Role::Host && state.players[0].watching == id) return true;
    return false;
}

bool Organiser::FightWatched(int id) const
{
    if (Watched(id)) return true;
    int other = state.OpponentOf(id);
    return other >= 0 && Watched(other);
}

void Organiser::SendPicture(const std::vector<uint8_t> &payload, bool key)
{
    if (!InGame()) return;
    if (role == Role::Host) { HostPicture(0, payload, key); return; }
    if (link.PendingBytes() > 1024 * 1024) return; // (our own line is slow: this picture is dropped; the next key one restarts it)
    Writer w((MsgType)OrgMsg::Picture);
    w.U8(key ? 1 : 0);
    std::vector<uint8_t> out = w.Data();
    out.insert(out.end(), payload.begin(), payload.end());
    link.SendFrame(out);
}

void Organiser::HostPicture(int from, const std::vector<uint8_t> &payload, bool key)
{
    if (from < 0 || from >= ORG_MAX_PLAYERS) return;
    std::vector<uint8_t> out;
    out.push_back((uint8_t)OrgMsg::Picture);
    out.push_back((uint8_t)from);
    out.push_back(key ? 1 : 0);
    out.insert(out.end(), payload.begin(), payload.end());
    // The fight's host sends; whoever watches either of the fight's two players gets it.
    int other = state.OpponentOf(from);
    auto watches = [&](int w) { return w == from || (other >= 0 && w == other); };
    for (auto &pp : peers)
    {
        Peer &p = *pp;
        if (p.closing || p.id <= 0 || !watches(state.players[p.id].watching)) continue;
        if (p.link.PendingBytes() > 768 * 1024) { p.needKey = true; continue; } // (a slow line: dropped, restarted at the next key picture)
        if (p.needKey && !key) continue;
        p.needKey = false;
        p.link.SendFrame(out);
    }
    if (watches(state.players[0].watching) && from != 0)
    {
        if (picturesNeedKey && !key) return;
        picturesNeedKey = false;
        LobbyMsg m;
        m.frame = payload;
        m.from = from;
        m.key = key;
        if (picturesIn.size() >= PICTURES_KEPT) { picturesIn.clear(); picturesNeedKey = true; return; }
        picturesIn.push_back(m);
    }
}

bool Organiser::PopPicture(int &from, std::vector<uint8_t> &payload)
{
    bool key;
    return PopPicture(from, payload, key);
}

bool Organiser::PopPicture(int &from, std::vector<uint8_t> &payload, bool &key)
{
    if (picturesIn.empty()) return false;
    payload = std::move(picturesIn.front().frame);
    from = picturesIn.front().from;
    key = picturesIn.front().key;
    picturesIn.erase(picturesIn.begin());
    return true;
}

void Organiser::TickClient(uint64_t now)
{
    link.Poll();
    if (link.GetState() == Transport::State::Connected)
    {
        if (!sentJoin)
        {
            sentJoin = true;
            heard = now;
            Writer w((MsgType)OrgMsg::Join);
            w.U32(ORG_MAGIC).U16(ORG_PROTOCOL_VERSION);
            std::vector<uint8_t> hello = EncodeHello(me.hello);
            for (size_t i = 1; i < hello.size(); ++i) w.U8(hello[i]);
            w.Str(wantName).U8(wantColour).U32(state.gameId).U8((uint8_t)(myId + 1));
            link.SendFrame(w.Data());
        }
        std::vector<uint8_t> frame;
        while (role == Role::Client && link.PopFrame(frame))
        {
            heard = now;
            if (!frame.empty()) ClientHandle(frame);
        }
        if (role != Role::Client) return;
        if (now - lastPing > ORG_PING_MS)
        {
            lastPing = now;
            link.SendFrame(Writer((MsgType)OrgMsg::Ping).U64(now).Data());
        }
        if (now - heard > ORG_SILENCE_MS) link.Close();
        else { link.Poll(); return; }
    }
    if (link.GetState() == Transport::State::Connecting)
    {
        if (now - since > ORG_JOIN_MS && myId < 0) { Reset(); problem = "nobody answers at " + hostAddress + ":" + std::to_string(port); Log(problem); }
        else if (myId >= 0 && now - lastPing > 5000) link.Close(); // (a call back into a running game that goes nowhere: try again)
        return;
    }
    // The line is down. A refusal may still be waiting to be read.
    std::vector<uint8_t> frame;
    while (role == Role::Client && link.PopFrame(frame)) if (!frame.empty()) ClientHandle(frame);
    if (role != Role::Client) return;
    bool midGame = myId >= 0 && state.phase != OrgPhase::Lobby;
    if (!midGame)
    {
        std::string why = myId < 0 ? "could not reach the game at " + hostAddress + ":" + std::to_string(port) : "lost the connection to the host";
        Reset();
        problem = why;
        Log(why);
        return;
    }
    // In a running game: keep calling, our place is kept.
    if (sentJoin) { sentJoin = false; since = now; lastPing = now; Log("lost the line to the organiser - calling again"); Changed(); }
    if (now - since > ORG_REJOIN_MS) { Reset(); problem = "lost the connection to the host"; Log(problem); return; }
    if (now - lastPing > 2000 || link.GetState() == Transport::State::Idle)
    {
        lastPing = now;
        link.Connect(hostAddress, port);
    }
}

// ---- what a player does

void Organiser::SetName(const std::string &name)
{
    wantName = CleanOrgName(name);
    if (role == Role::Host) HostApplyMe(0, wantName, wantColour, wantReady);
    else if (InGame()) link.SendFrame(Writer((MsgType)OrgMsg::Me).Str(wantName).U8(wantColour).U8(wantReady ? 1 : 0).Data());
}

void Organiser::SetColour(uint8_t colour)
{
    wantColour = (uint8_t)(colour % ORG_MAX_PLAYERS);
    if (role == Role::Host) HostApplyMe(0, wantName, wantColour, wantReady);
    else if (InGame()) link.SendFrame(Writer((MsgType)OrgMsg::Me).Str(wantName).U8(wantColour).U8(wantReady ? 1 : 0).Data());
}

void Organiser::SetReady(bool ready)
{
    wantReady = ready;
    if (!InGame()) return;
    // (the colour a player has may not be the one it asked for: keep what it was given)
    wantColour = Me().colour;
    wantName = Me().name;
    if (role == Role::Host) HostApplyMe(0, wantName, wantColour, wantReady);
    else link.SendFrame(Writer((MsgType)OrgMsg::Me).Str(wantName).U8(wantColour).U8(wantReady ? 1 : 0).Data());
}

bool Organiser::PickShip(int index, std::string *why)
{
    if (!InGame() || state.phase != OrgPhase::Draft) { if (why) *why = "no draft is on"; return false; }
    if (index < 0 || index >= (int)Me().offers.size()) { if (why) *why = "not one of the ships offered"; return false; }
    if (Me().pick >= 0) { if (why) *why = "already picked"; return false; }
    if (role == Role::Host) return HostPick(0, state.draftNo, index, why);
    link.SendFrame(Writer((MsgType)OrgMsg::Pick).U32(state.draftNo).U8((uint8_t)index).Data());
    return true;
}

void Organiser::ReportListening(uint32_t round, uint16_t fightPort)
{
    if (!InGame()) return;
    if (role == Role::Host) HostListening(0, round, fightPort);
    else link.SendFrame(Writer((MsgType)OrgMsg::Listening).U32(round).U16(fightPort).Data());
}

void Organiser::ReportResult(uint32_t round, uint8_t winner, int32_t missiles, int32_t droneParts, int stompPermille, int32_t oppMissiles, int32_t oppDroneParts)
{
    if (!InGame()) return;
    uint16_t st = (uint16_t)std::max(0, std::min(1000, stompPermille));
    if (role == Role::Host) HostResult(0, round, winner, missiles, droneParts, st, oppMissiles, oppDroneParts);
    else link.SendFrame(Writer((MsgType)OrgMsg::Result).U32(round).U8(winner).I32(missiles).I32(droneParts).U16(st).I32(oppMissiles).I32(oppDroneParts).Data());
}

void Organiser::SendLobby(const std::vector<uint8_t> &frame, int to)
{
    if (!InGame() || frame.empty()) return;
    std::vector<uint8_t> out;
    out.push_back((uint8_t)OrgMsg::Lobby);
    out.insert(out.end(), frame.begin(), frame.end());
    if (role == Role::Client) { link.SendFrame(out); return; }
    for (auto &p : peers)
        if (!p->closing && p->id > 0 && (to < 0 || p->id == to)) p->link.SendFrame(out);
}

bool Organiser::PopLobby(std::vector<uint8_t> &frame, int &from)
{
    if (lobbyIn.empty()) return false;
    frame = std::move(lobbyIn.front().frame);
    from = lobbyIn.front().from;
    lobbyIn.erase(lobbyIn.begin());
    return true;
}

std::string Organiser::FightAddress(const OrgPairing &p) const
{
    if (p.host == ORG_NOBODY || p.hostPort == 0) return std::string();
    if (!p.hostAddr.empty()) return p.hostAddr;
    return role == Role::Host ? std::string("127.0.0.1") : hostAddress;
}

// ---- what the organiser does

bool Organiser::SetSettings(const OrgSettings &sIn, std::string *why)
{
    if (role != Role::Host) { if (why) *why = "only the host changes the settings"; return false; }
    if (state.phase != OrgPhase::Lobby) { if (why) *why = "the settings are fixed once the game has started"; return false; }
    OrgSettings s = sIn;
    int highest = 0;
    for (int i = 0; i < ORG_MAX_PLAYERS; ++i) if (state.players[i].present) highest = i;
    s.slots = (uint8_t)std::max(std::max(2, highest + 1), std::min<int>(ORG_MAX_PLAYERS, s.slots));
    s.rounds = (uint16_t)std::max(1, std::min<int>(99, s.rounds));
    s.scrap = std::max(0, std::min(2000, s.scrap));
    s.scrapFloor = std::max(0, std::min(s.scrap, s.scrapFloor));
    s.draft = (uint8_t)std::min<int>(3, s.draft);
    const OrgSettings &o = state.set;
    s.shopSeconds = (uint16_t)std::max(3, std::min(600, (int)s.shopSeconds));
    s.fightSeconds = (uint16_t)std::max(10, std::min(1800, (int)s.fightSeconds));
    s.metaHp = std::max(1, std::min(1000, s.metaHp));
    s.betSeconds = (uint16_t)std::max(3, std::min(120, (int)s.betSeconds));
    s.hullStart = (uint8_t)std::max(10, std::min(100, (int)s.hullStart));
    s.hullStep = (uint8_t)std::max(0, std::min(50, (int)s.hullStep));
    s.aiDifficulty = (uint8_t)std::min((int)ORG_AI_HARD, (int)s.aiDifficulty);
    s.lastStanding = s.lastStanding ? 1 : 0;
    s.interestPer = (uint8_t)std::min(100, (int)s.interestPer);
    s.interestMax = (uint8_t)std::min(100, (int)s.interestMax);
    if (s.slots == o.slots && s.rounds == o.rounds && s.scrap == o.scrap && s.scrapFloor == o.scrapFloor && s.draft == o.draft && s.draftReference == o.draftReference && s.metaHp == o.metaHp && s.shopSeconds == o.shopSeconds &&
        s.rerollCost == o.rerollCost && s.fightSeconds == o.fightSeconds && s.tournamentEvery == o.tournamentEvery && s.incomeBase == o.incomeBase && s.incomeWin == o.incomeWin && s.betSeconds == o.betSeconds &&
        s.hullStart == o.hullStart && s.hullStep == o.hullStep && s.interestPer == o.interestPer && s.interestMax == o.interestMax &&
        s.aiDifficulty == o.aiDifficulty && s.lastStanding == o.lastStanding) return true;
    state.set = s;
    // What everybody said READY to has changed.
    for (int i = 1; i < ORG_MAX_PLAYERS; ++i) state.players[i].ready = false;
    Log("settings: " + std::to_string(s.slots) + " slots, " + std::to_string(s.rounds) + " rounds, starting scrap " + std::to_string(s.scrap) + " (floor " + std::to_string(s.scrapFloor) + "), draft of " + std::to_string(s.draft) +
        ", meta HP " + std::to_string(s.metaHp) + ", shop " + std::to_string(s.shopSeconds) + " s, fight limit " + std::to_string(s.fightSeconds) + " s, tournament every " + std::to_string(s.tournamentEvery) +
        ", hull in player fights " + std::to_string(s.hullStart) + "% +" + std::to_string(s.hullStep) + "% a round, AI " + OrgAiDifficultyName(s.aiDifficulty) + (s.lastStanding ? ", until one is left" : ""));
    Changed();
    return true;
}

bool Organiser::Kick(int id, const std::string &why)
{
    if (role != Role::Host || id <= 0 || id >= ORG_MAX_PLAYERS || !state.players[id].present) return false;
    Log("player " + std::to_string(id) + " '" + state.players[id].name + "' was kicked");
    if (Peer *p = PeerOf(id))
    {
        p->link.SendFrame(Writer((MsgType)OrgMsg::Refuse).Str(why.empty() ? "the host removed you from the game" : why).Data());
        p->link.Poll();
        p->closing = true;
        p->id = -1;
    }
    state.players[id] = OrgPlayer();
    Changed();
    return true;
}

bool Organiser::CanStart(std::string *why) const
{
    if (role != Role::Host) { if (why) *why = "only the host starts the game"; return false; }
    if (state.phase != OrgPhase::Lobby) { if (why) *why = "the game has started"; return false; }
    if (state.Count() < 2) { if (why) *why = "waiting for players"; return false; }
    for (int i = 1; i < ORG_MAX_PLAYERS; ++i)
        if (state.players[i].present && !state.players[i].ready) { if (why) *why = "waiting for " + state.players[i].name + " to be ready"; return false; }
    return true;
}

bool Organiser::Start(const std::vector<OrgOffer> &pool, uint32_t startSeed, std::string *why)
{
    if (!CanStart(why)) return false;
    if (startSeed) seed = startSeed;
    std::vector<int> ids;
    for (int i = 0; i < ORG_MAX_PLAYERS; ++i) if (state.players[i].present) ids.push_back(i);
    ++state.draftNo;
    state.round = OrgRound();
    std::memset(state.met, 0, sizeof(state.met));
    for (int id : ids)
    {
        OrgPlayer &pl = state.players[id];
        pl.offers.clear(); pl.pick = -1; pl.ship.clear(); pl.shipValue = 0;
        pl.scrap = state.set.scrap;
        pl.metaHp = state.set.metaHp;
        pl.wins = pl.losses = pl.winStreak = pl.lossStreak = 0;
        pl.eliminated = false;
        pl.place = 0;
        pl.missiles = pl.droneParts = -1;
        pl.lastDamage = pl.lastIncome = 0; pl.incBase = pl.incWin = pl.incStreak = pl.incPrize = pl.incInterest = 0; pl.incRound = 0;
        pl.loadout.clear();
        pl.ready = false;
    }
    state.winner = ORG_NOBODY;
    int per = std::min<int>(state.set.draft, (int)pool.size());
    if (per <= 0)
    {
        Log("game started with " + std::to_string(ids.size()) + " players, no draft (everybody picks in the hangar; starting scrap " + std::to_string(state.set.scrap) + ")");
        HostBeginRound();
        return true;
    }
    state.set.draftReference = OrgDraftReference(pool);
    std::vector<std::vector<int>> deal = OrgDraftDeal((int)pool.size(), (int)ids.size(), per, seed);
    for (size_t k = 0; k < ids.size(); ++k)
    {
        OrgPlayer &pl = state.players[ids[k]];
        std::string text;
        for (int idx : deal[k]) { pl.offers.push_back(pool[idx]); text += (text.empty() ? "" : ", ") + pool[idx].ship + " " + std::to_string(pool[idx].value); }
        Log("draft: player " + std::to_string(ids[k]) + " '" + pl.name + "' is offered " + text);
    }
    state.phase = OrgPhase::Draft;
    Log("game started with " + std::to_string(ids.size()) + " players: the draft (" + std::to_string(per) + " ships each out of " + std::to_string(pool.size()) + ", median value " + std::to_string(state.set.draftReference) + ", seed " + std::to_string(seed) + ")");
    Changed();
    return true;
}

bool Organiser::BackToLobby()
{
    if (role != Role::Host || state.phase == OrgPhase::Lobby) return false;
    state.phase = OrgPhase::Lobby;
    state.round = OrgRound();
    for (OrgPlayer &pl : state.players)
    {
        if (pl.present && !pl.connected) { pl = OrgPlayer(); continue; } // (whoever dropped out for good frees its slot)
        pl.ready = false; pl.offers.clear(); pl.pick = -1; pl.ship.clear(); pl.shipValue = 0; pl.scrap = 0; pl.loadout.clear();
    }
    Log("back in the lobby");
    Changed();
    return true;
}

void Organiser::SetLoadout(int id, const std::vector<uint8_t> &loadout)
{
    if (role != Role::Host || id < 0 || id >= ORG_MAX_PLAYERS || !state.players[id].present) return;
    OrgPlayer &pl = state.players[id];
    if (pl.loadout == loadout) return;
    pl.loadout = loadout;
    Changed();
}

} // namespace pvp
