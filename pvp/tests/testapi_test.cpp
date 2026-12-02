// Offline test of the test interface's socket and JSON code (the shipped
// PvpTestServer.cpp / PvpTestJson.h, no game): a small server that speaks the
// protocol's framing and the hello / token rule, driven by testapi_test.py.
//   testapi_test <port> <token> <seconds>   serve
//   testapi_test --json                     JSON parser / writer self-test
//   testapi_test --config <file>            print what Config::Load makes of it
#include "features/pvp/net/PvpTestServer.h"
#include "features/pvp/net/PvpTestJson.h"
#include "features/pvp/PvpSession.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

using pvp::JOut;
using pvp::JVal;

static int fails = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL line %d: %s\n", __LINE__, #c); ++fails; } } while (0)

static int JsonSelfTest()
{
    JVal v;
    std::string err;
    CHECK(JVal::Parse("{\"id\":7,\"cmd\":\"act\",\"action\":\"fire\",\"slot\":0,\"ship\":1,\"room\":3,\"deep\":{\"a\":[1,2.5,-3e2,true,false,null,\"x\\n\\u00e9\\ud83d\\ude00\"]}}", v, &err));
    CHECK(v.IntOr("id", 0) == 7 && v.StrOr("cmd", "") == "act" && v.IntOr("room", -1) == 3 && v.IntOr("none", -5) == -5);
    const JVal *deep = v.Get("deep");
    CHECK(deep && deep->Get("a") && deep->Get("a")->a.size() == 7 && deep->Get("a")->a[2].n == -300.0);
    CHECK(deep->Get("a")->a[6].s == "x\n\xc3\xa9\xf0\x9f\x98\x80");
    CHECK(v.BoolOr("slot", true) == false && v.BoolOr("ship", false) == true);
    JVal s;
    CHECK(JVal::Parse(" {\"n\":\"12\",\"b\":\"on\"} ", s) && s.IntOr("n", 0) == 12 && s.BoolOr("b", false));
    // refused
    const char *bad[] = { "", "{", "{\"a\":}", "[1,]", "{\"a\":1}x", "GET / HTTP/1.1", "{'a':1}", "{\"a\":\"\x01\"}", "nul", "-", "{\"a\":1,}", "\"open" };
    for (const char *b : bad) { JVal x; CHECK(!JVal::Parse(b, x, &err)); }
    std::string deepText(40, '[');
    JVal x;
    CHECK(!JVal::Parse(deepText, x, &err));
    // writer -> parser round trip, escaping, bad UTF-8, non-finite numbers
    JOut j;
    j.Obj();
    j.K("s").S(std::string("a\"b\\c\n\t\x01 caf") + "\xe9 \xc3\xa9").K("i").I(-42).K("f").F(1.5).K("z").F(-0.0001).K("nan").F(std::nan("")).K("b").B(true).K("n").Nul();
    j.K("arr").Arr(); j.I(1).F(2.25); j.Arr(); j.EndArr(); j.Obj(); j.K("k").S("v"); j.EndObj(); j.EndArr();
    j.K("empty").Obj(); j.EndObj();
    j.EndObj();
    CHECK(j.Balanced());
    JVal back;
    err.clear();
    CHECK(JVal::Parse(j.Text(), back, &err));
    if (!err.empty()) std::printf("round trip: %s\n%s\n", err.c_str(), j.Text().c_str());
    CHECK(back.StrOr("s", "") == std::string("a\"b\\c\n\t\x01 caf") + "\xc3\xa9 \xc3\xa9");
    CHECK(back.IntOr("i", 0) == -42 && back.NumOr("f", 0) == 1.5 && back.NumOr("z", 1) == 0.0 && back.Get("nan")->t == JVal::Null);
    CHECK(back.Get("arr")->a.size() == 4 && back.Get("arr")->a[3].StrOr("k", "") == "v" && back.Get("empty")->t == JVal::Obj);
    CHECK(j.Text().find('\n') == std::string::npos); // one line, always
    // random bytes never crash the parser
    std::srand(12345);
    for (int i = 0; i < 20000; ++i)
    {
        std::string r;
        int n = std::rand() % 60;
        static const char alphabet[] = "{}[]\",:\\ntrue falsenull0123456789.-eEu \x01\xff";
        for (int k = 0; k < n; ++k) r += alphabet[std::rand() % (sizeof(alphabet) - 1)];
        JVal y;
        JVal::Parse(r, y, &err);
    }
    std::printf(fails ? "json: %d FAILED\n" : "json: ok\n", fails);
    return fails ? 1 : 0;
}

int main(int argc, char **argv)
{
    if (argc >= 2 && std::string(argv[1]) == "--json") return JsonSelfTest();
    if (argc >= 3 && std::string(argv[1]) == "--config")
    {
        std::string problem;
        pvp::Config c = pvp::Config::Load(argv[2], &problem);
        std::printf("test_api=%d port=%d mode=%d problem=%s\n", c.testApi ? 1 : 0, (int)c.testApiPort, (int)c.mode, problem.c_str());
        return 0;
    }
    if (argc < 4) return 2;
    std::string token = argv[2], problem;
    pvp::TestServer server;
    if (!server.Start((uint16_t)std::atoi(argv[1]), 4, &problem)) { std::printf("start failed: %s\n", problem.c_str()); return 1; }
    std::printf("listening %d\n", (int)server.Port());
    std::fflush(stdout);
    auto end = std::chrono::steady_clock::now() + std::chrono::seconds(std::atoi(argv[3]));
    while (std::chrono::steady_clock::now() < end)
    {
        std::vector<pvp::TestServer::Request> reqs;
        server.Poll(reqs);
        for (const auto &r : reqs)
        {
            if (server.Dropped(r.client)) continue; // as PvpTestApiTick does
            JVal req;
            std::string err;
            // The same rules as PvpTestApi.cpp's Handle().
            if (!JVal::Parse(r.line, req, &err) || req.t != JVal::Obj)
            {
                server.Reply(r.client, "{\"ok\":false,\"error\":\"not a JSON object\"}");
                server.Drop(r.client);
                continue;
            }
            std::string cmd = req.StrOr("cmd", "");
            JOut j;
            j.Obj();
            j.K("id").I(req.IntOr("id", 0));
            if (!server.Authed(r.client))
            {
                if (cmd != "hello" || req.StrOr("token", "") != token)
                {
                    j.K("ok").B(false).K("error").S("say hello first");
                    j.EndObj();
                    server.Reply(r.client, j.Text());
                    server.Drop(r.client);
                    continue;
                }
                server.SetAuthed(r.client);
            }
            j.K("ok").B(true);
            if (cmd == "echo") j.K("text").S(req.StrOr("text", ""));
            else if (cmd == "big") j.K("text").S(std::string((size_t)req.IntOr("n", 1000), 'x'));
            else if (cmd == "stop") end = std::chrono::steady_clock::now();
            j.K("clients").I((long long)server.Clients());
            j.EndObj();
            server.Reply(r.client, j.Text());
        }
        server.Flush();
        std::this_thread::sleep_for(std::chrono::milliseconds(5)); // a "frame"
    }
    return 0;
}
