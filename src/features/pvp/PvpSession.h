#pragma once

// PvP session: finds the opponent, runs the handshake, keeps the link alive
// and logs every message. Pure C++ with no FTL headers, so it can be tested
// outside the game (see pvp/tests/).
//
// Game hooks (PvpHooks.cpp) only call Start(), Tick() and Stop(), and read
// StatusText() for the on-screen overlay.

#include "net/PvpProtocol.h"
#include "net/PvpTransport.h"
#include "net/PvpDataHash.h"

#include <cstdio>
#include <memory>
#include <string>
#include <deque>
#include <fstream>
#include <functional>
#include <vector>

namespace pvp
{

struct Config
{
    // Lobby (0.14): nothing is connected when the game starts; the main menu's
    // Host game / Join game make an organised game (PvpOrganiser.h), and the
    // organiser says who this copy fights and who hosts that fight.
    enum class Mode { Off, Auto, Host, Join, Relay, Steam, Lobby };
    Mode mode = Mode::Off;
    std::string peerIp = "127.0.0.1";
    uint16_t port = 27015;
    uint16_t lobbyPort = 0;         // lobby_port=: where a hosted game listens and is looked for (TCP and UDP); 0 = port + 1
    uint16_t LobbyPort() const { return lobbyPort ? lobbyPort : (uint16_t)(port + 1); }
    int lobbySlots = 4;             // host: slots= how many players a hosted game takes (2-8)
    int lobbyRounds = 8;            // host: rounds= (used from the round loop on)
    int scrapFloor = 30;            // host: scrap_floor= nobody starts the shop with less, whatever their ship is worth
    int draftShips = 3;             // host: draft= how many ships each player is offered (0 = no draft: FTL's hangar, any ship)
    std::string gameName;           // host: game_name= what the game is called in the Join list (default: "<name>'s game")
    // Internet play without port forwarding (see DESIGN.md "Internet play"):
    std::string relayHost;          // mode=relay: the relay server (name or IP), relay=host[:port]
    uint16_t relayPort = 27016;
    std::string room;               // mode=relay: both players use the same room name
    std::string steamPeer;          // mode=steam: the other player's Steam ID or Steam friend name
    std::string dataFile = "ftl.dat";
    std::string logFile = "pvp_netlog.txt";
    bool logPings = false;
    bool fairDelay = true; // host: hold its own orders as long as the guest's take (fair_delay=0 switches it off)
    int reconnectSeconds = 60;      // a fight waits this long, paused, for a lost connection to come back (reconnect_s=)
    int stallPauseMs = 1500;        // nothing heard for this long in a fight: both games pause until the line is back (stall_pause_ms=, 0 = never)
    std::string hazard = "none";    // host: the arena's environment (hazard=none|asteroids|sun|pulsar|nebula|storm)
    bool mirrorOpponent = true;     // host: the opponent's ship is drawn mirrored, facing yours (mirror_opponent=0: both ships face right, as before 0.13)
    // Test interface for automated testing (PvpTestApi.cpp, pvp/mcp). OFF unless
    // BOTH test_api=1 and test_api_port=<port> are in pvp_config.txt. It lets a
    // local program drive this copy of the game, so it is for the developer's
    // test PC only: no config that ships to players has these lines.
    bool testApi = false;
    uint16_t testApiPort = 0;
    // ask_mode=0: don't ask "PvP or Solo?" when the game starts (PvpModeDialog.cpp); it is a PvP run, as before 0.11.1.
    bool askMode = true;

    // The lobby before a fight (0.11, PvpLobby.cpp).
    std::string playerName;         // name=: shown over this player's ship on both screens (it can be changed in the lobby)
    bool lobby = true;              // host: lobby=0 starts the fight as soon as both have started a run (no scrap, no shop, no Ready)
    int startScrap = 150;           // host: scrap= the starting scrap for both players (it can be changed in the lobby)
    bool shopPerPlayer = true;      // host: shop_stock=per_player (default since 2026-12-06, Robert: "our shops are identical, it should be random between us") | shared (the same random stock for both)
    int shopWeapons = 12, shopDrones = 6, shopAugments = 6, shopCrew = 6; // host: how many of each the shop stocks (shop_weapons= ...)
    int shopItems = 12;                                                     // host, organised games: how many items (weapons, drones, augments, crew) a shop offers (shop_items=)
    int shopMissiles = 15, shopDroneParts = 15;                             // host: how many missiles / drone parts can be bought (shop_missiles=, shop_drone_parts=)
    bool allShips = true;           // all_ships=0: the hangar shows only the ships this player has unlocked (default: every ship can be picked for a PvP fight; the save is not touched)
    int shopSeed = 0;               // host: shop_seed= a fixed stock (0 = a new random one every round)

    // Reads "key=value" lines. Missing file => PvP stays off, so a normal
    // Hyperspace/Multiverse install is untouched unless the player opts in.
    static Config Load(const std::string &path, std::string *problem = nullptr);
};

class Session
{
public:
    enum class Phase
    {
        Off,
        HashingData,    // computing ftl.dat checksum in the background
        Searching,      // trying to reach the opponent
        WaitingForPeer, // hosting, nobody connected yet
        Handshaking,
        Ready,          // connected and verified
        Rejected,       // handshake failed; reason in StatusText()
        Lost,           // connection dropped; will search again (auto/join)
        Idle,           // mode=lobby, or between an organised game's fights: no link is wanted right now
    };

    Session() = default;
    ~Session();

    void Start(const Config &cfg, const std::string &hyperspaceVersion);
    void Tick();
    void Stop(const std::string &reason = "quit");

    Phase GetPhase() const { return phase; }
    bool IsReady() const { return phase == Phase::Ready; }
    // True when this copy accepted the connection (it was listening). The
    // host runs the authoritative fight; the guest only sends its player's
    // actions and shows what the host decided.
    // While a fight is on (SetFight), the part taken in it stands, whatever
    // a connection that is just being made says (0.10).
    bool IsHost() const { return spectating ? false : mine.resumeRole ? mine.resumeRole == 1 : isHost; }

    // Spectating (PvpSpectate.cpp): instead of a fight of our own, the link is a read-only feed of another fight -
    // its host's game messages, passed on by the organiser. The game code then runs exactly as that fight's guest
    // (IsReady, not IsHost, PopGame gives the fed messages); nothing is ever sent. StartLink / Park end it.
    void StartSpectate();
    void StopSpectate(const std::string &why);
    void FeedSpectate(const std::vector<uint8_t> &msg);
    bool Spectating() const { return spectating; }
    // Every game message this copy sends while it hosts a fight goes to the tap as well (PvpSpectate.cpp passes it
    // on to the organiser while somebody watches this fight).
    void SetGameTap(std::function<void(const std::vector<uint8_t>&)> tap) { gameTap = std::move(tap); }
    std::string StatusText() const;
    int LastPingMs() const { return lastPingMs; }
    const Config &GetConfig() const { return cfg; }
    const std::string &PeerAddress() const { return transport.PeerAddress(); }

    void SendText(const std::string &text);

    // Game messages (type >= FIRST_GAME_MSG): the session only transports them.
    // SendGame takes a fully encoded frame (from a Writer); PopGame returns the
    // next received one. Both no-ops unless Ready.
    void SendGame(const std::vector<uint8_t> &frame);
    bool PopGame(std::vector<uint8_t> &out);

    // ---- A fight and the connection under it (0.10).
    // The game says which fight it is in and as what (role 1 host, 2 guest;
    // 0 = none). While one is set, a lost connection is looked for again
    // with the parts kept (the host only listens, the guest only connects)
    // and the handshake carries the fight's number, so both sides know
    // whether the new connection continues it.
    void SetFight(uint8_t role, uint32_t fightId);

    // ---- Fights of an organised game (0.14). The organiser pairs the players
    // and says who hosts; the link itself is the one above.
    // StartLink: drop whatever link there is and make this one. The host
    // listens on `port` or, when that is taken (several copies on one PC), on
    // one of the next `portTries - 1`; ListenPort() is where. The guest calls
    // ip:port until it gets through. game / me / peer go into the handshake:
    // only player `peer` of game `game` is accepted.
    void StartLink(bool host, const std::string &ip, uint16_t port, int portTries, uint32_t game, int me, int peer);
    // No link wanted (lobby, draft, a round without an opponent).
    void Park(const std::string &why);
    uint16_t ListenPort() const { return phase == Phase::WaitingForPeer || (isHost && (phase == Phase::Handshaking || phase == Phase::Ready)) ? listenPort : 0; }
    // The game data has been read (Mine() is complete).
    bool Hashed() const { return phase != Phase::Off && phase != Phase::HashingData; }
    // Counts connections that reached READY; the game notices a new one by it.
    uint32_t ConnectionNo() const { return connectionNo; }
    // The connection we have now continues the fight named in SetFight.
    bool Resumed() const { return resumed; }
    // The opponent said goodbye (closed the game / left the arena): not a line problem.
    bool PeerLeft() const { return peerLeft; }
    const std::string &PeerLeftWhy() const { return peerLeftWhy; }
    // Milliseconds since anything arrived from the opponent (0 when not connected).
    uint64_t MsSinceHeard() const;
    // Bytes queued for sending that the line hasn't taken yet.
    size_t SendBacklog() const { return transport.PendingBytes(); }
    // Worth showing after a handshake that passed (art / sound differ). Empty otherwise.
    const std::string &DataNote() const { return dataNote; }

    // Tests: cut the connection without saying goodbye, as a dead line would.
    void DebugCutLine() { Drop(Phase::Lost, "line cut (test)"); }

    // Write a line to the PvP log (for game-side diagnostics).
    void Note(const std::string &line) { LogLine(line); }
    // Test interface: this copy's tag in the shared log, and what it told the opponent in its Hello.
    const std::string &InstanceTag() const { return instanceTag; }
    const HelloInfo &Mine() const { return mine; }

    // Arena: tell the opponent which ship we're fighting in / that we left.
    void SendArenaShip(const std::string &blueprint);
    void SendArenaLeave();
    // Opponent's arena ship blueprint id; empty when they're not in the arena.
    const std::string &OpponentArenaShip() const { return opponentArenaShip; }
    // Increments every time the opponent enters the arena (lets the game
    // notice a fresh entry even with the same ship).
    uint32_t OpponentArenaEntries() const { return opponentArenaEntries; }
    // Last free-text message received (link test).
    const std::string &LastText() const { return lastText; }

private:
    void BeginSearch();
    void OnConnected();
    void HandleFrame(const std::vector<uint8_t> &frame);
    void Send(const std::vector<uint8_t> &frame);
    void Log(const char *dir, const std::vector<uint8_t> &frame, const std::string &extra = "");
    void LogLine(const std::string &line);
    void Drop(Phase newPhase, const std::string &reason);

    Config cfg;
    Transport transport;
    Phase phase = Phase::Off;
    bool isHost = false;
    std::string detail;

    HelloInfo mine;
    bool steamSelfLogged = false;
    bool sentHello = false;
    bool theirHelloOk = false;   // we accepted their Hello
    bool ourHelloAccepted = false; // they accepted ours

    // What is installed, worked out a slice per frame (no threads needed).
    DataHasher hasher;
    bool hashOk = false;
    uint32_t connectionNo = 0;
    uint16_t listenPort = 0;
    int portTries = 1;
    int expectPeer = -1;         // organised game: the player id the link is for
    bool resumed = false;
    bool peerLeft = false;
    bool spectating = false;
    std::function<void(const std::vector<uint8_t>&)> gameTap;
    std::string peerLeftWhy;
    std::string dataNote;

    uint64_t phaseStartMs = 0;
    uint64_t lastPingSentMs = 0;
    uint64_t lastHeardMs = 0;
    uint32_t pingCounter = 0;
    int lastPingMs = -1;
    std::string lastText;
    std::deque<std::vector<uint8_t>> gameInbox;
    std::string myArenaShip;
    std::string opponentArenaShip;
    std::string lastOpponentShip;
    uint32_t opponentArenaEntries = 0;

    FILE *logHandle = nullptr;
    std::string instanceTag;
};

// CRC32 helpers. Crc32Update takes and returns the running (un-finalised) value;
// start from 0xFFFFFFFF and XOR the end result with 0xFFFFFFFF.
uint32_t Crc32Update(uint32_t crc, const char *data, size_t len);
bool HashFile(const std::string &path, uint32_t &crcOut, uint64_t &sizeOut);

} // namespace pvp
