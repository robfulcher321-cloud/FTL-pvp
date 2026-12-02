// Offline test of the "Lua state" part of PvpCombat.cpp (scripts' per-object
// tables sent as state): the code is cut out of PvpCombat.cpp by
// lua_state_test.sh and compiled here against a real Lua 5.3, without the game.
#include <lua.h>
#include <lauxlib.h>
#include <lualib.h>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include "features/pvp/net/PvpProtocol.h"

static lua_State *g_L = nullptr;
struct LuaScriptInit { lua_State *GetLua() { return g_L; } };
struct FakeGlobal { LuaScriptInit ctx; LuaScriptInit *getLuaContext() { return &ctx; } };
static FakeGlobal g_fake, *G_ = &g_fake;
static uint8_t Clamp8(int v) { return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v)); }
struct NetStub { void Note(const std::string &) {} };
static NetStub &Net() { static NetStub n; return n; }

namespace
{
#include "lua_state_section.inc"
}

static int fails = 0;
#define CHECK(c, what) do { if (c) printf("  ok: %s\n", what); else { printf("  FAIL: %s\n", what); ++fails; } } while (0)

static int hostObj, guestObj, noTable;

static void Run(const char *code)
{
    if (luaL_dostring(g_L, code)) { printf("lua error: %s\n", lua_tostring(g_L, -1)); exit(2); }
}

int main()
{
    g_L = luaL_newstate();
    luaL_openlibs(g_L);
    // The two objects' tables, as Hyperspace keeps them (registry, keyed by address).
    lua_newtable(g_L); lua_pushvalue(g_L, -1); lua_setglobal(g_L, "H"); lua_rawsetp(g_L, LUA_REGISTRYINDEX, &hostObj);
    lua_newtable(g_L); lua_pushvalue(g_L, -1); lua_setglobal(g_L, "G"); lua_rawsetp(g_L, LUA_REGISTRYINDEX, &guestObj);
    Run("H.flag = true; H.count = 7; H.ratio = 0.25; H.name = 'ion storm'; H[3] = 'three';"
        "H['mods.test'] = { timer = 12.5, stacks = 3, on = false, deep = { a = 1, deeper = { too = 'deep', deepest = { x = 1 } } } };"
        "H.fn = function() end; H.co = coroutine.create(function() end);"
        "G.stale = 99; G.count = 1; G.keep = function() return 'mine' end; G['mods.test'] = { timer = 1, gone = 'x', ud = io.stdout }; G.plainTable = 5");

    int top = lua_gettop(g_L);
    printf("1) capture -> wire -> read -> apply\n");
    LuaVal v;
    int budget = LUA_MAX_ENTRIES;
    CHECK(LuaCapture(&hostObj, v, budget), "host object has plain values");
    CHECK(lua_gettop(g_L) == top, "capture leaves Lua's stack as it was");
    LuaVal none;
    int b2 = LUA_MAX_ENTRIES;
    CHECK(!LuaCapture(&noTable, none, b2), "an object without a table gives nothing");
    pvp::Writer w(pvp::MsgType::Frame);
    LuaWriteVal(w, v);
    pvp::Reader r(w.Data());
    r.Type();
    LuaVal back;
    CHECK(LuaReadVal(r, back, 1) && r.Ok() && r.Left() == 0, "wire form reads back exactly to its end");
    CHECK(back == v, "what was read equals what was captured");
    LuaApply(&guestObj, back);
    CHECK(lua_gettop(g_L) == top, "apply leaves Lua's stack as it was");
    Run("ok = G.flag == true and G.count == 7 and math.type(G.count) == 'integer' and G.ratio == 0.25 and G.name == 'ion storm' and G[3] == 'three'");
    lua_getglobal(g_L, "ok"); CHECK(lua_toboolean(g_L, -1), "plain values arrive with their types (boolean, integer, float, string, integer key)"); lua_pop(g_L, 1);
    Run("local m = G['mods.test']; ok = m.timer == 12.5 and m.stacks == 3 and m.on == false and m.deep.a == 1");
    lua_getglobal(g_L, "ok"); CHECK(lua_toboolean(g_L, -1), "nested tables arrive (userdata_table style), false included"); lua_pop(g_L, 1);
    Run("ok = G.stale == nil and G.plainTable == nil and G['mods.test'].gone == nil");
    lua_getglobal(g_L, "ok"); CHECK(lua_toboolean(g_L, -1), "plain values the host doesn't have are removed"); lua_pop(g_L, 1);
    Run("ok = G.keep() == 'mine' and G['mods.test'].ud == io.stdout and G.fn == nil and G.co == nil");
    lua_getglobal(g_L, "ok"); CHECK(lua_toboolean(g_L, -1), "functions / userdata stay local: the guest's are kept, the host's aren't sent"); lua_pop(g_L, 1);
    Run("ok = G['mods.test'].deep.deeper == nil or G['mods.test'].deep.deeper.deepest == nil");
    lua_getglobal(g_L, "ok"); CHECK(lua_toboolean(g_L, -1), "nothing deeper than the depth limit is sent"); lua_pop(g_L, 1);

    printf("2) an object the host stops listing is emptied of plain values\n");
    LuaVal empty; empty.type = LV_TABLE;
    LuaApply(&guestObj, empty);
    Run("ok = G.flag == nil and G.count == nil and G.keep() == 'mine' and type(G['mods.test']) == 'table'");
    lua_getglobal(g_L, "ok"); CHECK(lua_toboolean(g_L, -1), "plain values gone, the rest kept"); lua_pop(g_L, 1);

    printf("3) budget\n");
    Run("for i = 1, 1000 do H['k' .. i] = i end");
    LuaVal big; int b3 = LUA_MAX_ENTRIES;
    LuaCapture(&hostObj, big, b3);
    size_t n = 0; for (auto &kv : big.t) { (void)kv; ++n; }
    CHECK(b3 == 0 && n <= (size_t)LUA_MAX_ENTRIES, "no more than the entry limit is captured");
    pvp::Writer wb(pvp::MsgType::Frame); LuaWriteVal(wb, big);
    pvp::Reader rb(wb.Data()); rb.Type(); LuaVal bigBack;
    CHECK(LuaReadVal(rb, bigBack, 1) && rb.Left() == 0, "an over-full table still reads back to its end (255 entries per table on the wire)");
    CHECK(lua_gettop(g_L) == top, "stack unchanged");

    printf("4) garbage on the wire\n");
    srand(12345);
    int accepted = 0;
    for (int i = 0; i < 20000; ++i)
    {
        std::vector<uint8_t> junk(1 + rand() % 60);
        for (uint8_t &x : junk) x = (uint8_t)(rand() % (i % 2 ? 256 : 6));
        junk[0] = (uint8_t)pvp::MsgType::Frame;
        pvp::Reader rj(junk); rj.Type();
        LuaVal jv;
        if (LuaReadVal(rj, jv, 1) && jv.type == LV_TABLE) { ++accepted; LuaApply(&guestObj, jv); }
    }
    printf("  (%d of 20000 random inputs parsed as a table and were applied)\n", accepted);
    CHECK(lua_gettop(g_L) == top, "20000 random inputs: no crash, stack unchanged");
    lua_close(g_L);
    printf(fails ? "\n%d FAILED\n" : "\nALL PASSED (0 failures)\n", fails);
    return fails ? 1 : 0;
}
