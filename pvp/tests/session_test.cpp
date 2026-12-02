// Runs two PvP sessions in one process over localhost, no game needed.
// Build: see pvp/tests/run.sh
#include "features/pvp/PvpSession.h"

#include <cstdlib>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <thread>

using namespace pvp;

static int failures = 0;
#define CHECK(cond, msg) do { if (!(cond)) { std::printf("  FAIL: %s\n", msg); ++failures; } else std::printf("  ok: %s\n", msg); } while (0)

static void WriteFile(const char *path, const std::string &content)
{
    std::ofstream f(path, std::ios::binary);
    f << content;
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

    std::printf("\n%s (%d failure%s)\n", failures ? "FAILED" : "ALL PASSED", failures, failures == 1 ? "" : "s");
#ifdef _WIN32
    std::printf("Press Enter to close.\n");
    std::getchar();
#endif
    return failures ? 1 : 0;
}
