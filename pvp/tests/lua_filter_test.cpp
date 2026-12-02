// Offline test of the "Lua callbacks" part of PvpCombat.cpp: see lua_filter_test.sh.
// The dispatch loop below is the one in lua/LuaLibScript.cpp
// (call_on_internal_event_callbacks) with its two PvP lines.
#include <lua.h>
#include <lauxlib.h>
#include <lualib.h>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>
#include "InternalEvents.h"

static bool g_fighting = true, g_host = true;
static bool PvpArenaFighting() { return g_fighting; }
static bool IsHost() { return g_host; }
static std::vector<std::string> g_notes;
struct NetStub { void Note(const std::string &s) { g_notes.push_back(s); } };
static NetStub &Net() { static NetStub n; return n; }
struct LuaLibScript
{
    static bool (*pvpCallbackFilter)(lua_State *L, int eventId, int nArg);
    static void (*pvpCallbackDone)(lua_State *L, int eventId);
};
bool (*LuaLibScript::pvpCallbackFilter)(lua_State *, int, int) = nullptr;
void (*LuaLibScript::pvpCallbackDone)(lua_State *, int) = nullptr;

namespace
{
#include "lua_filter_section.inc"
}

static int fails = 0;
#define CHECK(c, what) do { if (c) printf("  ok: %s\n", what); else { printf("  FAIL: %s\n", what); ++fails; } } while (0)

static lua_State *L;
static std::map<int, std::vector<int>> g_callbacks; // event -> registry refs, in registration order

// script.on_internal_event(event, fn)
static int l_on_internal_event(lua_State *l)
{
    int ev = (int)luaL_checkinteger(l, 1);
    lua_pushvalue(l, 2);
    g_callbacks[ev].push_back(luaL_ref(l, LUA_REGISTRYINDEX));
    return 0;
}

static void LoadScript(const char *name, const char *code)
{
    if (luaL_loadbufferx(L, code, strlen(code), name, "t") || lua_pcall(L, 0, 0, 0)) { printf("lua error in %s: %s\n", name, lua_tostring(L, -1)); exit(2); }
}

// As LuaLibScript::call_on_internal_event_callbacks, nRet = 0.
static void Fire(int ev, int nArg)
{
    for (int ref : g_callbacks[ev])
    {
        lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
        if (LuaLibScript::pvpCallbackFilter && !LuaLibScript::pvpCallbackFilter(L, ev, nArg)) { lua_pop(L, 1); continue; }
        for (int i = 0; i < nArg; ++i) lua_pushvalue(L, -1 - nArg);
        int status = lua_pcall(L, nArg, 0, 0);
        if (LuaLibScript::pvpCallbackDone) LuaLibScript::pvpCallbackDone(L, ev);
        if (status != 0) { printf("callback error: %s\n", lua_tostring(L, -1)); lua_pop(L, 1); ++fails; }
    }
}

static std::string Ran()
{
    lua_getglobal(L, "ran");
    std::string s = lua_tostring(L, -1) ? lua_tostring(L, -1) : "";
    lua_pop(L, 1);
    luaL_dostring(L, "ran = ''");
    return s;
}

int main(int argc, char **argv)
{
    L = luaL_newstate();
    luaL_openlibs(L);
    lua_newtable(L);
    lua_pushcfunction(L, l_on_internal_event);
    lua_setfield(L, -2, "on_internal_event");
    lua_setglobal(L, "script");
    luaL_dostring(L, "ran = ''");
    char buf[2000];

    // Stand-ins named like the real files, registered the way the real ones are.
    snprintf(buf, sizeof(buf), "script.on_internal_event(%d, function(p, w) ran = ran .. 'aim ' end)", (int)InternalEvents::PROJECTILE_FIRE);
    LoadScript("data/mv_scripts/tags/ai-system-target.lua", buf);
    snprintf(buf, sizeof(buf), "script.on_internal_event(%d, function(p, w) ran = ran .. 'stealth ' end)", (int)InternalEvents::PROJECTILE_FIRE);
    LoadScript("data/mv_scripts/tags/stealth.lua", buf);
    snprintf(buf, sizeof(buf), "script.on_internal_event(%d, function() ran = ran .. 'coal ' end)", (int)InternalEvents::DAMAGE_AREA_HIT);
    LoadScript("data/mv_scripts/oneoffs/chaotic-coal-aug.lua", buf);
    snprintf(buf, sizeof(buf),
             "local function armor() if math.random() < 0.5 then ran = ran .. 'negated(' .. math.random(21) .. ') ' else ran = ran .. 'through ' end end\n"
             "script.on_internal_event(%d, armor)\nscript.on_internal_event(%d, function() ran = ran .. 'armorhit ' end)",
             (int)InternalEvents::DAMAGE_AREA, (int)InternalEvents::DAMAGE_AREA_HIT);
    LoadScript("data/mv_scripts/damage-reduction-armor.lua", buf);
    snprintf(buf, sizeof(buf), "script.on_internal_event(%d, function() ran = ran .. 'addon ' end)", (int)InternalEvents::PROJECTILE_FIRE);
    LoadScript("data/some_addon/thing.lua", buf);

    printf("1) not in a fight: nothing is touched\n");
    LuaInstallFilter();
    g_fighting = false;
    Fire(InternalEvents::PROJECTILE_FIRE, 0);
    CHECK(Ran() == "aim stealth addon ", "every callback runs, in order");
    CHECK(g_notes.empty(), "nothing logged");

    printf("2) host in a fight\n");
    g_fighting = true; g_host = true;
    Fire(InternalEvents::PROJECTILE_FIRE, 0);
    CHECK(Ran() == "stealth addon ", "the AI re-aim script is skipped, the others run");
    Fire(InternalEvents::DAMAGE_AREA_HIT, 0);
    CHECK(Ran() == "coal armorhit ", "the host runs the scripts that make projectiles");
    bool addonNoted = false, ruleNoted = false;
    for (const std::string &n : g_notes) { if (n.find("some_addon/thing.lua") != std::string::npos) addonNoted = true; if (n.find("ai-system-target.lua") != std::string::npos) ruleNoted = true; }
    CHECK(addonNoted, "a script that isn't one of the checked ones is named in the log");
    CHECK(ruleNoted, "each rule that applies is logged once");
    size_t notes = g_notes.size();
    Fire(InternalEvents::PROJECTILE_FIRE, 0); Ran();
    CHECK(g_notes.size() == notes, "... and only once");
    lua_getglobal(L, "math"); lua_getfield(L, -1, "random");
    CHECK(!lua_iscfunction(L, -1) || lua_tocfunction(L, -1) != LuaForcedRandom, "the host's math.random is never replaced");
    lua_pop(L, 2);

    printf("3) guest in a fight\n");
    g_host = false; g_luaFn.clear();
    Fire(InternalEvents::DAMAGE_AREA_HIT, 0);
    CHECK(Ran() == "armorhit ", "the guest doesn't make projectiles of its own");
    g_ctxShot = 7; // the copy of host projectile #7 is being resolved
    FinalDmg neg; neg.has = true; neg.negated = true;
    g_final[7] = neg;
    bool allNeg = true, inRange = true;
    for (int i = 0; i < 50; ++i)
    {
        Fire(InternalEvents::DAMAGE_AREA, 0);
        std::string r = Ran();
        if (r.compare(0, 8, "negated(") != 0) allNeg = false;
        int v = atoi(r.c_str() + 8);
        if (v < 1 || v > 21) inRange = false;
    }
    CHECK(allNeg, "host negated -> the guest's copy of the armor script negates, 50 times out of 50");
    CHECK(inRange, "math.random(21) inside that callback stays within 1..21");
    g_final[7].negated = false;
    bool allThrough = true;
    for (int i = 0; i < 50; ++i) { Fire(InternalEvents::DAMAGE_AREA, 0); if (Ran() != "through ") allThrough = false; }
    CHECK(allThrough, "host didn't negate -> the guest's doesn't either, 50 times out of 50");
    g_ctxShot = 0;
    allThrough = true;
    for (int i = 0; i < 20; ++i) { Fire(InternalEvents::DAMAGE_AREA, 0); if (Ran() != "through ") allThrough = false; }
    CHECK(allThrough, "damage that isn't a copy of a host projectile: never negated on the guest's say-so");
    lua_getglobal(L, "math"); lua_getfield(L, -1, "random");
    CHECK(lua_tocfunction(L, -1) != LuaForcedRandom, "math.random is the real one again after the callback");
    lua_pop(L, 2);
    luaL_dostring(L, "local lo, hi = 1, 0 for i = 1, 200 do local v = math.random() if v < 0.25 then lo = 0 end if v > 0.75 then hi = 1 end end rolls_ok = (lo == 0 and hi == 1)");
    lua_getglobal(L, "rolls_ok");
    CHECK(lua_toboolean(L, -1), "... and rolls freely");
    lua_pop(L, 1);
    CHECK(lua_gettop(L) == 0, "the Lua stack is left as it was");

    printf("4) the rules name files that exist\n");
    if (argc > 1)
    {
        int missing = 0;
        for (const LuaRule &r : LUA_RULES)
        {
            std::string path = std::string(argv[1]) + "/" + r.file;
            FILE *f = fopen(path.c_str(), "rb");
            if (!f) { printf("     no such script: %s\n", path.c_str()); ++missing; } else fclose(f);
        }
        for (const char *k : KNOWN_SCRIPTS)
        {
            if (k[0] == '=') continue;
            std::string path = std::string(argv[1]) + "/" + k;
            FILE *f = fopen(path.c_str(), "rb");
            if (!f) { printf("     no such script: %s\n", path.c_str()); ++missing; } else fclose(f);
        }
        CHECK(missing == 0, "every rule and every known script is a file of the Multiverse data given");
    }
    else printf("     (skipped: give the folder that holds mv_scripts, e.g. .../data)\n");

    lua_close(L);
    printf("\n%s (%d failure%s)\n", fails ? "FAILED" : "ALL PASSED", fails, fails == 1 ? "" : "s");
    return fails ? 1 : 0;
}
