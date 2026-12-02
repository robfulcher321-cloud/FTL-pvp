// Runs two PvP sessions in one process over localhost, no game needed.
// Build: see pvp/tests/run.sh
#include "features/pvp/PvpSession.h"

#include <cstdlib>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <thread>
#include <cstring>
#include <zlib.h>

using namespace pvp;

static int failures = 0;
#define CHECK(cond, msg) do { if (!(cond)) { std::printf("  FAIL: %s\n", msg); ++failures; } else std::printf("  ok: %s\n", msg); } while (0)

static void WriteFile(const char *path, const std::string &content)
{
    std::ofstream f(path, std::ios::binary);
    f << content;
}

// A PKG archive (FTL's ftl.dat format) with the given files, in the given
// order, each stored plain or deflated.
struct PkgFile { std::string path, content; bool deflate; };
static void Be(std::string &o, uint32_t v, int bytes) { for (int i = bytes - 1; i >= 0; --i) o.push_back((char)(v >> (8 * i))); }
static void WritePkg(const char *path, const std::vector<PkgFile> &files)
{
    std::string index, paths, data;
    std::vector<std::string> blobs;
    for (const PkgFile &f : files)
    {
        std::string b = f.content;
        if (f.deflate)
        {
            uLongf n = compressBound((uLong)f.content.size());
            b.assign(n, 0);
            compress((Bytef *)&b[0], &n, (const Bytef *)f.content.data(), (uLong)f.content.size());
            b.resize(n);
        }
        blobs.push_back(b);
    }
    size_t pathBytes = 0;
    for (const PkgFile &f : files) pathBytes += f.path.size() + 1;
    uint32_t dataStart = 16 + 20 * (uint32_t)files.size() + (uint32_t)pathBytes;
    for (size_t i = 0; i < files.size(); ++i)
    {
        Be(index, 0x12345678u + (uint32_t)i, 4);
        Be(index, (files[i].deflate ? 1u << 24 : 0u) | (uint32_t)paths.size(), 4);
        Be(index, dataStart + (uint32_t)data.size(), 4);
        Be(index, (uint32_t)blobs[i].size(), 4);
        Be(index, (uint32_t)files[i].content.size(), 4);
        paths += files[i].path;
        paths.push_back('\0');
        data += blobs[i];
    }
    std::string out = "PKG\n";
    Be(out, 16, 2); Be(out, 20, 2); Be(out, (uint32_t)files.size(), 4); Be(out, (uint32_t)paths.size(), 4);
    WriteFile(path, out + index + paths + data);
}

static bool RunUntil(Session &a, Session &b, int ms, bool (*done)(Session &, Session &))
{
    for (int t = 0; t < ms; t += 5)
    {
        a.Tick();
        b.Tick();
        if (done(a, b)) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

static Config MakeCfg(Config::Mode mode, uint16_t port, const char *data, const char *log)
{
    Config c;
    c.mode = mode;
    c.port = port;
    c.dataFile = data;
    c.logFile = log;
    return c;
}

int main()
{
    WriteFile("pvp_test_data_a.dat", "same mod content");
    WriteFile("pvp_test_data_b.dat", "same mod content");
    WriteFile("pvp_test_data_c.dat", "DIFFERENT mod content");

    std::printf("1) auto + auto on one PC, same data -> both READY\n");
    {
        Session a, b;
        a.Start(MakeCfg(Config::Mode::Auto, 27101, "pvp_test_data_a.dat", "pvp_test_log_a.txt"), "1.23.2");
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        b.Start(MakeCfg(Config::Mode::Auto, 27101, "pvp_test_data_b.dat", "pvp_test_log_b.txt"), "1.23.2");
        bool ok = RunUntil(a, b, 8000, [](Session &x, Session &y) { return x.IsReady() && y.IsReady(); });
        CHECK(ok, "both sides reach READY");
        std::printf("     A: %s\n     B: %s\n", a.StatusText().c_str(), b.StatusText().c_str());

        RunUntil(a, b, 2500, [](Session &x, Session &y) { return x.LastPingMs() >= 0 && y.LastPingMs() >= 0; });
        CHECK(a.LastPingMs() >= 0 && b.LastPingMs() >= 0, "ping measured both ways");

        a.SendText("hello from A");
        RunUntil(a, b, 1000, [](Session &, Session &y) { return y.LastText() == "hello from A"; });
        CHECK(b.LastText() == "hello from A", "text message A -> B");

        a.SendArenaShip("PLAYER_SHIP_HARD");
        RunUntil(a, b, 1000, [](Session &, Session &y) { return y.OpponentArenaShip() == "PLAYER_SHIP_HARD"; });
        CHECK(b.OpponentArenaShip() == "PLAYER_SHIP_HARD" && b.OpponentArenaEntries() == 1, "arena ship A -> B");
        b.SendArenaShip("PLAYER_SHIP_FED");
        RunUntil(a, b, 1000, [](Session &x, Session &) { return x.OpponentArenaShip() == "PLAYER_SHIP_FED"; });
        CHECK(a.OpponentArenaShip() == "PLAYER_SHIP_FED", "arena ship B -> A");
        a.SendArenaLeave();
        RunUntil(a, b, 1000, [](Session &, Session &y) { return y.OpponentArenaShip().empty(); });
        CHECK(b.OpponentArenaShip().empty(), "arena leave clears opponent ship");
        a.SendArenaShip("PLAYER_SHIP_HARD");
        RunUntil(a, b, 1000, [](Session &, Session &y) { return y.OpponentArenaEntries() == 2; });
        CHECK(b.OpponentArenaEntries() == 2, "re-entering the arena is noticed");

        a.Stop("test over");
        RunUntil(a, b, 1000, [](Session &, Session &y) { return y.GetPhase() == Session::Phase::Lost; });
        CHECK(b.GetPhase() == Session::Phase::Lost, "B notices A leaving");
        CHECK(b.OpponentArenaShip().empty(), "disconnect clears opponent arena ship");
        std::printf("     B: %s\n", b.StatusText().c_str());
    }

    std::printf("2) host + join, different mods -> both REJECTED with a reason\n");
    {
        Session h, j;
        h.Start(MakeCfg(Config::Mode::Host, 27102, "pvp_test_data_a.dat", "pvp_test_log_h.txt"), "1.23.2");
        j.Start(MakeCfg(Config::Mode::Join, 27102, "pvp_test_data_c.dat", "pvp_test_log_j.txt"), "1.23.2");
        bool ok = RunUntil(h, j, 8000, [](Session &x, Session &y) {
            return x.GetPhase() == Session::Phase::Rejected && y.GetPhase() == Session::Phase::Rejected;
        });
        CHECK(ok, "both sides refuse to play");
        std::printf("     host: %s\n     join: %s\n", h.StatusText().c_str(), j.StatusText().c_str());
    }

    std::printf("3) Hyperspace version mismatch -> REJECTED\n");
    {
        Session h, j;
        h.Start(MakeCfg(Config::Mode::Host, 27103, "pvp_test_data_a.dat", "pvp_test_log_h2.txt"), "1.23.2");
        j.Start(MakeCfg(Config::Mode::Join, 27103, "pvp_test_data_b.dat", "pvp_test_log_j2.txt"), "1.22.0");
        bool ok = RunUntil(h, j, 8000, [](Session &x, Session &y) {
            return x.GetPhase() == Session::Phase::Rejected && y.GetPhase() == Session::Phase::Rejected;
        });
        CHECK(ok, "version mismatch refused");
        std::printf("     host: %s\n", h.StatusText().c_str());
    }

    std::printf("4) join starts before host exists -> keeps retrying, then connects\n");
    {
        Session h, j;
        j.Start(MakeCfg(Config::Mode::Join, 27104, "pvp_test_data_b.dat", "pvp_test_log_j3.txt"), "1.23.2");
        for (int i = 0; i < 300; ++i) { j.Tick(); std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
        CHECK(!j.IsReady(), "not ready while no host");
        std::printf("     join (alone): %s\n", j.StatusText().c_str());
        h.Start(MakeCfg(Config::Mode::Host, 27104, "pvp_test_data_a.dat", "pvp_test_log_h3.txt"), "1.23.2");
        bool ok = RunUntil(h, j, 8000, [](Session &x, Session &y) { return x.IsReady() && y.IsReady(); });
        CHECK(ok, "connects once host appears");
    }

    std::printf("5) config parsing\n");
    {
        WriteFile("pvp_test_cfg.txt", "# comment\nmode = Join\nip=192.168.1.20\nport=28000\n");
        Config c = Config::Load("pvp_test_cfg.txt");
        CHECK(c.mode == Config::Mode::Join && c.peerIp == "192.168.1.20" && c.port == 28000, "reads mode/ip/port");
        Config missing = Config::Load("pvp_test_missing.txt");
        CHECK(missing.mode == Config::Mode::Off, "missing file => PvP off");
        std::string problem;
        WriteFile("pvp_test_cfg2.txt", "mode=banana\n");
        Config::Load("pvp_test_cfg2.txt", &problem);
        CHECK(!problem.empty(), "bad mode reported");
    }

    // Needs pvp/relay/relay.py running on port 27190 (run.sh starts it).
    if (std::getenv("PVP_TEST_RELAY"))
    {
        std::printf("7) two players through the relay, same room -> READY, first one hosts\n");
        Session a, b, c;
        Config ca = MakeCfg(Config::Mode::Relay, 0, "pvp_test_data_a.dat", "pvp_test_log_a.txt");
        ca.relayHost = "localhost"; ca.relayPort = 27190; ca.room = "test-room";
        Config cb = ca; cb.dataFile = "pvp_test_data_b.dat"; cb.logFile = "pvp_test_log_b.txt";
        a.Start(ca, "1.23.2");
        RunUntil(a, c, 600, [](Session &, Session &) { return false; });
        CHECK(a.GetPhase() == Session::Phase::Searching, "first player waits at the relay");
        std::printf("     A: %s\n", a.StatusText().c_str());
        b.Start(cb, "1.23.2");
        bool ok = RunUntil(a, b, 8000, [](Session &x, Session &y) { return x.IsReady() && y.IsReady(); });
        CHECK(ok, "both sides reach READY through the relay");
        CHECK(a.IsHost() && !b.IsHost(), "first in the room is the host");
        std::printf("     A: %s\n     B: %s\n", a.StatusText().c_str(), b.StatusText().c_str());
        a.SendText("through the relay");
        RunUntil(a, b, 1000, [](Session &, Session &y) { return y.LastText() == "through the relay"; });
        CHECK(b.LastText() == "through the relay", "text message A -> B through the relay");
        std::vector<uint8_t> big(200000, 7);
        big[0] = 12; // a game message type
        a.SendGame(big);
        std::vector<uint8_t> got;
        bool arrived = false;
        for (int i = 0; i < 300 && !arrived; ++i) { a.Tick(); b.Tick(); arrived = b.PopGame(got); std::this_thread::sleep_for(std::chrono::milliseconds(5)); }
        CHECK(arrived && got == big, "a 200 kB game message arrives whole");
        a.Stop("test over");
        RunUntil(a, b, 1500, [](Session &, Session &y) { return y.GetPhase() == Session::Phase::Lost; });
        CHECK(b.GetPhase() == Session::Phase::Lost, "B notices A leaving (relay closes the pair)");

        std::printf("8) relay mode without a room is a config problem; Steam mode without Steam says so\n");
        std::string problem;
        WriteFile("pvp_test_cfg3.txt", "mode=relay\nrelay=example.org:1234\n");
        Config r = Config::Load("pvp_test_cfg3.txt", &problem);
        CHECK(!problem.empty() && r.relayHost == "example.org" && r.relayPort == 1234, "relay=host:port read, missing room reported");
        Session s;
        Config cs = MakeCfg(Config::Mode::Steam, 0, "pvp_test_data_a.dat", "pvp_test_log_a.txt");
        cs.steamPeer = "76561198000000000";
        s.Start(cs, "1.23.2");
        RunUntil(s, c, 500, [](Session &, Session &) { return false; });
        CHECK(s.GetPhase() == Session::Phase::Lost, "no Steam here -> not connected, with the reason");
        std::printf("     S: %s\n", s.StatusText().c_str());
    }

    std::printf("9) ftl.dat as a package: compared by what is in it, not by its bytes\n");
    {
        std::string blue(5000, 'b'), lua = "script.on_load(function() end)\n", img(3000, 'i'), img2(3000, 'j');
        WritePkg("pkg_a.dat", { {"data/blueprints.xml", blue, false}, {"data/mv_scripts/core.lua", lua, false}, {"img/ship/a.png", img, false} });
        // the same files in another order, one deflated, a path spelled with other case / slashes
        WritePkg("pkg_b.dat", { {"img/ship/a.png", img, false}, {"Data\\mv_scripts\\core.lua", lua, true}, {"data/blueprints.xml", blue, true} });
        // one data file differs by one byte
        std::string blue2 = blue; blue2[2500] = 'c';
        WritePkg("pkg_c.dat", { {"data/blueprints.xml", blue2, false}, {"data/mv_scripts/core.lua", lua, false}, {"img/ship/a.png", img, false} });
        // an extra image: allowed, with a note
        WritePkg("pkg_d.dat", { {"data/blueprints.xml", blue, false}, {"data/mv_scripts/core.lua", lua, false}, {"img/ship/a.png", img2, false}, {"img/ship/extra.png", img, false} });
        DataHasher ha, hb, hc, hd;
        ha.Open("pkg_a.dat"); while (!ha.Step(1000)) {}
        hb.Open("pkg_b.dat"); while (!hb.Step(1000)) {}
        hc.Open("pkg_c.dat"); while (!hc.Step(1 << 20)) {}
        hd.Open("pkg_d.dat"); while (!hd.Step(1 << 20)) {}
        CHECK(ha.Result().kind == 2 && ha.Result().dataFiles == 2 && ha.Result().otherFiles == 1, "package read: 2 data files, 1 other");
        CHECK(ha.Result().dataHash == hb.Result().dataHash && ha.Result().otherHash == hb.Result().otherHash, "other order / deflated / other spelling of the path -> same hashes");
        CHECK(ha.Result().dataHash != hc.Result().dataHash, "one byte of a data file changed -> different data hash");
        CHECK(ha.Result().dataHash == hd.Result().dataHash && ha.Result().otherHash != hd.Result().otherHash, "an extra image -> same data hash, different art hash");
        {
            Session a, b;
            a.Start(MakeCfg(Config::Mode::Host, 27141, "pkg_a.dat", "pvp_test_log_a.txt"), "1.23.2");
            b.Start(MakeCfg(Config::Mode::Join, 27141, "pkg_b.dat", "pvp_test_log_b.txt"), "1.23.2");
            bool ok = RunUntil(a, b, 6000, [](Session &x, Session &y) { return x.IsReady() && y.IsReady(); });
            CHECK(ok && a.DataNote().empty(), "byte-different packages with the same contents -> READY");
        }
        {
            Session a, b;
            a.Start(MakeCfg(Config::Mode::Host, 27142, "pkg_a.dat", "pvp_test_log_a.txt"), "1.23.2");
            b.Start(MakeCfg(Config::Mode::Join, 27142, "pkg_c.dat", "pvp_test_log_b.txt"), "1.23.2");
            RunUntil(a, b, 6000, [](Session &x, Session &y) { return x.GetPhase() == Session::Phase::Rejected && y.GetPhase() == Session::Phase::Rejected; });
            CHECK(a.GetPhase() == Session::Phase::Rejected && a.StatusText().find("installed mods differ") != std::string::npos, "different game data -> REJECTED");
            std::printf("     A: %s\n", a.StatusText().c_str());
        }
        {
            Session a, b;
            a.Start(MakeCfg(Config::Mode::Host, 27143, "pkg_a.dat", "pvp_test_log_a.txt"), "1.23.2");
            b.Start(MakeCfg(Config::Mode::Join, 27143, "pkg_d.dat", "pvp_test_log_b.txt"), "1.23.2");
            bool ok = RunUntil(a, b, 6000, [](Session &x, Session &y) { return x.IsReady() && y.IsReady(); });
            CHECK(ok && !a.DataNote().empty() && !b.DataNote().empty(), "only art differs -> READY, with a note on both sides");
            std::printf("     note: %s\n", a.DataNote().c_str());
        }
        {
            Session a, b; // a package against a file that isn't one
            a.Start(MakeCfg(Config::Mode::Host, 27144, "pkg_a.dat", "pvp_test_log_a.txt"), "1.23.2");
            b.Start(MakeCfg(Config::Mode::Join, 27144, "pvp_test_data_a.dat", "pvp_test_log_b.txt"), "1.23.2");
            RunUntil(a, b, 6000, [](Session &x, Session &y) { return x.GetPhase() == Session::Phase::Rejected && y.GetPhase() == Session::Phase::Rejected; });
            CHECK(a.GetPhase() == Session::Phase::Rejected, "a package against a file that isn't one -> REJECTED");
        }
        if (const char *real = std::getenv("PVP_TEST_FTLDAT"))
        {
            DataHasher h;
            bool opened = h.Open(real);
            int steps = 0;
            while (opened && !h.Step(4u << 20)) ++steps;
            std::printf("     %s: kind %d, %u data files, %u others, data %016llX, art %016llX, %d slices%s%s\n", real, h.Result().kind, h.Result().dataFiles, h.Result().otherFiles,
                        (unsigned long long)h.Result().dataHash, (unsigned long long)h.Result().otherHash, steps, h.Result().problem.empty() ? "" : " - ", h.Result().problem.c_str());
            CHECK(opened && h.Result().kind == 2 && h.Result().dataFiles > 10, "a real ftl.dat is read as a package");
        }
    }

    std::printf("10) a fight and the connection under it: line cut -> found again, parts kept\n");
    {
        Session a, b;
        a.Start(MakeCfg(Config::Mode::Auto, 27151, "pkg_a.dat", "pvp_test_log_a.txt"), "1.23.2");
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        b.Start(MakeCfg(Config::Mode::Auto, 27151, "pkg_a.dat", "pvp_test_log_b.txt"), "1.23.2");
        bool ok = RunUntil(a, b, 9000, [](Session &x, Session &y) { return x.IsReady() && y.IsReady(); });
        CHECK(ok && a.IsHost() != b.IsHost(), "auto + auto: READY, one host");
        Session &host = a.IsHost() ? a : b, &guest = a.IsHost() ? b : a;
        host.SendArenaShip("SHIP_H"); guest.SendArenaShip("SHIP_G");
        RunUntil(a, b, 1000, [](Session &x, Session &y) { return !x.OpponentArenaShip().empty() && !y.OpponentArenaShip().empty(); });
        uint32_t entriesBefore = host.OpponentArenaEntries();
        host.SetFight(1, 4711); guest.SetFight(2, 4711);
        // The line dies on the HOST's side this time; with mode=auto the old
        // guest would otherwise have become the listener.
        host.DebugCutLine();
        bool lost = RunUntil(a, b, 3000, [](Session &x, Session &y) { return !x.IsReady() && !y.IsReady(); });
        CHECK(lost && !guest.PeerLeft() && !host.PeerLeft(), "both notice; nobody 'left'");
        ok = RunUntil(a, b, 12000, [](Session &x, Session &y) { return x.IsReady() && y.IsReady(); });
        CHECK(ok, "found each other again");
        CHECK(host.IsHost() && !guest.IsHost(), "the host is still the host, the guest still the guest");
        CHECK(host.Resumed() && guest.Resumed() && host.ConnectionNo() == 2 && guest.ConnectionNo() == 2, "both know it is the same fight on a new connection");
        RunUntil(a, b, 500, [](Session &, Session &) { return false; });
        CHECK(host.OpponentArenaEntries() == entriesBefore && host.OpponentArenaShip() == "SHIP_G", "the opponent's ship is re-announced without counting as a new arena entry");
        // The guest's line dies; meanwhile the host has moved on to another fight.
        guest.DebugCutLine();
        host.SetFight(1, 9999);
        ok = RunUntil(a, b, 12000, [](Session &x, Session &y) { return x.IsReady() && y.IsReady(); });
        CHECK(ok && !guest.Resumed() && !host.Resumed(), "reconnected, but into different fights: not a resume");
        CHECK(host.IsHost() && !guest.IsHost(), "each still plays the part of the fight it is in");
        // A goodbye is not a line problem.
        guest.SetFight(2, 9999);
        guest.Stop("game closed");
        RunUntil(a, b, 2000, [](Session &x, Session &y) { return x.PeerLeft() || y.PeerLeft(); });
        CHECK(host.PeerLeft() && host.PeerLeftWhy() == "game closed", "closing the game is seen as leaving, with the reason");
    }

    std::printf("11) config: reconnect window, stall pause, hazard\n");
    {
        std::string problem;
        WriteFile("pvp_test_cfg4.txt", "mode=host\nreconnect_s=25\nstall_pause_ms=0\nhazard=Pulsar\n");
        Config c4 = Config::Load("pvp_test_cfg4.txt", &problem);
        CHECK(problem.empty() && c4.reconnectSeconds == 25 && c4.stallPauseMs == 0 && c4.hazard == "pulsar", "reconnect_s, stall_pause_ms, hazard read");
        WriteFile("pvp_test_cfg5.txt", "mode=host\nhazard=blackhole\n");
        Config::Load("pvp_test_cfg5.txt", &problem);
        CHECK(!problem.empty(), "unknown hazard reported");
        problem.clear();
        CHECK(c4.mirrorOpponent, "mirror_opponent is on when the file does not say");
        WriteFile("pvp_test_cfg6.txt", "mode=host\nmirror_opponent=0\n");
        Config c6 = Config::Load("pvp_test_cfg6.txt", &problem);
        CHECK(problem.empty() && !c6.mirrorOpponent, "mirror_opponent=0 read");
        WriteFile("pvp_test_cfg7.txt", "mode=host\nmirror_opponent=1\n");
        Config c7 = Config::Load("pvp_test_cfg7.txt", &problem);
        CHECK(problem.empty() && c7.mirrorOpponent, "mirror_opponent=1 read");
    }

    std::printf("\n%s (%d failure%s)\n", failures ? "FAILED" : "ALL PASSED", failures, failures == 1 ? "" : "s");
#ifdef _WIN32
    std::printf("Press Enter to close.\n");
    std::getchar();
#endif
    return failures ? 1 : 0;
}
