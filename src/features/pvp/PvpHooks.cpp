// FTL PvP - game hooks.
//
// The only file in the PvP feature that touches FTL. Keep it thin: game hooks
// call into pvp::Session, which holds all the logic and can be tested without
// the game.
//
// Opt-in: nothing happens unless pvp_config.txt exists next to FTLGame.exe
// with mode set to auto/host/join.

#include "Global.h"
#include "HSVersion.h"
#include "Colors.h"
#include "features/pvp/PvpGame.h"
#include "features/pvp/PvpTestApi.h"
#include "features/pvp/PvpLobby.h"
#include "features/pvp/PvpModeDialog.h"
#include "features/pvp/PvpUpdater.h"
#include "features/pvp/PvpSpectate.h"
#include "features/pvp/PvpOrgGame.h"
#include "overrides/FileHelper.h"
#include "features/pvp/PvpUi.h"

namespace
{
    pvp::Session g_session;
    std::string g_configProblem;
}

pvp::Session &PvpGetSession() { return g_session; }

extern bool g_pvpInGameLoop; // PvpCombat.cpp
extern bool g_pvpInputPhase;



// Lowest priority = outermost hook: the question below is asked before any
// other hook's part of OnInit and before FTL's own, which opens the window.
HOOK_METHOD_PRIORITY(CApp, OnInit, -9000, () -> bool)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CApp::OnInit -> Begin (PvpHooks.cpp)\n")

    // "PvP or Solo?" (PvpModeDialog.cpp). Solo = this run has no config, i.e.
    // it is the plain Hyperspace / Multiverse game of a copy without
    // pvp_config.txt. The file itself is not touched.
    pvp::Config cfg = pvp::Config::Load("pvp_config.txt", &g_configProblem);
    if (PvpAskMode(cfg.mode != pvp::Config::Mode::Off, cfg.askMode, cfg.testApi) == PvpModeChoice::Solo)
    {
        cfg = pvp::Config();
        g_configProblem.clear();
    }
    // A PvP run: is there a newer signed build? (PvpUpdater.cpp; may restart FTL with it, before its window opens)
    if (cfg.mode != pvp::Config::Mode::Off) PvpCheckForUpdate(cfg.testApi);

    bool ret = super();

    if (!g_configProblem.empty()) hs_log_file("PvP config problem: %s\n", g_configProblem.c_str());
    g_session.Start(cfg, HS_Version.toIdentifierString());
    PvpLobbyStart(cfg);
    PvpOrgStart(cfg);   // Host game / Join game in the main menu (an organised game of 2 - 8 players)
    PvpTestApiStart(cfg); // does nothing unless pvp_config.txt has test_api=1 and test_api_port=

    // A PvP copy keeps its run in a save of its own: starting a PvP run must not
    // overwrite the player's single-player Multiverse run (continue.sav), and
    // test copies on one PC each get their own file - several copies writing
    // one continue.sav at once make FTL stop with "unable to save progress".
    if (cfg.mode != pvp::Config::Mode::Off)
    {
        std::string name = SaveFileHandler::instance->savePrefix + "_pvp";
        if (int port = PvpTestApiPort()) name += "_test" + std::to_string(port);
        FileHelperExtension::setContinueFile(name + "_continue.sav");
        hs_log_file("PvP: this copy's run is saved in %s (the single-player save is left alone)\n", (name + "_continue.sav").c_str());
    }

    return ret;
}

// GenInputEvents keeps running while the window is unfocused (unlike the
// game update), so two copies of FTL on one PC both stay connected.
HOOK_METHOD(CApp, GenInputEvents, () -> void)
{
    LOG_HOOK("HOOK_METHOD -> CApp::GenInputEvents -> Begin (PvpHooks.cpp)\n")
    super();
    g_session.Tick();
    PvpOrgTick();
    // Test interface: requests are performed here, where the player's own
    // clicks arrive (after input, before FTL's update), on the game thread.
    PvpTestApiTick();
}

// Fallback in case GenInputEvents isn't called every frame on some platform.
// Ticking twice in a frame is harmless.
HOOK_METHOD(CApp, OnLoop, () -> void)
{
    LOG_HOOK("HOOK_METHOD -> CApp::OnLoop -> Begin (PvpHooks.cpp)\n")
    g_pvpInputPhase = false;
    PvpCombatPreUpdate();
    g_pvpInGameLoop = true;
    super();
    g_pvpInGameLoop = false;
    g_session.Tick();
    PvpOrgTick();
    PvpLobbyTick();
    PvpArenaTick();
    PvpCombatTick();
    g_pvpInputPhase = true;
}

// The cursor is drawn last, so drawing just before it puts our status on top.
HOOK_METHOD(MouseControl, OnRender, () -> void)
{
    LOG_HOOK("HOOK_METHOD -> MouseControl::OnRender -> Begin (PvpHooks.cpp)\n")

    PvpLobbyRender(); // the lobby / shop panel and the names over the ships
    PvpArenaRenderCountdown(); // the 3-2-1 before a fight
    PvpOrgRender();   // Host game / Join game, the lobby of an organised game, the ship draft

    std::string status = g_configProblem.empty() ? g_session.StatusText() : "PvP: " + g_configProblem;
    {
        // Loud on purpose: nobody should run with the test interface on without seeing it.
        std::string test = PvpTestApiStatus();
        if (!test.empty()) status = status.empty() ? test : test + "  |  " + status;
    }
    if (!status.empty())
    {
        GL_Color color = COLOR_WHITE;
        switch (g_session.GetPhase())
        {
        case pvp::Session::Phase::Ready: color = GL_Color(0.45f, 1.f, 0.45f, 1.f); break;
        case pvp::Session::Phase::Rejected: color = GL_Color(1.f, 0.4f, 0.35f, 1.f); break;
        default: color = GL_Color(1.f, 0.9f, 0.45f, 1.f); break;
        }
        CSurface::GL_SetColor(color);
        if (PvpArenaFighting() || PvpArenaAiFighting())
        {
            // In a fight the top-right corner belongs to the enemy window, so
            // use one short line in the gap below it (left of the subsystems).
            // (An AI / ghost fight too: its window is as wide now - 2026-12-06.)
            std::string line = status;
            std::string combat = PvpArenaAiFighting() ? PvpArenaStatus() : PvpCombatStatus();
            if (!combat.empty()) line += "  |  " + combat;
            freetype::easy_print(10, 660.f, 608.f, line);
            CSurface::GL_SetColor(COLOR_WHITE);
            super();
            return;
        }
        freetype::easy_printRightAlign(10, 1275.f, 20.f, status);

        std::string arena = PvpArenaStatus();
        if (!arena.empty())
        {
            CSurface::GL_SetColor(GL_Color(0.6f, 0.85f, 1.f, 1.f));
            freetype::easy_printRightAlign(10, 1275.f, 36.f, arena);
        }
        std::string combat = PvpCombatStatus();
        if (!combat.empty())
        {
            CSurface::GL_SetColor(GL_Color(0.6f, 0.85f, 1.f, 1.f));
            freetype::easy_printRightAlign(10, 1275.f, 52.f, combat);
        }
        CSurface::GL_SetColor(COLOR_WHITE);
    }

    super();
}

// The lobby panel's own buttons and its name field (PvpLobby.cpp). The
// handlers get window coordinates and turn them into the game's 1280 x 720
// (FTLGame.exe 0x401c29-0x401c68); the same sum here.
PvpUiMouse &PvpUiMouseState() { static PvpUiMouse m; return m; }

int PvpUiButtonState(int x, int y, int w, int h, GL_Color &fill, bool enabled)
{
    if (!enabled) return 0;
    MouseControl *mc = G_ ? G_->GetMouseControl() : nullptr;
    Point m = mc ? mc->position : Point(-1, -1);
    auto inside = [&](int px, int py) { return px >= x && px < x + w && py >= y && py < y + h; };
    const PvpUiMouse &ms = PvpUiMouseState();
    bool pressed = inside(ms.downX, ms.downY) && (ms.held || pvp::NowMs() - ms.downAt < 160);
    if (pressed)
    {
        fill = GL_Color(fill.r * 0.6f, fill.g * 0.6f, fill.b * 0.6f, 1.f);
        return 1;
    }
    if (inside(m.x, m.y)) fill = GL_Color(std::min(1.f, fill.r + 0.14f), std::min(1.f, fill.g + 0.16f), std::min(1.f, fill.b + 0.18f), 1.f);
    return 0;
}

HOOK_METHOD_PRIORITY(CApp, OnLButtonUp, -1000, (int x, int y) -> void)
{
    LOG_HOOK("HOOK_METHOD -> CApp::OnLButtonUp -> Begin (PvpHooks.cpp)\n")
    PvpUiMouseState().held = false;
    super(x, y);
}

HOOK_METHOD_PRIORITY(CApp, OnLButtonDown, -1000, (int x, int y) -> void)
{
    LOG_HOOK("HOOK_METHOD -> CApp::OnLButtonDown -> Begin (PvpHooks.cpp)\n")
    float mx = mouseModifier_x != 0.f ? mouseModifier_x : 1.f, my = mouseModifier_y != 0.f ? mouseModifier_y : 1.f;
    int gx = (int)((float)(x - x_bar) * mx) - modifier_x, gy = (int)((float)(y - y_bar) * my) - modifier_y;
    { PvpUiMouse &ms = PvpUiMouseState(); ms.downX = gx; ms.downY = gy; ms.downAt = pvp::NowMs(); ms.held = true; }
    if (PvpOrgMouseDown(gx, gy)) return;
    if (PvpLobbyMouseDown(gx, gy)) return;
    super(x, y);
}

// Spectating: the watched fight takes no orders (PvpSpectate.cpp), nor right clicks.
HOOK_METHOD_PRIORITY(CApp, OnRButtonDown, -1000, (int x, int y) -> void)
{
    LOG_HOOK("HOOK_METHOD -> CApp::OnRButtonDown -> Begin (PvpHooks.cpp)\n")
    if (PvpSpectateRightDown()) return;
    super(x, y);
}

HOOK_METHOD_PRIORITY(CApp, OnKeyDown, -1000, (SDLKey key) -> void)
{
    LOG_HOOK("HOOK_METHOD -> CApp::OnKeyDown -> Begin (PvpHooks.cpp)\n")
    if (PvpOrgKeyDown((int)key, shift_held)) return;
    if (PvpLobbyKeyDown((int)key, shift_held)) return;
    super(key);
}

HOOK_METHOD(CApp, OnExit, () -> void)
{
    LOG_HOOK("HOOK_METHOD -> CApp::OnExit -> Begin (PvpHooks.cpp)\n")
    PvpTestApiStop();
    PvpOrgStop();
    g_session.Stop("game closed");
    super();
}
