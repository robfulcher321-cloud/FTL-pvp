// FTL PvP - test interface.
//
// A local test program (pvp/mcp, an MCP server) connects to this copy of the
// game, asks for its state and presses its controls. It replaces "take a
// screenshot of the desktop and click on it" for testing the PvP sync.
//
// SAFETY
//   * Off by default. It starts only when pvp_config.txt has BOTH
//     `test_api=1` and `test_api_port=<port>`. No config that ships to
//     players has those lines (pvp/tests/testapi_test.sh checks the example
//     config, the installer and the release scripts for it).
//   * Listens on 127.0.0.1 only (PvpTestServer.cpp), and a client must first
//     show the token this copy wrote into pvp_test_api_<port>.json next to
//     FTLGame.exe - so only a program that can read the game folder gets in,
//     not a web page that happens to know the port.
//   * Loud: a log line when it starts and a line on screen for as long as it
//     is on.
//
// PROTOCOL: one JSON object per line, both ways, over TCP.
//   -> {"id":1,"cmd":"hello","token":"..."}
//   <- {"id":1,"ok":true,...}            or {"id":1,"ok":false,"error":"..."}
// Requests are read and performed on the game thread, from
// CApp::GenInputEvents - the place in FTL's frame where the player's own
// mouse and keyboard arrive (after input, before the game update; FTLGame.exe
// CApp::OnExecute 0x40421e-0x4044e3). So to the PvP code a request is a
// click: on the guest it goes to the host as a WeaponCmd / CrewOrder /
// SysCmd, on the host it is held for the fair delay, exactly like a click.
//
// WHAT AN ACTION CALLS. Each action enters FTL at the function the mouse
// click or hotkey itself calls (checked against FTLGame.exe 1.6.9; the
// addresses are of the call sites in the UI code):
//   power      SystemBox::MouseClick(force) / MouseRightClick(force) on the
//              player's own system box: the handlers behind a click on the
//              box, which call ShipSystem::IncreasePower(1, true) (0x4cbf06)
//              / DecreasePower(true) (0x4cbd7d). `force` is what FTL's own
//              hotkeys pass instead of "the mouse is over the box".
//   weapon     WeaponControl::SelectArmament(slot) (a click on the weapon's
//              box or its hotkey: on an unpowered weapon it powers it, 0x55155e
//              ShipManager::PowerWeapon; on a powered one it arms it, 0x5513e1)
//              / DeselectArmament(slot) (right click: 0x55119a
//              ShipManager::DePowerWeapon)
//   fire       WeaponControl::SelectArmament(slot) (twice if the weapon has to
//              be powered first, as with the mouse), then WeaponControl::Fire(
//              points, target, autofire) - what CombatControl::SelectTarget
//              calls for a click on a room (0x566979; 0x56648a for the own
//              ship), which sets autofire and calls ProjectileFactory::Fire
//              (0x553998, 0x553a3e)
//   autofire   WeaponControl::SetAutofiring(on, false): the autofire button
//              (WeaponControl::LButton 0x554e4f)
//   drone      DroneControl::SelectArmament / DeselectArmament (0x5383ed
//              ShipManager::PowerDrone, 0x53827a DePowerDrone)
//   door       Door::Manipulate() after ShipManager::DoorsFunction(), as
//              CrewControl::RButton / LButtonUp do (0x4f21c3, 0x4f2434)
//   doors_all  ShipManager::ManipulateAllDoors(open): the door box's buttons
//              (DoorBox::MouseClick 0x4ca5b4 / 0x4ca5f3)
//   cloak, battery, hack (arm / pulse), mind (arm), teleport (arm)
//              the system box's own MouseClick with the mouse on its button:
//              CloakingBox 0x4cc0bb SetTurnedOn(true), BatteryBox 0x4b220a,
//              HackBox 0x4b0dbc SetArmed / 0x4b0e3c InitiatePulse, MindBox
//              0x4acea0 SetArmed, TeleportBox 0x4cc20a SetArmed(1 send) /
//              0x4cc1a6 SetArmed(2 return)
//   hack, mind, teleport, temporal (the click on the room)
//              CombatControl::SelectTarget() with the room selected, the
//              function CombatControl::MouseClick calls (0x568443): it
//              queues the teleport command for CommandGui::OnLoop (0x5226d4
//              CompleteShip::InitiateTeleport), calls
//              MindSystem::QueueMindControl (0x5666e6) and
//              HackingSystem::StartHacking (0x566349); Hyperspace's hook on
//              it queues time dilation.
//   crew_move  ShipManager::CommandCrewMoveRoom(crew, room), as
//              CrewControl::RButton does (0x4f2219); with a square,
//              CrewMember::MoveToRoom(room, square, false), the call that
//              one makes (0x4944fa) - FTL's mouse can't pick a square.
//   ability    ActivatedPower::PreparePower() when PowerReady() and
//              GetPowerOwner() == 0, as Hyperspace's crew box button does
//              (CustomCrew.cpp, CrewBox::MouseClick)
//   luabox     SystemBox::MouseMove, then MouseClick(shift) / KeyDown(key,
//              shift) on the player's own box: scripts get their
//              SYSTEM_BOX_* events as for a real press
//   console    CommandGui::RunCommand, where the console's Enter ends
//   mouse, key CApp::OnMouseMove / OnLButtonDown / ... / OnKeyDown: raw input
//              (for menus and anything without an action of its own)
//   new_game, hangar, main_menu
//              the Esc menu's command (MenuScreen::command, read by
//              CApp::OnLoop through CommandGui::GetCommand 0x51c79b: 6 =
//              hangar, 5 = main menu), MainMenu::OpenShipBuilder (0x4c6871),
//              ShipBuilder::SwitchShip, and the hangar's START (bDone, which
//              MainMenu::OnLoop turns into WorldManager::StartGame 0x4023c0).

#include "Global.h"
#include "HSVersion.h"
#include "CrewMember_Extend.h"
#include "System_Extend.h"
#include "CustomShipSelect.h"
#include "features/pvp/PvpGame.h"
#include "features/pvp/PvpTestApi.h"
#include "features/pvp/PvpLobby.h"
#include "features/pvp/PvpOrgGame.h"
#include "features/pvp/net/PvpTestServer.h"
#include "features/pvp/net/PvpTestJson.h"

#include <GL/gl.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>

#ifdef _WIN32
#include <process.h>
#include <direct.h>
#else
#include <unistd.h>
#include <climits>
#endif

using pvp::JOut;
using pvp::JVal;

namespace
{
    const int API_VERSION = 1;

    pvp::TestServer g_server;
    bool g_on = false;
    std::string g_token, g_file, g_logFile;
    uint64_t g_requests = 0;

    // Requests that take more than one frame (changing screens, a
    // screenshot, waiting): answered when done or when their time is up.
    struct Pending
    {
        int client = 0;
        JVal req;
        std::string kind;
        uint64_t since = 0, deadline = 0, stepAt = 0;
        int step = 0, frames = 0;
    };
    std::vector<Pending> g_pending;
    int g_captureNo = 0;

    pvp::Session &Net() { return PvpGetSession(); }

    // ------------------------------------------------------------ small things

    int Pid()
    {
#ifdef _WIN32
        return (int)_getpid();
#else
        return (int)getpid();
#endif
    }

    std::string AbsPath(const std::string &p)
    {
#ifdef _WIN32
        char buf[1024];
        if (_fullpath(buf, p.c_str(), sizeof(buf))) return buf;
#else
        char buf[PATH_MAX];
        if (!p.empty() && p[0] != '/' && getcwd(buf, sizeof(buf))) return std::string(buf) + "/" + p;
#endif
        return p;
    }

    // Ship numbers in everything this interface says and takes are the
    // HOST's: 0 = the host's ship, 1 = the guest's (DESIGN.md: the log's
    // `sync:` lines use the same). On the host that is FTL's own numbering,
    // on the guest it is the other way round. Not connected: FTL's own.
    bool Mirrored() { return (Net().IsReady() || PvpArenaFighting()) && !Net().IsHost(); }
    int Num(int shipId) { return Mirrored() && (shipId == 0 || shipId == 1) ? 1 - shipId : shipId; }

    const char *SysName(int type)
    {
        static const char *names[] = { "shields", "engines", "oxygen", "weapons", "drones", "medbay", "pilot", "sensors", "doors",
                                       "teleporter", "cloaking", "artillery", "battery", "clonebay", "mind", "hacking" };
        if (type >= 0 && type < 16) return names[type];
        if (type == 20) return "temporal";
        return "";
    }

    // A system named by number (7), by FTL's name ("sensors") or anything FTL's own parser knows.
    int SysFromArg(const JVal &req, const char *key)
    {
        const JVal *v = req.Get(key);
        if (!v) return -1;
        if (v->t == JVal::Num) return (int)std::lround(v->n);
        if (v->t != JVal::Str || v->s.empty()) return -1;
        bool digits = true;
        for (char c : v->s) if (c < '0' || c > '9') digits = false;
        if (digits) return std::atoi(v->s.c_str());
        for (int i = 0; i <= 20; ++i) if (v->s == SysName(i)) return i;
        return ShipSystem::NameToSystemId(v->s);
    }

    CApp *App() { return G_ ? G_->GetCApp() : nullptr; }
    WorldManager *World() { return G_ ? G_->GetWorld() : nullptr; }
    // In a run (not the menu, not the hangar), with the player's ship and its UI there.
    CommandGui *Gui()
    {
        CApp *app = App();
        WorldManager *world = World();
        if (!app || !world || app->menu.bOpen || !world->bStartedGame || !world->playerShip || !app->gui) return nullptr;
        return app->gui->shipComplete ? app->gui : nullptr;
    }
    ShipManager *Me() { return Gui() ? G_->GetShipManager(0) : nullptr; }
    ShipManager *Them()
    {
        CommandGui *gui = Gui();
        return gui && gui->combatControl.currentTarget ? gui->combatControl.currentTarget->shipManager : nullptr;
    }

    const char *Screen()
    {
        CApp *app = App();
        if (!app) return "starting";
        if (app->menu.bOpen) return app->menu.shipBuilder.bOpen ? "hangar" : "menu";
        WorldManager *world = World();
        return world && world->bStartedGame && world->playerShip ? "game" : "starting";
    }

    SystemBox *BoxOf(CommandGui *gui, ShipSystem *sys)
    {
        if (!gui || !sys) return nullptr;
        for (SystemBox *box : gui->sysControl.sysBoxes) if (box && box->pSystem == sys) return box;
        return nullptr;
    }

    // The n-th system of a type (a ship can have several artillery systems).
    ShipSystem *SysOf(ShipManager *ship, int type, int nth = 0)
    {
        if (!ship || type < 0) return nullptr;
        int k = 0;
        for (ShipSystem *sys : ship->vSystemList)
            if (sys && sys->iSystemType == type && k++ == nth) return sys;
        return nullptr;
    }

    // ------------------------------------------------------------ state

    void WriteInfo(JOut &j)
    {
        pvp::Session &s = Net();
        PvpTestInfo t;
        PvpTestGetInfo(t);
        const pvp::HelloInfo &mine = s.Mine();
        bool connected = s.IsReady();
        static const char *phases[] = { "off", "checking game data", "searching", "waiting for opponent", "handshaking", "ready", "rejected", "lost", "idle" };
        int ph = (int)s.GetPhase();
        char hash[40];
        std::snprintf(hash, sizeof(hash), "%016llX", (unsigned long long)mine.dataHash);

        j.K("api").I(API_VERSION);
        j.K("role").S(connected || t.fighting ? (s.IsHost() ? "HOST" : "GUEST") : "NONE");
        j.K("numbering").S(Mirrored() ? "mirrored (this copy's own ship is ship 1)" : "own (this copy's own ship is ship 0)");
        j.K("my_ship").I(Num(0));
        j.K("connected").B(connected);
        j.K("phase").S(ph >= 0 && ph < 9 ? phases[ph] : "?");
        j.K("tag").S(s.InstanceTag());
        j.K("pid").I(Pid());
        j.K("port").I(g_server.Port());
        j.K("build").S(BUILD_IDENTIFIER_HASH);
        j.K("branch").S(BUILD_BRANCH);
        j.K("hyperspace").S(HS_Version.toIdentifierString());
        j.K("pvp_version").S(pvp::PVP_MOD_VERSION);
        j.K("protocol").I(pvp::PROTOCOL_VERSION);
        j.K("data_hash").S(mine.dataKind ? hash : "");
        j.K("data_kind").S(mine.dataKind == 2 ? "package contents" : (mine.dataKind == 1 ? "whole-file CRC" : "unknown"));
        j.K("data_files").I(mine.dataFiles);
        j.K("ping_ms").I(s.LastPingMs());
        {
            // The organised game this copy is in (the whole of it: cmd org / state.org).
            pvp::Organiser &o = PvpOrg();
            j.K("org").Obj();
            j.K("role").S(o.IsHost() ? "host" : (o.GetRole() == pvp::Organiser::Role::Client ? "client" : "none")).K("in_game").B(o.InGame()).K("my_id").I(o.MyId());
            j.K("phase").S(o.InGame() ? pvp::OrgPhaseName(o.State().phase) : "").K("players").I(o.InGame() ? o.State().Count() : 0).K("round").I(o.InGame() ? (long long)o.State().round.number : 0);
            j.EndObj();
        }
        j.K("now_ms").I((long long)pvp::NowMs());
        j.K("screen").S(Screen());
        j.K("fighting").B(t.fighting);
        j.K("fight").I(t.fightId);
        {
            // Where the ships are drawn: a room's x / y (ship points) is at
            // origin + scale * point on this copy's screen; the opponent's,
            // when view_opp_mirror, at view_opp_x + scale * (view_opp_axis - x) across.
            float ox = 0.f, oy = 0.f, sc = 1.f, axis = 0.f;
            bool mir = false;
            if (PvpArenaView(0, ox, oy, sc)) j.K("view_own_x").F(ox).K("view_own_y").F(oy).K("view_scale").F(sc);
            if (PvpArenaView(1, ox, oy, sc, &mir, &axis)) j.K("view_opp_x").F(ox).K("view_opp_y").F(oy).K("view_opp_mirror").B(mir).K("view_opp_axis").F(axis);
            j.K("mirror_opponent").B(PvpArenaMirror());
            std::string fitShip;
            int over = PvpArenaLastFit(fitShip);
            j.K("window_fit_ship").S(fitShip).K("window_fit_over_px").I(over);
        }
        j.K("link").S(t.link == 0 ? "ok" : (t.link == 1 ? "paused" : "over"));
        j.K("link_why").S(t.linkWhy);
        j.K("reconnects").I(t.reconnects);
        j.K("roster_done").B(t.rosterDone);
        j.K("shots_fired").I(t.shotsFired);
        j.K("live_shots").I(t.liveShots);
        if (s.IsHost())
        {
            j.K("fair_delay_ms").I(t.fairDelayMs);
            j.K("guest_buffer_ms").I(t.guestBufferMs);
            j.K("frames_sent").I(t.framesSent);
            j.K("bytes_per_frame").I(t.bytesPerFrame);
            j.K("orders_done").I(t.ordersSeen);
            j.K("own_orders_held").I(t.held);
            j.K("own_orders_waiting").I(t.heldWaiting);
        }
        else
        {
            j.K("buffer_ms").I(t.bufferMs);
            j.K("jitter_ms").I(t.jitterMs);
            j.K("behind_ms").I(t.behindMs);
            j.K("frames_queued").I(t.framesQueued);
            j.K("frames_shown").I(t.framesShown);
            j.K("ms_since_frame").I(t.msSinceFrame);
            j.K("orders_sent").I(t.ordersSent);
            j.K("orders_unconfirmed").I(t.ordersUnconfirmed);
            j.K("clicks_sent").I(t.clicksSent);
        }
        j.K("problems").Obj();
        j.K("replay").I(t.replayMismatch).K("lost_shots").I(t.shotsLost + t.spawnProblems).K("late_results").I(t.resultsLate)
         .K("crew").I(t.crewProblems).K("drones").I(t.droneProblems).K("local_only_shots").I(t.strays).K("frame_self_check").I(t.selfCheckFails);
        j.EndObj();
        j.K("status").S(s.StatusText());
        j.K("arena").S(PvpArenaStatus());
        j.K("combat").S(PvpCombatStatus());
        if (CommandGui *gui = Gui())
        {
            j.K("paused").B(gui->bPaused);
            // A window is open (ship screens, store, Esc menu ...): FTL performs no teleporter order meanwhile.
            j.K("window_open").B(gui->menu_pause).K("ship_screen_open").B(gui->shipScreens.bOpen || gui->equipScreen.bOpen);
            j.K("event_window").B(gui->choiceBox.bOpen);
            j.K("game_over").B(gui->gameover);
        }
    }

    int RoomOfPoint(ShipManager *ship, const Pointf &p)
    {
        return ship ? ship->GetSelectedRoom((int)p.x, (int)p.y, true) : -1;
    }

    void WriteWeapon(JOut &j, ShipManager *ship, ProjectileFactory *pf, int slot, ProjectileFactory *armed)
    {
        j.Obj();
        j.K("slot").I(slot);
        if (!pf) { j.K("empty").B(true); j.EndObj(); return; }
        j.K("name").S(pf->blueprint ? pf->blueprint->name : std::string());
        j.K("type").I(pf->blueprint ? pf->blueprint->type : -1);
        j.K("powered").B(pf->powered);
        j.K("power_needed").I(pf->requiredPower);
        j.K("autofire").B(pf->autoFiring);
        j.K("charge").F(pf->cooldown.first).K("charge_max").F(pf->cooldown.second);
        j.K("charges").I(pf->chargeLevel).K("boost").I(pf->boostLevel);
        j.K("ammo").I(pf->iAmmo);
        j.K("queued_shots").I((long long)pf->queuedProjectiles.size());
        j.K("fire_when_ready").B(pf->fireWhenReady);
        // Which way its shots leave the ship (0 = right, 270 = up) and how it sits on its mount.
        j.K("firing_angle").F(pf->currentFiringAngle).K("mount_x").I(pf->mount.position.x).K("mount_y").I(pf->mount.position.y).K("mount_rotate").B(pf->mount.rotate).K("mount_mirror").B(pf->mount.mirror);
        j.K("armed").B(armed != nullptr && armed == pf);
        // Where it is aimed (the player's own copy knows; the copy of the
        // opponent's weapon only while it fires).
        const std::vector<Pointf> &aim = pf->targets;
        j.K("aimed").B(!aim.empty());
        if (!aim.empty())
        {
            ShipManager *target = G_->GetShipManager(pf->targetId);
            j.K("target_ship").I(Num(pf->targetId));
            j.K("target_room").I(RoomOfPoint(target, aim[0]));
            j.K("target_points").Arr();
            for (const Pointf &p : aim) { j.Arr(); j.F(p.x).F(p.y); j.EndArr(); }
            j.EndArr();
        }
        (void)ship;
        j.EndObj();
    }

    void WriteCrew(JOut &j, CrewMember *c, ShipManager *aboard)
    {
        j.Obj();
        int id = PvpTestCrewId(c);
        if (id >= 0) j.K("id").I(id); else j.K("id").Nul();
        j.K("owner").I(Num(c->iShipId));
        j.K("aboard").I(Num(c->currentShipId));
        j.K("race").S(c->species);
        j.K("name").S(c->GetName());
        j.K("drone").B(c->IsDrone());
        j.K("room").I(c->iRoomId);
        // Squares are numbered as PvpCombat.cpp numbers them (row * width + column
        // of the room). `square` is where it is going: on the host worked out
        // from its destination point, on the guest the number the host sent
        // (the guest's copy has no destination of its own: it is put where the
        // host's is, every frame). `at_square` is the square under its feet now.
        int destRoom = c->currentSlot.roomId >= 0 ? c->currentSlot.roomId : c->iRoomId;
        int square = c->currentSlot.slotId, atSquare = -1;
        auto squareOf = [aboard](int room, float px, float py) -> int
        {
            if (!aboard || room < 0 || room >= (int)aboard->ship.vRoomList.size() || !aboard->ship.vRoomList[room]) return -1;
            Room *r = aboard->ship.vRoomList[room];
            int w = r->rect.w / 35, h = r->rect.h / 35;
            int tx = (int)std::floor((px - r->rect.x) / 35.f), ty = (int)std::floor((py - r->rect.y) / 35.f);
            return w > 0 && tx >= 0 && ty >= 0 && tx < w && ty < h ? ty * w + tx : -1;
        };
        if (!(Mirrored() && PvpArenaFighting()))
        {
            int s = squareOf(destRoom, (float)c->currentSlot.worldLocation.x, (float)c->currentSlot.worldLocation.y);
            if (s >= 0) square = s;
        }
        atSquare = squareOf(c->iRoomId, c->x, c->y);
        j.K("dest_room").I(destRoom);
        // Where FTL draws the green destination square of a selected crew member
        // (CrewMember::OnRenderPath: at currentSlot.worldLocation), as room + square.
        {
            int hr = -1, hs = -1;
            if (aboard)
                for (size_t ri = 0; ri < aboard->ship.vRoomList.size() && hr < 0; ++ri)
                {
                    int sq = squareOf((int)ri, (float)c->currentSlot.worldLocation.x, (float)c->currentSlot.worldLocation.y);
                    if (sq >= 0) { hr = (int)ri; hs = sq; }
                }
            j.K("highlight_room").I(hr).K("highlight_square").I(hs);
        }
        if (c->crewAnim)
            j.K("anim_target_x").F(c->crewAnim->target.x).K("anim_target_y").F(c->crewAnim->target.y).K("anim_shots").I((long long)c->crewAnim->shots.size())
             .K("anim_status").I(c->crewAnim->status);
        j.K("square").I(square);
        j.K("at_square").I(atSquare);
        j.K("x").F(c->x).K("y").F(c->y);
        // FTL's own "has it arrived": CrewMember::AtFinalGoal (FTLGame.exe 0x471210),
        // position against currentSlot.worldLocation (the guest's copy gets that
        // point from the host's room and square). x_destination is not a destination.
        j.K("moving").B(std::fabs(c->x - (float)c->currentSlot.worldLocation.x) > 1.5f || std::fabs(c->y - (float)c->currentSlot.worldLocation.y) > 1.5f);
        j.K("hp").F(c->health.first).K("hp_max").F(c->health.second);
        j.K("dead").B(c->bDead);
        j.K("mind_controlled").B(c->bMindControlled);
        j.K("stun").F(c->fStunTime);
        j.K("fighting").B(c->bFighting);
        j.K("repairing").B(c->currentRepair != nullptr);
        j.K("suffocating").B(c->bSuffocating);
        j.K("on_fire").I(c->iOnFire);
        j.K("manning").I(c->bActiveManning && c->currentSystem ? c->currentSystem->iSystemType : -1);
        j.K("task").Obj();
        j.K("id").I(c->task.taskId).K("room").I(c->task.room).K("system").I(c->task.system);
        j.EndObj();
        if (!c->IsDrone())
            if (CrewMember_Extend *ex = CM_EX(c))
            {
                j.K("abilities").Arr();
                for (size_t k = 0; k < ex->crewPowers.size() && k < 8; ++k)
                {
                    ActivatedPower *pw = ex->crewPowers[k];
                    j.Obj();
                    j.K("index").I((long long)k);
                    if (pw)
                    {
                        j.K("enabled").B(pw->enabled);
                        j.K("ready").B(pw->enabled && pw->PowerReady() == PowerReadyState::POWER_READY);
                        j.K("cooldown").F(pw->powerCooldown.first).K("cooldown_max").F(pw->powerCooldown.second);
                        j.K("active").F(pw->temporaryPowerDuration.first).K("active_max").F(pw->temporaryPowerDuration.second);
                        j.K("charges").I(pw->powerCharges.first);
                    }
                    j.EndObj();
                }
                j.EndArr();
            }
        j.EndObj();
    }

    void WriteDrone(JOut &j, Drone *d, int slot)
    {
        j.Obj();
        j.K("slot").I(slot);
        if (!d) { j.K("empty").B(true); j.EndObj(); return; }
        j.K("name").S(d->blueprint ? d->blueprint->name : std::string());
        j.K("type").I(d->type);
        j.K("powered").B(d->powered).K("deployed").B(d->deployed).K("dead").B(d->bDead);
        j.K("hack").I(d->iHackLevel);
        j.K("destroyed_timer").F(d->destroyedTimer);
        // Space drones (defense 0, combat 1, boarding pod 4, ship repair 5, hacking 6, shield 7) fly around a ship.
        if (d->type == 0 || d->type == 1 || d->type == 4 || d->type == 5 || d->type == 6 || d->type == 7)
        {
            SpaceDrone *sd = static_cast<SpaceDrone*>(d);
            j.K("space").I(Num(sd->currentSpace));
            j.K("x").F(sd->currentLocation.x).K("y").F(sd->currentLocation.y);
            // What its picture is turned by: the speed vector while it flies, last_aim once it has stopped.
            j.K("speed_x").F(sd->speedVector.x).K("speed_y").F(sd->speedVector.y).K("aim").F(sd->aimingAngle).K("last_aim").F(sd->lastAimingAngle);
            if (d->type == 6)
            {
                HackingDrone *h = static_cast<HackingDrone*>(d);
                j.K("arrived").B(h->arrived).K("setup_done").B(h->finishedSetup).K("final_x").F(h->finalDestination.x).K("final_y").F(h->finalDestination.y)
                 .K("unfolding_frame").I(h->extending.tracker.running ? h->extending.currentFrame : -1).K("unfolded").B(h->extending.Done());
            }
        }
        j.EndObj();
    }

    // Every projectile in space, with what decides its picture (flak pieces: the
    // flight animation and its frame; beams: the sweep and whether it is still alive).
    void WriteProjectiles(JOut &j)
    {
        j.Arr();
        if (WorldManager *world = Gui() ? World() : nullptr)
            for (Projectile *p : world->space.projectiles)
            {
                if (!p) continue;
                j.Obj();
                unsigned id = PvpTestProjectileId(p);
                if (id) j.K("id").I(id); else j.K("id").Nul();
                int type = p->GetType();
                j.K("type").I(type);
                j.K("owner").I(Num(p->ownerId));
                j.K("space").I(Num(p->currentSpace)).K("dest_space").I(Num(p->destinationSpace));
                j.K("x").F(p->position.x).K("y").F(p->position.y);
                j.K("target_x").F(p->target.x).K("target_y").F(p->target.y);
                j.K("heading").F(p->heading);
                j.K("damage").I(p->damage.iDamage);
                j.K("dying").B(p->startedDeath || p->dead);
                j.K("dead").B(p->dead).K("missed").B(p->missed).K("hit_target").B(p->hitTarget).K("passed_target").B(p->passedTarget);
                j.K("lifespan").F(p->lifespan).K("speed").F(p->speed_magnitude);
                j.K("anim").S(p->flight_animation.animName).K("anim_frame").I(p->flight_animation.currentFrame).K("anim_frames").I(p->flight_animation.info.numFrames)
                 .K("anim_running").B(p->flight_animation.tracker.running).K("anim_image").B(p->flight_animation.animationStrip != nullptr)
                 .K("anim_w").I(p->flight_animation.info.frameWidth).K("anim_h").I(p->flight_animation.info.frameHeight).K("anim_scale").F(p->flight_animation.fScale);
                j.K("fake").B(p->death_animation.fScale == 0.25f);
                if (type == 1 || type == 6)
                {
                    LaserBlast *l = static_cast<LaserBlast*>(p);
                    j.K("spin_angle").F(l->spinAngle).K("spin_speed").F(l->spinSpeed);
                }
                if (type == 5)
                {
                    BeamWeapon *b = static_cast<BeamWeapon*>(p);
                    j.K("beam").Obj();
                    j.K("target1_x").F(b->target1.x).K("target1_y").F(b->target1.y).K("target2_x").F(b->target2.x).K("target2_y").F(b->target2.y);
                    j.K("sub_start_x").F(b->sub_start.x).K("sub_start_y").F(b->sub_start.y).K("sub_end_x").F(b->sub_end.x).K("sub_end_y").F(b->sub_end.y);
                    j.K("shield_end_x").F(b->shield_end.x).K("shield_end_y").F(b->shield_end.y).K("final_end_x").F(b->final_end.x).K("final_end_y").F(b->final_end.y);
                    j.K("lifespan").F(b->lifespan).K("length").F(b->length).K("dh").F(b->dh).K("timer").F(b->timer).K("animation_timer").F(b->animationTimer);
                    j.K("pierced_shield").B(b->piercedShield).K("one_space").B(b->oneSpace).K("checked_collision").B(b->checkedCollision);
                    j.K("collision_type").I(b->last_collision.collision_type);
                    j.K("weapon_anim").B(b->weapAnimation != nullptr);
                    if (b->weapAnimation) j.K("weapon_powered").B(b->weapAnimation->bPowered).K("weapon_firing").B(b->weapAnimation->bFiring);
                    j.EndObj();
                }
                j.EndObj();
            }
        j.EndArr();
    }

    void WriteShip(JOut &j, ShipManager *ship, int localId)
    {
        CommandGui *gui = Gui();
        j.Obj();
        j.K("ship").I(Num(localId));
        j.K("local_id").I(localId);
        j.K("is_mine").B(localId == 0);
        j.K("blueprint").S(ship->myBlueprint.blueprintName);
        j.K("hull").I(ship->ship.hullIntegrity.first).K("hull_max").I(ship->ship.hullIntegrity.second);
        j.K("destroyed").B(ship->bDestroyed);
        j.K("hostile").B(ship->_targetable.hostile);
        j.K("missiles").I(ship->GetMissileCount()).K("drone_parts").I(ship->GetDroneCount());

        j.K("shields").Obj();
        if (Shields *sh = ship->shieldSystem)
            j.K("layers").I(sh->shields.power.first).K("max").I(sh->shields.power.second).K("super").I(sh->shields.power.super.first)
             .K("super_max").I(sh->shields.power.super.second).K("charge").F(sh->shields.charger)
             .K("bubble_x").I(sh->baseShield.center.x).K("bubble_y").I(sh->baseShield.center.y).K("bubble_a").F(sh->baseShield.a).K("bubble_b").F(sh->baseShield.b);
        j.EndObj();

        j.K("reactor").Obj();
        if (PowerManager *pm = PowerManager::GetPowerManager(localId))
            j.K("used").I(pm->currentPower.first).K("max").I(pm->currentPower.second).K("cap").I(pm->iTempPowerCap).K("loss").I(pm->iTempPowerLoss)
             .K("divide").I(pm->iTempDividePower).K("hacked").I(pm->iHacked).K("battery").I(pm->batteryPower.first).K("battery_max").I(pm->batteryPower.second);
        j.EndObj();

        j.K("systems").Arr();
        for (ShipSystem *sys : ship->vSystemList)
        {
            if (!sys) continue;
            j.Obj();
            j.K("type").I(sys->iSystemType);
            j.K("name").S(SysName(sys->iSystemType)[0] ? std::string(SysName(sys->iSystemType)) : ShipSystem::SystemIdToName(sys->iSystemType));
            j.K("room").I(sys->roomId);
            // Medbay / clone bay: the square their machine stands on, which FTL never
            // gives to crew (ShipManager::AddSystem, FTLGame.exe 0x49cf36-0x49d4cd:
            // the blueprint's <slot><number>, 1 when it has none, nothing when -2;
            // Ship::FillRoomSlot for crew and for intruders).
            if (sys->iSystemType == 5 || sys->iSystemType == 13)
            {
                int slot = -1;
                auto ti = ship->myBlueprint.systemInfo.find(sys->iSystemType);
                if (ti != ship->myBlueprint.systemInfo.end()) slot = ti->second.slot;
                if (slot == -1) slot = 1;
                if (slot >= 0) j.K("blocked_square").I(slot); else j.K("blocked_square").Nul();
            }
            j.K("power").I(sys->powerState.first).K("power_max").I(sys->powerState.second);
            j.K("health").I(sys->healthState.first).K("health_max").I(sys->healthState.second);
            j.K("manned").B(sys->bManned).K("manned_level").I(sys->iActiveManned);
            j.K("effective_power").I(sys->GetEffectivePower());
            j.K("hack").I(sys->iHackEffect).K("under_attack").B(sys->bUnderAttack);
            j.K("ion").I(sys->iLockCount).K("ion_timer").F(sys->lockTimer.currTime).K("ion_goal").F(sys->lockTimer.currGoal);
            j.K("bonus").I(sys->iBonusPower).K("battery").I(sys->iBatteryPower);
            j.K("cap").I(sys->iTempPowerCap).K("loss").I(sys->iTempPowerLoss).K("divide").I(sys->iTempDividePower);
            j.K("repair").F(sys->fRepairOverTime).K("damage").F(sys->fDamageOverTime);
            j.EndObj();
        }
        j.EndArr();

        // Rooms: oxygen, and what THIS copy's player sees of it (sensors).
        int seen = 0;
        j.K("rooms").Arr();
        for (size_t i = 0; i < ship->ship.vRoomList.size(); ++i)
        {
            Room *r = ship->ship.vRoomList[i];
            if (!r) continue;
            ShipSystem *in = ship->GetSystemInRoom((int)i);
            j.Obj();
            j.K("room").I((long long)i);
            j.K("system").I(in ? in->iSystemType : -1);
            j.K("squares").I((r->rect.w / 35) * (r->rect.h / 35));
            if (ship->oxygenSystem && i < ship->oxygenSystem->oxygenLevels.size()) j.K("o2").F(ship->oxygenSystem->oxygenLevels[i]);
            j.K("seen").B(!r->bBlackedOut);
            // The system's interior picture (med unit, consoles ...): its name and whether it is loaded on this copy.
            if (in) j.K("interior").S(in->interiorImageName).K("interior_loaded").B(in->interiorImage != nullptr);
            j.K("x").I(r->rect.x).K("y").I(r->rect.y).K("w").I(r->rect.w).K("h").I(r->rect.h);
            j.EndObj();
            if (!r->bBlackedOut) ++seen;
        }
        j.EndArr();
        j.K("rooms_seen").I(seen);

        j.K("crew").Arr();
        for (CrewMember *c : ship->vCrewList)
            if (c && !c->bOutOfGame && (c->iShipId == 0 || c->iShipId == 1)) WriteCrew(j, c, ship);
        j.EndArr();

        ProjectileFactory *armed = localId == 0 && gui ? gui->combatControl.weapControl.armedWeapon : nullptr;
        j.K("weapons").Arr();
        if (ship->weaponSystem)
            for (size_t i = 0; i < ship->weaponSystem->weapons.size(); ++i) WriteWeapon(j, ship, ship->weaponSystem->weapons[i], (int)i, armed);
        j.EndArr();
        j.K("artillery").Arr();
        for (size_t i = 0; i < ship->artillerySystems.size(); ++i)
            WriteWeapon(j, ship, ship->artillerySystems[i] ? ship->artillerySystems[i]->projectileFactory : nullptr, 100 + (int)i, nullptr);
        j.EndArr();

        j.K("drones").Arr();
        if (ship->droneSystem)
            for (size_t i = 0; i < ship->droneSystem->drones.size(); ++i) WriteDrone(j, ship->droneSystem->drones[i], (int)i);
        j.EndArr();

        j.K("doors").Arr();
        std::vector<Door*> allDoors = PvpTestDoors(ship);
        for (size_t i = 0; i < allDoors.size(); ++i)
        {
            Door *d = allDoors[i];
            j.Obj();
            j.K("door").I((long long)i);
            if (d)
                j.K("open").B(d->bOpen).K("airlock").B(i >= ship->ship.vDoorList.size()).K("room1").I(d->iRoom1).K("room2").I(d->iRoom2).K("health").I(d->health).K("hacked").I(d->iHacked)
                 .K("ioned").B(d->bIoned).K("held_open").B(d->bFakeOpen);
            j.EndObj();
        }
        j.EndArr();

        j.K("fires").Arr();
        if (ship->GetFireCount() > 0)
        {
            std::vector<std::vector<Fire>> &grid = ship->fireSpreader.grid;
            for (size_t gx = 0; gx < grid.size(); ++gx)
                for (size_t gy = 0; gy < grid[gx].size(); ++gy)
                    if (grid[gx][gy].fDamage > 0.f) { j.Arr(); j.I((long long)gx).I((long long)gy).F(grid[gx][gy].fDamage); j.EndArr(); }
        }
        j.EndArr();

        j.K("breaches").Arr();
        for (Repairable *b : ship->ship.GetHullBreaches(true))
            if (b) { j.Arr(); j.I(b->pLoc.x).I(b->pLoc.y).I(b->roomId).F(b->fDamage); j.EndArr(); }
        j.EndArr();

        j.K("cloak").Obj();
        if (CloakingSystem *cs = ship->cloakSystem)
            j.K("on").B(cs->bTurnedOn).K("cloaked").B(ship->ship.bCloaked).K("timer").F(cs->timer.currTime).K("goal").F(cs->timer.currGoal);
        j.EndObj();
        j.K("battery").Obj();
        if (BatterySystem *bs = ship->batterySystem)
            j.K("on").B(bs->bTurnedOn).K("timer").F(bs->timer.currTime).K("goal").F(bs->timer.currGoal);
        j.EndObj();
        j.K("hacking").Obj();
        if (HackingSystem *hs = ship->hackingSystem)
        {
            j.K("active").B(hs->bHacking).K("armed").B(hs->bArmed).K("target").I(hs->currentSystem ? hs->currentSystem->iSystemType : -1)
             .K("queued").I(hs->queuedSystem ? hs->queuedSystem->iSystemType : -1).K("timer").F(hs->effectTimer.first).K("goal").F(hs->effectTimer.second)
             .K("can_hack").B(hs->CanHack()).K("can_pulse").B(hs->CanPulse());
            j.K("drone");
            WriteDrone(j, &hs->drone, 90);
        }
        j.EndObj();
        j.K("mind").Obj();
        if (MindSystem *ms = ship->mindSystem)
            j.K("timer").F(ms->controlTimer.first).K("goal").F(ms->controlTimer.second).K("armed").I(ms->iArmed).K("controlled").I((long long)ms->controlledCrew.size());
        j.EndObj();
        j.K("teleporter").Obj();
        if (TeleportSystem *tp = ship->teleportSystem)
            j.K("charge").F(tp->chargeLevel).K("charged").B(tp->Charged()).K("armed").I(tp->iArmed);
        j.EndObj();
        j.K("clone").Obj();
        if (CloneSystem *cs = ship->cloneSystem)
        {
            j.K("timer").F(cs->fTimeToClone).K("goal").F(cs->fTimeGoal);
            if (cs->clone) j.K("cloning").I(PvpTestCrewId(cs->clone)); else j.K("cloning").Nul();
            j.K("waiting").Arr();
            if (CrewMemberFactory *cf = G_->GetCrewFactory())
                for (CrewMember *c : cf->crewMembers)
                    if (c && c->iShipId == localId && c->bDead && c->clone_ready && !c->IsDrone()) j.I(PvpTestCrewId(c));
            j.EndArr();
        }
        j.EndObj();
        j.K("temporal").Obj();
        if (ShipSystem *tsys = ship->GetSystem(20))
            if (ShipSystem_Extend *ex = SYS_EX(tsys))
                if (TemporalSystem_Wrapper *ts = ex->temporalSystem)
                {
                    int room = -1;
                    ShipManager *in = ts->currentRoom ? G_->GetShipManager(ts->currentShipId) : nullptr;
                    if (in)
                        for (size_t i = 0; i < in->ship.vRoomList.size(); ++i)
                            if (in->ship.vRoomList[i] == ts->currentRoom) { room = (int)i; break; }
                    j.K("on").B(ts->bTurnedOn).K("fast").B(ts->isSpeeding).K("room").I(room).K("in_ship").I(ts->currentShipId < 0 ? -1 : Num(ts->currentShipId))
                     .K("strength").I(ts->dilationStrength).K("ready").B(ts->IsReady());
                }
        j.EndObj();

        j.K("augments").Obj();
        if (ShipInfo *info = G_->GetShipInfo(localId))
            for (const auto &kv : info->augList) j.K(kv.first).I(kv.second);
        j.EndObj();
        j.EndObj();
    }

    void WriteState(JOut &j)
    {
        j.K("info").Obj();
        WriteInfo(j);
        j.EndObj();

        // Both ships, keyed by the host's numbering.
        j.K("ships").Obj();
        if (Gui())
            for (int host = 0; host < 2; ++host)
            {
                int local = Num(host);
                ShipManager *ship = G_->GetShipManager(local);
                if (!ship) continue;
                j.K(std::to_string(host));
                WriteShip(j, ship, local);
            }
        j.EndObj();

        j.K("projectiles");
        WriteProjectiles(j);

        // The lobby before a fight: players, the host's settings, the stock, the store's boxes (PvpLobby.cpp).
        j.K("lobby");
        PvpLobbyTestState(j);
        j.K("org");
        PvpOrgTestState(j);

        j.K("environment").Obj();
        if (WorldManager *world = Gui() ? World() : nullptr)
        {
            j.K("asteroids").B(world->space.asteroidGenerator.bRunning);
            j.K("sun").B(world->space.sunLevel);
            j.K("pulsar").B(world->space.pulsarLevel);
            j.K("nebula").B(world->space.bNebula);
            j.K("storm").B(world->space.bStorm);
            const PvpScenery &sc = PvpArenaScenery();
            j.K("background").S(sc.back).K("planet").S(sc.planet).K("planet_x").I(world->space.currentPlanet.x).K("planet_y").I(world->space.currentPlanet.y).K("planet_rot").I(world->space.currentPlanet.rot);
        }
        j.EndObj();
    }

    // ------------------------------------------------------------ actions

    // Press one of a system box's own buttons the way the mouse does: put the
    // mouse on the button (the box's own MouseMove sets the hover flag), run
    // the box's click handler, take the mouse away again.
    bool PressBoxButton(SystemBox *box, GenericButton *btn, std::string &err)
    {
        if (!box || !btn) { err = "that system has no such button"; return false; }
        if (!btn->bActive) { err = "the button is not active (the system is locked, unpowered, damaged or not ready)"; return false; }
        int x = btn->hitbox.x + btn->hitbox.w / 2, y = btn->hitbox.y + btn->hitbox.h / 2;
        box->MouseMove(x, y);
        btn->bHover = true; // (the same flag the move sets when the button is on screen where its hit box says)
        // Only the button: the box's own power bars take a click when the mouse is over the box.
        bool boxHover = box->mouseHover;
        box->mouseHover = false;
        box->MouseClick(false);
        box->mouseHover = boxHover;
        box->MouseMove(-1, -1);
        btn->bHover = false;
        return true;
    }

    // A click on a room of a ship with whatever is armed: the fields FTL's
    // CombatControl::MouseMove fills in for the room under the mouse, then
    // the function its MouseClick calls.
    bool ClickRoom(CommandGui *gui, int localShip, int room, std::string &err)
    {
        CombatControl &cc = gui->combatControl;
        ShipManager *ship = G_->GetShipManager(localShip);
        if (!ship || room < 0 || room >= (int)ship->ship.vRoomList.size()) { err = "no such room on ship " + std::to_string(Num(localShip)); return false; }
        if (localShip == 1 && !cc.currentTarget) { err = "there is no opponent ship to target"; return false; }
        cc.DisarmWeapons(); // a weapon left armed would be fired at the room by the same click
        cc.selectedRoom = localShip == 1 ? room : -1;
        cc.selectedSelfRoom = localShip == 0 ? room : -1;
        cc.potentialAiming = Pointf(-1.f, -1.f);
        cc.aimingPoints.clear();
        cc.SelectTarget();
        cc.selectedRoom = -1;
        cc.selectedSelfRoom = -1;
        return true;
    }

    ProjectileFactory *WeaponSlot(ShipManager *me, int slot)
    {
        if (!me || !me->weaponSystem || slot < 0 || slot >= (int)me->weaponSystem->weapons.size()) return nullptr;
        return me->weaponSystem->weapons[slot];
    }

    // Which ship a request means. `ship` is in the host's numbering, like
    // everything else; "mine" / "theirs" also work. Returns the local number.
    int ShipArg(const JVal &req, const char *key, int defLocal)
    {
        const JVal *v = req.Get(key);
        if (!v) return defLocal;
        if (v->t == JVal::Str)
        {
            if (v->s == "mine" || v->s == "own" || v->s == "self") return 0;
            if (v->s == "theirs" || v->s == "enemy" || v->s == "opponent") return 1;
        }
        int n = req.IntOr(key, -1);
        return n == 0 || n == 1 ? Num(n) : -1;
    }

    void ActPower(const JVal &req, JOut &j, std::string &err)
    {
        CommandGui *gui = Gui();
        ShipManager *me = Me();
        if (!gui || !me) { err = "not in a run"; return; }
        int type = SysFromArg(req, "system");
        ShipSystem *sys = SysOf(me, type, req.IntOr("nth", 0));
        SystemBox *box = BoxOf(gui, sys);
        if (!sys) { err = "this ship has no such system"; return; }
        if (!box) { err = "that system has no box in the player's UI"; return; }
        int was = sys->powerState.first;
        int delta = req.Has("set") ? req.IntOr("set", was) - was : req.IntOr("delta", 1);
        if (delta > 16) delta = 16;
        if (delta < -16) delta = -16;
        int clicks = 0;
        for (int i = 0; i < delta; ++i) { box->MouseClick(true); ++clicks; }
        for (int i = 0; i < -delta; ++i) { box->MouseRightClick(true); ++clicks; }
        j.K("system").I(type).K("clicks").I(clicks).K("power_before").I(was).K("power_now").I(sys->powerState.first).K("power_max").I(sys->powerState.second);
        j.K("note").S("on the host a click takes effect after the fair delay, so power_now can still be the old value");
    }

    void ActWeapon(const JVal &req, JOut &j, std::string &err)
    {
        CommandGui *gui = Gui();
        ShipManager *me = Me();
        if (!gui || !me) { err = "not in a run"; return; }
        int slot = req.IntOr("slot", -1);
        ProjectileFactory *pf = WeaponSlot(me, slot);
        if (!pf) { err = "no weapon in that slot"; return; }
        bool on = req.BoolOr("on", true);
        WeaponControl &wc = gui->combatControl.weapControl;
        bool was = pf->powered;
        if (on && !pf->powered)
        {
            wc.SelectArmament((unsigned)slot);   // a click on an unpowered weapon's box powers it
            gui->combatControl.DisarmWeapons();  // (nothing is left armed)
        }
        else if (!on && pf->powered) wc.DeselectArmament((unsigned)slot);
        j.K("slot").I(slot).K("name").S(pf->blueprint ? pf->blueprint->name : std::string()).K("powered_before").B(was).K("powered_now").B(pf->powered);
    }

    void ActFire(const JVal &req, JOut &j, std::string &err)
    {
        CommandGui *gui = Gui();
        ShipManager *me = Me();
        if (!gui || !me) { err = "not in a run"; return; }
        int slot = req.IntOr("slot", -1);
        ProjectileFactory *pf = WeaponSlot(me, slot);
        if (!pf || !pf->blueprint) { err = "no weapon in that slot"; return; }
        int target = ShipArg(req, "ship", 1);
        ShipManager *targetShip = target >= 0 ? G_->GetShipManager(target) : nullptr;
        if (!targetShip) { err = "no such target ship (ship: 0 = the host's, 1 = the guest's)"; return; }
        CombatControl &cc = gui->combatControl;
        if (target == 1 && (!cc.currentTarget || cc.currentTarget->shipManager != targetShip)) { err = "the opponent's ship is not the current target"; return; }
        int rooms = (int)targetShip->ship.vRoomList.size();
        int room = req.IntOr("room", -1), room2 = req.IntOr("room2", -1);
        if (room < 0 || room >= rooms) { err = "no such room on the target ship (it has " + std::to_string(rooms) + ")"; return; }

        WeaponControl &wc = cc.weapControl;
        bool wasPowered = pf->powered;
        // The clicks on the weapon's box (or its hotkey). FTL 1.6.9 takes two:
        // a click on an unpowered weapon powers it (WeaponControl::SelectArmament,
        // 0x55155e) and arms nothing; a click on a powered one arms it and takes
        // its old aim away (0x5513e1, 0x551405).
        if (!pf->powered) wc.SelectArmament((unsigned)slot);
        if (pf->powered) wc.SelectArmament((unsigned)slot);
        if (wc.armedWeapon != pf)
        {
            err = pf->powered ? "the weapon did not arm" : "the weapon could not be powered (not enough power, no missiles, or the weapon system is locked / damaged)";
            PvpTestInfo t;
            PvpTestGetInfo(t);
            if (t.host && t.fairDelayMs > 0 && !pf->powered)
                err += " - on the host a click that powers a weapon only takes effect after the fair delay (" + std::to_string(t.fairDelayMs) + " ms): power it first (action weapon), wait, then fire";
            cc.DisarmWeapons();
            return;
        }
        // FTL only lets some weapons (healing bombs ...) be aimed at the own ship.
        if (target == 0 && !cc.CanTargetSelf()) { cc.DisarmWeapons(); err = "FTL does not let this weapon be aimed at its own ship"; return; }
        // The click on the room. FTL repeats the point for a weapon that takes
        // several (NumTargetsRequired); a beam takes a start and an end.
        std::vector<Pointf> points;
        Pointf p1 = targetShip->GetRoomCenter(room);
        if (req.Has("x") && req.Has("y")) p1 = Pointf((float)req.NumOr("x", p1.x), (float)req.NumOr("y", p1.y));
        if (pf->blueprint->type == 2)
        {
            Pointf to = room2 >= 0 && room2 < rooms ? targetShip->GetRoomCenter(room2) : Pointf(p1.x + 100.f, p1.y);
            float dx = to.x - p1.x, dy = to.y - p1.y, len = std::sqrt(dx * dx + dy * dy);
            float want = (float)std::max(1, pf->blueprint->length);
            if (len < 1.f) { dx = 1.f; dy = 0.f; len = 1.f; }
            points.push_back(p1);
            points.push_back(Pointf(p1.x + dx / len * want, p1.y + dy / len * want));
        }
        else
        {
            int need = std::max(1, std::min(16, pf->NumTargetsRequired()));
            for (int i = 0; i < need; ++i) points.push_back(p1);
        }
        bool ctrl = req.BoolOr("autofire_toggle", false); // Ctrl + click: this volley with the autofire setting turned round
        wc.Fire(points, target, ctrl);
        j.K("slot").I(slot).K("name").S(pf->blueprint->name).K("target_ship").I(Num(target)).K("room").I(room).K("points").I((long long)points.size());
        j.K("powered_before").B(wasPowered).K("powered_now").B(pf->powered).K("autofire").B(pf->autoFiring);
        j.K("charge").F(pf->cooldown.first).K("charge_max").F(pf->cooldown.second);
    }

    void ActAimClear(const JVal &req, JOut &j, std::string &err)
    {
        CommandGui *gui = Gui();
        ShipManager *me = Me();
        int slot = req.IntOr("slot", -1);
        ProjectileFactory *pf = WeaponSlot(me, slot);
        if (!gui || !pf) { err = "no weapon in that slot"; return; }
        if (!pf->powered) { err = "the weapon is not powered"; return; }
        // Selecting a powered weapon takes its aim away (WeaponControl::SelectArmament, 0x551405 ClearAiming).
        gui->combatControl.weapControl.SelectArmament((unsigned)slot);
        gui->combatControl.DisarmWeapons();
        j.K("slot").I(slot).K("aimed").B(!pf->targets.empty());
    }

    void ActAutofire(const JVal &req, JOut &j, std::string &err)
    {
        CommandGui *gui = Gui();
        if (!gui || !Me()) { err = "not in a run"; return; }
        WeaponControl &wc = gui->combatControl.weapControl;
        bool on = req.BoolOr("on", !wc.autoFiring);
        if (wc.autoFiring != on) wc.SetAutofiring(on, false);
        j.K("autofire").B(wc.autoFiring);
    }

    void ActDrone(const JVal &req, JOut &j, std::string &err)
    {
        CommandGui *gui = Gui();
        ShipManager *me = Me();
        DroneSystem *ds = me ? me->droneSystem : nullptr;
        int slot = req.IntOr("slot", -1);
        Drone *d = ds && slot >= 0 && slot < (int)ds->drones.size() ? ds->drones[slot] : nullptr;
        if (!gui || !d) { err = "no drone in that slot"; return; }
        bool on = req.BoolOr("on", true), was = d->powered;
        DroneControl &dc = gui->combatControl.droneControl;
        if (on && !d->powered) dc.SelectArmament((unsigned)slot);
        else if (!on && d->powered) dc.DeselectArmament((unsigned)slot);
        j.K("slot").I(slot).K("name").S(d->blueprint ? d->blueprint->name : std::string()).K("powered_before").B(was).K("powered_now").B(d->powered)
         .K("deployed").B(d->deployed).K("drone_parts").I(me->GetDroneCount());
    }

    void ActDoor(const JVal &req, JOut &j, std::string &err)
    {
        ShipManager *me = Me();
        if (!me) { err = "not in a run"; return; }
        if (!me->DoorsFunction()) { err = "the doors system is not working (FTL ignores door clicks then)"; return; }
        if (req.Has("all"))
        {
            bool open = req.BoolOr("all", true);
            me->ManipulateAllDoors(open);
            j.K("all").B(open);
            return;
        }
        int idx = req.IntOr("door", -1);
        std::vector<Door*> allDoors = PvpTestDoors(me);
        Door *d = idx >= 0 && idx < (int)allDoors.size() ? allDoors[idx] : nullptr;
        if (!d) { err = "no such door"; return; }
        bool was = d->bOpen;
        bool want = req.Has("open") ? req.BoolOr("open", !was) : !was;
        if (want != was) d->Manipulate();
        j.K("door").I(idx).K("open_before").B(was).K("open_now").B(d->bOpen);
    }

    void ActCloak(const JVal &, JOut &j, std::string &err)
    {
        CommandGui *gui = Gui();
        ShipManager *me = Me();
        CloakingSystem *cs = me ? me->cloakSystem : nullptr;
        if (!cs) { err = "this ship has no cloaking"; return; }
        CloakingBox *box = static_cast<CloakingBox*>(BoxOf(gui, cs));
        if (!box) { err = "the cloaking system has no box in the player's UI"; return; }
        bool was = cs->bTurnedOn;
        if (!PressBoxButton(box, box->currentButton, err)) return;
        j.K("on_before").B(was).K("on_now").B(cs->bTurnedOn);
    }

    void ActBattery(const JVal &, JOut &j, std::string &err)
    {
        CommandGui *gui = Gui();
        ShipManager *me = Me();
        BatterySystem *bs = me ? me->batterySystem : nullptr;
        if (!bs) { err = "this ship has no battery"; return; }
        BatteryBox *box = static_cast<BatteryBox*>(BoxOf(gui, bs));
        if (!box) { err = "the battery has no box in the player's UI"; return; }
        bool was = bs->bTurnedOn;
        if (!PressBoxButton(box, &box->batteryButton, err)) return;
        j.K("on_before").B(was).K("on_now").B(bs->bTurnedOn);
    }

    void ActCrewMove(const JVal &req, JOut &j, std::string &err)
    {
        if (!Me()) { err = "not in a run"; return; }
        int id = req.IntOr("crew", -1);
        CrewMember *c = PvpTestCrewById(0, id);
        if (!c)
        {
            // Outside a fight crew have no shared numbers yet: the n-th of the own crew.
            ShipManager *me = Me();
            int k = 0;
            if (!PvpArenaFighting())
                for (CrewMember *o : me->vCrewList)
                    if (o && o->iShipId == 0 && !o->bDead && !o->IsDrone() && ++k == id) { c = o; break; }
        }
        if (!c || c->bDead || c->iShipId != 0) { err = "no living crew member of this copy's own has that id (ids are in state: ships[my_ship].crew[].id)"; return; }
        ShipManager *aboard = G_->GetShipManager(c->currentShipId);
        int room = req.IntOr("room", -1);
        if (!aboard || room < 0 || room >= (int)aboard->ship.vRoomList.size()) { err = "no such room on the ship that crew member is aboard"; return; }
        bool ok;
        if (req.Has("square")) ok = c->MoveToRoom(room, req.IntOr("square", -1), false);
        else ok = aboard->CommandCrewMoveRoom(c, room);
        j.K("crew").I(id).K("race").S(c->species).K("aboard").I(Num(c->currentShipId)).K("room").I(room).K("accepted").B(ok);
    }

    void ActHack(const JVal &req, JOut &j, std::string &err)
    {
        CommandGui *gui = Gui();
        ShipManager *me = Me(), *them = Them();
        HackingSystem *hs = me ? me->hackingSystem : nullptr;
        if (!hs) { err = "this ship has no hacking system"; return; }
        HackBox *box = static_cast<HackBox*>(BoxOf(gui, hs));
        if (!box) { err = "the hacking system has no box in the player's UI"; return; }
        if (req.BoolOr("pulse", false))
        {
            if (!hs->bHacking || !hs->CanPulse()) { err = "nothing to pulse (the hacking drone must be attached and the system ready)"; return; }
            if (!PressBoxButton(box, box->currentButton, err)) return;
            j.K("pulse").B(true);
            return;
        }
        if (!them) { err = "there is no opponent ship"; return; }
        int room = req.IntOr("room", -1);
        if (req.Has("system")) room = them->GetSystemRoom(SysFromArg(req, "system"));
        if (room < 0 || room >= (int)them->ship.vRoomList.size()) { err = "no such room / system on the opponent's ship"; return; }
        // FTL only takes a hacking click on a room that holds a system.
        if (!them->GetSystemInRoom(room)) { err = "that room holds no system (hacking targets a system's room)"; return; }
        if (hs->bHacking || !hs->CanHack()) { err = "the hacking system can't start a hack now (already hacking, no drone part, locked or unpowered)"; return; }
        if (!PressBoxButton(box, &box->hackButton, err)) return;
        if (!hs->bArmed) { err = "the hacking system did not arm (blocked by a super shield, or no drone part)"; return; }
        if (!ClickRoom(gui, 1, room, err)) return;
        ShipSystem *target = them->GetSystemInRoom(room);
        j.K("room").I(room).K("system").I(target ? target->iSystemType : -1).K("queued").B(hs->queuedSystem != nullptr || hs->bHacking);
    }

    void ActMind(const JVal &req, JOut &j, std::string &err)
    {
        CommandGui *gui = Gui();
        ShipManager *me = Me();
        MindSystem *ms = me ? me->mindSystem : nullptr;
        if (!ms) { err = "this ship has no mind control"; return; }
        MindBox *box = static_cast<MindBox*>(BoxOf(gui, ms));
        if (!box) { err = "mind control has no box in the player's UI"; return; }
        int ship = ShipArg(req, "ship", 1);
        int room = req.IntOr("room", -1);
        if (req.Has("crew"))
        {
            // The room a crew member stands in: {crew: id, owner: ship number of its owner}.
            int owner = ShipArg(req, "owner", 1);
            CrewMember *c = PvpTestCrewById(owner, req.IntOr("crew", -1));
            if (!c || c->bDead) { err = "no such crew member"; return; }
            ship = c->currentShipId;
            room = c->iRoomId;
        }
        if (ship != 0 && ship != 1) { err = "no such ship"; return; }
        if (!PressBoxButton(box, &box->mindControl, err)) return;
        if (!ms->iArmed) { err = "mind control did not arm (blocked by a super shield?)"; return; }
        if (!ClickRoom(gui, ship, room, err)) return;
        j.K("ship").I(Num(ship)).K("room").I(room);
    }

    void ActTeleport(const JVal &req, JOut &j, std::string &err)
    {
        CommandGui *gui = Gui();
        ShipManager *me = Me(), *them = Them();
        TeleportSystem *tp = me ? me->teleportSystem : nullptr;
        if (!tp) { err = "this ship has no teleporter"; return; }
        if (!them) { err = "there is no opponent ship"; return; }
        TeleportBox *box = static_cast<TeleportBox*>(BoxOf(gui, tp));
        if (!box) { err = "the teleporter has no box in the player's UI"; return; }
        std::string mode = req.StrOr("mode", "send");
        bool back = mode == "return" || mode == "back" || mode == "retrieve";
        int room = req.IntOr("room", -1);
        if (room < 0 || room >= (int)them->ship.vRoomList.size()) { err = "no such room on the opponent's ship"; return; }
        if (!PressBoxButton(box, back ? &box->teleportArrive : &box->teleportLeave, err)) return;
        if (tp->iArmed != (back ? 2 : 1)) { err = "the teleporter did not arm (blocked by a super shield?)"; return; }
        if (!ClickRoom(gui, 1, room, err)) return;
        // CommandGui::OnLoop performs it in FTL's next update.
        j.K("mode").S(back ? "return" : "send").K("room").I(room).K("charged").B(tp->Charged());
    }

    void ActTemporal(const JVal &req, JOut &j, std::string &err)
    {
        CommandGui *gui = Gui();
        ShipManager *me = Me();
        ShipSystem *sys = me ? me->GetSystem(20) : nullptr;
        ShipSystem_Extend *ex = sys ? SYS_EX(sys) : nullptr;
        TemporalSystem_Wrapper *ts = ex ? ex->temporalSystem : nullptr;
        if (!ts) { err = "this ship has no temporal system"; return; }
        // What TemporalBox::LeftMouseClick does for a button that is active (its buttons are private to it).
        if (sys->GetLocked() || !ts->IsReady()) { err = "the temporal system is not ready"; return; }
        std::string speed = req.StrOr("speed", "slow");
        bool fast = speed == "fast" || speed == "speed" || speed == "up";
        int ship = ShipArg(req, "ship", fast ? 0 : 1);
        if (ship != 0 && ship != 1) { err = "no such ship"; return; }
        ts->SetArmed(fast ? TEMPORAL_ARM_SPEED : TEMPORAL_ARM_SLOW);
        if (!ClickRoom(gui, ship, req.IntOr("room", -1), err)) { ts->SetArmed(TEMPORAL_ARM_NONE); return; }
        j.K("ship").I(Num(ship)).K("room").I(req.IntOr("room", -1)).K("fast").B(fast).K("queued").B(ts->queuedRoomId != -1);
    }

    void ActAbility(const JVal &req, JOut &j, std::string &err)
    {
        if (!Me()) { err = "not in a run"; return; }
        int id = req.IntOr("crew", -1), idx = req.IntOr("index", 0);
        CrewMember *c = PvpTestCrewById(0, id);
        if (!c || c->bDead || c->IsDrone()) { err = "no living crew member of this copy's own has that id"; return; }
        CrewMember_Extend *ex = CM_EX(c);
        ActivatedPower *pw = ex && idx >= 0 && idx < (int)ex->crewPowers.size() ? ex->crewPowers[idx] : nullptr;
        if (!pw || !pw->enabled) { err = "that crew member has no such ability"; return; }
        bool ready = pw->PowerReady() == PowerReadyState::POWER_READY && c->GetPowerOwner() == 0;
        if (ready) pw->PreparePower();
        j.K("crew").I(id).K("index").I(idx).K("pressed").B(ready);
        if (!ready) j.K("note").S("not ready (cooldown, wrong place, or not this player's to use): the button would do nothing");
    }

    void ActLuaBox(const JVal &req, JOut &j, std::string &err)
    {
        CommandGui *gui = Gui();
        ShipManager *me = Me();
        ShipSystem *sys = SysOf(me, SysFromArg(req, "system"), req.IntOr("nth", 0));
        SystemBox *box = BoxOf(gui, sys);
        if (!box) { err = "this ship has no such system box"; return; }
        int x = box->location.x + req.IntOr("x", 0), y = box->location.y + req.IntOr("y", 0);
        bool shift = req.BoolOr("shift", false);
        if (MouseControl *mouse = G_->GetMouseControl()) mouse->position = Point(x, y);
        box->MouseMove(x, y);
        bool hover = box->mouseHover;
        if (req.Has("key")) box->KeyDown((SDLKey)req.IntOr("key", 0), shift);
        else
        {
            // A script's button sits beside the power bars; the click itself
            // is FTL's SystemBox::MouseClick, which our own hook forwards.
            box->mouseHover = true;
            box->MouseClick(shift);
        }
        box->mouseHover = hover;
        box->MouseMove(-1, -1);
        j.K("system").I(sys->iSystemType).K("x").I(x).K("y").I(y).K("key").B(req.Has("key"));
    }

    // ------------------------------------------------------------ Lua

    void LuaToJson(lua_State *L, int idx, JOut &j, int depth)
    {
        idx = lua_absindex(L, idx);
        switch (lua_type(L, idx))
        {
        case LUA_TNIL: j.Nul(); break;
        case LUA_TBOOLEAN: j.B(lua_toboolean(L, idx) != 0); break;
        case LUA_TNUMBER:
            if (lua_isinteger(L, idx)) j.I((long long)lua_tointeger(L, idx));
            else j.F(lua_tonumber(L, idx));
            break;
        case LUA_TSTRING:
        {
            size_t n = 0;
            const char *s = lua_tolstring(L, idx, &n);
            j.S(std::string(s ? s : "", n > 20000 ? 20000 : n));
            break;
        }
        case LUA_TTABLE:
            if (depth < 4 && lua_checkstack(L, 4))
            {
                j.Obj();
                int count = 0;
                lua_pushnil(L);
                while (lua_next(L, idx) != 0)
                {
                    if (++count <= 200)
                    {
                        std::string key;
                        if (lua_type(L, -2) == LUA_TSTRING) key = lua_tostring(L, -2);
                        else if (lua_isinteger(L, -2)) key = std::to_string((long long)lua_tointeger(L, -2));
                        else if (lua_type(L, -2) == LUA_TNUMBER) key = std::to_string(lua_tonumber(L, -2));
                        else key = std::string("<") + luaL_typename(L, -2) + ">";
                        j.K(key);
                        LuaToJson(L, -1, j, depth + 1);
                    }
                    lua_pop(L, 1);
                }
                j.EndObj();
                break;
            }
            // fall through
        default:
            j.S(std::string("<") + luaL_typename(L, idx) + ">");
        }
    }

    void DoLua(const JVal &req, JOut &j, std::string &err)
    {
        LuaScriptInit *ctx = G_ ? G_->getLuaContext() : nullptr;
        lua_State *L = ctx ? ctx->GetLua() : nullptr;
        if (!L) { err = "Lua is not running yet"; return; }
        std::string code = req.StrOr("code", "");
        if (code.empty()) { err = "no code"; return; }
        int top = lua_gettop(L);
        // An expression gives its value; statements run as they are.
        std::string expr = "return " + code;
        if (luaL_loadbuffer(L, expr.data(), expr.size(), "=test") != 0)
        {
            lua_settop(L, top);
            if (luaL_loadbuffer(L, code.data(), code.size(), "=test") != 0)
            {
                err = std::string("Lua: ") + (lua_tostring(L, -1) ? lua_tostring(L, -1) : "syntax error");
                lua_settop(L, top);
                return;
            }
        }
        if (lua_pcall(L, 0, LUA_MULTRET, 0) != 0)
        {
            err = std::string("Lua: ") + (lua_tostring(L, -1) ? lua_tostring(L, -1) : "error");
            lua_settop(L, top);
            return;
        }
        int n = lua_gettop(L) - top;
        j.K("results").Arr();
        for (int i = 1; i <= n && i <= 16; ++i) LuaToJson(L, top + i, j, 0);
        j.EndArr();
        lua_settop(L, top);
    }

    // ------------------------------------------------------------ raw input

    // Game coordinates (the 1280 x 720 the game draws in) to the window
    // coordinates CApp's handlers take; they turn them back the same way
    // (CApp::OnLButtonDown, FTLGame.exe 0x401c29-0x401c68).
    void ToWindow(CApp *app, int gx, int gy, int &wx, int &wy)
    {
        float mx = app->mouseModifier_x != 0.f ? app->mouseModifier_x : 1.f, my = app->mouseModifier_y != 0.f ? app->mouseModifier_y : 1.f;
        wx = (int)std::ceil((float)(gx + app->modifier_x) / mx) + app->x_bar;
        wy = (int)std::ceil((float)(gy + app->modifier_y) / my) + app->y_bar;
    }

    void DoMouse(const JVal &req, JOut &j, std::string &err)
    {
        CApp *app = App();
        if (!app) { err = "the game is still starting"; return; }
        int gx = req.IntOr("x", -1), gy = req.IntOr("y", -1);
        if (gx < 0 || gy < 0 || gx > 4000 || gy > 4000) { err = "x and y are game coordinates (0-1279, 0-719)"; return; }
        // (`do`, not `action`: over the MCP's act tool "action" is the name of this action itself, "mouse" -
        // so until 2026-12-02 a mouse action only ever moved the mouse and a key action did nothing.)
        std::string button = req.StrOr("button", "left"), action = req.StrOr("do", req.StrOr("action", "click"));
        if (action != "down" && action != "up" && action != "move") action = "click";
        int wx, wy;
        ToWindow(app, gx, gy, wx, wy);
        app->OnMouseMove(wx, wy, 0, 0, false, false, false);
        bool right = button == "right";
        if (action == "click" || action == "down") { if (right) app->OnRButtonDown(wx, wy); else app->OnLButtonDown(wx, wy); }
        if (action == "click" || action == "up") { if (right) app->OnRButtonUp(wx, wy); else app->OnLButtonUp(wx, wy); }
        j.K("x").I(gx).K("y").I(gy).K("button").S(right ? "right" : "left").K("action").S(action);
    }

    void DoKey(const JVal &req, JOut &j, std::string &err)
    {
        CApp *app = App();
        if (!app) { err = "the game is still starting"; return; }
        int key = req.IntOr("key", -1);
        const JVal *k = req.Get("key");
        if (k && k->t == JVal::Str && k->s.size() == 1) key = (unsigned char)k->s[0];
        else if (k && k->t == JVal::Str)
        {
            static const struct { const char *name; int code; } keys[] = {
                { "escape", 27 }, { "esc", 27 }, { "space", 32 }, { "enter", 13 }, { "return", 13 }, { "tab", 9 }, { "backspace", 8 },
                { "up", 273 }, { "down", 274 }, { "right", 275 }, { "left", 276 },
                { "f1", 282 }, { "f2", 283 }, { "f3", 284 }, { "f4", 285 }, { "f5", 286 }, { "f6", 287 }, { "f7", 288 }, { "f8", 289 }, { "f9", 290 },
                { "lshift", 304 }, { "lctrl", 306 } };
            for (const auto &e : keys) if (k->s == e.name) key = e.code;
        }
        if (key <= 0) { err = "key: an SDL 1.2 key number, one character, or a name (escape, space, enter, tab, f1-f9, up, down, left, right)"; return; }
        std::string action = req.StrOr("do", req.StrOr("action", "press"));
        if (action != "down" && action != "up") action = "press";
        if (action == "press" || action == "down") app->OnKeyDown((SDLKey)key);
        if (action == "press" || action == "up") app->OnKeyUp((SDLKey)key);
        j.K("key").I(key).K("action").S(action);
    }

    // ------------------------------------------------------------ log

    void DoLog(const JVal &req, JOut &j, std::string &err)
    {
        const std::string tag = Net().InstanceTag();
        FILE *f = std::fopen(g_logFile.c_str(), "rb");
        if (!f) { err = "can't open " + g_logFile; return; }
        std::fseek(f, 0, SEEK_END);
        long size = std::ftell(f);
        long from = (long)req.NumOr("from", -1.0);
        const long maxRead = 4L << 20;
        bool tail = from < 0 || from > size;
        if (tail) from = size > (512L << 10) ? size - (512L << 10) : 0;
        if (size - from > maxRead) from = size - maxRead;
        std::string data((size_t)(size - from), '\0');
        std::fseek(f, from, SEEK_SET);
        size_t got = data.empty() ? 0 : std::fread(&data[0], 1, data.size(), f);
        std::fclose(f);
        data.resize(got);
        // Whole lines only: a line still being written stays for the next call.
        size_t lastNl = data.rfind('\n');
        long end = from + (lastNl == std::string::npos ? 0 : (long)lastNl + 1);
        int want = std::max(1, std::min(5000, req.IntOr("n", 200)));
        std::string contains = req.StrOr("contains", "");
        bool all = req.BoolOr("all_copies", false);
        const std::string mark = "][" + tag + "] ";
        std::vector<std::pair<size_t, size_t>> lines;
        size_t at = 0;
        if (tail && from > 0) { size_t nl = data.find('\n'); at = nl == std::string::npos ? data.size() : nl + 1; } // (the first line is cut)
        while (lastNl != std::string::npos && at <= lastNl)
        {
            size_t nl = data.find('\n', at);
            size_t stop = nl > 0 && data[nl - 1] == '\r' ? nl - 1 : nl;
            // "[time][TAG] text"
            size_t close = data.find("][", at);
            bool mine = all || (!tag.empty() && close != std::string::npos && close < at + 24 && data.compare(close, mark.size(), mark) == 0);
            if (mine && (contains.empty() || (data.find(contains, at) != std::string::npos && data.find(contains, at) < stop))) lines.emplace_back(at, stop - at);
            at = nl + 1;
        }
        size_t first = lines.size() > (size_t)want ? lines.size() - (size_t)want : 0;
        j.K("tag").S(tag).K("file").S(AbsPath(g_logFile)).K("from").I(from).K("end").I(end).K("size").I(size);
        j.K("matched").I((long long)lines.size()).K("dropped").I((long long)first);
        j.K("lines").Arr();
        for (size_t i = first; i < lines.size(); ++i) j.S(data.substr(lines[i].first, std::min<size_t>(lines[i].second, 2000)));
        j.EndArr();
    }

    // ------------------------------------------------------------ screenshot (PNG without a library)

    uint32_t Adler(const uint8_t *p, size_t n, uint32_t a)
    {
        uint32_t s1 = a & 0xffff, s2 = a >> 16;
        while (n)
        {
            size_t k = n < 5552 ? n : 5552;
            n -= k;
            while (k--) { s1 += *p++; s2 += s1; }
            s1 %= 65521; s2 %= 65521;
        }
        return (s2 << 16) | s1;
    }

    void Be32(std::vector<uint8_t> &v, uint32_t x) { v.push_back((uint8_t)(x >> 24)); v.push_back((uint8_t)(x >> 16)); v.push_back((uint8_t)(x >> 8)); v.push_back((uint8_t)x); }

    void Chunk(std::vector<uint8_t> &png, const char *type, const std::vector<uint8_t> &data)
    {
        Be32(png, (uint32_t)data.size());
        size_t start = png.size();
        png.insert(png.end(), type, type + 4);
        png.insert(png.end(), data.begin(), data.end());
        uint32_t crc = pvp::Crc32Update(0xFFFFFFFFu, (const char *)&png[start], png.size() - start) ^ 0xFFFFFFFFu;
        Be32(png, crc);
    }

    // RGB rows, top row first. The image data is stored, not compressed (the
    // MCP server on the other end compresses it before it goes anywhere).
    bool WritePng(const std::string &path, const std::vector<uint8_t> &rgb, int w, int h)
    {
        std::vector<uint8_t> raw;
        raw.reserve((size_t)(w * 3 + 1) * (size_t)h);
        for (int y = 0; y < h; ++y)
        {
            raw.push_back(0); // filter: none
            raw.insert(raw.end(), rgb.begin() + (size_t)y * w * 3, rgb.begin() + (size_t)(y + 1) * w * 3);
        }
        std::vector<uint8_t> z;
        z.push_back(0x78); z.push_back(0x01);
        size_t at = 0;
        do
        {
            size_t n = std::min<size_t>(65535, raw.size() - at);
            z.push_back(at + n >= raw.size() ? 1 : 0);
            z.push_back((uint8_t)(n & 0xff)); z.push_back((uint8_t)(n >> 8));
            z.push_back((uint8_t)(~n & 0xff)); z.push_back((uint8_t)((~n >> 8) & 0xff));
            z.insert(z.end(), raw.begin() + (long)at, raw.begin() + (long)(at + n));
            at += n;
        } while (at < raw.size());
        Be32(z, Adler(raw.data(), raw.size(), 1));

        std::vector<uint8_t> png = { 0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a };
        std::vector<uint8_t> ihdr;
        Be32(ihdr, (uint32_t)w); Be32(ihdr, (uint32_t)h);
        ihdr.push_back(8); ihdr.push_back(2); ihdr.push_back(0); ihdr.push_back(0); ihdr.push_back(0);
        Chunk(png, "IHDR", ihdr);
        Chunk(png, "IDAT", z);
        Chunk(png, "IEND", std::vector<uint8_t>());
        FILE *f = std::fopen(path.c_str(), "wb");
        if (!f) return false;
        bool ok = std::fwrite(png.data(), 1, png.size(), f) == png.size();
        std::fclose(f);
        return ok;
    }

    bool CaptureTo(const std::string &path, int scale, bool flip, int cx, int cy, int cw, int ch, int &ow, int &oh, std::string &err);

    // Called at the end of a frame's drawing (see the hook at the bottom).
    bool Capture(const JVal &req, JOut &j, std::string &err)
    {
        std::string path = req.StrOr("path", "");
        if (path.empty()) path = "pvp_capture_" + std::to_string(g_server.Port()) + "_" + std::to_string(++g_captureNo % 20) + ".png";
        if (path.size() < 5 || path.compare(path.size() - 4, 4, ".png") != 0) { err = "path must end in .png"; return false; }
        int scale = std::max(1, std::min(8, req.IntOr("scale", 1))), ow = 0, oh = 0;
        if (!CaptureTo(path, scale, req.BoolOr("flip", false), req.IntOr("crop_x", 0), req.IntOr("crop_y", 0), req.IntOr("crop_w", 0), req.IntOr("crop_h", 0), ow, oh, err)) return false;
        j.K("path").S(AbsPath(path)).K("width").I(ow).K("height").I(oh).K("scale").I(scale).K("screen").S(Screen());
        return true;
    }

    // The frame FTL has just drawn, or a part of it (crop in the frame's own pixels; 0 = all), to a .png.
    bool CaptureTo(const std::string &path, int scale, bool flip, int cx, int cy, int cw, int ch, int &ow, int &oh, std::string &err)
    {
        // FTL draws through its own graphics layer (SIL), which on Windows runs on
        // Direct3D 11 unless told otherwise ("Renderer: Direct3D 11.0" in FTL.log on
        // the test PC), so OpenGL's glReadPixels has nothing to read: it answered
        // "viewport 0 x 0" whatever the window did (2026-12-02). The layer has its
        // own read-back, graphics_read_pixels(x, y, w, h, buffer) - RGBA, first row
        // at the bottom - at FTLGame.exe 0x6251d0 (it hands over to the Direct3D or
        // the OpenGL back end at 0x67c0c0). It is not in Hyperspace's definitions,
        // so it is found by its first 24 bytes, which occur once in the 1.6.9 exe.
        typedef int (__cdecl *ReadPixelsFn)(int, int, int, int, void*);
        static ReadPixelsFn readPixels = nullptr;
        static bool looked = false;
        if (!looked)
        {
            looked = true;
            static const uint8_t sig[24] = { 0x55,0x89,0xe5,0x57,0x56,0x53,0x83,0xe4,0xf0,0x83,0xec,0x20,0x8b,0x45,0x18,0x8b,0x55,0x08,0x8b,0x4d,0x0c,0x8b,0x5d,0x10 };
            uint8_t *at = (uint8_t*)GetModuleHandleA(nullptr) + 0x2251d0;
            MEMORY_BASIC_INFORMATION mbi;
            if (VirtualQuery(at, &mbi, sizeof(mbi)) && mbi.State == MEM_COMMIT && (uint8_t*)mbi.BaseAddress + mbi.RegionSize >= at + sizeof(sig) && !std::memcmp(at, sig, sizeof(sig)))
                readPixels = (ReadPixelsFn)at;
        }
        if (!readPixels) { err = "this FTLGame.exe is not the 1.6.9 one the screenshot code knows (graphics_read_pixels not found at 0x6251d0)"; return false; }
        CApp *app = App();
        int w = 1280, h = 720;
        if (app && !app->useFrameBuffer) { w = app->screen_x; h = app->screen_y; }
        if (w < 16 || h < 16 || w > 8192 || h > 8192) { err = "no drawing surface to read (" + std::to_string(w) + " x " + std::to_string(h) + ")"; return false; }
        std::vector<uint8_t> rgba((size_t)w * h * 4);
        if (!readPixels(0, 0, w, h, rgba.data())) { err = "FTL's graphics layer could not read the frame back"; return false; }
        std::vector<uint8_t> px((size_t)w * h * 3);
        for (size_t i = 0, n = (size_t)w * h; i < n; ++i) { px[i * 3] = rgba[i * 4]; px[i * 3 + 1] = rgba[i * 4 + 1]; px[i * 3 + 2] = rgba[i * 4 + 2]; }
        // OpenGL's first row is the bottom one; shrink by whole pixels if asked.
        // (`flip`: should a setup hand the frame over the other way up, the caller can turn it.)
        if (cw <= 0 || ch <= 0) { cx = 0; cy = 0; cw = w; ch = h; }
        cx = std::max(0, std::min(w - 1, cx)); cy = std::max(0, std::min(h - 1, cy));
        cw = std::max(1, std::min(w - cx, cw)); ch = std::max(1, std::min(h - cy, ch));
        ow = cw / scale; oh = ch / scale;
        if (ow < 1 || oh < 1) { err = "nothing left of the picture at that scale"; return false; }
        std::vector<uint8_t> out((size_t)ow * oh * 3);
        for (int y = 0; y < oh; ++y)
            for (int x = 0; x < ow; ++x)
                for (int c = 0; c < 3; ++c)
                {
                    unsigned sum = 0;
                    for (int sy = 0; sy < scale; ++sy)
                        for (int sx = 0; sx < scale; ++sx)
                        {
                            int row = cy + y * scale + sy; // from the top of the picture
                            sum += px[((size_t)(flip ? row : (h - 1 - row)) * w + (size_t)(cx + x * scale + sx)) * 3 + c];
                        }
                    out[((size_t)y * ow + x) * 3 + c] = (uint8_t)(sum / (unsigned)(scale * scale));
                }
        if (!WritePng(path, out, ow, oh)) { err = "could not write " + path; return false; }
        return true;
    }

    // ---- film: a run of frames, each with the projectiles in space at that frame.
    // `act film` [frames=12] [every_ms=100] [scale=2] [name=...] [wait=projectile|beam|none] [wait_ms=15000]
    // [crop_x, crop_y, crop_w, crop_h]; `act film purge=true [all=true]` deletes the films (all: the
    // screenshots too). Answers at once; the frames are written while the game runs, into the folder
    // pvp_film: film_<port>_<name>_<nn>.png and film_<port>_<name>.json
    // (one entry per frame: local time, the host time shown, projectiles). With
    // wait=projectile the first frame is the first one that has a projectile in
    // space (wait=beam: a beam), so a volley fired after the call is caught in flight.
    struct Film
    {
        bool on = false;
        std::string name, wait, json;
        int frames = 0, done = 0, everyMs = 100, scale = 2, cx = 0, cy = 0, cw = 0, ch = 0;
        uint64_t nextAt = 0, giveUpAt = 0, startedAt = 0;
        bool started = false;
        std::string problem;
    };
    Film g_film;
    const char *FILM_DIR = "pvp_film";
    std::string FilmPath(const std::string &rest) { return std::string(FILM_DIR) + "/film_" + std::to_string(g_server.Port()) + "_" + rest; }

    // Test files this interface (and the PvP / Solo window's test hook) left in the
    // game folder: every film, the dialog pictures, and with `all` the screenshots.
    int PurgeTestFiles(bool all)
    {
        int n = 0;
#ifdef _WIN32
        auto purge = [&n](const std::string &dir, const std::string &pattern)
        {
            WIN32_FIND_DATAA fd;
            HANDLE h = FindFirstFileA((dir + pattern).c_str(), &fd);
            if (h == INVALID_HANDLE_VALUE) return;
            do
            {
                if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
                if (DeleteFileA((dir + fd.cFileName).c_str())) ++n;
            } while (FindNextFileA(h, &fd));
            FindClose(h);
        };
        purge(std::string(FILM_DIR) + "\\", "film_*.png");
        purge(std::string(FILM_DIR) + "\\", "film_*.json");
        purge("", "pvp_film_*.png");   // (builds 3f4202e - 3d288cb wrote films into the game folder itself)
        purge("", "pvp_film_*.json");
        purge("", "pvp_mode_dialog_*.bmp");
        if (all) purge("", "pvp_capture_*.png");
#else
        (void)all;
#endif
        return n;
    }

    void FilmFinish()
    {
        if (!g_film.on) return;
        g_film.on = false;
        std::string path = FilmPath(g_film.name + ".json");
        std::string text = "{\"name\":\"" + g_film.name + "\",\"frames_wanted\":" + std::to_string(g_film.frames) + ",\"frames\":[" + g_film.json + "]" +
                           (g_film.problem.empty() ? std::string() : ",\"problem\":\"" + g_film.problem + "\"") + "}\n";
        if (FILE *f = std::fopen(path.c_str(), "wb")) { std::fwrite(text.data(), 1, text.size(), f); std::fclose(f); }
    }

    // At the end of a frame's drawing.
    void FilmFrame()
    {
        if (!g_film.on) return;
        uint64_t now = pvp::NowMs();
        if (!g_film.started)
        {
            bool go = g_film.wait.empty() || g_film.wait == "none";
            if (!go)
                if (WorldManager *world = Gui() ? World() : nullptr)
                    for (Projectile *p : world->space.projectiles)
                        if (p && p->GetType() != 0 && (g_film.wait != "beam" || p->GetType() == 5)) { go = true; break; }
            if (!go)
            {
                if (now > g_film.giveUpAt) { g_film.problem = "nothing to film appeared in time"; FilmFinish(); }
                return;
            }
            g_film.started = true;
            g_film.startedAt = now;
            g_film.nextAt = now;
        }
        if (now < g_film.nextAt) return;
        char nn[8];
        std::snprintf(nn, sizeof(nn), "%02d", g_film.done);
        std::string path = FilmPath(g_film.name + "_" + nn + ".png");
        int ow = 0, oh = 0;
        std::string err;
        bool ok = CaptureTo(path, g_film.scale, false, g_film.cx, g_film.cy, g_film.cw, g_film.ch, ow, oh, err);
        JOut j;
        j.Obj();
        j.K("frame").I(g_film.done).K("t_ms").I((long long)(now - g_film.startedAt)).K("at_ms").I((long long)now).K("file").S(ok ? path : std::string()).K("width").I(ow).K("height").I(oh);
        if (!ok) j.K("error").S(err);
        PvpTestInfo t;
        PvpTestGetInfo(t);
        j.K("fight").B(t.fighting).K("behind_ms").I(t.behindMs);
        j.K("projectiles");
        WriteProjectiles(j);
        // The ships' shields and the space drones around them (a drone's shot starts where the drone is).
        j.K("ships").Arr();
        if (Gui())
            for (int host = 0; host < 2; ++host)
            {
                ShipManager *ship = G_->GetShipManager(Num(host));
                if (!ship) continue;
                j.Obj();
                j.K("ship").I(host).K("hull").I(ship->ship.hullIntegrity.first);
                if (Shields *sh = ship->shieldSystem)
                    j.K("shield_layers").I(sh->shields.power.first).K("bubble_x").I(sh->baseShield.center.x).K("bubble_y").I(sh->baseShield.center.y).K("bubble_a").F(sh->baseShield.a).K("bubble_b").F(sh->baseShield.b);
                j.K("drones").Arr();
                if (ship->droneSystem)
                    for (Drone *d : ship->droneSystem->drones)
                    {
                        if (!d || !d->deployed || !(d->type == 0 || d->type == 1 || d->type == 4 || d->type == 5 || d->type == 6 || d->type == 7)) continue;
                        SpaceDrone *sd = static_cast<SpaceDrone*>(d);
                        j.Obj();
                        j.K("name").S(d->blueprint ? d->blueprint->name : std::string()).K("space").I(Num(sd->currentSpace)).K("x").F(sd->currentLocation.x).K("y").F(sd->currentLocation.y);
                        j.EndObj();
                    }
                j.EndArr();
                j.EndObj();
            }
        j.EndArr();
        j.EndObj();
        if (!g_film.json.empty()) g_film.json += ",\n";
        g_film.json += j.Text();
        ++g_film.done;
        g_film.nextAt += (uint64_t)g_film.everyMs;
        if (g_film.nextAt < now) g_film.nextAt = now;
        if (g_film.done >= g_film.frames) FilmFinish();
    }

    void ActFilm(const JVal &req, JOut &j, std::string &err)
    {
        if (req.BoolOr("stop", false)) { FilmFinish(); j.K("stopped").B(true); return; }
        if (req.BoolOr("purge", false))
        {
            // Films are big (a frame is 0.7 MB at scale 2): take them away when they have been looked at.
            if (g_film.on) FilmFinish();
            j.K("purged_files").I(PurgeTestFiles(req.BoolOr("all", false)));
            return;
        }
#ifdef _WIN32
        _mkdir(FILM_DIR);
#endif
        if (g_film.on) { err = "a film is still being taken (" + std::to_string(g_film.done) + " of " + std::to_string(g_film.frames) + " frames); stop=true ends it"; return; }
        std::string name = req.StrOr("name", "film");
        for (char &c : name) if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) c = '_';
        if (name.empty() || name.size() > 40) { err = "name: 1 - 40 letters, digits, _ or -"; return; }
        g_film = Film();
        g_film.on = true;
        g_film.name = name;
        g_film.frames = std::max(1, std::min(60, req.IntOr("frames", 12)));
        g_film.everyMs = std::max(0, std::min(5000, req.IntOr("every_ms", 100)));
        g_film.scale = std::max(1, std::min(8, req.IntOr("scale", 2)));
        g_film.cx = req.IntOr("crop_x", 0); g_film.cy = req.IntOr("crop_y", 0); g_film.cw = req.IntOr("crop_w", 0); g_film.ch = req.IntOr("crop_h", 0);
        g_film.wait = req.StrOr("wait", "none");
        g_film.giveUpAt = pvp::NowMs() + (uint64_t)std::max(100, std::min(120000, req.IntOr("wait_ms", 15000)));
        j.K("film").S(name).K("frames").I(g_film.frames).K("every_ms").I(g_film.everyMs).K("scale").I(g_film.scale).K("wait").S(g_film.wait)
         .K("files").S(AbsPath(FilmPath(name + "_NN.png")))
         .K("index").S(AbsPath(FilmPath(name + ".json")));
    }

    // ------------------------------------------------------------ changing screens

    // Which hangar entry a blueprint name is: Hyperspace's custom ships are
    // 100 + their place in its list, FTL's own are 0-9; the variant is the
    // _2 / _3 at the end of the name.
    bool ResolveShip(const std::string &name, int &id, int &variant)
    {
        CustomShipSelect *sel = CustomShipSelect::GetInstance();
        if (sel)
        {
            std::pair<int, int> r = sel->GetShipIdAndVariantFromName(name);
            if (r.first >= 0) { id = r.first + 100; variant = r.second; return true; }
        }
        if (ScoreKeeper *sk = G_->GetScoreKeeper())
        {
            std::pair<int, int> r = sk->GetShipId(name);
            if (r.first >= 0) { id = r.first; variant = r.second; return true; }
        }
        return false;
    }

    // One step per frame towards what a navigation request wants. Returns
    // true when it is finished (j or err filled in).
    bool StepNavigate(Pending &p, JOut &j, std::string &err)
    {
        CApp *app = App();
        WorldManager *world = World();
        if (!app || !world) return false;
        uint64_t now = pvp::NowMs();
        bool wantGame = p.kind == "new_game", wantHangar = p.kind == "hangar", wantMenu = p.kind == "main_menu";
        ShipBuilder &hangar = app->menu.shipBuilder;
        bool inGame = !app->menu.bOpen && world->bStartedGame;
        if (now - p.stepAt < 150) return false; // let each step's frames pass

        if (wantMenu)
        {
            if (app->menu.bOpen && !hangar.bOpen) { j.K("screen").S("menu"); return true; }
            if (p.step == 0 && inGame && app->gui)
            {
                // The Esc menu's "main menu" (or the game-over window's).
                if (app->gui->gameover) app->gui->gameOverScreen.command = 5; else app->gui->menuBox.command = 5;
                p.step = 1; p.stepAt = now;
            }
            else if (p.step == 0 && hangar.bOpen) { hangar.Close(); p.step = 1; p.stepAt = now; }
            return false;
        }

        // 1. Out of a run: the Esc menu's "hangar".
        if (p.step == 0)
        {
            if (inGame && app->gui)
            {
                if (app->gui->gameover) app->gui->gameOverScreen.command = 6; else app->gui->menuBox.command = 6;
                p.step = 1; p.stepAt = now;
                return false;
            }
            p.step = 1;
        }
        // 2. Main menu -> hangar (the menu's "new game").
        if (p.step == 1)
        {
            if (!app->menu.bOpen) return false;        // still leaving the run
            if (!hangar.bOpen) { app->menu.OpenShipBuilder(); p.stepAt = now; return false; }
            p.step = 2; p.stepAt = now;
            return false;
        }
        // 3. Pick the ship.
        if (p.step == 2)
        {
            if (!hangar.bOpen || !hangar.currentShip) return false;
            std::string ship = p.req.StrOr("ship", "");
            const JVal *layout = p.req.Get("layout");
            if (!ship.empty() && layout)
            {
                // layout: A / B / C or 0 / 1 / 2, added to a name that doesn't carry one
                int v = layout->t == JVal::Str && !layout->s.empty() ? (layout->s[0] == 'B' || layout->s[0] == 'b' ? 1 : (layout->s[0] == 'C' || layout->s[0] == 'c' ? 2 : std::atoi(layout->s.c_str()))) : p.req.IntOr("layout", 0);
                bool has = ship.size() > 2 && (ship.compare(ship.size() - 2, 2, "_2") == 0 || ship.compare(ship.size() - 2, 2, "_3") == 0);
                if (!has && v == 1) ship += "_2";
                if (!has && v == 2) ship += "_3";
            }
            if (!ship.empty() && hangar.currentShip->myBlueprint.blueprintName != ship)
            {
                int id = -1, variant = 0;
                if (!ResolveShip(ship, id, variant)) { err = "the hangar has no ship with the blueprint name '" + ship + "' (now selected: " + hangar.currentShip->myBlueprint.blueprintName + ")"; return true; }
                hangar.SwitchShip(id, variant);
                if (!hangar.currentShip || hangar.currentShip->myBlueprint.blueprintName != ship)
                {
                    err = "asked the hangar for '" + ship + "' and it shows '" + (hangar.currentShip ? hangar.currentShip->myBlueprint.blueprintName : std::string("nothing")) + "'";
                    return true;
                }
            }
            if (wantHangar) { j.K("screen").S("hangar").K("ship").S(hangar.currentShip->myBlueprint.blueprintName); return true; }
            p.step = 3; p.stepAt = now;
            return false;
        }
        // 4. START.
        if (p.step == 3)
        {
            if (!hangar.bOpen) return false;
            hangar.Finish();
            p.step = 4; p.stepAt = now;
            return false;
        }
        // 5. In the run.
        if (wantGame && Gui() && G_->GetShipManager(0))
        {
            j.K("screen").S("game").K("ship").S(G_->GetShipManager(0)->myBlueprint.blueprintName);
            return true;
        }
        return false;
    }

    // ------------------------------------------------------------ requests

    void Begin(JOut &j, const JVal &req, bool ok)
    {
        j.Obj();
        if (const JVal *id = req.Get("id"))
        {
            if (id->t == JVal::Num) j.K("id").I((long long)id->n);
            else if (id->t == JVal::Str) j.K("id").S(id->s);
        }
        j.K("ok").B(ok);
    }

    void SendError(int client, const JVal &req, const std::string &why)
    {
        JOut j;
        Begin(j, req, false);
        j.K("error").S(why);
        j.EndObj();
        g_server.Reply(client, j.Text());
    }

    void AddPending(int client, const JVal &req, const std::string &kind, int timeoutMs)
    {
        Pending p;
        p.client = client;
        p.req = req;
        p.kind = kind;
        p.since = pvp::NowMs();
        p.deadline = p.since + (uint64_t)std::max(100, std::min(120000, req.IntOr("timeout_ms", timeoutMs)));
        g_pending.push_back(p);
    }

    void HandleAct(const JVal &req, JOut &j, std::string &err)
    {
        std::string what = req.StrOr("action", "");
        if (what == "power") ActPower(req, j, err);
        else if (what == "weapon") ActWeapon(req, j, err);
        else if (what == "fire") ActFire(req, j, err);
        else if (what == "aim_clear") ActAimClear(req, j, err);
        else if (what == "autofire") ActAutofire(req, j, err);
        else if (what == "drone") ActDrone(req, j, err);
        else if (what == "door") ActDoor(req, j, err);
        else if (what == "cloak") ActCloak(req, j, err);
        else if (what == "battery") ActBattery(req, j, err);
        else if (what == "crew_move") ActCrewMove(req, j, err);
        else if (what == "hack") ActHack(req, j, err);
        else if (what == "mind") ActMind(req, j, err);
        else if (what == "teleport") ActTeleport(req, j, err);
        else if (what == "temporal") ActTemporal(req, j, err);
        else if (what == "ability") ActAbility(req, j, err);
        else if (what == "luabox") ActLuaBox(req, j, err);
        else if (what == "lobby") PvpLobbyTestAct(req, j, err);
        else if (what == "org") PvpOrgTestAct(req, j, err);
        else if (what == "film") ActFilm(req, j, err);
        else if (what == "test_ai_ship")
        {
            // The enemy of this copy's next AI fights ("" = FTL's ship generator again): to check ship by ship
            // that the measured window holds it (arena: fit ... in pvp_netlog.txt; window_fit_* in state).
            PvpArenaTestAiShip(req.StrOr("name", ""));
            j.K("test_ai_ship").S(req.StrOr("name", ""));
        }
        else if (what == "mirror")
        {
            // The mirror_opponent setting, changed in the middle of a fight: the
            // host's counts and reaches the guest with the next Frame.
            if (!Net().IsHost()) err = "mirror: the host's setting counts (ask the host's copy)";
            else { PvpArenaSetMirror(req.BoolOr("on", true), "host: test interface"); j.K("mirror_opponent").B(PvpArenaMirror()); }
        }
        else if (what == "mouse") DoMouse(req, j, err);
        else if (what == "key") DoKey(req, j, err);
        else err = "unknown action '" + what + "' (power, weapon, fire, aim_clear, autofire, drone, door, cloak, battery, crew_move, hack, mind, teleport, temporal, ability, luabox, lobby, org, film, mirror, mouse, key)";
        if (err.empty()) j.K("action").S(what).K("at_ms").I((long long)pvp::NowMs()).K("role").S(Net().IsHost() ? "HOST" : "GUEST");
    }

    void Handle(int client, const std::string &line)
    {
        JVal req;
        std::string perr;
        if (!JVal::Parse(line, req, &perr) || req.t != JVal::Obj)
        {
            // Not this protocol (a browser, a port scanner): say so once and hang up.
            g_server.Reply(client, "{\"ok\":false,\"error\":\"not a JSON object\"}");
            g_server.Drop(client);
            return;
        }
        ++g_requests;
        std::string cmd = req.StrOr("cmd", "");
        if (!g_server.Authed(client))
        {
            if (cmd != "hello" || req.StrOr("token", "") != g_token || g_token.empty())
            {
                SendError(client, req, "say hello first: {\"cmd\":\"hello\",\"token\":<the token in " + g_file + ">}");
                g_server.Drop(client);
                return;
            }
            g_server.SetAuthed(client);
        }

        JOut j;
        std::string err;
        Begin(j, req, true);
        if (cmd == "hello" || cmd == "info") WriteInfo(j);
        else if (cmd == "state") WriteState(j);
        else if (cmd == "org") PvpOrgTestState(j.K("org"));                 // (only the organised game's part of the state: small)
        else if (cmd == "ship_values") PvpOrgTestShipValues(req, j, err);   // what every ship is worth (PvpShipValue.h)
        else if (cmd == "act" && req.StrOr("action", "") == "lobby" && (req.StrOr("op", "") == "start" || req.StrOr("op", "") == "hangar" || req.StrOr("op", "") == "main_menu"))
        {
            // act lobby op=start [ship]: hangar -> ship -> START with the shop (what a player gets);
            // op=hangar [ship]: only as far as the hangar; op=main_menu.
            std::string op = req.StrOr("op", "");
            if (op == "start") PvpLobbyTestSkipShop(false);
            AddPending(client, req, op == "start" ? "new_game" : op, 30000);
            return;
        }
        else if (cmd == "act") HandleAct(req, j, err);
        else if (cmd == "console")
        {
            CommandGui *gui = Gui();
            std::string command = req.StrOr("command", "");
            if (!gui) err = "not in a run (the console belongs to the game screen)";
            else if (command.empty()) err = "no command";
            else { gui->RunCommand(command); j.K("command").S(command); }
        }
        else if (cmd == "lua") DoLua(req, j, err);
        else if (cmd == "log") DoLog(req, j, err);
        else if (cmd == "capture") { AddPending(client, req, "capture", 3000); return; }
        else if (cmd == "new_game" || cmd == "hangar" || cmd == "main_menu")
        {
            // new_game is the tests' way into a fight: no shop unless it says shop=true
            // (the lobby's own way in is `act lobby op=start`).
            if (cmd == "new_game") PvpLobbyTestSkipShop(!req.BoolOr("shop", false));
            AddPending(client, req, cmd, 30000);
            return;
        }
        else if (cmd == "quit")
        {
            if (CApp *app = App()) app->OnRequestExit();
            j.K("quitting").B(true);
        }
        else err = "unknown cmd '" + cmd + "' (hello, info, state, org, ship_values, act, console, lua, log, capture, new_game, hangar, main_menu, quit)";

        if (!err.empty()) { SendError(client, req, err); return; }
        j.EndObj();
        g_server.Reply(client, j.Text());
    }

    void RunPending(bool rendering)
    {
        uint64_t now = pvp::NowMs();
        for (size_t i = 0; i < g_pending.size();)
        {
            Pending &p = g_pending[i];
            bool isCapture = p.kind == "capture";
            bool done = false;
            JOut j;
            std::string err;
            Begin(j, p.req, true);
            if (isCapture == rendering)
            {
                ++p.frames;
                if (isCapture) { Capture(p.req, j, err); done = true; }
                else done = StepNavigate(p, j, err);
            }
            if (!done && now > p.deadline)
            {
                err = "timed out after " + std::to_string((int)(now - p.since)) + " ms (" + p.kind + ", step " + std::to_string(p.step) + ", screen " + Screen() + ")";
                done = true;
            }
            if (!done) { ++i; continue; }
            if (!err.empty()) SendError(p.client, p.req, err);
            else
            {
                j.K("took_ms").I((long long)(now - p.since));
                j.EndObj();
                g_server.Reply(p.client, j.Text());
            }
            g_pending.erase(g_pending.begin() + (long)i);
        }
    }
}

// ============================================================ entry points (PvpHooks.cpp)

int PvpTestApiPort() { return g_on ? (int)g_server.Port() : 0; }

void PvpTestApiStart(const pvp::Config &cfg)
{
    // Both lines, or nothing happens.
    if (!cfg.testApi || cfg.testApiPort == 0) return;
    std::string problem;
    // Two copies on one PC read the same pvp_config.txt: the second finds the
    // first's port taken and uses the next.
    if (!g_server.Start(cfg.testApiPort, 8, &problem))
    {
        hs_log_file("PvP TEST INTERFACE could not start: %s\n", problem.c_str());
        Net().Note("TEST INTERFACE could not start: " + problem);
        return;
    }
    g_on = true;
    g_logFile = cfg.logFile;
    std::random_device rd;
    char tok[40];
    std::snprintf(tok, sizeof(tok), "%08x%08x%08x", (unsigned)rd(), (unsigned)rd(), (unsigned)(pvp::NowMs() ^ (uint64_t)Pid() * 2654435761u));
    g_token = tok;
    g_file = "pvp_test_api_" + std::to_string(g_server.Port()) + ".json";
    JOut j;
    j.Obj();
    j.K("port").I(g_server.Port()).K("pid").I(Pid()).K("token").S(g_token).K("tag").S(Net().InstanceTag()).K("api").I(API_VERSION).K("build").S(BUILD_IDENTIFIER_HASH);
    j.EndObj();
    if (FILE *f = std::fopen(g_file.c_str(), "wb"))
    {
        std::fwrite(j.Text().data(), 1, j.Text().size(), f);
        std::fputc('\n', f);
        std::fclose(f);
    }
    std::string msg = "TEST INTERFACE IS ON - 127.0.0.1:" + std::to_string(g_server.Port()) + " - a local program can drive this copy of the game (pvp_config.txt: test_api=1). Not for normal play: remove that line.";
    hs_log_file("PvP %s\n", msg.c_str());
    Net().Note("=== " + msg);
}

void PvpTestApiTick()
{
    if (!g_on) return;
    std::vector<pvp::TestServer::Request> requests;
    g_server.Poll(requests);
    for (const pvp::TestServer::Request &r : requests)
        if (!g_server.Dropped(r.client)) Handle(r.client, r.line); // (after a line that got its sender dropped, the rest of what it sent is not read)
    RunPending(false);
    g_server.Flush();
}

void PvpTestApiStop()
{
    if (!g_on) return;
    g_on = false;
    g_server.Stop();
    if (!g_file.empty()) std::remove(g_file.c_str());
}

std::string PvpTestApiStatus()
{
    if (!g_on) return std::string();
    return "TEST API ON :" + std::to_string(g_server.Port());
}

// Screenshots are read when a frame's drawing is complete: the mouse cursor
// is the last thing FTL draws into its frame (CApp::OnRender, FTLGame.exe
// 0x4031e3), still into the game's own 1280 x 720 surface when it uses one.
// Lowest priority = outermost hook: after PvpHooks.cpp's status line and
// every other hook have drawn.
// For the frames a screenshot waits for, FTL is told to draw the way it does
// for a scaled window: into its own 1280 x 720 frame buffer, which is then
// copied to the window (CApp::OnRender, FTLGame.exe 0x4030ad: the
// useFrameBuffer branch; CApp::UpdateWindowSettings 0x402f10 decides it each
// frame). The picture is read from that buffer, so it is 1280 x 720 whatever
// size the window has. Nothing of the window changes.
HOOK_METHOD_PRIORITY(CApp, UpdateWindowSettings, -10000, () -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CApp::UpdateWindowSettings -> Begin (PvpTestApi.cpp)\n")
    super();
    if (!g_on || useFrameBuffer) return;
    bool wanted = false;
    for (const Pending &p : g_pending) if (p.kind == "capture") wanted = true;
    if (g_film.on) wanted = true;
    // (fboSupport is false on the test PC although frame buffers work there:
    // the first try, which went by it, changed nothing - 2026-12-02.)
    if (!wanted || !CSurface::IsFrameBufferSupported()) return;
    if (!framebuffer) framebuffer = CSurface::GL_CreateFrameBuffer(1280, 720);
    if (!framebuffer) return;
    useFrameBuffer = true;
    modifier_x = 0;
    modifier_y = 0;
}

HOOK_METHOD_PRIORITY(MouseControl, OnRender, -10000, () -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> MouseControl::OnRender -> Begin (PvpTestApi.cpp)\n")
    super();
    if (g_on && g_film.on) FilmFrame();
    if (g_on && !g_pending.empty())
    {
        RunPending(true);
        g_server.Flush();
    }
}
