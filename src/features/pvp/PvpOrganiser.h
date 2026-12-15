#pragma once

// FTL PvP - the organiser (0.14): a game of 2 - 8 players.
//
// One player HOSTS a game; the others JOIN it (from the list of games found
// on the local network, or by address). The host's copy is the ORGANISER: it
// owns the lobby (slots, names, colours, ready, settings), deals the ship
// draft, works out everybody's starting scrap, pairs the players for a round
// and says which of the two hosts their fight. It does NOT run the fights:
// FTL runs one fight per process, so each pair fights over its own link
// (pvp::Session, the 1v1 sync that existed before), one of the two as that
// fight's host, and reports the result here.
//
//   every player  ---- organiser link (this file, TCP, lobby port) ---->  organiser
//   player A      <--- fight link (PvpSession, TCP, game port) ------->  player B
//
// The organiser link has its own message numbers and its own version
// (ORG_PROTOCOL_VERSION), apart from the fight link's. The four messages of
// the shop (LobbyPlayer, LobbySettings, ShopStock, LobbyGo: PvpLobby.cpp)
// travel inside it unchanged (OrgMsg::Lobby).
//
// Pure C++ with no FTL headers (pvp/tests/organiser_test.cpp runs several of
// these against each other in one process). The game side is PvpOrgGame.cpp.
//
// The state is kept per player id and per round so that the round loop, AI
// rounds, meta HP, streaks, the timed shop phase with rerolls and inspecting
// another player's ship (MULTIPLAYER_PLAN.md stages 4+) fit without a new
// layout: see OrgPlayer and OrgRound.

#include "net/PvpProtocol.h"
#include "net/PvpTransport.h"

#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace pvp
{

static const uint32_t ORG_MAGIC = 0x47524F46; // "FORG"
static const uint16_t ORG_PROTOCOL_VERSION = 8; // 2: the draft's reference value in the settings; 3: the round loop (stage 4); 4: ghosts; 5: hull in player fights; 6: income by reason, interest; 7: AI difficulty; 8: round-robin tournament, last one standing
static const int ORG_MAX_PLAYERS = 8;
static const uint8_t ORG_NOBODY = 255;
static const uint8_t ORG_AI = 254; // a fight's winner: the AI (a player's fight against an AI ship)
static const uint8_t ORG_BOTH = 253; // a fight's "winner": nobody - both ships went down together, and BOTH lose (like TFT)

enum class OrgMsg : uint8_t
{
    Join = 1,      // player -> organiser: versions + game data (as the fight link's Hello), name, wanted colour
    Welcome = 2,   // organiser -> player: your id, the game's number
    Refuse = 3,    // organiser -> player: not let in / kicked (+ reason); the link closes
    State = 4,     // organiser -> player: the whole game state, as that player sees it
    Me = 5,        // player -> organiser: my name, colour, ready
    Pick = 6,      // player -> organiser: the ship I take from my draft offer
    Listening = 7, // fight host -> organiser: my fight link listens on this port
    Result = 8,    // fighter -> organiser: who won my fight of this round (ORG_AI: the AI), + my missiles and drone parts left
    Lobby = 9,     // both ways: one of the shop's messages (PvpLobby.cpp), unchanged
    Leave = 10,    // player -> organiser: goodbye (+ reason)
    Ping = 11,
    Pong = 12,
    Watch = 13,    // player -> organiser: I watch this player's fight (ORG_NOBODY: I stop)
    Picture = 14,  // a fight's host -> organiser -> whoever watches that fight: one of its game messages (PvpSpectate.cpp; "key": a whole Frame)
    Bet = 15,      // player -> organiser: in the tournament, my bet on the next fight (round, fight, on whom, scrap)
};

// ---- colours: eight that can be told apart, none of them the red FTL gives an AI enemy.
struct OrgColour { uint8_t r, g, b; const char *name; };
extern const OrgColour ORG_PALETTE[ORG_MAX_PLAYERS];
extern const OrgColour ORG_AI_RED;
// The colour a player gets: the one asked for when it is free, otherwise the first free one. usedMask: bit per colour.
uint8_t OrgAssignColour(uint8_t usedMask, uint8_t wanted);

enum class OrgPhase : uint8_t
{
    Lobby = 0,   // players come and go, settings, ready
    Draft = 1,   // everybody picks one of the ships offered
    Playing = 2, // a round is on (shop -> fights)
    Results = 3, // the last round's fights are over (a game of one round, before the loop: not used by the loop)
    Over = 4,    // the game is over: the winner and the standings
};
const char *OrgPhaseName(OrgPhase p);

enum class OrgRoundKind : uint8_t { PvP = 0, AI = 1, Shop = 2, Tournament = 3 };

struct OrgSettings
{
    uint8_t slots = 4;        // 2 - 8
    uint16_t rounds = 8;      // how many rounds the game has (the round loop: stage 4)
    int32_t scrap = 150;      // starting scrap before the ship's value is taken into account
    int32_t scrapFloor = 30;  // nobody starts with less
    uint8_t draft = 3;        // ships offered to each player (0 = no draft: FTL's hangar)
    int32_t draftReference = 0; // the value a ship's worth is measured against: the median of the whole draft pool, set by the organiser at START
    int32_t metaHp = 100;     // every player's meta HP at the start
    uint16_t shopSeconds = 120; // the shop phase before each round's fights (2 min, Robert 2026-12-04; everybody READY starts it sooner)
    int32_t rerollCost = 20;  // the first reroll of a shop phase (doubles each time)
    uint16_t fightSeconds = 300; // sudden death after this: an anti-ship battery fires at both ships, twice as often every minute (PvpOrgGame.cpp)
    uint8_t tournamentEvery = 5; // every Nth round is the tournament (0 = never); 5 since 2026-12-16 (it came too often)
    int32_t incomeBase = 40;  // scrap after every fight
    int32_t incomeWin = 20;   // + this for a win
    // Interest (Robert, 2026-12-06): 1 scrap per `interestPer` scrap kept when the shop closes, up to `interestMax`.
    // interestPer 0: none.
    uint8_t interestPer = 10;
    uint8_t interestMax = 10;
    uint16_t betSeconds = 20; // the tournament: time to bet before each fight
    // Hull in player fights (Robert, 2026-12-06: "you get stronger and do more damage as the game goes on ... start at
    // 50% and work up by 5% every time you vs a player"): every ship has hullStart % of its hull in the game's first
    // round of player fights, hullStep % more in each later one, never over 100. AI rounds: full hull.
    uint8_t hullStart = 50;
    uint8_t hullStep = 5;
    // How fast the AI rounds' ships get stronger (Robert, 2026-12-06): the sector each AI round's ship is made for,
    // round by round. Easy: 1 1 1 2 2 2 3 3 3 4 ...; medium: 1 1 2 2 3 3 4 4 (the rule until now); hard: 1 2 3 4 5 ...
    // Easy and medium stop at sector 4 (as medium did: the AI was too strong - 2026-12-04); hard goes on to 8.
    uint8_t aiDifficulty = 1; // ORG_AI_EASY / MEDIUM / HARD
    // The game goes on until one player is left (Robert, 2026-12-16); off: it ends after `rounds` rounds.
    uint8_t lastStanding = 1;
};
enum : uint8_t { ORG_AI_EASY = 0, ORG_AI_MEDIUM = 1, ORG_AI_HARD = 2 };
const char *OrgAiDifficultyName(uint8_t d);
struct OrgState;
std::string OrgRoundLabel(const OrgState &st, const char *of); // "5 of 8" - or "5" when the game goes on until one is left

struct OrgOffer
{
    std::string ship;   // blueprint name
    std::string name;   // what the hangar calls it
    int32_t value = 0;  // PvpShipValue.h
};

struct OrgPlayer
{
    bool present = false;
    bool connected = false;     // its link is up (a player who dropped mid-game keeps its place)
    std::string name;
    uint8_t colour = 0;         // index into ORG_PALETTE, unique in the game
    bool ready = false;
    // Draft.
    std::vector<OrgOffer> offers;
    int8_t pick = -1;           // index into offers
    std::string ship;           // the blueprint it plays
    int32_t shipValue = 0;
    int32_t scrap = 0;          // its scrap account (the starting scrap now; income and bets later)
    // Stage 4+ (carried in the state, not driven yet).
    int32_t metaHp = 0;
    uint16_t wins = 0, losses = 0, winStreak = 0, lossStreak = 0;
    bool eliminated = false;
    uint8_t place = 0;          // its final place once eliminated or the game is over (1 = the winner); 0 = still in it
    int32_t missiles = -1, droneParts = -1; // left after its last fight (-1: as its loadout says)
    int32_t lastDamage = 0, lastIncome = 0; // what the last round did to it (the round screen says so)
    // lastIncome by reason (protocol 6): the hover box on the scrap count and the "+N for ..." lines under it.
    int32_t incBase = 0, incWin = 0, incStreak = 0, incPrize = 0, incInterest = 0;
    uint16_t incRound = 0;      // the round those were paid for
    uint8_t watching = ORG_NOBODY; // whose fight it watches (stage 5): that player's copy sends pictures while somebody does
    // The tournament's bets (stage 6): on whom and how much for the fight being bet on; what the last bet paid (+) or cost (-).
    uint8_t betOn = ORG_NOBODY;
    int32_t betAmount = 0, betResult = 0;
    uint32_t shopSeed = 0;      // its own stock for this round's shop
    uint16_t rerolls = 0;       // rerolls bought in this shop phase
    std::vector<uint8_t> loadout; // its ship as the organiser last accepted it (PvpLobby's Snapshot): the reset between fights, and what others inspect
    // Organiser only (never sent): where its fight link can be reached.
    std::string address;
};

struct OrgPairing
{
    uint8_t a = ORG_NOBODY, b = ORG_NOBODY; // b == ORG_NOBODY: a has no opponent this round (an AI fight later)
    uint8_t host = ORG_NOBODY;              // which of the two runs the fight
    std::string hostAddr;                   // where the other one reaches it ("" = at the organiser's own address)
    uint16_t hostPort = 0;                  // 0 until the fight host says it listens
    uint8_t winner = ORG_NOBODY;            // the result, once reported
    bool done = false;
    // A GHOST (like TFT's): with an odd number of players the one left over fights a copy of another player's
    // ship, flown by FTL's AI - the player eliminated last, or (nobody out yet) a random one still in. Its
    // loss doesn't touch that player. `ghostStands`: the ghost fights FOR that player (whose line dropped
    // before the fight): then the result is that player's. b stays ORG_NOBODY; a ghost win is reported as ORG_AI.
    uint8_t ghost = ORG_NOBODY;
    bool ghostStands = false;
    uint16_t stomp = 0; // how well the winner came out of it, 0 - 1000 (OrgScaledDamage): from the first report that named the winner
};

struct OrgRound
{
    uint32_t number = 0;
    OrgRoundKind kind = OrgRoundKind::PvP;
    std::vector<OrgPairing> pairings;
    int32_t msLeft = -1;        // the countdown: the shop before GO, the fight limit after; -1 = none
    bool fighting = false;      // GO was given: the fights of this round are on
    uint8_t aiLevel = 0;        // AI rounds: the sector level the AI ships are made for (0 - 7)
    // The tournament (stage 6): its fights one after another, everybody watching; before each, time to bet.
    uint8_t current = ORG_NOBODY; // the pairing being bet on / fought
    bool betting = false;
};

struct OrgState
{
    uint32_t gameId = 0;
    std::string gameName;
    OrgPhase phase = OrgPhase::Lobby;
    OrgSettings set;
    OrgPlayer players[ORG_MAX_PLAYERS]; // id 0 = the organiser
    OrgRound round;
    uint32_t draftNo = 0;       // counts drafts (a pick names the draft it is for)
    uint8_t met[ORG_MAX_PLAYERS][ORG_MAX_PLAYERS] = {}; // how often two players have been paired
    uint8_t winner = ORG_NOBODY; // the game's winner (phase Over)

    int Count() const { int n = 0; for (const OrgPlayer &p : players) n += p.present ? 1 : 0; return n; }
    // The pairing a player is in this round (nullptr: none).
    const OrgPairing *PairingOf(int id) const;
    int OpponentOf(int id) const; // -1: none
};

void OrgWriteState(Writer &w, const OrgState &s);
bool OrgReadState(Reader &r, OrgState &s);

// ---- the draft and the scrap (pure functions)

// Which ships each player is offered: `players` lists of `per` indexes into a
// pool of `poolSize`. No ship twice in one list; none in two lists when the
// pool is big enough (poolSize >= players * per).
std::vector<std::vector<int>> OrgDraftDeal(int poolSize, int players, int per, uint32_t seed);
// starting scrap = the host's figure - (the ship's value - the reference) / ORG_VALUE_PER_SCRAP, the difference limited
// to +- 3/4 of the host's figure, and not below the floor (1 scrap per 2 points of value: Robert, 2026-12-03; at 1 per
// point 172 of the 312 ships sat at a limit, at 1 per 2 about 70). The reference is ONE number for the whole game (the median value of the
// whole draft pool): a ship's scrap depends on that ship alone, never on what else was offered next to it.
static const int ORG_VALUE_PER_SCRAP = 2;
int32_t OrgDraftScrap(int32_t setting, int32_t shipValue, int32_t reference, int32_t floor);
// The median of the pool's values (0 for an empty pool).
int32_t OrgDraftReference(const std::vector<OrgOffer> &pool);
// Pairs for a round: random, the pairs that have met least first; with an odd
// number one player has no opponent. The fight's host: the organiser (id 0)
// when it is one of the two, otherwise the lower id.
// The round-robin tournament: every pair of these players once, in the order they fight.
std::vector<OrgPairing> OrgRoundRobin(const std::vector<int> &ids, uint32_t seed);
std::vector<OrgPairing> OrgMakePairings(const std::vector<int> &ids, const uint8_t met[ORG_MAX_PLAYERS][ORG_MAX_PLAYERS], uint32_t seed);
// Whose ship the player left over fights as a ghost: the player eliminated last (with a ship to copy), else a
// random other player still in; ORG_NOBODY when there is no ship to copy (then it is an ordinary AI fight).
uint8_t OrgPickGhost(const OrgState &s, int forPlayer, uint32_t seed);

// ---- the round loop (pure functions)

// Round 1, 3, 5 ...: everybody fights an AI ship of its own; 2, 4, 6 ...: players against each other; every
// tournamentEvery-th round (4, 8 ...) the mini tournament instead.
OrgRoundKind OrgKindOfRound(uint32_t round, const OrgSettings &set);
// The hull every ship has in round `round`'s fights, in % of its own (100 in an AI round).
int OrgFightHullPercent(uint32_t round, const OrgSettings &set);
// The meta HP a lost fight costs: more in later rounds, more against a player than against the AI; nothing in
// the tournament.
int32_t OrgLossDamage(uint32_t round, OrgRoundKind kind);
// The damage a loss does, by how one-sided it was (like TFT, where the winner's units left add damage): the
// round's damage x (0.6 + 0.8 x stomp / 1000), stomp being the winner's condition at the end (PvpOrgGame.cpp:
// hull, crew alive, crew health, systems, fires and breaches). A narrow loss 0.6x, a total stomp 1.4x.
int32_t OrgScaledDamage(int32_t damage, int stompPermille);
// Scrap after a fight: base, + the win bonus, + a streak bonus (2 in a row +10, 3 +20, 4 or more +30; a win
// streak and a loss streak alike).
int32_t OrgIncome(const OrgSettings &set, bool won, int winStreak, int lossStreak);
// The same by reason, with the tournament's prize and the interest on `kept` (the scrap held when the shop closed).
// `noResult`: nobody won the fight - the base and the interest only, streaks untouched.
struct OrgIncomeParts { int32_t base = 0, win = 0, streak = 0, prize = 0, interest = 0; int32_t Total() const { return base + win + streak + prize + interest; } };
OrgIncomeParts OrgIncomeFor(const OrgSettings &set, bool won, int winStreak, int lossStreak, bool tournament, int32_t kept, bool noResult = false);
int32_t OrgInterest(const OrgSettings &set, int32_t kept);
// The streak bonus for a streak of `streak` (0 below 2).
int32_t OrgStreakBonus(int streak);
// The AI's sector level (0 - 7) for the k-th AI round (1 = the first) of a game with `total` of them: weak for
// the first rounds, slowly harder, the last one at 7.
int OrgAiLevel(int k, const OrgSettings &set); // the k-th AI round's sector level (0 = sector 1)
// How many AI rounds a game of `rounds` rounds has.
int OrgAiRounds(int rounds, const OrgSettings &set);
// Everybody's place: the alive by meta HP, then wins, then fewer losses; the eliminated after them, the last out last.
std::vector<int> OrgStandings(const OrgState &s);
// The tournament's bets on one fight, settled: each stake is (bettor, on whom, scrap). The pool is every stake;
// it goes to those who backed the winner, in proportion to their stakes (rounded down); if nobody backed the
// winner, or there is no winner, everybody gets its stake back. Returns each bettor's net change.
struct OrgStake { int bettor; int on; int32_t amount; };
std::vector<std::pair<int, int32_t>> OrgSettleBets(const std::vector<OrgStake> &stakes, int winner);

// ---- finding games

struct GameAd
{
    std::string address;     // where to join
    uint16_t port = 0;
    uint32_t gameId = 0;
    std::string name, hostName, pvpVersion;
    uint16_t protocol = 0;
    uint8_t players = 0, slots = 0;
    OrgPhase phase = OrgPhase::Lobby;
    uint64_t seenMs = 0;
    std::string source;      // which list found it ("lan")
};

// A source of games to join. The lobby only knows this interface: the local
// network list below is the first one; a Steam lobby list or a list kept by a
// small server can be added as two more of these.
class GameList
{
public:
    virtual ~GameList() {}
    virtual const char *Name() const = 0;
    virtual bool Start() = 0;                 // begin looking
    virtual void Poll() = 0;                  // every frame while the list is shown
    virtual void Stop() = 0;
    virtual const std::vector<GameAd> &Games() const = 0;
    virtual std::string Problem() const = 0;  // "" = fine
};

// Games on the local network, a virtual one (ZeroTier, Radmin) included: once
// a second a question goes out by UDP broadcast on every network this PC is
// on, and every hosting copy answers with what its game is.
class LanGameList : public GameList
{
public:
    explicit LanGameList(uint16_t lobbyPort) : port(lobbyPort) {}
    const char *Name() const override { return "lan"; }
    bool Start() override;
    void Poll() override;
    void Stop() override;
    const std::vector<GameAd> &Games() const override { return games; }
    std::string Problem() const override { return problem; }
    // For the log / the test interface: where the last question was sent from and to.
    const std::vector<std::string> &Asked() const { return asked; }

private:
    void Ask();
    uint16_t port;
    std::vector<std::unique_ptr<UdpSocket>> socks; // one per local address (a broadcast leaves by the network its socket is bound to) + one unbound
    std::vector<std::string> sockAddr;
    std::vector<GameAd> games;
    std::vector<std::string> asked;
    std::string problem;
    uint64_t lastAsk = 0;
};

// ---- one copy's part in an organised game

class Organiser
{
public:
    enum class Role { None, Host, Client };

    struct Identity
    {
        HelloInfo hello;       // versions and game data, as in the fight link's handshake
        std::string name;
        uint8_t wantColour = 0;
    };

    Organiser();
    ~Organiser();

    std::function<void(const std::string &)> log; // a line for the PvP log

    // Host a game on `port` (TCP for the players, UDP for the list).
    bool Host(uint16_t port, const Identity &me, const OrgSettings &set, const std::string &gameName);
    // Join the game at address:port.
    bool Join(const std::string &address, uint16_t port, const Identity &me);
    void Leave(const std::string &why);
    void Tick();

    Role GetRole() const { return role; }
    bool IsHost() const { return role == Role::Host; }
    // In a game: hosting, or joined and let in.
    bool InGame() const { return role == Role::Host || (role == Role::Client && myId >= 0); }
    bool Joining() const { return role == Role::Client && myId < 0; }
    int MyId() const { return myId; }
    const OrgState &State() const { return state; }
    const OrgPlayer &Me() const { return state.players[myId < 0 ? 0 : myId]; }
    // Goes up whenever the state changed.
    uint32_t Revision() const { return revision; }
    // Why we are not in a game any more (refused, kicked, the host left, the line dropped). "" = nothing to say.
    const std::string &Problem() const { return problem; }
    void ClearProblem() { problem.clear(); }
    const std::string &HostAddress() const { return hostAddress; }
    uint16_t Port() const { return port; }
    int PingMs() const { return pingMs; }

    // ---- every player
    void SetName(const std::string &name);
    void SetColour(uint8_t colour);
    void SetReady(bool ready);
    bool PickShip(int index, std::string *why = nullptr);
    void ReportListening(uint32_t round, uint16_t fightPort);
    void ReportResult(uint32_t round, uint8_t winner, int32_t missiles = -1, int32_t droneParts = -1, int stompPermille = 500, int32_t oppMissiles = -1, int32_t oppDroneParts = -1);
    // The tournament: bet `amount` scrap on player `on` winning the fight being bet on (0 takes the bet back).
    bool PlaceBet(int on, int32_t amount, std::string *why = nullptr);
    // The shop's messages (PvpLobby.cpp). A player's go to the organiser; the organiser's to one player or (to < 0) to all.
    void SendLobby(const std::vector<uint8_t> &frame, int to = -1);
    bool PopLobby(std::vector<uint8_t> &frame, int &from);
    // Spectating (stage 5): watch a player's fight (ORG_NOBODY: stop); a fighter's pictures (a payload
    // PvpSpectate.cpp makes) go to the organiser, which passes them on to whoever watches that fighter.
    void Watch(int target);
    void SendPicture(const std::vector<uint8_t> &payload, bool key);
    bool PopPicture(int &from, std::vector<uint8_t> &payload);
    bool PopPicture(int &from, std::vector<uint8_t> &payload, bool &key); // key: a whole picture (the others are differences)
    // Somebody watches this player (its copy should send pictures).
    bool Watched(int id) const;
    // Somebody watches this player's fight (this player or its opponent): the fight's host sends its game messages.
    bool FightWatched(int id) const;
    // Where the fight of this pairing is reached by its guest ("" = not known yet).
    std::string FightAddress(const OrgPairing &p) const;

    // ---- the organiser only
    bool SetSettings(const OrgSettings &s, std::string *why = nullptr);
    bool Kick(int id, const std::string &why);
    bool CanStart(std::string *why = nullptr) const;
    // Leaves the lobby: deals the draft out of `pool` (or, with draft = 0 or an empty pool, goes straight to round 1).
    bool Start(const std::vector<OrgOffer> &pool, uint32_t seed, std::string *why = nullptr);
    // Results -> Lobby (everybody un-ready, the draft forgotten).
    bool BackToLobby();
    // What the organiser accepted as a player's ship (the shop's audit): kept in the state for the reset and for inspection.
    void SetLoadout(int id, const std::vector<uint8_t> &loadout);
    // The shop's GO for this round (PvpLobby.cpp): each player's scrap is now what it had left; the fights are on.
    void FightsStarted(const std::vector<std::pair<int, int32_t>> &scrapLeft);

    // Tests.
    void DebugCutLine();

private:
    struct Peer
    {
        Transport link;
        int id = -1;              // -1 until its Join was accepted
        uint64_t since = 0, heard = 0, lastPing = 0;
        std::string address;
        uint32_t sentRevision = 0;
        bool closing = false;
        bool needKey = true;      // its picture stream broke (dropped for a slow line): only a key picture can restart it
    };
    void HostPicture(int from, const std::vector<uint8_t> &payload, bool key);
    bool HostBet(int id, uint32_t round, int fight, int on, int32_t amount, std::string *why);
    void HostNextTournamentFight();
    void SettleTournamentFight();

    void Log(const std::string &s) { if (log) log("org: " + s); }
    void Changed() { ++revision; }
    void Reset();
    void TickHost(uint64_t now);
    void TickClient(uint64_t now);
    void HostHandle(Peer &p, const std::vector<uint8_t> &frame);
    void ClientHandle(const std::vector<uint8_t> &frame);
    void HostDrop(Peer &p, const std::string &why);
    void HostSendState(Peer &p);
    void HostApplyMe(int id, const std::string &name, uint8_t colour, bool ready);
    bool HostPick(int id, uint32_t draftNo, int index, std::string *why);
    void HostListening(int id, uint32_t round, uint16_t fightPort);
    void HostResult(int id, uint32_t round, uint8_t winner, int32_t missiles, int32_t droneParts, int stomp, int32_t oppMissiles = -1, int32_t oppDroneParts = -1);
    void HostBeginRound();
    void HostEndRound();
    void HostTickRound(uint64_t now);
    void AnswerQueries();
    Peer *PeerOf(int id);
    uint8_t UsedColours(int except) const;
    std::string UniqueName(const std::string &want, int except) const;

    Role role = Role::None;
    Identity me;
    int myId = -1;
    OrgState state;
    uint32_t revision = 1;
    std::string problem, hostAddress;
    uint16_t port = 0;
    int pingMs = -1;
    uint32_t seed = 0;
    uint64_t phaseEndsAt = 0;   // the organiser's clock for round.msLeft
    int eliminatedSoFar = 0;

    // Host.
    Listener listener;
    UdpSocket announce;
    std::vector<std::unique_ptr<Peer>> peers;
    // Client.
    Transport link;
    bool sentJoin = false;
    uint64_t since = 0, heard = 0, lastPing = 0;
    // Me, as last asked for (a client sends it; the organiser applies it).
    std::string wantName;
    uint8_t wantColour = 0;
    bool wantReady = false;

    struct LobbyMsg { std::vector<uint8_t> frame; int from; bool key = false; };
    std::vector<LobbyMsg> lobbyIn;
    std::vector<LobbyMsg> picturesIn;
    // The feed is a fight's game messages (60 a second): kept until the spectator takes them, up to ~30 s.
    static const size_t PICTURES_KEPT = 2400;
    bool picturesNeedKey = true;
};

} // namespace pvp
