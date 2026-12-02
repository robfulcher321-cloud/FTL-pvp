#pragma once

// PvP session: finds the opponent, runs the handshake, keeps the link alive
// and logs every message. Pure C++ with no FTL headers, so it can be tested
// outside the game (see pvp/tests/).
//
// Game hooks (PvpHooks.cpp) only call Start(), Tick() and Stop(), and read
// StatusText() for the on-screen overlay.

#include "net/PvpProtocol.h"
#include "net/PvpTransport.h"

#include <cstdio>
#include <memory>
#include <string>
#include <deque>
#include <fstream>
#include <vector>

namespace pvp
{

struct Config
{
    enum class Mode { Off, Auto, Host, Join, Relay, Steam };
    Mode mode = Mode::Off;
    std::string peerIp = "127.0.0.1";
    uint16_t port = 27015;
    // Internet play without port forwarding (see DESIGN.md "Internet play"):
    std::string relayHost;          // mode=relay: the relay server (name or IP), relay=host[:port]
    uint16_t relayPort = 27016;
    std::string room;               // mode=relay: both players use the same room name
    std::string steamPeer;          // mode=steam: the other player's Steam ID or Steam friend name
    std::string dataFile = "ftl.dat";
    std::string logFile = "pvp_netlog.txt";
    bool logPings = false;
    bool fairDelay = true; // host: hold its own orders as long as the guest's take (fair_delay=0 switches it off)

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
    bool IsHost() const { return isHost; }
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

    // Write a line to the PvP log (for game-side diagnostics).
    void Note(const std::string &line) { LogLine(line); }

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

    // ftl.dat checksum, computed a slice per frame (no threads needed).
    std::ifstream hashFile;
    std::vector<char> hashBuf;
    uint32_t hashCrc = 0;
    uint64_t hashSize = 0;
    bool hashOk = false;

    uint64_t phaseStartMs = 0;
    uint64_t lastPingSentMs = 0;
    uint64_t lastHeardMs = 0;
    uint32_t pingCounter = 0;
    int lastPingMs = -1;
    std::string lastText;
    std::deque<std::vector<uint8_t>> gameInbox;
    std::string myArenaShip;
    std::string opponentArenaShip;
    uint32_t opponentArenaEntries = 0;

    FILE *logHandle = nullptr;
    std::string instanceTag;
};

// CRC32 helpers. Crc32Update takes and returns the running (un-finalised) value;
// start from 0xFFFFFFFF and XOR the end result with 0xFFFFFFFF.
uint32_t Crc32Update(uint32_t crc, const char *data, size_t len);
bool HashFile(const std::string &path, uint32_t &crcOut, uint64_t &sizeOut);

} // namespace pvp
