#include "PvpSession.h"
#include <algorithm>

#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

namespace pvp
{

// ---------------------------------------------------------------- config

static std::string Trim(const std::string &s)
{
    size_t a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return std::string();
    size_t b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

static std::string Lower(std::string s)
{
    for (auto &c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

Config Config::Load(const std::string &path, std::string *problem)
{
    Config c;
    std::ifstream in(path);
    if (!in) return c; // no file: PvP off

    std::string line;
    int lineNo = 0;
    while (std::getline(in, line))
    {
        ++lineNo;
        line = Trim(line);
        if (line.empty() || line[0] == '#') continue;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = Lower(Trim(line.substr(0, eq)));
        std::string val = Trim(line.substr(eq + 1));

        if (key == "mode")
        {
            std::string v = Lower(val);
            if (v == "auto") c.mode = Mode::Auto;
            else if (v == "host") c.mode = Mode::Host;
            else if (v == "join") c.mode = Mode::Join;
            else if (v == "off") c.mode = Mode::Off;
            else if (v == "relay") c.mode = Mode::Relay;
            else if (v == "steam") c.mode = Mode::Steam;
            else if (v == "lobby" || v == "menu") c.mode = Mode::Lobby;
            else if (problem) *problem = "pvp_config.txt line " + std::to_string(lineNo) + ": unknown mode '" + val + "'";
        }
        else if (key == "ip" || key == "peer_ip" || key == "host_ip") c.peerIp = val;
        else if (key == "port")
        {
            int p = std::atoi(val.c_str());
            if (p > 0 && p < 65536) c.port = (uint16_t)p;
            else if (problem) *problem = "pvp_config.txt line " + std::to_string(lineNo) + ": bad port";
        }
        else if (key == "lobby_port")
        {
            int p = std::atoi(val.c_str());
            if (p > 0 && p < 65536) c.lobbyPort = (uint16_t)p;
            else if (problem) *problem = "pvp_config.txt line " + std::to_string(lineNo) + ": bad lobby_port";
        }
        else if (key == "slots") c.lobbySlots = std::max(2, std::min(8, std::atoi(val.c_str())));
        else if (key == "rounds") c.lobbyRounds = std::max(1, std::min(99, std::atoi(val.c_str())));
        else if (key == "scrap_floor") c.scrapFloor = std::max(0, std::min(2000, std::atoi(val.c_str())));
        else if (key == "draft") c.draftShips = std::max(0, std::min(3, std::atoi(val.c_str())));
        else if (key == "game_name") c.gameName = val.substr(0, 24);
        else if (key == "relay")
        {
            size_t colon = val.rfind(':');
            c.relayHost = Trim(colon == std::string::npos ? val : val.substr(0, colon));
            int p = colon == std::string::npos ? 0 : std::atoi(val.c_str() + colon + 1);
            if (p > 0 && p < 65536) c.relayPort = (uint16_t)p;
        }
        else if (key == "room") c.room = val;
        else if (key == "steam" || key == "steam_id" || key == "steam_friend") c.steamPeer = val;
        else if (key == "data_file") c.dataFile = val;
        else if (key == "log_file") c.logFile = val;
        else if (key == "log_pings") c.logPings = (val == "1" || Lower(val) == "true");
        else if (key == "fair_delay") c.fairDelay = !(val == "0" || Lower(val) == "false" || Lower(val) == "off");
        else if (key == "reconnect_s") c.reconnectSeconds = std::max(0, std::min(600, std::atoi(val.c_str())));
        else if (key == "stall_pause_ms") c.stallPauseMs = std::max(0, std::min(9000, std::atoi(val.c_str())));
        else if (key == "test_api") c.testApi = (val == "1" || Lower(val) == "true" || Lower(val) == "on");
        else if (key == "ask_mode") c.askMode = !(val == "0" || Lower(val) == "false" || Lower(val) == "off");
        else if (key == "test_api_port")
        {
            int p = std::atoi(val.c_str());
            if (p >= 1024 && p < 65528) c.testApiPort = (uint16_t)p;
            else if (problem) *problem = "pvp_config.txt line " + std::to_string(lineNo) + ": bad test_api_port (1024 - 65527)";
        }
        else if (key == "name" || key == "player_name") c.playerName = val.substr(0, 16);
        else if (key == "lobby") c.lobby = !(val == "0" || Lower(val) == "false" || Lower(val) == "off");
        else if (key == "scrap" || key == "start_scrap") c.startScrap = std::max(0, std::min(2000, std::atoi(val.c_str())));
        else if (key == "shop_stock")
        {
            std::string v = Lower(val);
            if (v == "shared" || v == "per_player") c.shopPerPlayer = v == "per_player";
            else if (problem) *problem = "pvp_config.txt line " + std::to_string(lineNo) + ": unknown shop_stock '" + val + "' (shared, per_player)";
        }
        else if (key == "shop_weapons") c.shopWeapons = std::max(0, std::min(30, std::atoi(val.c_str())));
        else if (key == "shop_drones") c.shopDrones = std::max(0, std::min(30, std::atoi(val.c_str())));
        else if (key == "shop_augments") c.shopAugments = std::max(0, std::min(30, std::atoi(val.c_str())));
        else if (key == "shop_crew") c.shopCrew = std::max(0, std::min(30, std::atoi(val.c_str())));
        else if (key == "shop_missiles") c.shopMissiles = std::max(0, std::min(99, std::atoi(val.c_str())));
        else if (key == "shop_items") c.shopItems = std::max(5, std::min(40, std::atoi(val.c_str())));
        else if (key == "shop_drone_parts") c.shopDroneParts = std::max(0, std::min(99, std::atoi(val.c_str())));
        else if (key == "all_ships") c.allShips = !(val == "0" || Lower(val) == "false" || Lower(val) == "off");
        else if (key == "shop_seed") c.shopSeed = std::atoi(val.c_str());
        else if (key == "mirror_opponent") c.mirrorOpponent = !(val == "0" || Lower(val) == "false" || Lower(val) == "off");
        else if (key == "hazard" || key == "arena_hazard")
        {
            std::string v = Lower(val);
            if (v == "none" || v == "asteroids" || v == "sun" || v == "pulsar" || v == "nebula" || v == "storm") c.hazard = v;
            else if (problem) *problem = "pvp_config.txt line " + std::to_string(lineNo) + ": unknown hazard '" + val + "' (none, asteroids, sun, pulsar, nebula, storm)";
        }
    }
    if (problem && problem->empty())
    {
        if (c.mode == Mode::Relay && (c.relayHost.empty() || c.room.empty())) *problem = "pvp_config.txt: mode=relay needs relay=<server> and room=<a name you both use>";
        if (c.mode == Mode::Steam && c.steamPeer.empty()) *problem = "pvp_config.txt: mode=steam needs steam=<the other player's Steam ID or friend name>";
    }
    return c;
}

// ---------------------------------------------------------------- hashing

uint32_t Crc32Update(uint32_t crc, const char *data, size_t len)
{
    static uint32_t table[256];
    static bool tableReady = false;
    if (!tableReady)
    {
        for (uint32_t i = 0; i < 256; ++i)
        {
            uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
        tableReady = true;
    }
    for (size_t i = 0; i < len; ++i) crc = table[(crc ^ (uint8_t)data[i]) & 0xFF] ^ (crc >> 8);
    return crc;
}

bool HashFile(const std::string &path, uint32_t &crcOut, uint64_t &sizeOut)
{
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::vector<char> buf(1 << 20);
    uint32_t crc = 0xFFFFFFFFu;
    uint64_t total = 0;
    while (in)
    {
        in.read(buf.data(), (std::streamsize)buf.size());
        std::streamsize n = in.gcount();
        crc = Crc32Update(crc, buf.data(), (size_t)n);
        total += (uint64_t)n;
    }
    crcOut = crc ^ 0xFFFFFFFFu;
    sizeOut = total;
    return total > 0;
}

// ---------------------------------------------------------------- timings

static const uint64_t CONNECT_TRY_MS = 1500;   // auto: how long to try reaching a host
static const uint64_t RETRY_MS = 2000;         // join/host: wait before retrying
static const uint64_t HANDSHAKE_TIMEOUT_MS = 10000;
static const uint64_t PING_EVERY_MS = 1000;
static const uint64_t SILENCE_TIMEOUT_MS = 10000;
static const uint64_t RESEARCH_AFTER_LOST_MS = 3000;

// ---------------------------------------------------------------- session

Session::~Session()
{
    Stop("shutdown");
}

void Session::Start(const Config &config, const std::string &hyperspaceVersion)
{
    cfg = config;
    if (cfg.mode == Config::Mode::Off)
    {
        phase = Phase::Off;
        return;
    }

    // Two copies of FTL on one PC share the log file; tag each copy's lines.
    char tag[8];
    std::snprintf(tag, sizeof(tag), "%04X", (unsigned)((NowMs() ^ (uint64_t)(uintptr_t)this) & 0xFFFF));
    instanceTag = tag;
    logHandle = std::fopen(cfg.logFile.c_str(), "a");
    LogLine("=== PvP session start, mod " + std::string(PVP_MOD_VERSION) + ", protocol " + std::to_string(PROTOCOL_VERSION) + ", Hyperspace " + hyperspaceVersion);

    mine = HelloInfo();
    mine.hyperspaceVersion = hyperspaceVersion;

    phase = Phase::HashingData;
    phaseStartMs = NowMs();
    hashOk = hasher.Open(cfg.dataFile);
    connectionNo = 0;
    resumed = peerLeft = false;
    peerLeftWhy.clear();
    dataNote.clear();
}

void Session::Stop(const std::string &reason)
{
    if (transport.GetState() == Transport::State::Connected)
    {
        Send(Writer(MsgType::Bye).Str(reason).Data());
        transport.Poll(); // best effort flush
    }
    transport.Close();
    if (phase != Phase::Off) LogLine("=== PvP session stop: " + reason);
    phase = Phase::Off;
    if (logHandle)
    {
        std::fclose(logHandle);
        logHandle = nullptr;
    }
}

void Session::BeginSearch()
{
    sentHello = theirHelloOk = ourHelloAccepted = false;
    lastPingMs = -1;
    phaseStartMs = NowMs();

    if (cfg.mode == Config::Mode::Lobby)
    {
        // Nothing to look for until the organiser pairs us (StartLink).
        transport.Close();
        phase = Phase::Idle;
        detail.clear();
        return;
    }

    // In the middle of a fight the parts are kept: its host waits to be
    // called, its guest calls.
    if (cfg.mode == Config::Mode::Host || (cfg.mode == Config::Mode::Auto && mine.resumeRole == 1))
    {
        // (once a port has been taken the same one is asked for again: the guest was told it)
        bool ok = false;
        for (int k = 0; k < (listenPort ? 1 : std::max(1, portTries)) && !ok; ++k)
        {
            uint16_t p = listenPort ? listenPort : (uint16_t)(cfg.port + k);
            if (portTries > 1 && !listenPort && p == cfg.LobbyPort()) continue; // (the organiser's own)
            ok = transport.Listen(p);
            if (ok) listenPort = p;
        }
        if (ok)
        {
            phase = Phase::WaitingForPeer;
            detail.clear();
            if (portTries > 1) LogLine("fight link: listening on port " + std::to_string(listenPort));
        }
        else
        {
            phase = Phase::Lost; // retry later
            detail = transport.LastError();
        }
        return;
    }

    if (cfg.mode == Config::Mode::Relay || cfg.mode == Config::Mode::Steam)
    {
        bool ok = cfg.mode == Config::Mode::Relay ? transport.ConnectRelay(cfg.relayHost, cfg.relayPort, cfg.room) : transport.ConnectSteam(cfg.steamPeer);
        if (cfg.mode == Config::Mode::Steam && !steamSelfLogged)
        {
            steamSelfLogged = true;
            std::string self = Transport::SteamSelf();
            LogLine(self.empty() ? "steam: " + transport.LastError() : "steam: you are " + self + " - the other player puts that number (or your Steam name) in their pvp_config.txt");
        }
        phase = ok ? Phase::Searching : Phase::Lost;
        detail = ok ? std::string() : transport.LastError();
        return;
    }

    // Auto and Join both start by trying to reach the opponent.
    transport.Connect(cfg.peerIp, cfg.port);
    phase = Phase::Searching;
    detail.clear();
}

void Session::Tick()
{
    if (spectating) return; // (no line of our own: the organiser feeds us)
    uint64_t now = NowMs();

    switch (phase)
    {
    case Phase::Off:
    case Phase::Rejected:
    case Phase::Idle:
        return;

    case Phase::HashingData:
    {
        // ~4 MB per frame. The files under data/ are a few tens of MB, so
        // this is over in a moment; only a file that isn't a package is read
        // whole (a ~1 GB Multiverse ftl.dat then takes a few seconds).
        if (hashOk && !hasher.Step(4u << 20)) return;
        const DataHash &dh = hasher.Result();
        mine.dataKind = hashOk ? dh.kind : 0;
        mine.dataHash = dh.dataHash;
        mine.dataFiles = dh.dataFiles;
        mine.otherHash = dh.otherHash;
        mine.dataSize = dh.fileSize;
        char buf[300];
        if (mine.dataKind == 2)
            std::snprintf(buf, sizeof(buf), "game data %016llX (%u files under data/, by content), art and sound %016llX (%u files, by name and size), from %s",
                          (unsigned long long)dh.dataHash, dh.dataFiles, (unsigned long long)dh.otherHash, dh.otherFiles, cfg.dataFile.c_str());
        else if (mine.dataKind == 1)
            std::snprintf(buf, sizeof(buf), "%s is not read as a package (%s): CRC of the whole file %08llX (%llu bytes)", cfg.dataFile.c_str(), dh.problem.c_str(),
                          (unsigned long long)dh.dataHash, (unsigned long long)dh.fileSize);
        else std::snprintf(buf, sizeof(buf), "COULD NOT READ %s (%s)", cfg.dataFile.c_str(), dh.problem.c_str());
        LogLine(buf);
        BeginSearch();
        return;
    }

    case Phase::Searching:
        transport.Poll();
        if (transport.GetState() == Transport::State::Connected) { OnConnected(); return; }
        if (cfg.mode == Config::Mode::Relay || cfg.mode == Config::Mode::Steam)
        {
            // Waiting for the other player can take as long as it takes.
            if (transport.GetState() == Transport::State::Failed) Drop(Phase::Lost, transport.LastError());
            return;
        }
        if (transport.GetState() == Transport::State::Failed || now - phaseStartMs > CONNECT_TRY_MS)
        {
            if (cfg.mode == Config::Mode::Auto && mine.resumeRole != 2)
            {
                // Nobody hosting: become the host.
                if (transport.Listen(cfg.port))
                {
                    phase = Phase::WaitingForPeer;
                    // Random wait so two auto players on different PCs don't
                    // both sit listening forever.
                    phaseStartMs = now + (uint64_t)(std::rand() % 4000);
                    detail.clear();
                }
                else
                {
                    // Port taken (probably another copy on this PC is hosting): try again.
                    transport.Connect(cfg.peerIp, cfg.port);
                    phaseStartMs = now;
                }
            }
            else if (now - phaseStartMs > RETRY_MS)
            {
                transport.Connect(cfg.peerIp, cfg.port);
                phaseStartMs = now;
            }
        }
        return;

    case Phase::WaitingForPeer:
        transport.Poll();
        if (transport.GetState() == Transport::State::Connected) { OnConnected(); return; }
        if (transport.GetState() == Transport::State::Failed)
        {
            Drop(Phase::Lost, transport.LastError());
            return;
        }
        if (cfg.mode == Config::Mode::Auto && mine.resumeRole != 1 && now > phaseStartMs && now - phaseStartMs > 6000)
        {
            transport.Close();
            BeginSearch();
        }
        return;

    case Phase::Lost:
        if (now - phaseStartMs > (mine.resumeRole ? (uint64_t)500 : RESEARCH_AFTER_LOST_MS)) BeginSearch();
        return;

    case Phase::Handshaking:
    case Phase::Ready:
        break;
    }

    // Connected phases.
    transport.Poll();
    std::vector<uint8_t> frame;
    while (transport.PopFrame(frame))
    {
        lastHeardMs = now;
        HandleFrame(frame);
        if (phase != Phase::Handshaking && phase != Phase::Ready) return;
    }

    if (transport.GetState() != Transport::State::Connected)
    {
        Drop(Phase::Lost, transport.LastError());
        return;
    }

    if (phase == Phase::Handshaking && now - phaseStartMs > HANDSHAKE_TIMEOUT_MS)
    {
        Drop(Phase::Lost, "handshake timed out");
        return;
    }

    if (now - lastPingSentMs > PING_EVERY_MS)
    {
        lastPingSentMs = now;
        Send(Writer(MsgType::Ping).U32(++pingCounter).U64(now).Data());
    }

    if (now - lastHeardMs > SILENCE_TIMEOUT_MS)
    {
        Drop(Phase::Lost, "opponent stopped responding");
        return;
    }

    transport.Poll(); // flush anything queued this tick
}

void Session::OnConnected()
{
    isHost = transport.Role() != 0 ? transport.Role() == 1 : (phase == Phase::WaitingForPeer);
    phase = Phase::Handshaking;
    phaseStartMs = lastHeardMs = lastPingSentMs = NowMs();
    LogLine("connected to " + transport.PeerAddress() + (isHost ? " (we are HOST)" : " (we are GUEST)"));
    Send(EncodeHello(mine));
    sentHello = true;
}

void Session::HandleFrame(const std::vector<uint8_t> &frame)
{
    Reader r(frame);
    MsgType type = r.Type();

    switch (type)
    {
    case MsgType::Hello:
    {
        HelloInfo theirs;
        bool decoded = DecodeHello(r, theirs);
        std::string reason = decoded ? CheckCompatible(mine, theirs) : "malformed handshake";
        if (reason.empty() && mine.orgGame && expectPeer >= 0 && theirs.orgPlayer != expectPeer + 1)
            reason = "not the opponent the organiser paired this player with (player " + std::to_string((int)theirs.orgPlayer - 1) + " called, player " + std::to_string(expectPeer) + " is expected)";
        Log("RECV", frame, "hs=" + theirs.hyperspaceVersion + " pvp=" + theirs.pvpVersion);
        Send(Writer(MsgType::HelloResult).U8(reason.empty() ? 1 : 0).Str(reason).Data());
        if (!reason.empty())
        {
            transport.Poll(); // flush the rejection so they see why
            Drop(Phase::Rejected, reason);
            return;
        }
        theirHelloOk = true;
        dataNote = CompatibilityNote(mine, theirs);
        if (!dataNote.empty()) LogLine("note: " + dataNote);
        // The same fight, the opposite parts: carry on as before, whoever
        // called whom this time.
        resumed = mine.resumeRole != 0 && theirs.resumeRole != 0 && mine.resumeFight == theirs.resumeFight && mine.resumeRole != theirs.resumeRole;
        if (resumed)
        {
            bool was = isHost;
            isHost = mine.resumeRole == 1;
            LogLine(std::string("reconnected into fight #") + std::to_string(mine.resumeFight) + " as " + (isHost ? "HOST" : "GUEST") + (was != isHost ? " (parts kept, the connection came up the other way round)" : ""));
        }
        else if (mine.resumeRole != 0)
            LogLine("connected, but the opponent isn't in our fight #" + std::to_string(mine.resumeFight) + " any more (theirs: #" + std::to_string(theirs.resumeFight) + " part " + std::to_string(theirs.resumeRole) + ")");
        break;
    }
    case MsgType::HelloResult:
    {
        bool ok = r.U8() != 0;
        std::string reason = r.Str();
        Log("RECV", frame, ok ? "accepted" : reason);
        if (!ok)
        {
            Drop(Phase::Rejected, "opponent's game refused: " + reason);
            return;
        }
        ourHelloAccepted = true;
        break;
    }
    case MsgType::Ping:
    {
        uint32_t id = r.U32();
        uint64_t t = r.U64();
        if (cfg.logPings) Log("RECV", frame);
        Send(Writer(MsgType::Pong).U32(id).U64(t).Data());
        break;
    }
    case MsgType::Pong:
    {
        r.U32();
        uint64_t t = r.U64();
        if (r.Ok()) lastPingMs = (int)(NowMs() - t);
        if (cfg.logPings) Log("RECV", frame);
        break;
    }
    case MsgType::Text:
        lastText = r.Str();
        Log("RECV", frame, "\"" + lastText + "\"");
        break;
    case MsgType::ArenaShip:
        opponentArenaShip = r.Str();
        peerLeft = false;
        // (a re-announcement after a reconnect into the same fight is not a new entry)
        if (!(resumed && opponentArenaShip == lastOpponentShip)) ++opponentArenaEntries;
        lastOpponentShip = opponentArenaShip;
        Log("RECV", frame, opponentArenaShip);
        break;
    case MsgType::ArenaLeave:
        opponentArenaShip.clear();
        peerLeft = true;
        peerLeftWhy = "left the arena";
        Log("RECV", frame);
        break;
    case MsgType::Bye:
    {
        std::string reason = r.Str();
        Log("RECV", frame, reason);
        Drop(Phase::Lost, "opponent left (" + reason + ")");
        peerLeft = true;
        peerLeftWhy = reason;
        return;
    }
    default:
        if ((uint8_t)type >= FIRST_GAME_MSG && phase == Phase::Ready)
        {
            if (cfg.logPings || DeliveryOf(type) != Delivery::State) Log("RECV", frame);
            gameInbox.push_back(frame);
            if (gameInbox.size() > 2000) gameInbox.pop_front(); // game not reading: don't grow forever
        }
        else
        {
            Log("RECV", frame, "UNKNOWN TYPE - ignored");
        }
        break;
    }

    if (phase == Phase::Handshaking && theirHelloOk && ourHelloAccepted)
    {
        phase = Phase::Ready;
        detail.clear();
        ++connectionNo;
        peerLeft = false;
        LogLine("handshake complete - ready");
        // Reconnected while already in an arena run: tell them again.
        if (!myArenaShip.empty()) Send(Writer(MsgType::ArenaShip).Str(myArenaShip).Data());
    }
}

void Session::StartLink(bool host, const std::string &ip, uint16_t port, int tries, uint32_t game, int me, int peer)
{
    if (phase == Phase::Off) return;
    if (spectating) StopSpectate("a fight of our own");
    if (transport.GetState() == Transport::State::Connected)
    {
        Send(Writer(MsgType::Bye).Str("next fight").Data());
        transport.Poll();
    }
    transport.Close();
    opponentArenaShip.clear();
    lastOpponentShip.clear();
    gameInbox.clear();
    peerLeft = false;
    resumed = false;
    mine.resumeRole = 0;
    mine.resumeFight = 0;
    mine.orgGame = game;
    mine.orgPlayer = (uint8_t)(me + 1);
    expectPeer = peer;
    cfg.mode = host ? Config::Mode::Host : Config::Mode::Join;
    cfg.peerIp = ip;
    cfg.port = port;
    portTries = host ? std::max(1, tries) : 1;
    listenPort = 0;
    LogLine(std::string("fight link: game ") + std::to_string(game) + ", we are player " + std::to_string(me) + " and " + (host ? "HOST the fight against player " + std::to_string(peer) + " (port " + std::to_string(port) + (tries > 1 ? " or one of the next" : "") + ")"
                                                                                                                        : "JOIN player " + std::to_string(peer) + " at " + ip + ":" + std::to_string(port)));
    // (still reading the game data: the search begins when that is done)
    if (phase != Phase::HashingData) BeginSearch();
}

void Session::Park(const std::string &why)
{
    if (phase == Phase::Off) return;
    if (spectating) StopSpectate(why);
    bool had = phase != Phase::Idle && phase != Phase::HashingData;
    if (transport.GetState() == Transport::State::Connected)
    {
        Send(Writer(MsgType::Bye).Str(why).Data());
        transport.Poll();
    }
    transport.Close();
    opponentArenaShip.clear();
    lastOpponentShip.clear();
    myArenaShip.clear();
    gameInbox.clear();
    mine.resumeRole = 0;
    mine.resumeFight = 0;
    mine.orgGame = 0;
    mine.orgPlayer = 0;
    expectPeer = -1;
    listenPort = 0;
    portTries = 1;
    resumed = peerLeft = false;
    cfg.mode = Config::Mode::Lobby;
    if (had) LogLine("fight link: closed (" + why + ")");
    if (phase != Phase::HashingData) { phase = Phase::Idle; detail.clear(); }
}

void Session::SetFight(uint8_t role, uint32_t fightId)
{
    if (mine.resumeRole == role && mine.resumeFight == fightId) return;
    mine.resumeRole = role;
    mine.resumeFight = fightId;
    if (role == 0) resumed = false;
}

uint64_t Session::MsSinceHeard() const
{
    if (phase != Phase::Ready) return 0;
    uint64_t now = NowMs();
    return now > lastHeardMs ? now - lastHeardMs : 0;
}

void Session::SendText(const std::string &text)
{
    if (phase != Phase::Ready) return;
    Send(Writer(MsgType::Text).Str(text).Data());
}

void Session::SendGame(const std::vector<uint8_t> &frame)
{
    if (phase != Phase::Ready || frame.empty() || spectating) return;
    Send(frame);
    if (gameTap && IsHost()) gameTap(frame);
}

void Session::StartSpectate()
{
    if (phase == Phase::Off || phase == Phase::HashingData) return;
    if (!spectating) Park("spectating");
    spectating = true;
    isHost = false;
    mine.resumeRole = 0;
    mine.resumeFight = 0;
    gameInbox.clear();
    peerLeft = resumed = false;
    phase = Phase::Ready;
    detail.clear();
    lastHeardMs = NowMs();
    LogLine("spectate: the link is now a feed of another fight (read only)");
}

void Session::StopSpectate(const std::string &why)
{
    if (!spectating) return;
    spectating = false;
    gameInbox.clear();
    if (phase == Phase::Ready) { phase = Phase::Idle; detail.clear(); }
    LogLine("spectate: feed closed (" + why + ")");
}

void Session::FeedSpectate(const std::vector<uint8_t> &msg)
{
    if (!spectating || msg.empty()) return;
    gameInbox.push_back(msg);
    if (gameInbox.size() > 2000) gameInbox.pop_front();
    lastHeardMs = NowMs();
}

bool Session::PopGame(std::vector<uint8_t> &out)
{
    if (gameInbox.empty()) return false;
    out = std::move(gameInbox.front());
    gameInbox.pop_front();
    return true;
}

void Session::SendArenaShip(const std::string &blueprint)
{
    myArenaShip = blueprint;
    LogLine("arena: entering with " + blueprint);
    if (phase == Phase::Ready) Send(Writer(MsgType::ArenaShip).Str(blueprint).Data());
}

void Session::SendArenaLeave()
{
    if (myArenaShip.empty()) return;
    myArenaShip.clear();
    LogLine("arena: leaving");
    if (phase == Phase::Ready) Send(Writer(MsgType::ArenaLeave).Data());
}

void Session::Send(const std::vector<uint8_t> &frame)
{
    if (spectating) return; // (read only)
    MsgType t = frame.empty() ? (MsgType)0 : (MsgType)frame[0];
    if (cfg.logPings || DeliveryOf(t) != Delivery::State) Log("SEND", frame);
    transport.SendFrame(frame);
}

void Session::Drop(Phase newPhase, const std::string &reason)
{
    transport.Close();
    opponentArenaShip.clear();
    gameInbox.clear();
    phase = newPhase;
    detail = reason;
    phaseStartMs = NowMs();
    LogLine((newPhase == Phase::Rejected ? "REJECTED: " : "disconnected: ") + reason);
}

void Session::Log(const char *dir, const std::vector<uint8_t> &frame, const std::string &extra)
{
    MsgType t = frame.empty() ? (MsgType)0 : (MsgType)frame[0];
    std::string line = std::string(dir) + " " + NameOf(t) + " (" + std::to_string(frame.size()) + " bytes)";
    if (!extra.empty()) line += " " + extra;
    LogLine(line);
}

void Session::LogLine(const std::string &line)
{
    if (!logHandle) return;
    std::fprintf(logHandle, "[%llu][%s] %s\n", (unsigned long long)NowMs(), instanceTag.c_str(), line.c_str());
    std::fflush(logHandle);
}

std::string Session::StatusText() const
{
    std::string where = cfg.peerIp + ":" + std::to_string(cfg.port);
    switch (phase)
    {
    case Phase::Off: return std::string();
    case Phase::Idle: return std::string();
    case Phase::HashingData: return "PvP: checking game data...";
    case Phase::Searching:
        if (cfg.mode == Config::Mode::Relay || cfg.mode == Config::Mode::Steam)
            return "PvP: waiting for " + (transport.WaitingFor().empty() ? std::string("the opponent") : transport.WaitingFor()) + "...";
        return "PvP: looking for opponent at " + where + "...";
    case Phase::WaitingForPeer: return "PvP: hosting on port " + std::to_string(listenPort ? listenPort : cfg.port) + ", waiting for opponent...";
    case Phase::Handshaking: return "PvP: connected to " + transport.PeerAddress() + ", verifying...";
    case Phase::Ready:
    {
        std::string s = "PvP: READY vs " + transport.PeerAddress();
        if (lastPingMs >= 0) s += " (" + std::to_string(lastPingMs) + " ms)";
        return s;
    }
    case Phase::Rejected: return "PvP: can't play - " + detail;
    case Phase::Lost: return "PvP: " + (detail.empty() ? std::string("disconnected") : detail) + " - retrying...";
    }
    return std::string();
}

} // namespace pvp
