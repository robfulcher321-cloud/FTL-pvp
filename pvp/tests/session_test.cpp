// Runs two PvP sessions in one process over localhost, no game needed.
// Build: see pvp/tests/run.sh
#include "features/pvp/PvpSession.h"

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

    std::printf("\n%s (%d failure%s)\n", failures ? "FAILED" : "ALL PASSED", failures, failures == 1 ? "" : "s");
#ifdef _WIN32
    std::printf("Press Enter to close.\n");
    std::getchar();
#endif
    return failures ? 1 : 0;
}
