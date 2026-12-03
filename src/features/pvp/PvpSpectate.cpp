// FTL PvP - spectating (stage 5, 0.15): watching another player's fight in an
// organised game.
//
// A fight runs on its players' copies only (a player fight on the two of
// them, an AI fight on one), so what a spectator sees is a picture of the
// fighter's screen: while somebody watches a player (OrgPlayer::watching, in
// the organiser's state), that player's copy reads its own finished frame six
// times a second, halves it to 640 x 360, and sends it - as RGB565, the
// difference to the picture before it (XOR) packed with zlib, every twelfth
// one whole (a "key" picture) - to the organiser, which passes it on to the
// players watching (PvpOrganiser.cpp: HostPicture). The spectator unpacks it
// into a texture and draws it over the whole screen, with a bar to switch
// fights or stop. A stream that loses a picture (a slow line: the organiser
// drops it) waits for the next key picture.
//
// FTL draws through its own graphics layer (SIL). Reading the frame back is
// graphics_read_pixels (the screenshot code in PvpTestApi.cpp found it at
// FTLGame.exe 0x6251d0); making a texture from pixels is SIL's
// texture_create_with_data (0x6284b0: width, height, data, format 0 = RGBA8888,
// stride in pixels, mem flags, mipmaps) and texture_destroy (0x629000). Neither
// is in Hyperspace's definitions, so each is found by its first bytes, which
// occur once in the 1.6.9 exe (checked 2026-12-03); a texture is drawn the way
// FTL draws its own (ResourceControl::LoadImage makes a GL_Texture of the id).
// If any of them is not there (another FTL build), there is no spectating and
// the bar says why.

#include "Global.h"
#include "features/pvp/PvpGame.h"
#include "features/pvp/PvpOrgGame.h"
#include "features/pvp/PvpSpectate.h"
#include "features/pvp/net/PvpTestJson.h"
#include <zlib.h>
#include <algorithm>
#include <cstring>

using pvp::OrgPhase;

namespace
{
    const int PW = 640, PH = 360;          // the picture sent
    const int SHOT_MS = 166;               // six a second
    const int KEY_EVERY = 12;              // a whole picture every two seconds

    typedef int (__cdecl *ReadPixelsFn)(int, int, int, int, void *);
    typedef int (__cdecl *TexCreateFn)(int, int, const void *, int, int, int, int);
    typedef void (__cdecl *TexDestroyFn)(int);
    ReadPixelsFn g_read = nullptr;
    TexCreateFn g_texCreate = nullptr;
    TexDestroyFn g_texDestroy = nullptr;
    bool g_looked = false;
    std::string g_problem;

    // sig's bytes from absAt to absAt + 4 (if absAt >= 0) are an absolute address
    // in the exe: Windows may load FTLGame.exe somewhere other than 0x400000, so
    // they are compared with that address moved by as much as the exe was.
    void *Find(uint32_t rva, const uint8_t *sig, size_t n, int absAt = -1)
    {
        uint8_t *base = (uint8_t *)GetModuleHandleA(nullptr);
        uint8_t *at = base + rva;
        MEMORY_BASIC_INFORMATION mbi;
        if (!VirtualQuery(at, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT || (uint8_t *)mbi.BaseAddress + mbi.RegionSize < at + n) return nullptr;
        if (absAt < 0) return std::memcmp(at, sig, n) ? nullptr : at;
        uint32_t want, have;
        std::memcpy(&want, sig + absAt, 4);
        std::memcpy(&have, at + absAt, 4);
        want = want - 0x400000u + (uint32_t)(uintptr_t)base;
        if (std::memcmp(at, sig, absAt) || have != want || std::memcmp(at + absAt + 4, sig + absAt + 4, n - absAt - 4)) return nullptr;
        return at;
    }
    void Look()
    {
        if (g_looked) return;
        g_looked = true;
        static const uint8_t readSig[24] = { 0x55,0x89,0xe5,0x57,0x56,0x53,0x83,0xe4,0xf0,0x83,0xec,0x20,0x8b,0x45,0x18,0x8b,0x55,0x08,0x8b,0x4d,0x0c,0x8b,0x5d,0x10 };
        static const uint8_t createSig[28] = { 0x55,0x89,0xe5,0x57,0x56,0x53,0x83,0xe4,0xf0,0x83,0xec,0x50,0x8b,0x55,0x10,0x8b,0x45,0x18,0x8b,0x7d,0x0c,0x85,0xd2,0x0f,0x94,0xc2,0xc1,0xe8 };
        static const uint8_t destroySig[28] = { 0x55,0x89,0xe5,0x57,0x56,0x53,0x83,0xe4,0xf0,0x83,0xec,0x10,0x8b,0x5d,0x08,0x85,0xdb,0x7e,0x6f,0x3b,0x1d,0xe4,0x80,0x82,0x00,0x7d,0x67,0x80 };
        g_read = (ReadPixelsFn)Find(0x2251d0, readSig, sizeof(readSig));
        g_texCreate = (TexCreateFn)Find(0x2284b0, createSig, sizeof(createSig));
        g_texDestroy = (TexDestroyFn)Find(0x229000, destroySig, sizeof(destroySig), 21); // cmp ebx, [0x8280e4]
        if (!g_read || !g_texCreate || !g_texDestroy)
        {
            g_problem = "spectating needs FTL 1.6.9 (this FTLGame.exe is another build)";
            PvpGetSession().Note(std::string("spectate: ") + g_problem + " - read " + (g_read ? "ok" : "missing") + ", texture create " + (g_texCreate ? "ok" : "missing") +
                                 ", texture destroy " + (g_texDestroy ? "ok" : "missing"));
        }
    }

    pvp::Organiser &Org() { return PvpOrg(); }
    CApp *App() { return G_ ? G_->GetCApp() : nullptr; }

    // ---------------------------------------------------------------- sending (the fighter's copy)

    uint64_t g_nextShot = 0;
    int g_sinceKey = KEY_EVERY;
    std::vector<uint16_t> g_sent;  // the last picture sent (the next one is its difference)
    uint32_t g_sentRound = 0;
    int g_shots = 0;

    bool Broadcasting()
    {
        if (!Org().InGame()) return false;
        const pvp::OrgState &st = Org().State();
        if (st.phase != OrgPhase::Playing || !st.round.fighting) return false;
        const pvp::OrgPairing *pr = st.PairingOf(Org().MyId());
        if (!pr || pr->done) return false;
        if (!PvpArenaFighting() && !PvpArenaAiFighting()) return false;
        CApp *app = App();
        if (!app || app->menu.bOpen) return false;
        return Org().Watched(Org().MyId());
    }

    void Shoot()
    {
        CApp *app = App();
        int w = 1280, h = 720;
        if (app && !app->useFrameBuffer) { w = app->screen_x; h = app->screen_y; }
        if (w < PW || h < PH || w > 8192 || h > 8192) return;
        static std::vector<uint8_t> rgba;
        rgba.resize((size_t)w * h * 4);
        if (!g_read(0, 0, w, h, rgba.data())) return;
        // Down to 640 x 360 (a box of the source per pixel), top row first (the read gives the bottom row first).
        std::vector<uint16_t> pic((size_t)PW * PH);
        for (int y = 0; y < PH; ++y)
        {
            int sy0 = y * h / PH, sy1 = std::max(sy0 + 1, (y + 1) * h / PH);
            for (int x = 0; x < PW; ++x)
            {
                int sx0 = x * w / PW, sx1 = std::max(sx0 + 1, (x + 1) * w / PW);
                unsigned r = 0, g = 0, b = 0, n = 0;
                for (int sy = sy0; sy < sy1; ++sy)
                {
                    const uint8_t *row = rgba.data() + (size_t)(h - 1 - sy) * w * 4;
                    for (int sx = sx0; sx < sx1; ++sx) { const uint8_t *p = row + sx * 4; r += p[0]; g += p[1]; b += p[2]; ++n; }
                }
                r /= n; g /= n; b /= n;
                pic[(size_t)y * PW + x] = (uint16_t)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
            }
        }
        uint32_t round = Org().State().round.number;
        bool key = g_sinceKey >= KEY_EVERY || g_sent.size() != pic.size() || g_sentRound != round;
        std::vector<uint16_t> body = pic;
        if (!key) for (size_t i = 0; i < body.size(); ++i) body[i] ^= g_sent[i];
        uLongf packedLen = compressBound((uLong)(body.size() * 2));
        std::vector<uint8_t> packed(packedLen);
        if (compress2(packed.data(), &packedLen, (const Bytef *)body.data(), (uLong)(body.size() * 2), 1) != Z_OK) return;
        packed.resize(packedLen);
        std::vector<uint8_t> payload;
        payload.push_back((uint8_t)(PW & 0xff)); payload.push_back((uint8_t)(PW >> 8));
        payload.push_back((uint8_t)(PH & 0xff)); payload.push_back((uint8_t)(PH >> 8));
        payload.insert(payload.end(), packed.begin(), packed.end());
        Org().SendPicture(payload, key);
        g_sent.swap(pic);
        g_sentRound = round;
        g_sinceKey = key ? 1 : g_sinceKey + 1;
        if (++g_shots == 1 || g_shots % 300 == 0)
            PvpGetSession().Note("spectate: sending pictures of our fight (" + std::to_string(g_shots) + " so far, the last " + std::to_string(payload.size() / 1024) + " KB" + (key ? ", whole" : ", difference") + ")");
    }

    // ---------------------------------------------------------------- watching (the spectator's copy)

    int g_watch = -1;               // the player whose fight we watch
    std::vector<uint16_t> g_have;   // the picture as it stands
    bool g_fresh = false;           // g_have changed since the texture was made
    int g_tex = 0, g_oldTex = 0;
    GL_Texture g_glTex;
    uint64_t g_lastPicAt = 0, g_doneSince = 0, g_watchSince = 0;
    int g_pics = 0;
    struct Btn { int x, y, w, h, act; };
    std::vector<Btn> g_btns;

    void FreeTextures()
    {
        if (g_texDestroy)
        {
            if (g_oldTex) g_texDestroy(g_oldTex);
            if (g_tex) g_texDestroy(g_tex);
        }
        g_tex = g_oldTex = 0;
    }

    // The fights one can watch now: one player of each fight that is on (not ours).
    std::vector<int> Watchable()
    {
        std::vector<int> out;
        if (!Org().InGame()) return out;
        const pvp::OrgState &st = Org().State();
        if (st.phase != OrgPhase::Playing || !st.round.fighting) return out;
        bool tournament = st.round.kind == pvp::OrgRoundKind::Tournament;
        if (tournament && st.round.betting) return out; // (the next fight hasn't begun)
        // Our own fight comes first: nothing to watch until it is decided (Robert, 2026-12-04) - in the tournament,
        // while it is the fight that is on.
        int me = Org().MyId();
        if (!Org().Me().eliminated)
            for (size_t pi = 0; pi < st.round.pairings.size(); ++pi)
            {
                const pvp::OrgPairing &p = st.round.pairings[pi];
                if ((p.a == me || p.b == me) && !p.done && (!tournament || pi == st.round.current)) return out;
            }
        for (size_t pi = 0; pi < st.round.pairings.size(); ++pi)
        {
            const pvp::OrgPairing &p = st.round.pairings[pi];
            if (tournament && pi != st.round.current) continue;
            if (p.done || (p.b == pvp::ORG_NOBODY && p.ghost == pvp::ORG_NOBODY && tournament) || p.a == Org().MyId() || p.b == Org().MyId()) continue;
            if (!st.players[p.a].connected && p.b != pvp::ORG_NOBODY && st.players[p.b].connected) out.push_back(p.b);
            else out.push_back(p.a);
        }
        return out;
    }

    std::string FightName(int id)
    {
        const pvp::OrgState &st = Org().State();
        if (id < 0 || id >= pvp::ORG_MAX_PLAYERS || !st.players[id].present) return "?";
        int o = st.OpponentOf(id);
        const pvp::OrgPairing *p = st.PairingOf(id);
        if (o >= 0) return st.players[id].name + "  v  " + st.players[o].name;
        if (p && p->ghost != pvp::ORG_NOBODY && p->ghost < pvp::ORG_MAX_PLAYERS) return st.players[id].name + "  v  GHOST of " + st.players[p->ghost].name;
        return st.players[id].name + "  v  AI";
    }

    void StartWatching(int id)
    {
        Look();
        if (!g_problem.empty()) { PvpGetSession().Note("spectate: " + g_problem); return; }
        if (id == g_watch) return;
        g_watch = id;
        g_have.clear();
        g_fresh = false;
        g_lastPicAt = 0;
        g_doneSince = 0;
        g_watchSince = pvp::NowMs();
        g_pics = 0;
        Org().Watch(id);
        PvpGetSession().Note("spectate: watching player " + std::to_string(id) + " (" + FightName(id) + ")");
    }

    void StopWatching(const char *why)
    {
        if (g_watch < 0) return;
        PvpGetSession().Note(std::string("spectate: stopped watching (") + why + "), " + std::to_string(g_pics) + " pictures shown");
        g_watch = -1;
        Org().Watch(-1);
        FreeTextures();
        g_have.clear();
    }

    void Step(int dir)
    {
        std::vector<int> all = Watchable();
        if (all.empty()) return;
        auto it = std::find(all.begin(), all.end(), g_watch);
        int i = it == all.end() ? 0 : (int)(it - all.begin()) + dir;
        i = ((i % (int)all.size()) + (int)all.size()) % (int)all.size();
        StartWatching(all[i]);
    }

    void Unpack(const std::vector<uint8_t> &payload, bool key)
    {
        if (payload.size() < 5) return;
        int w = payload[0] | (payload[1] << 8), h = payload[2] | (payload[3] << 8);
        if (w != PW || h != PH) return;
        // A difference needs the picture before it: none yet (we just began watching this fight, or one was lost)
        // means waiting for the next whole one.
        if (!key && g_have.size() != (size_t)w * h) return;
        std::vector<uint16_t> body((size_t)w * h);
        uLongf len = (uLongf)(body.size() * 2);
        if (uncompress((Bytef *)body.data(), &len, payload.data() + 4, (uLong)(payload.size() - 4)) != Z_OK || len != body.size() * 2) { g_have.clear(); return; }
        // A key picture REPLACES what we have (XORing it in, as before, showed the difference between two
        // pictures: black where nothing moved); the others are the difference to the one before.
        if (key) g_have.swap(body);
        else for (size_t i = 0; i < body.size(); ++i) g_have[i] ^= body[i];
        g_fresh = true;
        g_lastPicAt = pvp::NowMs();
        ++g_pics;
    }

    void MakeTexture()
    {
        if (!g_fresh || g_have.size() != (size_t)PW * PH || !g_texCreate) return;
        g_fresh = false;
        static std::vector<uint8_t> rgba;
        rgba.resize((size_t)PW * PH * 4);
        for (size_t i = 0; i < g_have.size(); ++i)
        {
            uint16_t c = g_have[i];
            uint8_t *p = rgba.data() + i * 4;
            p[0] = (uint8_t)(((c >> 11) & 31) * 255 / 31);
            p[1] = (uint8_t)(((c >> 5) & 63) * 255 / 63);
            p[2] = (uint8_t)((c & 31) * 255 / 31);
            p[3] = 255;
        }
        int id = g_texCreate(PW, PH, rgba.data(), 0, PW, 0, 0);
        if (id <= 0) return;
        // The texture drawn last frame goes a frame later (it may still be in the graphics layer's queue).
        if (g_oldTex && g_texDestroy) g_texDestroy(g_oldTex);
        g_oldTex = g_tex;
        g_tex = id;
    }

    void Box(int x, int y, int w, int h, GL_Color fill, GL_Color edge)
    {
        CSurface::GL_DrawRect((float)x, (float)y, (float)w, (float)h, fill);
        CSurface::GL_DrawRectOutline(x, y, w, h, edge, 2.f);
    }
    void BarButton(int x, int y, int w, int h, const std::string &label, int act)
    {
        MouseControl *m = G_->GetMouseControl();
        bool hover = m && m->position.x >= x && m->position.x < x + w && m->position.y >= y && m->position.y < y + h;
        Box(x, y, w, h, hover ? GL_Color(0.24f, 0.3f, 0.38f, 0.98f) : GL_Color(0.12f, 0.16f, 0.22f, 0.95f), GL_Color(0.75f, 0.9f, 1.f, 1.f));
        CSurface::GL_SetColor(COLOR_WHITE);
        freetype::easy_printCenter(12, (float)(x + w / 2), (float)(y + (h - 14) / 2), label);
        g_btns.push_back(Btn{ x, y, w, h, act });
    }
}

// ============================================================ entry points

bool PvpSpectateWatching() { return g_watch >= 0; }
int PvpSpectateTarget() { return g_watch; }
void PvpSpectateWatch(int player) { if (player < 0) StopWatching("asked"); else StartWatching(player); }
bool PvpSpectateCanWatch(int player)
{
    std::vector<int> all = Watchable();
    for (int id : all)
    {
        if (id == player) return true;
        int o = Org().State().OpponentOf(id);
        if (o == player) return true;
    }
    return false;
}

void PvpSpectateTick()
{
    // Sending (the picture itself is taken at the end of a drawn frame, below).
    if (Broadcasting()) Look();
    else { g_sinceKey = KEY_EVERY; g_sent.clear(); }

    // Watching: what arrived, and where the fight we watch stands.
    int from = -1;
    std::vector<uint8_t> payload;
    bool key = false;
    while (Org().PopPicture(from, payload, key))
        if (from == g_watch) Unpack(payload, key);
    if (g_watch < 0)
    {
        // Out of the game, or not in the tournament's fight that is on: the fight is watched by itself.
        bool tournament = Org().InGame() && Org().State().round.kind == pvp::OrgRoundKind::Tournament;
        if (Org().InGame() && (Org().Me().eliminated || tournament) && !Watchable().empty() && g_problem.empty()) StartWatching(Watchable()[0]);
        return;
    }
    if (!Org().InGame() || Org().State().phase != OrgPhase::Playing || !Org().State().round.fighting) { StopWatching("the round's fights are over"); return; }
    const pvp::OrgState &st = Org().State();
    const pvp::OrgPairing *mine = st.PairingOf(Org().MyId());
    bool tournament = st.round.kind == pvp::OrgRoundKind::Tournament;
    bool ourFightOn = mine && !mine->done && (!tournament || (!st.round.betting && st.round.current < st.round.pairings.size() && &st.round.pairings[st.round.current] == mine));
    if (!Org().Me().eliminated && ourFightOn) { StopWatching("our own fight goes on"); return; }
    const pvp::OrgPairing *pr = st.PairingOf(g_watch);
    if (!pr || pr->done)
    {
        // That fight is over: show its end for a moment, then the next one, or stop.
        uint64_t now = pvp::NowMs();
        if (!g_doneSince) g_doneSince = now;
        if (now - g_doneSince > 3000)
        {
            std::vector<int> all = Watchable();
            if (all.empty()) StopWatching("no fight left to watch");
            else StartWatching(all[0]);
        }
    }
    else g_doneSince = 0;
}

// The end of a drawn frame (the cursor included): the fighter's picture is taken here.
HOOK_METHOD_PRIORITY(MouseControl, OnRender, -9000, () -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> MouseControl::OnRender -> Begin (PvpSpectate.cpp)\n")
    super();
    if (!g_read || !Broadcasting()) return;
    uint64_t now = pvp::NowMs();
    if (now < g_nextShot) return;
    g_nextShot = now + SHOT_MS;
    Shoot();
}

// The picture is read from FTL's own 1280 x 720 frame buffer: while this copy sends pictures, FTL draws into it
// (as it does for a scaled window) - the same as the test interface's screenshots.
HOOK_METHOD_PRIORITY(CApp, UpdateWindowSettings, -9000, () -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CApp::UpdateWindowSettings -> Begin (PvpSpectate.cpp)\n")
    super();
    if (useFrameBuffer || !Broadcasting() || !CSurface::IsFrameBufferSupported()) return;
    if (!framebuffer) framebuffer = CSurface::GL_CreateFrameBuffer(1280, 720);
    if (!framebuffer) return;
    useFrameBuffer = true;
    modifier_x = 0;
    modifier_y = 0;
}

void PvpSpectateRender()
{
    g_btns.clear();
    if (g_watch < 0) return;
    MakeTexture();
    const pvp::OrgState &st = Org().State();
    CSurface::GL_DrawRect(0.f, 0.f, 1280.f, 720.f, GL_Color(0.f, 0.f, 0.f, 1.f));
    if (g_tex)
    {
        g_glTex.id_ = g_tex;
        g_glTex.width_ = PW;
        g_glTex.height_ = PH;
        g_glTex.isLogical_ = false;
        g_glTex.u_base_ = 0.f; g_glTex.v_base_ = 0.f; g_glTex.u_size_ = 1.f; g_glTex.v_size_ = 1.f;
        CSurface::GL_BlitImage(&g_glTex, 0.f, 0.f, 1280.f, 720.f, 0.f, COLOR_WHITE, false);
    }
    else
    {
        CSurface::GL_SetColor(GL_Color(0.7f, 0.8f, 0.9f, 1.f));
        freetype::easy_printCenter(14, 640.f, 340.f, pvp::NowMs() - g_watchSince > 6000 ? "No picture from that fight yet..." : "Tuning in...");
    }
    // The bar: whose fight, switch, stop.
    Box(0, 0, 1280, 34, GL_Color(0.02f, 0.04f, 0.07f, 0.82f), GL_Color(0.45f, 0.7f, 0.95f, 1.f));
    const pvp::OrgPairing *pr = st.PairingOf(g_watch);
    std::string what = "WATCHING  " + FightName(g_watch);
    if (pr && pr->done) what += pr->winner == pvp::ORG_AI ? "   -   the AI won" : pr->winner == pvp::ORG_NOBODY ? "   -   no winner" : "   -   " + st.players[pr->winner].name + " won";
    else if (g_lastPicAt && pvp::NowMs() - g_lastPicAt > 3000) what += "   (the picture is late)";
    CSurface::GL_SetColor(COLOR_WHITE);
    freetype::easy_print(12, 12.f, 9.f, what);
    int n = (int)Watchable().size();
    if (n > 1)
    {
        BarButton(820, 3, 90, 28, "< PREV", 1);
        BarButton(916, 3, 90, 28, "NEXT >", 2);
    }
    BarButton(1012, 3, 260, 28, Org().Me().eliminated ? "STOP WATCHING" : "STOP WATCHING (Esc)", 3);
    CSurface::GL_SetColor(COLOR_WHITE);
}

bool PvpSpectateMouseDown(int x, int y)
{
    if (g_watch < 0) return false;
    for (const Btn &b : g_btns)
    {
        if (x < b.x || x >= b.x + b.w || y < b.y || y >= b.y + b.h) continue;
        if (b.act == 1) Step(-1);
        else if (b.act == 2) Step(1);
        else StopWatching("STOP WATCHING");
        return true;
    }
    return true; // (the picture covers the game: nothing under it gets the click)
}

bool PvpSpectateKeyDown(int key)
{
    if (g_watch < 0) return false;
    if (key == 27) { StopWatching("Esc"); return true; }
    if (key == 276) { Step(-1); return true; } // left
    if (key == 275) { Step(1); return true; }  // right
    return true;
}

void PvpSpectateTestState(pvp::JOut &j)
{
    Look();
    j.Obj();
    j.K("problem").S(g_problem).K("watching").I(g_watch).K("pictures_shown").I(g_pics).K("texture").I(g_tex);
    j.K("last_picture_ms_ago").I(g_lastPicAt ? (long long)(pvp::NowMs() - g_lastPicAt) : -1);
    j.K("sending").B(Broadcasting()).K("pictures_sent").I(g_shots);
    j.K("watchable").Arr();
    for (int id : Watchable()) j.I(id);
    j.EndArr();
    j.EndObj();
}
