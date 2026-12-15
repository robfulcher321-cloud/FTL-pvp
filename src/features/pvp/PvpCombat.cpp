// FTL PvP - live combat as a frame stream (0.7+).
//
// The host (the copy that accepted the connection) runs the one real fight:
// its own ship is ship 0, the guest's ship is ship 1, and FTL resolves
// everything for both. The guest's game decides nothing. It is a player of
// the host's fight, shown a little late (a jitter buffer, 40-400 ms):
//
//   host -> guest   Frame      after every host game frame: the events that
//                              happened in it (a weapon started a volley, a
//                              shot hit a shield, a shot hit / missed its
//                              room), both ships' full state, every crew
//                              member's position and animation, every
//                              projectile's position
//   guest -> host   Intent     wanted power, weapon power/autofire, doors,
//                              cloak/battery presses (+ the crew roster once)
//                   WeaponCmd  weapon N aimed at these points / aim cleared
//                   CrewOrder  crew member N ordered to room R
//   both ways       Loadout    at fight start
//
// On the guest, FTL's own simulation still runs every frame, but only as an
// animation engine:
//   * everything that could change the fight locally is switched off (crew
//     brain, crew walking, repairs, crew health changes, weapons firing on
//     their own, projectiles hitting things on their own);
//   * after FTL's update and before drawing, the state of the newest host
//     frame that is due is written over the game (positions interpolated to
//     the exact display time), so what is drawn is always the host's state;
//   * one-off visuals are replayed through FTL's own code at the host's
//     moment: a volley is fired from the guest's copy of the weapon and its
//     projectiles are tied to the host's by id and follow the host's
//     positions; an impact is replayed by running that projectile's own
//     collision code with the host's outcome forced.
//
// Ship numbering: host ship 0 = guest ship 1 and vice versa (Mirror()).
// Both games have the same layout for the same ship, so ship-local
// coordinates mean the same spot in both.

#include "Global.h"
#include "Projectile_Extend.h"
#include "CustomDamage.h"
#include "CrewMember_Extend.h"
#include "System_Extend.h"
#include "CustomAugments.h"
#include "CustomLockdowns.h"
#include "Room_Extend.h"
#include "CustomWeapons.h"
#include "CustomEvents.h"
#include "features/pvp/PvpGame.h"
#include "features/pvp/PvpSpectate.h"
#include "features/pvp/PvpLobby.h"
#include "features/pvp/PvpPower.h"
#include "features/pvp/PvpTestApi.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <set>

using pvp::MsgType;

extern bool g_pvpInGameLoop; // set around FTL's own update (PvpHooks.cpp)
extern bool g_pvpInputPhase; // set from the end of our tick until just before FTL's next update: only the player's input (and drawing) runs then

namespace
{
    const uint64_t FRAME_MIN_MS = 10;    // host: never more than 100 frames a second
    const uint64_t INTENT_EVERY_MS = 100;
    // Guest: how far behind the host's clock the fight is shown. Since 0.9.3
    // this is measured (a jitter buffer, see GuestSeeHostTime): just enough to
    // cover how unevenly the host's frames arrive, between these two limits.
    const int GUEST_DELAY_MIN_MS = 40, GUEST_DELAY_MAX_MS = 400, GUEST_DELAY_START_MS = 100;
    const int GUEST_DELAY_MARGIN_MS = 22; // one frame + a little, on top of the measured spread

    pvp::Session &Net() { return PvpGetSession(); }
    bool IsHostFight();
    bool IsGuestFight();
    // An AI (or ghost) fight on this copy that somebody watches (PvpSpectate.cpp): it is recorded and sent the way
    // a player fight's host records and sends its fight - the recording only: nothing in how the fight is played
    // changes (the host's player-fight rules - its own orders held, the guest's crew kept from FTL's AI - stay off).
    bool g_aiRec = false;
    bool AiRec();
    bool HostSide(); // this copy runs the fight and records it (a player fight's host, or a watched AI fight)
    bool InFight();  // a fight the combat code looks at (a player fight, or a watched AI fight)
    bool IsHost() { return PvpGetSession().IsHost(); }
    // The guest sees the host's ship 0 as its ship 1 and the other way round. A spectator watching the fight's
    // HOST (PvpSpectate.cpp) keeps the host's numbering: the watched player's ship is on the left either way.
    bool g_specHostSide = false;
    bool g_specLoadouts = false; // a spectator: the host's Loadouts are of our right-hand ship (watching its guest, or an AI fight's AI ship)
    int Mirror(int shipId) { return g_specHostSide ? shipId : shipId == 0 ? 1 : (shipId == 1 ? 0 : shipId); }

    // ------------------------------------------------------------ helpers

    struct ShotPoint
    {
        int room;
        float dx, dy;
    };

    ShotPoint EncodePoint(ShipManager *ship, const Pointf &p)
    {
        ShotPoint out;
        int room = ship->GetSelectedRoom((int)p.x, (int)p.y, true);
        if (room < 0) room = 0; // aimed between rooms: anchor to room 0, keep the offset
        Pointf c = ship->GetRoomCenter(room);
        out.room = room;
        out.dx = p.x - c.x;
        out.dy = p.y - c.y;
        return out;
    }

    Pointf DecodePoint(ShipManager *ship, const ShotPoint &sp)
    {
        int rooms = (int)ship->ship.vRoomList.size();
        int room = (sp.room >= 0 && sp.room < rooms) ? sp.room : 0;
        Pointf c = ship->GetRoomCenter(room);
        return Pointf(c.x + sp.dx, c.y + sp.dy);
    }

    void WritePoints(pvp::Writer &w, ShipManager *ship, const std::vector<Pointf> &pts)
    {
        w.U8((uint8_t)std::min<size_t>(pts.size(), 16));
        for (size_t i = 0; i < pts.size() && i < 16; ++i)
        {
            ShotPoint sp = EncodePoint(ship, pts[i]);
            w.I32(sp.room).I32((int32_t)std::lround(sp.dx * 100.f)).I32((int32_t)std::lround(sp.dy * 100.f));
        }
    }

    std::vector<ShotPoint> ReadPoints(pvp::Reader &r)
    {
        std::vector<ShotPoint> pts;
        int n = r.U8();
        for (int i = 0; i < n; ++i)
        {
            ShotPoint sp;
            sp.room = r.I32();
            sp.dx = r.I32() / 100.f;
            sp.dy = r.I32() / 100.f;
            pts.push_back(sp);
        }
        return pts;
    }

    // What a guest copy of a host projectile may still do when its impact
    // is replayed: the visible, non-random part (hull / system / ion numbers,
    // so the same damage numbers and flashes show). Everything rolled by
    // chance or aimed at crew is dropped - the host's state brings the real
    // fires, breaches and crew health.
    void SafeDamage(Damage &d)
    {
        d.fireChance = 0;
        d.breachChance = 0;
        d.stunChance = 0;
        d.iPersDamage = 0;
        d.bLockdown = false;
        d.crystalShard = false;
        d.iStun = 0;
    }

    uint8_t Clamp8(int v) { return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v)); }

    std::vector<ProjectileFactory*> *Weapons(ShipManager *ship)
    {
        if (!ship || !ship->weaponSystem) return nullptr;
        return &ship->weaponSystem->weapons;
    }

    int WeaponIndex(ShipManager *ship, ProjectileFactory *w)
    {
        std::vector<ProjectileFactory*> *ws = Weapons(ship);
        if (!ws) return -1;
        for (size_t i = 0; i < ws->size(); ++i) if ((*ws)[i] == w) return (int)i;
        return -1;
    }

    // Every projectile factory of a ship has a number: 0.. are the weapon
    // system's slots, ARTILLERY_BASE.. the artillery systems' weapons. Only
    // the first kind is aimed by a player.
    const int ARTILLERY_BASE = 100;
    int FactoryIndex(ShipManager *ship, ProjectileFactory *w)
    {
        int idx = WeaponIndex(ship, w);
        if (idx >= 0 || !ship) return idx;
        for (size_t i = 0; i < ship->artillerySystems.size(); ++i)
            if (ship->artillerySystems[i] && ship->artillerySystems[i]->projectileFactory == w) return ARTILLERY_BASE + (int)i;
        return -1;
    }

    ProjectileFactory *WeaponAt(ShipManager *ship, int idx)
    {
        if (ship && idx >= ARTILLERY_BASE)
        {
            size_t k = (size_t)(idx - ARTILLERY_BASE);
            return k < ship->artillerySystems.size() && ship->artillerySystems[k] ? ship->artillerySystems[k]->projectileFactory : nullptr;
        }
        std::vector<ProjectileFactory*> *ws = Weapons(ship);
        if (!ws || idx < 0 || idx >= (int)ws->size()) return nullptr;
        return (*ws)[idx];
    }

    bool IsOwnCrewAboard(CrewMember *c, int shipId)
    {
        return c && !c->bDead && !c->bOutOfGame && c->iShipId == shipId && c->currentShipId == shipId && !c->IsDrone();
    }

    std::vector<CrewMember*> OwnCrew(ShipManager *ship, int shipId)
    {
        std::vector<CrewMember*> out;
        for (CrewMember *c : ship->vCrewList) if (IsOwnCrewAboard(c, shipId)) out.push_back(c);
        return out;
    }

    // Every door of a ship, in one numbering for the wire, the clicks and the
    // log: the doors between rooms, then the airlocks. FTL keeps the airlocks
    // in a list of their own (Ship::vOuterAirlocks); until 0.10.0 only
    // vDoorList was synced, so an airlock a player opened stayed shut on the
    // other screen and the guest's airlock clicks never reached the host
    // (found 2026-12-02 by the test MCP: `state` listed no airlock at all).
    std::vector<Door*> AllDoors(ShipManager *ship)
    {
        std::vector<Door*> out = ship->ship.vDoorList;
        out.insert(out.end(), ship->ship.vOuterAirlocks.begin(), ship->ship.vOuterAirlocks.end());
        return out;
    }

    // Which way a weapon's shots leave its ship. FTL decides that by ship
    // number alone: ProjectileFactory::Fire (FTLGame.exe 0x40cc3f-0x40cc57)
    // sets currentFiringAngle to 0 (right) for ship 0 and to 270 (up, the
    // constant at 0x82a838) for any other ship, because an enemy ship's layout
    // has its bow up. Every projectile a weapon makes takes its heading from
    // that angle (laser 0x40dac2, missile 0x40da1d, beam 0x40d662, bomb), and
    // the muzzle offset of a missile goes by it too (0x40d4a9 / 0x40e537). It
    // then flies straight until it is 800 px from the ship's origin on either
    // axis (SpaceManager::OnLoop 0x41caca: +-800, any direction) and enters the
    // target's space. In the arena the opponent is a player ship drawn bow to
    // the right, so its shots left through the top of its box (Robert,
    // 2026-12-02). Here the angle is the way the weapon is drawn on its mount,
    // for both ships and on both copies: weapon art points up, and a mount with
    // rotate="true" turns it a quarter clockwise, to the right
    // (WeaponAnimation::OnRender 0x458506: GL_Rotate(90) when bRotation).
    // ShipManager::RenderWeapons (0x49aaf2) hands the mount to the weapon every
    // frame; a weapon that was never drawn fires to the right like a player's.
    std::set<std::pair<int, std::string>> g_angleNoted;
    void ArenaFiringAngle(ProjectileFactory *pf)
    {
        if (!PvpArenaFighting() || !pf || (pf->iShipId != 0 && pf->iShipId != 1)) return;
        bool seen = pf->mount.position.x != 0 || pf->mount.position.y != 0;
        float was = pf->currentFiringAngle;
        pf->currentFiringAngle = (!seen || pf->mount.rotate) ? 0.f : 270.f;
        std::string name = pf->blueprint ? pf->blueprint->name : std::string("?");
        if (g_angleNoted.insert(std::make_pair(pf->iShipId * 2 + (pf->mount.rotate ? 1 : 0) + (seen ? 0 : 4), name)).second)
        {
            char b[220];
            snprintf(b, sizeof(b), "arena: ship %d weapon %s fires along %.0f degrees (mount at %d,%d rotate=%d mirror=%d%s; FTL's own: %.0f)", PvpArenaFighting() && IsGuestFight() ? Mirror(pf->iShipId) : pf->iShipId,
                     name.c_str(), pf->currentFiringAngle, pf->mount.position.x, pf->mount.position.y, pf->mount.rotate ? 1 : 0, pf->mount.mirror ? 1 : 0, seen ? "" : ", not drawn yet", was);
            Net().Note(b);
        }
    }

    int CrewDestRoom(CrewMember *c) { return c->currentSlot.roomId >= 0 ? c->currentSlot.roomId : c->iRoomId; }

    // The square a crew member is standing on / walking to, as a slot number
    // in its room. FTL's currentSlot isn't always where they actually end up
    // (Robert, 2026-12-02: crew stood on different squares on the two
    // screens), so use the real destination point.
    int CrewDestSlot(CrewMember *c)
    {
        int room = CrewDestRoom(c);
        ShipManager *ship = G_->GetShipManager(c->currentShipId);
        if (ship && room >= 0 && room < (int)ship->ship.vRoomList.size() && ship->ship.vRoomList[room])
        {
            Room *r = ship->ship.vRoomList[room];
            int w = r->rect.w / 35, h = r->rect.h / 35;
            // currentSlot.worldLocation is the point FTL walks it to and tests
            // "arrived" against (CrewMember::AtFinalGoal, FTLGame.exe 0x471210:
            // |x - crew+0x90|, |y - crew+0x94|). x_destination, used here until
            // 0.10.0, is not a destination (seen 2026-12-02: 0 for standing crew).
            int tx = (int)std::floor(((float)c->currentSlot.worldLocation.x - r->rect.x) / 35.f);
            int ty = (int)std::floor(((float)c->currentSlot.worldLocation.y - r->rect.y) / 35.f);
            if (w > 0 && tx >= 0 && ty >= 0 && tx < w && ty < h) return ty * w + tx;
        }
        return c->currentSlot.slotId;
    }

    // Fixed point on the wire: 1/16 px, signed 16 bit (ship coordinates stay within +-2000).
    void WFix(pvp::Writer &w, float v)
    {
        long q = std::lround(v * 16.f);
        if (q > 32767) q = 32767;
        if (q < -32768) q = -32768;
        w.U16((uint16_t)(int16_t)q);
    }
    float RFix(pvp::Reader &r) { return (float)(int16_t)r.U16() / 16.f; }
    void WPt(pvp::Writer &w, const Pointf &p) { w.I32((int32_t)std::lround(p.x * 100.f)).I32((int32_t)std::lround(p.y * 100.f)); }
    Pointf RPt(pvp::Reader &r) { float x = r.I32() / 100.f; float y = r.I32() / 100.f; return Pointf(x, y); }

    bool InList(const std::vector<Projectile*> &list, Projectile *p) { return std::find(list.begin(), list.end(), p) != list.end(); }
    const std::vector<Projectile*> *LiveProjectiles()
    {
        WorldManager *world = G_->GetWorld();
        return world ? &world->space.projectiles : nullptr;
    }

    // ---- The fight and the connection under it (0.10).
    // A fight has a number (the host picks it, every Frame carries it). When
    // the connection drops or goes silent, both games pause (FTL's own
    // pause) and wait: reconnect_s seconds for a new connection that names
    // the same fight (pvp::Session::Resumed), then it picks up where it
    // stopped. A player who leaves on purpose (closed the game, went to the
    // menu: a goodbye arrives) has forfeited at once.
    enum { LINK_OK = 0, LINK_WAIT = 1, LINK_OVER = 2 };
    uint32_t g_fightId = 0;
    int g_link = LINK_OK;
    bool g_linkStall = false;        // waiting on a silent line (the connection is still there), not on a new connection
    bool g_linkWon = false;          // over because the opponent left: ours by forfeit
    bool g_awaitResume = false;      // new connection: host waits for the guest's Resume, guest for the host's first frame
    uint64_t g_linkSince = 0;
    uint32_t g_linkConn = 0;         // pvp::Session::ConnectionNo() the fight runs on
    std::string g_linkWhy;
    int g_reconnects = 0;
    void LinkWait(const std::string &why, bool stall);
    void LinkResume(const char *why);
    void LinkOver(const std::string &why, bool won);
    void HostResume(pvp::Reader &r);

    // Guest -> host commands (WeaponCmd, CrewOrder, SysCmd) are numbered. The
    // host says in every Frame which number it has; the guest keeps what
    // isn't confirmed and sends it again after a reconnect; the host skips
    // what it already did. So no order is lost or done twice over a drop.
    uint32_t g_cmdNo = 0;            // guest: last number given out
    uint32_t g_cmdSeen = 0;          // host: last number done
    std::deque<std::pair<uint32_t, std::vector<uint8_t>>> g_unacked;
    void GuestSendCmd(const std::vector<uint8_t> &msg)
    {
        if (msg.empty()) return;
        ++g_cmdNo;
        std::vector<uint8_t> out;
        out.reserve(msg.size() + 4);
        out.push_back(msg[0]);
        for (int i = 0; i < 4; ++i) out.push_back((uint8_t)(g_cmdNo >> (8 * i)));
        out.insert(out.end(), msg.begin() + 1, msg.end());
        g_unacked.emplace_back(g_cmdNo, out);
        if (g_unacked.size() > 4000) g_unacked.pop_front();
        Net().SendGame(out); // (nothing goes out while the line is down: it is sent again on resume)
    }

    // ---- The arena's environment (0.10). One per fight, the host's choice
    // (pvp_config.txt hazard=), carried in every Frame: FTL's own hazard
    // (asteroids, sun, pulsar, nebula, ion storm), the hazard flash timer, and
    // the game variables scripts read to tell where the ship is
    // (loc_environment_*, loc_hazard_*: Multiverse's atmosphere, blue giant,
    // gravastar, light nebula). The default is open space: no hazard, all of
    // those variables 0 - including the atmosphere the hangar beacon has.
    enum { HZ_NONE = 0, HZ_ASTEROIDS = 1, HZ_SUN = 2, HZ_NEBULA = 3, HZ_STORM = 4, HZ_PULSAR = 5 }; // = WorldManager::ModifyEnvironment's numbers (FTLGame.exe 0x5ee240)
    struct EnvState
    {
        uint8_t hazard = HZ_NONE;
        bool flashRunning = false;
        float flashT = 0.f, flashGoal = 0.f;
        std::vector<std::pair<std::string, int>> vars;
        PvpScenery scenery;          // backdrop and planet (protocol 22): the host's pick, shown by both
        bool mirror = true;          // the opponent's ship is drawn mirrored, facing ours (protocol 25): the host's mirror_opponent=
    };
    int g_envApplied = -1;           // hazard our copy of the beacon has been given (-1 = not yet)
    bool IsEnvVar(const std::string &name) { return name.compare(0, 16, "loc_environment_") == 0 || name.compare(0, 11, "loc_hazard_") == 0; }
    int HazardFromName(const std::string &n)
    {
        return n == "asteroids" ? HZ_ASTEROIDS : n == "sun" ? HZ_SUN : n == "pulsar" ? HZ_PULSAR : n == "nebula" ? HZ_NEBULA : n == "storm" ? HZ_STORM : HZ_NONE;
    }
    const char *HazardName(int h)
    {
        static const char *names[] = { "none (open space)", "asteroid field", "sun", "nebula", "ion storm", "pulsar" };
        return h >= 0 && h <= 5 ? names[h] : "?";
    }
    void ApplyHazard(int hazard, const char *who)
    {
        WorldManager *world = G_->GetWorld();
        if (!world) return;
        world->space.ClearEnvironment();
        world->space.asteroidGenerator.bRunning = false;
        if (PowerManager *pm0 = PowerManager::GetPowerManager(0)) pm0->ClearStatus(); // (an ion storm's halved reactor, if one was set)
        if (PowerManager *pm1 = PowerManager::GetPowerManager(1)) pm1->ClearStatus();
        if (hazard != HZ_NONE) world->ModifyEnvironment(hazard, 0);
        // An ion storm's halved reactor is not part of the storm itself: FTL's
        // storm events add it as a status effect (ShipManager::SetSystemDividePower
        // with system 17 = the reactor, FTLGame.exe 0x493ef0). Here for both ships.
        if (hazard == HZ_STORM)
            for (int i = 0; i < 2; ++i)
                if (ShipManager *sm = G_->GetShipManager(i)) sm->SetSystemDividePower(17, 2);
        g_envApplied = hazard;
        Net().Note(std::string("env: ") + who + " arena environment = " + HazardName(hazard));
    }
    EnvState HostEnv()
    {
        EnvState e;
        e.hazard = (uint8_t)std::max(0, g_envApplied);
        if (WorldManager *world = G_->GetWorld())
        {
            e.flashRunning = world->space.flashTimer.running;
            e.flashT = world->space.flashTimer.currTime;
            e.flashGoal = world->space.flashTimer.currGoal;
        }
        for (const auto &kv : playerVariables)
            if (kv.second != 0 && IsEnvVar(kv.first) && e.vars.size() < 32) e.vars.push_back(kv);
        std::sort(e.vars.begin(), e.vars.end());
        e.scenery = PvpArenaScenery();
        e.mirror = PvpArenaMirror();
        return e;
    }
    void ZeroEnvVars()
    {
        for (auto &kv : playerVariables) if (kv.second != 0 && IsEnvVar(kv.first)) kv.second = 0;
    }

    // ------------------------------------------------------------ crew on the wire

    enum : uint8_t { CF2_MIND = 1, CF2_DRONE = 2, CF2_EXACT = 4 }; // CF2_EXACT: CrewAnimation::bExactShooting
    enum : uint8_t
    {
        CF_MOVING = 1, CF_FIGHTING = 2, CF_REPAIRING = 4, CF_DYING = 8, CF_ONFIRE = 16,
        CF_TYPING = 32, CF_ANIM = 64, // CF_ANIM: the animation fields below are valid
    };

    struct RemoteCrew
    {
        uint16_t id = 0; // the owner's number for this crew member
        int owner = 0;   // whose crew (host numbering); the ship they are aboard is the one whose state lists them
        uint8_t flags2 = 0;
        float stun = 0.f;
        struct Power { float cd = 0.f, cdMax = 0.f, dur = 0.f, durMax = 0.f; int charges = 0; };
        std::vector<Power> powers;
        std::vector<uint32_t> boostAnims; // stat boosts whose animation is drawn over this crew member (Hyperspace's number of the boost definition)
        std::string species;
        int room = 0;
        int destRoom = -1;  // the room it is walking to (= room when it stands; protocol 24)
        int slot = 0;       // its square in destRoom
        float x = 0.f, y = 0.f;
        float aimX = 0.f, aimY = 0.f; // what its animation shoots at (protocol 24)
        float health = 0.f, maxHealth = 0.f;
        // Looks: name, gender, colour picks (from the hangar's Customize).
        std::string name;
        bool male = true;
        std::vector<int> colors;
        // What the host's copy is doing (host -> guest only).
        uint8_t flags = 0;
        int direction = 0, subDirection = 0, moveDirection = 0;
        // Skill points, roster only (guest -> host).
        std::vector<int> skills;
    };

    void WriteCrewLooks(pvp::Writer &w, CrewMember *c)
    {
        w.Str(c->GetName()).U8(c->crewAnim && c->crewAnim->bMale ? 1 : 0);
        const std::vector<int> &ch = c->blueprint.colorChoices;
        w.U8(Clamp8((int)ch.size()));
        for (size_t i = 0; i < ch.size() && i < 255; ++i) w.U8(ch[i] < 0 ? 255 : Clamp8(ch[i]));
    }

    void ReadCrewLooks(pvp::Reader &r, RemoteCrew &rc)
    {
        rc.name = r.Str();
        rc.male = r.U8() != 0;
        rc.colors.resize(r.U8());
        for (int &v : rc.colors) { v = r.U8(); if (v == 255) v = -1; }
    }

    // Make a mirrored crew member look like the real one. FTL draws a ship-1
    // crew member as an enemy (no uniform colour layer, so humans come out
    // white like rebels - Robert, 2026-12-02): draw them as a player's crew.
    void DressCrew(CrewMember *c, const RemoteCrew &rc)
    {
        CrewAnimation *anim = c->crewAnim;
        if (!anim) return;
        bool changed = false;
        if (!rc.name.empty() && c->GetName() != rc.name)
        {
            TextString t(rc.name, true);
            c->SetName(&t, true);
        }
        if (!anim->bPlayer) { anim->bPlayer = true; changed = true; }
        if (c->species == "human" && anim->bMale != rc.male)
        {
            anim->SetMale(rc.male);
            c->blueprint.male = rc.male;
        }
        if (!rc.colors.empty() && c->blueprint.colorChoices != rc.colors && !anim->bDrone)
        {
            c->blueprint.colorChoices = rc.colors;
            const auto &layers = c->blueprint.colorLayers;
            anim->layerColors.resize(layers.size());
            for (size_t i = 0; i < layers.size(); ++i)
            {
                int ch = i < rc.colors.size() ? rc.colors[i] : -1;
                if (ch >= 0 && ch < (int)layers[i].size()) anim->layerColors[i] = layers[i][ch];
            }
            changed = true;
        }
        if (changed) anim->SetupStrips();
    }

    // Stable crew numbers. Each side numbers its own crew (1, 2, ...); a
    // mirror remembers which local crew member is the other side's number N
    // (numbers it has to make up itself start at 0x8000).
    struct CrewIds
    {
        std::map<uint16_t, CrewMember*> byId;
        std::map<CrewMember*, uint16_t> idOf;
        uint16_t first, next;
        explicit CrewIds(uint16_t start) : first(start), next(start) {}
        void Clear() { byId.clear(); idOf.clear(); next = first; }
        CrewMember *Find(uint16_t id) const { auto it = byId.find(id); return it == byId.end() ? nullptr : it->second; }
        void Forget(CrewMember *c)
        {
            auto it = idOf.find(c);
            if (it == idOf.end()) return;
            byId.erase(it->second);
            idOf.erase(it);
        }
        void Set(uint16_t id, CrewMember *c)
        {
            Forget(c);
            auto it = byId.find(id);
            if (it != byId.end()) idOf.erase(it->second);
            byId[id] = c;
            idOf[c] = id;
        }
        uint16_t Get(CrewMember *c)
        {
            auto it = idOf.find(c);
            if (it != idOf.end()) return it->second;
            uint16_t id = next++;
            Set(id, c);
            return id;
        }
    };

    CrewIds g_ownIds(1);          // our own crew (both sides)
    CrewIds g_theirIds(0x8000);   // the other side's crew on our copy of their ship
    CrewIds &IdsFor(int localOwner) { return localOwner == 0 ? g_ownIds : g_theirIds; }

    // Crew-shaped drones (repair, battle, the boarder a pod delivers) are
    // numbered by the drone slot they belong to, the same on both sides.
    const uint16_t DRONE_CREW_ID = 0x7000;
    bool IsDroneCrewId(uint16_t id) { return id >= DRONE_CREW_ID && id < 0x8000; }
    enum { DT_DEFENSE = 0, DT_COMBAT = 1, DT_REPAIR = 2, DT_BATTLE = 3, DT_BOARDER = 4, DT_SHIP_REPAIR = 5, DT_HACKING = 6, DT_SHIELD = 7 };
    bool IsCrewDroneType(int type) { return type == DT_REPAIR || type == DT_BATTLE; }

    CrewMember *DroneCrewOf(Drone *d)
    {
        if (!d) return nullptr;
        // CrewDrone holds its Drone part as a member (same cast as CustomDrones.cpp).
        if (IsCrewDroneType(d->type)) return reinterpret_cast<CrewDrone*>(reinterpret_cast<uintptr_t>(d) - offsetof(CrewDrone, _drone));
        if (d->type == DT_BOARDER) return static_cast<BoarderPodDrone*>(d)->boarderDrone;
        return nullptr;
    }

    void RegisterDroneCrew(ShipManager *ship, CrewIds &ids)
    {
        if (!ship || !ship->droneSystem) return;
        std::vector<Drone*> &ds = ship->droneSystem->drones;
        for (size_t i = 0; i < ds.size() && i < 64; ++i)
        {
            CrewMember *c = DroneCrewOf(ds[i]);
            uint16_t id = (uint16_t)(DRONE_CREW_ID + i);
            CrewMember *old = ids.Find(id);
            if (c && old != c) ids.Set(id, c);
            else if (!c && old) ids.Forget(old);
        }
    }

    // Everyone aboard a ship, whoever they belong to.
    std::vector<CrewMember*> CrewAboard(ShipManager *ship)
    {
        std::vector<CrewMember*> out;
        for (CrewMember *c : ship->vCrewList)
            if (c && !c->bDead && !c->bOutOfGame && (c->iShipId == 0 || c->iShipId == 1)) out.push_back(c);
        return out;
    }

    bool g_applyingState = false; // guest: we are doing something because the host's state says so

    // What FTL's animation code was last told about each crew member.
    // Host: recorded every frame and sent. Guest: what the host sent, fed to
    // the animation code instead of the guest's own idea.
    struct AnimState
    {
        Pointf pos;
        uint8_t flags = 0;
        int direction = 0, subDirection = 0, moveDirection = 0;
        // Where its shots go (CrewAnimation::target, set by FTL's
        // SetDirection(position, goal), FTLGame.exe 0x473c50) and whether they go
        // exactly there. The guest's copy never works these out for a crew
        // member attacking a system or a door (that is CrewMember::UpdateRepair /
        // UpdateMovement, which don't run there), so its UpdateShooting
        // (0x47d030) found the target "too far, in another room" and fired
        // nothing: no laser at systems and doors on the guest (Robert, 0.11.0).
        Pointf target;
        bool exact = false;
    };
    std::map<CrewAnimation*, AnimState> g_anim;

    // Guest: crew the host no longer has. They die here (with the animation)
    // and must not come back through the guest's own clone bay.
    struct Zombie { CrewMember *crew; int shipId; uint64_t since; };
    std::vector<Zombie> g_zombies;

    bool CrewOnShip(int shipId, CrewMember *c)
    {
        ShipManager *ship = G_->GetShipManager(shipId);
        return ship && std::find(ship->vCrewList.begin(), ship->vCrewList.end(), c) != ship->vCrewList.end();
    }


    // ------------------------------------------------------------ Lua state
    //
    // Hyperspace gives scripts one table per game object (`obj.table`, kept in
    // Lua's registry under the object's address: ships, systems, rooms, crew,
    // weapons, space drones). Multiverse's scripts keep what they know about a
    // fight there (usually through `userdata_table(obj, "mods.x.y")`, a table
    // inside that table). The host's scripts run the real fight, so the plain
    // values in those tables (booleans, numbers, strings, tables of them) are
    // state like any other: sent every frame, written over the guest's.
    // Functions, userdata and anything deeper than LUA_DEPTH stay local.
    const int LUA_DEPTH = 3, LUA_MAX_ENTRIES = 400, LUA_MAX_STR = 96;
    enum : uint8_t { LV_BOOL = 1, LV_INT = 2, LV_STR = 3, LV_TABLE = 4, LV_NUM = 5 };
    struct LuaVal
    {
        uint8_t type = 0;
        bool b = false;
        int64_t i = 0;
        double n = 0.0;
        std::string s;
        std::map<std::string, LuaVal> t; // key: 's' + string key, or 'i' + integer key in decimal
        bool operator==(const LuaVal &o) const { return type == o.type && b == o.b && i == o.i && n == o.n && s == o.s && t == o.t; }
    };
    enum : uint8_t { LO_SHIP = 1, LO_SYSTEM = 2, LO_ROOM = 3, LO_WEAPON = 4, LO_DRONE = 5, LO_CREW = 6 };
    struct LuaObj { uint8_t kind = 0, owner = 0; uint16_t index = 0; LuaVal val; };

    lua_State *LuaState()
    {
        LuaScriptInit *ctx = G_->getLuaContext();
        return ctx ? ctx->GetLua() : nullptr;
    }

    // The table on top of the stack -> `out` (plain values only). False if nothing plain is in it.
    bool LuaReadTable(lua_State *L, LuaVal &out, int depth, int &budget)
    {
        out.type = LV_TABLE;
        int t = lua_gettop(L);
        lua_pushnil(L);
        while (lua_next(L, t) != 0)
        {
            std::string key;
            int kt = lua_type(L, -2);
            if (kt == LUA_TSTRING) { size_t len = 0; const char *k = lua_tolstring(L, -2, &len); if (len <= (size_t)LUA_MAX_STR) key = "s" + std::string(k, len); }
            else if (kt == LUA_TNUMBER && lua_isinteger(L, -2)) key = "i" + std::to_string((long long)lua_tointeger(L, -2));
            if (!key.empty() && budget > 0)
            {
                LuaVal v;
                int vt = lua_type(L, -1);
                if (vt == LUA_TBOOLEAN) { v.type = LV_BOOL; v.b = lua_toboolean(L, -1) != 0; }
                else if (vt == LUA_TNUMBER && lua_isinteger(L, -1)) { v.type = LV_INT; v.i = (int64_t)lua_tointeger(L, -1); }
                else if (vt == LUA_TNUMBER) { v.type = LV_NUM; v.n = (double)lua_tonumber(L, -1); }
                else if (vt == LUA_TSTRING) { size_t len = 0; const char *sv = lua_tolstring(L, -1, &len); if (len <= (size_t)LUA_MAX_STR) { v.type = LV_STR; v.s.assign(sv, len); } }
                else if (vt == LUA_TTABLE && depth < LUA_DEPTH && lua_checkstack(L, 6)) { if (!LuaReadTable(L, v, depth + 1, budget)) v.type = 0; }
                if (v.type) { --budget; out.t[key] = v; }
            }
            lua_pop(L, 1);
        }
        return !out.t.empty();
    }

    // Host: `obj`'s table, if it holds anything plain.
    bool LuaCapture(void *obj, LuaVal &out, int &budget)
    {
        lua_State *L = LuaState();
        if (!L || !obj || budget <= 0 || !lua_checkstack(L, 8)) return false;
        int top = lua_gettop(L);
        lua_rawgetp(L, LUA_REGISTRYINDEX, obj);
        bool any = lua_istable(L, -1) && LuaReadTable(L, out, 1, budget);
        lua_settop(L, top);
        return any;
    }

    void LuaWriteVal(pvp::Writer &w, const LuaVal &v)
    {
        w.U8(v.type);
        if (v.type == LV_BOOL) w.U8(v.b ? 1 : 0);
        else if (v.type == LV_INT) w.U64((uint64_t)v.i);
        else if (v.type == LV_NUM) { uint64_t bits = 0; memcpy(&bits, &v.n, 8); w.U64(bits); }
        else if (v.type == LV_STR) w.Str(v.s);
        else if (v.type == LV_TABLE)
        {
            w.U8(Clamp8((int)v.t.size()));
            size_t k = 0;
            for (const auto &kv : v.t) { if (k++ >= 255) break; w.Str(kv.first); LuaWriteVal(w, kv.second); }
        }
    }

    bool LuaReadVal(pvp::Reader &r, LuaVal &v, int depth)
    {
        v.type = r.U8();
        if (v.type == LV_BOOL) v.b = r.U8() != 0;
        else if (v.type == LV_INT) v.i = (int64_t)r.U64();
        else if (v.type == LV_NUM) { uint64_t bits = r.U64(); memcpy(&v.n, &bits, 8); }
        else if (v.type == LV_STR) v.s = r.Str();
        else if (v.type == LV_TABLE && depth <= LUA_DEPTH)
        {
            int n = r.U8();
            for (int k = 0; k < n && r.Ok(); ++k)
            {
                std::string key = r.Str();
                LuaVal child;
                if (!LuaReadVal(r, child, depth + 1)) return false;
                v.t[key] = child;
            }
        }
        else return false;
        return r.Ok();
    }

    void LuaPushKey(lua_State *L, const std::string &key)
    {
        if (key[0] == 'i') lua_pushinteger(L, (lua_Integer)std::strtoll(key.c_str() + 1, nullptr, 10));
        else lua_pushlstring(L, key.data() + 1, key.size() - 1);
    }

    // Guest: the table on top of the stack gets the host's plain values; plain
    // values the host's table doesn't have are removed; everything that isn't
    // plain (functions, userdata, deeper tables) is left as it is.
    void LuaApplyTable(lua_State *L, const LuaVal &want, int depth)
    {
        if (!lua_checkstack(L, 8)) return;
        int t = lua_gettop(L);
        std::vector<std::string> drop;
        lua_pushnil(L);
        while (lua_next(L, t) != 0)
        {
            std::string key;
            int kt = lua_type(L, -2);
            if (kt == LUA_TSTRING) { size_t len = 0; const char *k = lua_tolstring(L, -2, &len); key = "s" + std::string(k, len); }
            else if (kt == LUA_TNUMBER && lua_isinteger(L, -2)) key = "i" + std::to_string((long long)lua_tointeger(L, -2));
            int vt = lua_type(L, -1);
            bool plain = vt == LUA_TBOOLEAN || vt == LUA_TNUMBER || vt == LUA_TSTRING;
            if (!key.empty() && plain && key.size() <= (size_t)LUA_MAX_STR + 1 && !want.t.count(key)) drop.push_back(key);
            lua_pop(L, 1);
        }
        for (const std::string &key : drop) { LuaPushKey(L, key); lua_pushnil(L); lua_rawset(L, t); }
        for (const auto &kv : want.t)
        {
            const LuaVal &v = kv.second;
            if (kv.first.empty()) continue;
            LuaPushKey(L, kv.first);
            if (v.type == LV_BOOL) lua_pushboolean(L, v.b ? 1 : 0);
            else if (v.type == LV_INT) lua_pushinteger(L, (lua_Integer)v.i);
            else if (v.type == LV_NUM) lua_pushnumber(L, (lua_Number)v.n);
            else if (v.type == LV_STR) lua_pushlstring(L, v.s.data(), v.s.size());
            else if (v.type == LV_TABLE && depth < LUA_DEPTH)
            {
                lua_pushvalue(L, -1);
                lua_rawget(L, t);
                if (!lua_istable(L, -1)) { lua_pop(L, 1); lua_newtable(L); }
                LuaApplyTable(L, v, depth + 1);
            }
            else { lua_pop(L, 1); continue; }
            lua_rawset(L, t);
        }
        lua_settop(L, t);
    }

    void LuaApply(void *obj, const LuaVal &want)
    {
        lua_State *L = LuaState();
        if (!L || !obj || !lua_checkstack(L, 8)) return;
        int top = lua_gettop(L);
        lua_rawgetp(L, LUA_REGISTRYINDEX, obj);
        if (lua_istable(L, -1)) LuaApplyTable(L, want, 1);
        lua_settop(L, top);
    }

    bool g_luaTruncNoted = false;
    int g_luaNoted = 0;

    // ------------------------------------------------------------ Lua callbacks (0.10)
    //
    // Scripts are written for a single-player game: ship 0 is "the player",
    // ship 1 an AI ship. In a PvP fight both ships are players, the host's
    // copy decides everything and the guest's copy only shows it. Hyperspace
    // asks PvpLuaFilter before every internal-event callback (the two lines
    // added to lua/LuaLibScript.cpp); what a callback gets is decided by the
    // script file it was defined in and the event:
    //
    //   LP_SKIP      doesn't run (on the host, the guest, or both)
    //   LP_HOSTROLL  guest: runs, with math.random answering what the host's
    //                roll came to (the guest then shows the same outcome,
    //                with the script's own visuals)
    //
    // The list is every case found reading all 52 scripts of Multiverse 5.5.1
    // (pvp/INVENTORY.md has one row per script). A script file that is not in
    // KNOWN_SCRIPTS (an addon) runs unchanged and is named in the log once.
    enum : uint8_t { LP_RUN = 0, LP_SKIP = 1, LP_HOSTROLL = 2 };
    struct LuaRule { const char *file; int event; uint8_t host, guest; };
    const LuaRule LUA_RULES[] = {
        // Re-aim weapons "fired from ship 1" at a system / at crew: AI help. Ship 1 is a player here (on the guest: the host).
        { "mv_scripts/tags/ai-system-target.lua", InternalEvents::PROJECTILE_FIRE, LP_SKIP, LP_SKIP },
        { "mv_scripts/tags/ai-crew-target.lua", InternalEvents::PROJECTILE_FIRE, LP_SKIP, LP_SKIP },
        // A teleport lock for crew the AI moves: (iShipId == 0) == mind-controlled. Would hit one player's crew only.
        { "mv_scripts/tp-spam-bandaid.lua", InternalEvents::CREW_LOOP, LP_SKIP, LP_SKIP },
        // Instant clone / heal out of danger, ship 0 only; never in a fight, and never for one side only.
        { "mv_scripts/instant-clone-heal.lua", InternalEvents::SHIP_LOOP, LP_SKIP, LP_SKIP },
        // Drone timers after the toggle menu (ship 0 only; an arena fight has no event menus).
        { "mv_scripts/toggle-exploit-fix.lua", InternalEvents::SHIP_LOOP, LP_SKIP, LP_SKIP },
        // Ion storm reactor rule for ship 0's reactor only; the arena sets a storm's halved reactor for both ships (ApplyHazard).
        { "mv_scripts/events.lua", InternalEvents::ON_TICK, LP_SKIP, LP_SKIP },
        // Make projectiles / drones of their own, with random choices: the host's reach the guest as spawns / state.
        { "mv_scripts/oneoffs/chaotic-coal-aug.lua", InternalEvents::DAMAGE_AREA_HIT, LP_RUN, LP_SKIP },
        { "mv_scripts/oneoffs/chaotic-coal-aug.lua", InternalEvents::DAMAGE_BEAM, LP_RUN, LP_SKIP },
        { "mv_scripts/oneoffs/wonderdrone.lua", InternalEvents::DRONE_FIRE, LP_RUN, LP_SKIP },
        { "mv_scripts/tags/drone-shooter.lua", InternalEvents::PROJECTILE_PRE, LP_RUN, LP_SKIP },
        { "mv_scripts/tags/drone-missile-cost.lua", InternalEvents::SHIP_LOOP, LP_RUN, LP_SKIP },
        // Rolls whether armor negates a hit and shows "negated": the guest's copy rolls what the host's did.
        { "mv_scripts/damage-reduction-armor.lua", InternalEvents::DAMAGE_AREA, LP_RUN, LP_HOSTROLL },
        { "mv_scripts/damage-reduction-armor.lua", InternalEvents::DAMAGE_BEAM, LP_RUN, LP_HOSTROLL },
    };
    const char *const KNOWN_SCRIPTS[] = {
        "mv_scripts/core.lua", "mv_scripts/damage-reduction-armor.lua", "mv_scripts/value-trackers.lua", "mv_scripts/events.lua", "mv_scripts/hull-anims.lua",
        "mv_scripts/toggle-exploit-fix.lua", "mv_scripts/instant-clone-heal.lua", "mv_scripts/tp-spam-bandaid.lua", "mv_scripts/orchid-oxygen-start.lua",
        "mv_scripts/dead-end-eliminator.lua", "mv_scripts/tutorial.lua", "mv_scripts/addon-icon.lua",
        "mv_scripts/tags/tag-data-init.lua", "mv_scripts/tags/aoe.lua", "mv_scripts/tags/conservative.lua", "mv_scripts/tags/ai-crew-target.lua",
        "mv_scripts/tags/ai-system-target.lua", "mv_scripts/tags/drone-missile-cost.lua", "mv_scripts/tags/drone-shooter.lua", "mv_scripts/tags/fire-fill.lua",
        "mv_scripts/tags/hack.lua", "mv_scripts/tags/map-image.lua", "mv_scripts/tags/mind-control.lua", "mv_scripts/tags/pop.lua", "mv_scripts/tags/pride-beam.lua",
        "mv_scripts/tags/resources.lua", "mv_scripts/tags/stealth.lua", "mv_scripts/tags/tile-damage.lua", "mv_scripts/tags/sys-limit.lua", "mv_scripts/tags/tag-data-read.lua",
        "mv_scripts/environments/icons.lua", "mv_scripts/environments/base-star-like.lua", "mv_scripts/environments/blue-giant.lua", "mv_scripts/environments/gravastar.lua",
        "mv_scripts/environments/atmosphere.lua", "mv_scripts/environments/light-nebula.lua",
        "mv_scripts/oneoffs/fix-pro-hull-beam.lua", "mv_scripts/oneoffs/custom-gatling-name.lua", "mv_scripts/oneoffs/rhyme-map-icon.lua", "mv_scripts/oneoffs/auto-manning-fed.lua",
        "mv_scripts/oneoffs/advanced-sensors.lua", "mv_scripts/oneoffs/astrometrics.lua", "mv_scripts/oneoffs/expanded-circuitry.lua", "mv_scripts/oneoffs/bonus-power-augs.lua",
        "mv_scripts/oneoffs/wonderdrone.lua", "mv_scripts/oneoffs/artillery-targeting.lua", "mv_scripts/oneoffs/mafan-resist.lua", "mv_scripts/oneoffs/her-cursor.lua",
        "mv_scripts/oneoffs/her-sector.lua", "mv_scripts/oneoffs/chaotic-coal-aug.lua",
        "=luaConsole",
    };

    bool EndsWith(const std::string &s, const char *tail)
    {
        size_t n = std::strlen(tail);
        return s.size() >= n && s.compare(s.size() - n, n, tail) == 0;
    }

    std::map<std::pair<const void*, int>, LuaRule> g_luaFn; // callback (the function, the event) -> what it gets
    std::set<std::string> g_luaNotedFiles;
    int g_luaSkips = 0;

    // What the host's roll came to, for the callback that is about to run on the guest (see LP_HOSTROLL).
    struct FinalDmg { bool has = false, negated = false; int hull = 0, sys = 0, ion = 0; };
    std::map<uint32_t, FinalDmg> g_final;      // guest: projectile id -> the host's final damage (EV_DA), known as soon as it arrives
    std::set<uint64_t> g_beamNeg;              // guest: (beam id << 8 | room) where the host's scripts negated the beam
    uint32_t g_ctxShot = 0;                    // guest: the copy whose damage is being worked out right now (0 = none)
    int g_ctxRoom = -1;
    bool g_randomForced = false;
    double g_forcedRoll = 0.999999;
    int g_luaRandomRef = LUA_NOREF;

    int LuaForcedRandom(lua_State *L)
    {
        int n = lua_gettop(L);
        if (n == 0) { lua_pushnumber(L, g_forcedRoll); return 1; }
        lua_Integer lo = 1, hi = luaL_checkinteger(L, 1);
        if (n >= 2) { lo = hi; hi = luaL_checkinteger(L, 2); }
        if (hi < lo) return luaL_error(L, "bad argument to 'random' (interval is empty)");
        lua_pushinteger(L, lo + (lua_Integer)(g_forcedRoll * (double)(hi - lo + 1)));
        return 1;
    }

    void LuaSwapRandom(lua_State *L, bool forced)
    {
        if (forced == g_randomForced || !lua_checkstack(L, 4)) return;
        lua_getglobal(L, "math");
        if (!lua_istable(L, -1)) { lua_pop(L, 1); return; }
        if (forced)
        {
            if (g_luaRandomRef == LUA_NOREF)
            {
                lua_getfield(L, -1, "random");
                g_luaRandomRef = luaL_ref(L, LUA_REGISTRYINDEX);
            }
            lua_pushcfunction(L, LuaForcedRandom);
        }
        else lua_rawgeti(L, LUA_REGISTRYINDEX, g_luaRandomRef);
        lua_setfield(L, -2, "random");
        lua_pop(L, 1);
        g_randomForced = forced;
    }

    bool PvpLuaFilter(lua_State *L, int ev, int /*nArg*/)
    {
        if (!PvpArenaFighting()) return true;
        std::pair<const void*, int> key(lua_topointer(L, -1), ev);
        auto it = g_luaFn.find(key);
        if (it == g_luaFn.end())
        {
            LuaRule rule = { "", ev, LP_RUN, LP_RUN };
            std::string src;
            if (lua_checkstack(L, 2))
            {
                lua_Debug ar;
                std::memset(&ar, 0, sizeof(ar));
                lua_pushvalue(L, -1);
                if (lua_getinfo(L, ">S", &ar) && ar.source) src = ar.source;
            }
            if (!src.empty() && src[0] == '@') src.erase(0, 1);
            for (char &c : src) { if (c == '\\') c = '/'; else c = (char)std::tolower((unsigned char)c); }
            for (const LuaRule &r : LUA_RULES)
                if (r.event == ev && EndsWith(src, r.file)) { rule = r; break; }
            bool known = src.empty();
            for (const char *k : KNOWN_SCRIPTS) if (EndsWith(src, k)) { known = true; break; }
            if (!known && g_luaNotedFiles.insert(src).second && g_luaNotedFiles.size() <= 40)
                Net().Note("lua: script '" + src + "' is not one of the scripts this build was checked against (an addon?): it runs unchanged on both copies; "
                           "what it does to hull, systems, crew, projectiles and its objects' tables still reaches the guest as state");
            if ((rule.host != LP_RUN || rule.guest != LP_RUN) && g_luaNotedFiles.insert(std::string("rule:") + rule.file + ":" + std::to_string(ev)).second)
                Net().Note(std::string("lua: ") + rule.file + " on " + InternalEvents::GetName((InternalEvents::Identifiers)ev) + ": host " +
                           (rule.host == LP_SKIP ? "skips it" : "runs it") + ", guest " + (rule.guest == LP_SKIP ? "skips it" : rule.guest == LP_HOSTROLL ? "runs it with the host's roll" : "runs it"));
            it = g_luaFn.insert(std::make_pair(key, rule)).first;
        }
        uint8_t what = IsHost() ? it->second.host : it->second.guest;
        if (what == LP_SKIP) { ++g_luaSkips; return false; }
        if (what == LP_HOSTROLL)
        {
            // "Negated" on the host = the roll was under the chance: answer 0. Otherwise as high as it goes.
            bool negated = false;
            if (g_ctxShot)
            {
                if (ev == InternalEvents::DAMAGE_BEAM) negated = g_beamNeg.count(((uint64_t)g_ctxShot << 8) | (uint64_t)(g_ctxRoom & 0xff)) != 0;
                else { auto f = g_final.find(g_ctxShot); negated = f != g_final.end() && f->second.negated; }
            }
            g_forcedRoll = negated ? 0.0 : 0.999999;
            LuaSwapRandom(L, true);
        }
        return true;
    }

    void PvpLuaDone(lua_State *L, int /*ev*/)
    {
        if (g_randomForced) LuaSwapRandom(L, false);
    }

    void LuaInstallFilter()
    {
        LuaLibScript::pvpCallbackFilter = PvpLuaFilter;
        LuaLibScript::pvpCallbackDone = PvpLuaDone;
    }

    // ------------------------------------------------------------ ship state
    //
    // Per ship: I32 hull, I32 maxHull
    //   U8 nSystems; per system U8 type, power, maxPower, health, maxHealth, ionLock,
    //     U16 repair x10, U16 damage x10, U8 manned (bit 0 manned, bits 1.. active level)
    //   U8 shieldLayers, shieldMax, super, superMax; U16 charge x1000
    //   U8 nRooms; U8 oxygen % per room
    //   U8 nCrew; per crew U16 id, Str species, I8 room, I8 destination room, U8 square there, fix x, fix y, U16 hp x10, U16 maxHp x10,
    //     looks (Str name, U8 male, U8 n, U8 colour pick each), U8 flags, I8 direction, I8 subDirection, I8 moveDirection,
    //     fix shooting target x, y
    //   U8 cloakOn, U8 cloaked, U8 batteryOn
    //   U8 nDoors; U8 open per door
    //   U8 nFires; per burning square I16 x, I16 y, U8 strength
    //   U8 nBreaches; I32 x, I32 y each
    //   U8 nWeapons; per weapon U8 powered, U8 autofire, U16 cooldown x100, U16 cooldownMax x100

    struct SysState { int type, power, maxPower, health, maxHealth, lock, manned, hack; float repair, damage; };
    enum : uint8_t { DF_POWERED = 1, DF_DEPLOYED = 2, DF_DEAD = 4, DF_SPACE = 8, DF_ARRIVED = 16, DF_SETUP = 32, DF_HACKDRONE = 64 };
    struct DroneState
    {
        uint8_t flags = 0;
        int hack = 0, space = 0, dest = 0;
        float destroyed = 0.f, x = 0.f, y = 0.f, tx = 0.f, ty = 0.f, aim = 0.f, angle = 0.f, cd = 0.f, stun = 0.f, heading = 0.f;
        float sx = 0.f, sy = 0.f, lastAim = 0.f, fx = 0.f, fy = 0.f;
    };
    struct WeaponState { bool powered, autofire; float cd, cdMax; };
    struct FireSq { int x, y, strength; };
    struct ErosionState { int room; float timer, speed, repairMult, amount; bool anim; std::string look; }; // look: a weapon blueprint whose erosion effect has this room's animation

    struct ShipStateData
    {
        int hull = 0, maxHull = 0;
        std::vector<SysState> systems;
        int layers = 0, maxLayers = 0, superUp = 0, superMax = 0;
        float charge = 0.f;
        std::vector<int> o2;
        std::vector<RemoteCrew> crew;
        bool cloakOn = false, cloaked = false, batteryOn = false;
        std::vector<int> doors;
        std::vector<FireSq> fires;
        std::vector<Point> breaches;
        std::vector<WeaponState> weapons;
        std::vector<WeaponState> artillery;
        int missiles = 0, droneParts = 0;
        std::vector<DroneState> drones; // the drone system's slots, then the hacking system's drone if there is one
        bool hasHack = false, hacking = false;
        int hackTarget = -1;
        float hackT1 = 0.f, hackT2 = 0.f;
        bool hasMind = false;
        float mindT1 = 0.f, mindT2 = 0.f;
        bool hasTele = false;
        float teleCharge = 0.f;
        bool hasClone = false;
        float cloneT = -1.f, cloneGoal = 0.f;
        uint16_t cloningId = 0;
        std::vector<uint16_t> cloneWaiting; // dead crew of this ship the clone bay will bring back
        bool hasTemporal = false, tempOn = false, tempSpeed = false;
        int tempRoom = -1, tempShip = -1, tempStrength = 0;
        std::vector<ErosionState> erosion; // rooms being eroded (Hyperspace's erosion effect)
        std::vector<LuaObj> lua;           // scripts' per-object tables that hold anything (see "Lua state")
        // 0.10: the rest of what a system box, a weapon box and the reactor show.
        struct SysMore { int cap = 1000, loss = 0, divide = 1, bonus = 0, battery = 0; float lockT = 0.f, lockGoal = 0.f; };
        std::vector<SysMore> sysMore;      // per system, same order: power limits (events, hazards, scripts), ion lock timer
        std::vector<std::pair<int, int>> weaponCharge; // per weapon: stored charges (charge weapons), boost level (chain weapons)
        int reactor = 0, pmUsed = 0, pmCap = 1000, pmLoss = 0, pmDivide = 1, pmHacked = 0, pmBattery = 0, pmBatteryMax = 0;
        float cloakT = 0.f, cloakGoal = 0.f, batteryT = 0.f, batteryGoal = 0.f;
        std::vector<std::pair<int, int>> doorMore; // per door: health, flags (bits 0-1 hacked level, 4 ioned, 8 held open by a fight / a crew member passing)
    };

    // Systems travel in vSystemList order. A ship can have several systems
    // of one type (the flagship has four artillery systems), so the n-th
    // entry is the n-th system; by type only if the lists don't line up.
    ShipSystem *SysNth(ShipManager *ship, size_t n, int type)
    {
        size_t k = 0;
        for (ShipSystem *sys : ship->vSystemList)
        {
            if (!sys) continue;
            if (k++ == n) { if (sys->iSystemType == type) return sys; break; }
        }
        return ship->GetSystem(type);
    }
    // Log label of a system: its type, or 1000 + list position for a second one of that type.
    int SysLabel(ShipManager *ship, ShipSystem *sys)
    {
        if (ship->GetSystem(sys->iSystemType) == sys) return sys->iSystemType;
        int k = 0;
        for (ShipSystem *o : ship->vSystemList) { if (o == sys) break; if (o) ++k; }
        return 1000 + k;
    }

    void WF32(pvp::Writer &w, float v) { w.I32((int32_t)std::lround(std::max(-2.0e7f, std::min(2.0e7f, v)) * 100.f)); }
    float RF32(pvp::Reader &r) { return r.I32() / 100.f; }
    uint16_t U16x(float v, float scale) { return (uint16_t)std::max(0.f, std::min(65535.f, v * scale)); }

    void WriteDrone(pvp::Writer &w, Drone *d, bool hackDrone)
    {
        bool space = !IsCrewDroneType(d->type);
        uint8_t f = (uint8_t)((d->powered ? DF_POWERED : 0) | (d->deployed ? DF_DEPLOYED : 0) | (d->bDead ? DF_DEAD : 0) | (space ? DF_SPACE : 0) |
                              (hackDrone ? DF_HACKDRONE : 0));
        if (hackDrone)
        {
            HackingDrone *h = static_cast<HackingDrone*>(d);
            f |= (uint8_t)((h->arrived ? DF_ARRIVED : 0) | (h->finishedSetup ? DF_SETUP : 0));
        }
        w.U8(f).U8(Clamp8(d->iHackLevel)).U16(U16x(d->destroyedTimer, 100.f));
        if (!space) return;
        SpaceDrone *sd = static_cast<SpaceDrone*>(d);
        w.U8((uint8_t)(int8_t)sd->currentSpace).U8((uint8_t)(int8_t)sd->destinationSpace);
        WFix(w, sd->currentLocation.x); WFix(w, sd->currentLocation.y);
        WFix(w, sd->pointTarget.x); WFix(w, sd->pointTarget.y);
        WF32(w, sd->aimingAngle); WF32(w, sd->current_angle);
        w.U16(U16x(sd->weaponCooldown, 100.f)).U16(U16x(sd->ionStun, 100.f));
        WF32(w, d->type == DT_COMBAT ? static_cast<CombatDrone*>(sd)->heading : 0.f);
        // What FTL turns a drone's picture by (protocol 22): its speed vector while
        // it flies and lastAimingAngle once it has stopped (HackingDrone::RenderDrone,
        // FTLGame.exe 0x44bc87 / 0x44bd21); the hacking drone's landing point.
        WF32(w, sd->speedVector.x); WF32(w, sd->speedVector.y); WF32(w, sd->lastAimingAngle);
        if (hackDrone)
        {
            HackingDrone *h = static_cast<HackingDrone*>(d);
            WFix(w, h->finalDestination.x); WFix(w, h->finalDestination.y);
        }
    }

    void ReadDrone(pvp::Reader &r, DroneState &d)
    {
        d.flags = r.U8(); d.hack = r.U8(); d.destroyed = r.U16() / 100.f;
        if (!(d.flags & DF_SPACE)) return;
        d.space = (int8_t)r.U8(); d.dest = (int8_t)r.U8();
        d.x = RFix(r); d.y = RFix(r); d.tx = RFix(r); d.ty = RFix(r);
        d.aim = RF32(r); d.angle = RF32(r);
        d.cd = r.U16() / 100.f; d.stun = r.U16() / 100.f;
        d.heading = RF32(r);
        d.sx = RF32(r); d.sy = RF32(r); d.lastAim = RF32(r);
        if (d.flags & DF_HACKDRONE) { d.fx = RFix(r); d.fy = RFix(r); }
    }

    // Host: which erosion effect's animation is this? The running effect
    // doesn't remember the weapon that started it (Room_Extend::StartErosion
    // copies numbers and builds the animation), and weapons can each bring
    // their own (in Multiverse the default effect has none and five weapons
    // define theirs). So the animation itself is compared - layer, and the
    // image strips of its room / wall / tile parts - with what every weapon
    // definition's erosion effect would build for this room. The answer (a
    // weapon blueprint name, the same data on both copies) is what the guest
    // builds its animation from.
    std::string AnimSig(const Animation *a)
    {
        if (!a) return "-";
        char b[96];
        snprintf(b, sizeof(b), "%p:%d:%d:%d:%d", (void*)a->animationStrip, a->info.stripStartX, a->info.stripStartY, a->info.numFrames, a->info.frameWidth);
        return b;
    }
    std::string RoomAnimSig(RoomAnim &ra)
    {
        return std::to_string(ra.renderLayer) + "|" + AnimSig(ra.anim.get()) + "|" + AnimSig(ra.wallAnim.get()) + "|" + AnimSig(ra.tileAnims.empty() ? nullptr : &ra.tileAnims[0]);
    }
    std::string ErosionLook(RoomAnim *running, Room *room)
    {
        static std::map<std::string, std::string> known; // signature -> weapon blueprint ("" = no weapon has it)
        std::string sig = RoomAnimSig(*running);
        auto it = known.find(sig);
        if (it != known.end()) return it->second;
        std::string found;
        if (CustomWeaponManager::instance)
        {
            std::vector<std::string> names; // sorted: the same answer every time
            for (auto &kv : CustomWeaponManager::instance->weaponDefs)
                if (kv.second.customDamage && kv.second.customDamage->erosionEffect.animation) names.push_back(kv.first);
            std::sort(names.begin(), names.end());
            for (const std::string &n : names)
            {
                RoomAnim probe(*CustomWeaponManager::instance->weaponDefs[n].customDamage->erosionEffect.animation, room);
                if (RoomAnimSig(probe) == sig) { found = n; break; }
            }
        }
        known[sig] = found;
        Net().Note("room: erosion animation " + (found.empty() ? std::string("not found in any weapon's erosion effect (the guest shows the default one)") : "is the one of weapon " + found));
        return found;
    }

    TemporalSystem_Wrapper *TemporalOf(ShipManager *ship)
    {
        ShipSystem *sys = ship ? ship->GetSystem(20) : nullptr;
        ShipSystem_Extend *ex = sys ? SYS_EX(sys) : nullptr;
        return ex ? ex->temporalSystem : nullptr;
    }

    void WriteShipState(pvp::Writer &w, ShipManager *me, int shipId, CrewIds &ids)
    {
        w.I32(me->ship.hullIntegrity.first).I32(me->ship.hullIntegrity.second);

        std::vector<ShipSystem*> systems;
        for (ShipSystem *sys : me->vSystemList) if (sys) systems.push_back(sys);
        w.U8(Clamp8((int)systems.size()));
        for (ShipSystem *sys : systems)
            w.U8(Clamp8(sys->iSystemType)).U8(Clamp8(sys->powerState.first)).U8(Clamp8(sys->powerState.second))
             .U8(Clamp8(sys->healthState.first)).U8(Clamp8(sys->healthState.second)).U8((uint8_t)(int8_t)std::max(-128, std::min(127, sys->iLockCount))) // signed: -1 = locked by its own cooldown (mind control, cloak, teleporter ...); sent as 0 until protocol 21
             .U16((uint16_t)std::min(6000.f, std::max(0.f, sys->fRepairOverTime) * 10.f))
             .U16((uint16_t)std::min(6000.f, std::max(0.f, sys->fDamageOverTime) * 10.f))
             .U8((uint8_t)((sys->bManned ? 1 : 0) | (Clamp8(sys->iActiveManned) << 1)))
             .U8((uint8_t)((Clamp8(sys->iHackEffect) & 0x7f) | (sys->bUnderAttack ? 0x80 : 0)));

        Shields *sh = me->shieldSystem;
        if (sh)
            w.U8(Clamp8(sh->shields.power.first)).U8(Clamp8(sh->shields.power.second))
             .U8(Clamp8(sh->shields.power.super.first)).U8(Clamp8(sh->shields.power.super.second))
             .U16((uint16_t)(std::max(0.f, sh->shields.charger) * 1000.f));
        else
            w.U8(0).U8(0).U8(0).U8(0).U16(0);

        if (me->oxygenSystem)
        {
            const std::vector<float> &o2 = me->oxygenSystem->oxygenLevels;
            w.U8(Clamp8((int)o2.size()));
            for (size_t i = 0; i < o2.size() && i < 255; ++i) w.U8(Clamp8((int)o2[i]));
        }
        else w.U8(0);

        // Everyone aboard, with whose crew they are: boarders are listed by
        // the ship they stand on.
        struct Listed { CrewMember *c; uint16_t id; };
        std::vector<Listed> crew;
        for (CrewMember *c : CrewAboard(me))
        {
            CrewIds &cids = IdsFor(c->iShipId);
            if (c->IsDrone())
            {
                auto it = cids.idOf.find(c);
                if (it == cids.idOf.end() || !IsDroneCrewId(it->second)) continue; // not one of the drone system's
                crew.push_back(Listed{c, it->second});
            }
            else crew.push_back(Listed{c, cids.Get(c)});
        }
        w.U8(Clamp8((int)crew.size()));
        for (size_t ci = 0; ci < crew.size() && ci < 255; ++ci)
        {
            CrewMember *c = crew[ci].c;
            w.U8((uint8_t)c->iShipId).U16(crew[ci].id).Str(c->species).U8((uint8_t)(int8_t)c->iRoomId).U8((uint8_t)(int8_t)CrewDestRoom(c)).U8(Clamp8(CrewDestSlot(c)));
            WFix(w, c->x);
            WFix(w, c->y);
            w.U16((uint16_t)(std::max(0.f, c->health.first) * 10.f)).U16((uint16_t)(c->health.second * 10.f));
            WriteCrewLooks(w, c);
            AnimState a;
            auto it = c->crewAnim ? g_anim.find(c->crewAnim) : g_anim.end();
            if (it != g_anim.end()) a = it->second;
            w.U8(a.flags).U8((uint8_t)(int8_t)a.direction).U8((uint8_t)(int8_t)a.subDirection).U8((uint8_t)(int8_t)a.moveDirection);
            WFix(w, a.target.x);
            WFix(w, a.target.y);
            w.U8((uint8_t)((c->bMindControlled ? CF2_MIND : 0) | (c->IsDrone() ? CF2_DRONE : 0) | (a.exact ? CF2_EXACT : 0))).U16(U16x(c->fStunTime, 10.f));
            // Abilities (Hyperspace): what the buttons show.
            CrewMember_Extend *ex = c->IsDrone() ? nullptr : CM_EX(c);
            size_t np = ex ? std::min<size_t>(ex->crewPowers.size(), 8) : 0;
            w.U8((uint8_t)np);
            for (size_t k = 0; k < np; ++k)
            {
                ActivatedPower *pw = ex->crewPowers[k];
                w.U16(U16x(pw ? pw->powerCooldown.first : 0.f, 10.f)).U16(U16x(pw ? pw->powerCooldown.second : 0.f, 10.f))
                 .U16(U16x(pw ? pw->temporaryPowerDuration.first : 0.f, 10.f)).U16(U16x(pw ? pw->temporaryPowerDuration.second : 0.f, 10.f))
                 .U8(Clamp8(pw ? pw->powerCharges.first : 0));
            }
            // Stat boosts drawn over the crew member (poisoned, slowed, shielded ...).
            std::vector<uint32_t> ba;
            if (CrewAnimation_Extend *aex = c->crewAnim ? CMA_EX(c->crewAnim) : nullptr)
                for (const auto &kv : aex->boostAnim) if (ba.size() < 6 && kv.first < 65535) ba.push_back((uint32_t)kv.first);
            std::sort(ba.begin(), ba.end());
            w.U8((uint8_t)ba.size());
            for (uint32_t id : ba) w.U16((uint16_t)id);
        }

        w.U8(me->cloakSystem && me->cloakSystem->bTurnedOn ? 1 : 0).U8(me->ship.bCloaked ? 1 : 0)
         .U8(me->batterySystem && me->batterySystem->bTurnedOn ? 1 : 0);

        const std::vector<Door*> doors = AllDoors(me);
        w.U8(Clamp8((int)doors.size()));
        for (size_t i = 0; i < doors.size() && i < 255; ++i) w.U8(doors[i] && doors[i]->bOpen ? 1 : 0);

        // Fires by square of the ship's fire grid (the same grid on both copies).
        std::vector<FireSq> fires;
        if (me->GetFireCount() > 0)
        {
            std::vector<std::vector<Fire>> &grid = me->fireSpreader.grid;
            for (size_t gx = 0; gx < grid.size() && gx < 255; ++gx)
                for (size_t gy = 0; gy < grid[gx].size() && gy < 255; ++gy)
                    if (grid[gx][gy].fDamage > 0.f && fires.size() < 255)
                        fires.push_back(FireSq{(int)gx, (int)gy, std::max(1, std::min(255, (int)std::ceil(grid[gx][gy].fDamage)))});
        }
        w.U8((uint8_t)fires.size());
        for (const FireSq &f : fires) w.U8((uint8_t)f.x).U8((uint8_t)f.y).U8((uint8_t)f.strength);

        std::vector<Repairable*> breaches = me->ship.GetHullBreaches(true);
        w.U8(Clamp8((int)breaches.size()));
        for (size_t i = 0; i < breaches.size() && i < 255; ++i) w.I32(breaches[i]->pLoc.x).I32(breaches[i]->pLoc.y);

        std::vector<ProjectileFactory*> *ws = Weapons(me);
        int nw = ws ? (int)ws->size() : 0;
        w.U8(Clamp8(nw));
        for (int i = 0; i < nw; ++i)
        {
            ProjectileFactory *pf = (*ws)[i];
            w.U8(pf && pf->powered ? 1 : 0).U8(pf && pf->autoFiring ? 1 : 0)
             .U16(pf ? (uint16_t)(std::max(0.f, pf->cooldown.first) * 100.f) : 0)
             .U16(pf ? (uint16_t)(std::max(0.f, pf->cooldown.second) * 100.f) : 0);
        }

        // Artillery: charge only (it aims and fires by itself, on the host).
        w.U8(Clamp8((int)me->artillerySystems.size()));
        for (size_t i = 0; i < me->artillerySystems.size() && i < 255; ++i)
        {
            ProjectileFactory *pf = me->artillerySystems[i] ? me->artillerySystems[i]->projectileFactory : nullptr;
            w.U16(pf ? U16x(pf->cooldown.first, 100.f) : 0).U16(pf ? U16x(pf->cooldown.second, 100.f) : 0);
        }

        w.I32(me->GetMissileCount()).I32(me->GetDroneCount());

        // Drones: the drone system's slots, then the hacking system's drone.
        DroneSystem *ds = me->droneSystem;
        HackingSystem *hs = me->hackingSystem;
        size_t nd = ds ? std::min<size_t>(ds->drones.size(), 32) : 0;
        w.U8((uint8_t)(nd + (hs ? 1 : 0)));
        for (size_t i = 0; i < nd; ++i)
        {
            if (ds->drones[i]) WriteDrone(w, ds->drones[i], false);
            else w.U8(0).U8(0).U16(0);
        }
        if (hs) WriteDrone(w, &hs->drone, true);

        w.U8(hs ? 1 : 0);
        if (hs)
        {
            w.U8(hs->bHacking ? 1 : 0).U8((uint8_t)(int8_t)(hs->currentSystem ? hs->currentSystem->iSystemType : -1));
            WF32(w, hs->effectTimer.first); WF32(w, hs->effectTimer.second);
        }
        MindSystem *ms = me->mindSystem;
        w.U8(ms ? 1 : 0);
        if (ms) { WF32(w, ms->controlTimer.first); WF32(w, ms->controlTimer.second); }
        w.U8(me->teleportSystem ? 1 : 0);
        if (me->teleportSystem) WF32(w, me->teleportSystem->chargeLevel);

        // Clone bay: who it is bringing back and who is waiting.
        CloneSystem *cs = me->cloneSystem;
        w.U8(cs ? 1 : 0);
        if (cs)
        {
            WF32(w, cs->fTimeToClone); WF32(w, cs->fTimeGoal);
            uint16_t cloning = 0;
            std::vector<uint16_t> waiting;
            if (CrewMemberFactory *cf = G_->GetCrewFactory())
                for (CrewMember *c : cf->crewMembers)
                    if (c && c->iShipId == shipId && c->bDead && c->clone_ready && !c->IsDrone() && waiting.size() < 32)
                    {
                        uint16_t id = ids.Get(c);
                        waiting.push_back(id);
                        if (c == cs->clone) cloning = id;
                    }
            w.U16(cloning).U8((uint8_t)waiting.size());
            for (uint16_t id : waiting) w.U16(id);
        }

        TemporalSystem_Wrapper *ts = TemporalOf(me);
        w.U8(ts ? 1 : 0);
        if (ts)
        {
            int room = -1;
            ShipManager *in = ts->currentRoom ? G_->GetShipManager(ts->currentShipId) : nullptr;
            if (in)
                for (size_t i = 0; i < in->ship.vRoomList.size(); ++i)
                    if (in->ship.vRoomList[i] == ts->currentRoom) { room = (int)i; break; }
            w.U8(ts->bTurnedOn ? 1 : 0).U8(ts->isSpeeding ? 1 : 0).U8((uint8_t)(int8_t)room).U8((uint8_t)(int8_t)ts->currentShipId).U8(Clamp8(ts->dilationStrength));
        }

        // Room effects (Hyperspace's Room_Extend): erosion per room.
        std::vector<ErosionState> er;
        for (size_t i = 0; i < me->ship.vRoomList.size() && i < 255 && er.size() < 255; ++i)
        {
            Room_Extend *rx = me->ship.vRoomList[i] ? RM_EX(me->ship.vRoomList[i]) : nullptr;
            if (rx && rx->erosion.timer > 0.f)
                er.push_back(ErosionState{(int)i, rx->erosion.timer, rx->erosion.speed, rx->erosion.systemRepairMultiplier, rx->erosion.amount, rx->erosion.anim != nullptr,
                                          rx->erosion.anim ? ErosionLook(rx->erosion.anim, me->ship.vRoomList[i]) : std::string()});
        }
        w.U8((uint8_t)er.size());
        for (const ErosionState &e : er)
            w.U8((uint8_t)e.room).U16(U16x(e.timer, 100.f)).U16(U16x(e.speed, 1000.f)).U8(Clamp8((int)std::lround(e.repairMult * 100.f))).U16(U16x(e.amount, 10.f)).U8(e.anim ? 1 : 0).Str(e.look);

        // Scripts' state: the Lua table of the ship, each system, room, weapon,
        // space drone and crew member aboard, where it holds anything plain.
        std::vector<LuaObj> lua;
        int budget = LUA_MAX_ENTRIES;
        auto capture = [&](uint8_t kind, uint8_t owner, size_t index, void *obj)
        {
            LuaObj o;
            if (lua.size() >= 255 || !LuaCapture(obj, o.val, budget)) return;
            o.kind = kind; o.owner = owner; o.index = (uint16_t)index;
            lua.push_back(o);
        };
        capture(LO_SHIP, 0, 0, me);
        for (size_t i = 0; i < systems.size(); ++i) capture(LO_SYSTEM, 0, i, systems[i]);
        for (size_t i = 0; i < me->ship.vRoomList.size(); ++i) capture(LO_ROOM, 0, i, me->ship.vRoomList[i]);
        for (int i = 0; i < nw; ++i) capture(LO_WEAPON, 0, (size_t)i, (*ws)[i]);
        for (size_t i = 0; i < nd; ++i)
            if (ds->drones[i] && !IsCrewDroneType(ds->drones[i]->type)) capture(LO_DRONE, 0, i, static_cast<SpaceDrone*>(ds->drones[i]));
        for (size_t ci = 0; ci < crew.size() && ci < 255; ++ci)
            if (!crew[ci].c->IsDrone()) capture(LO_CREW, (uint8_t)crew[ci].c->iShipId, crew[ci].id, crew[ci].c);
        if (budget <= 0 && !g_luaTruncNoted)
        {
            g_luaTruncNoted = true;
            Net().Note("host: ship " + std::to_string(shipId) + "'s scripts keep more than " + std::to_string(LUA_MAX_ENTRIES) + " values in their object tables - the rest isn't sent");
        }
        w.U8((uint8_t)lua.size());
        for (const LuaObj &o : lua) { w.U8(o.kind).U8(o.owner).U16(o.index); LuaWriteVal(w, o.val); }
        if (!lua.empty() && g_luaNoted < 4)
        {
            ++g_luaNoted;
            Net().Note("host: ship " + std::to_string(shipId) + " sends script state for " + std::to_string(lua.size()) + " object(s), " + std::to_string(LUA_MAX_ENTRIES - budget) + " value(s)");
        }

        // 0.10: power limits and the ion lock timer per system, charges per weapon, the reactor, cloak / battery timers.
        w.U8(Clamp8((int)systems.size()));
        for (ShipSystem *sys : systems)
            w.U16((uint16_t)std::max(0, std::min(1000, sys->iTempPowerCap))).U8(Clamp8(sys->iTempPowerLoss)).U8(Clamp8(sys->iTempDividePower))
             .U16(U16x(sys->lockTimer.currTime, 100.f)).U16(U16x(sys->lockTimer.currGoal, 100.f)).U8(Clamp8(sys->iBonusPower)).U8(Clamp8(sys->iBatteryPower));
        w.U8(Clamp8(nw));
        for (int i = 0; i < nw; ++i)
        {
            ProjectileFactory *pf = (*ws)[i];
            w.U8(Clamp8(pf ? pf->chargeLevel : 0)).U8(Clamp8(pf ? pf->boostLevel : 0));
        }
        PowerManager *pm = PowerManager::GetPowerManager(shipId);
        w.U8(Clamp8(pm ? pm->currentPower.first : 0)).U8(Clamp8(pm ? pm->currentPower.second : 0)).U16((uint16_t)std::max(0, std::min(1000, pm ? pm->iTempPowerCap : 1000))).U8(Clamp8(pm ? pm->iTempPowerLoss : 0))
         .U8(Clamp8(pm ? pm->iTempDividePower : 1)).U8(Clamp8(pm ? pm->iHacked : 0)).U8(Clamp8(pm ? pm->batteryPower.first : 0)).U8(Clamp8(pm ? pm->batteryPower.second : 0));
        WF32(w, me->cloakSystem ? me->cloakSystem->timer.currTime : 0.f);
        WF32(w, me->cloakSystem ? me->cloakSystem->timer.currGoal : 0.f);
        WF32(w, me->batterySystem ? me->batterySystem->timer.currTime : 0.f);
        WF32(w, me->batterySystem ? me->batterySystem->timer.currGoal : 0.f);
        w.U8(Clamp8((int)doors.size()));
        for (size_t i = 0; i < doors.size() && i < 255; ++i)
        {
            Door *d = doors[i];
            w.U8(Clamp8(d ? d->health : 0)).U8((uint8_t)(d ? ((d->iHacked & 3) | (d->bIoned ? 4 : 0) | (d->bFakeOpen ? 8 : 0)) : 0));
        }
    }

    void ReadShipState(pvp::Reader &r, ShipStateData &s)
    {
        s.hull = r.I32();
        s.maxHull = r.I32();
        s.systems.resize(r.U8());
        for (SysState &st : s.systems)
        {
            st.type = r.U8(); st.power = r.U8(); st.maxPower = r.U8();
            st.health = r.U8(); st.maxHealth = r.U8(); st.lock = (int8_t)r.U8();
            st.repair = r.U16() / 10.f; st.damage = r.U16() / 10.f;
            st.manned = r.U8();
            st.hack = r.U8();
        }
        s.layers = r.U8(); s.maxLayers = r.U8(); s.superUp = r.U8(); s.superMax = r.U8();
        s.charge = r.U16() / 1000.f;
        s.o2.resize(r.U8());
        for (int &v : s.o2) v = r.U8();
        s.crew.resize(r.U8());
        for (RemoteCrew &rc : s.crew)
        {
            rc.owner = r.U8();
            rc.id = r.U16();
            rc.species = r.Str();
            rc.room = (int8_t)r.U8();
            rc.destRoom = (int8_t)r.U8();
            rc.slot = r.U8();
            rc.x = RFix(r);
            rc.y = RFix(r);
            rc.health = r.U16() / 10.f;
            rc.maxHealth = r.U16() / 10.f;
            ReadCrewLooks(r, rc);
            rc.flags = r.U8();
            rc.direction = (int8_t)r.U8();
            rc.subDirection = (int8_t)r.U8();
            rc.moveDirection = (int8_t)r.U8();
            rc.aimX = RFix(r);
            rc.aimY = RFix(r);
            rc.flags2 = r.U8();
            rc.stun = r.U16() / 10.f;
            rc.powers.resize(std::min<int>(r.U8(), 8));
            for (RemoteCrew::Power &pw : rc.powers)
            {
                pw.cd = r.U16() / 10.f; pw.cdMax = r.U16() / 10.f;
                pw.dur = r.U16() / 10.f; pw.durMax = r.U16() / 10.f;
                pw.charges = r.U8();
            }
            rc.boostAnims.resize(std::min<int>(r.U8(), 6));
            for (uint32_t &id : rc.boostAnims) id = r.U16();
        }
        s.cloakOn = r.U8() != 0;
        s.cloaked = r.U8() != 0;
        s.batteryOn = r.U8() != 0;
        s.doors.resize(r.U8());
        for (int &d : s.doors) d = r.U8();
        s.fires.resize(r.U8());
        for (FireSq &f : s.fires) { f.x = r.U8(); f.y = r.U8(); f.strength = r.U8(); }
        s.breaches.resize(r.U8());
        for (Point &b : s.breaches) { b.x = r.I32(); b.y = r.I32(); }
        s.weapons.resize(r.U8());
        for (WeaponState &ws : s.weapons)
        {
            ws.powered = r.U8() != 0;
            ws.autofire = r.U8() != 0;
            ws.cd = r.U16() / 100.f;
            ws.cdMax = r.U16() / 100.f;
        }
        s.artillery.resize(r.U8());
        for (WeaponState &ws : s.artillery) { ws.powered = ws.autofire = false; ws.cd = r.U16() / 100.f; ws.cdMax = r.U16() / 100.f; }
        s.missiles = r.I32();
        s.droneParts = r.I32();
        s.drones.resize(std::min<int>(r.U8(), 40));
        for (DroneState &d : s.drones) ReadDrone(r, d);
        s.hasHack = r.U8() != 0;
        if (s.hasHack) { s.hacking = r.U8() != 0; s.hackTarget = (int8_t)r.U8(); s.hackT1 = RF32(r); s.hackT2 = RF32(r); }
        s.hasMind = r.U8() != 0;
        if (s.hasMind) { s.mindT1 = RF32(r); s.mindT2 = RF32(r); }
        s.hasTele = r.U8() != 0;
        if (s.hasTele) s.teleCharge = RF32(r);
        s.hasClone = r.U8() != 0;
        if (s.hasClone)
        {
            s.cloneT = RF32(r); s.cloneGoal = RF32(r);
            s.cloningId = r.U16();
            s.cloneWaiting.resize(std::min<int>(r.U8(), 32));
            for (uint16_t &id : s.cloneWaiting) id = r.U16();
        }
        s.hasTemporal = r.U8() != 0;
        if (s.hasTemporal)
        {
            s.tempOn = r.U8() != 0; s.tempSpeed = r.U8() != 0;
            s.tempRoom = (int8_t)r.U8(); s.tempShip = (int8_t)r.U8(); s.tempStrength = r.U8();
        }
        s.erosion.resize(r.U8());
        for (ErosionState &e : s.erosion)
        {
            e.room = r.U8(); e.timer = r.U16() / 100.f; e.speed = r.U16() / 1000.f; e.repairMult = r.U8() / 100.f; e.amount = r.U16() / 10.f; e.anim = r.U8() != 0; e.look = r.Str();
        }
        s.lua.resize(r.U8());
        for (LuaObj &o : s.lua)
        {
            o.kind = r.U8(); o.owner = r.U8(); o.index = r.U16();
            if (!LuaReadVal(r, o.val, 1) || o.val.type != LV_TABLE) { s.lua.clear(); r.Fail(); return; }
        }
        s.sysMore.resize(r.U8());
        for (ShipStateData::SysMore &m : s.sysMore)
        {
            m.cap = r.U16(); m.loss = r.U8(); m.divide = r.U8(); m.lockT = r.U16() / 100.f; m.lockGoal = r.U16() / 100.f; m.bonus = r.U8(); m.battery = r.U8();
        }
        s.weaponCharge.resize(r.U8());
        for (std::pair<int, int> &wc : s.weaponCharge) { wc.first = r.U8(); wc.second = r.U8(); }
        s.pmUsed = r.U8(); s.reactor = r.U8(); s.pmCap = r.U16(); s.pmLoss = r.U8(); s.pmDivide = r.U8(); s.pmHacked = r.U8(); s.pmBattery = r.U8(); s.pmBatteryMax = r.U8();
        s.cloakT = RF32(r); s.cloakGoal = RF32(r); s.batteryT = RF32(r); s.batteryGoal = RF32(r);
        s.doorMore.resize(r.U8());
        for (std::pair<int, int> &dm : s.doorMore) { dm.first = r.U8(); dm.second = r.U8(); }
    }

    bool g_fireFallbackLogged = false;

    // Guest: the same squares burn as on the host (by square of the fire grid;
    // until 0.8.7 squares were matched by pixel position, which failed for a
    // square that had never burnt on this copy, and the fire was then lit on
    // some other square of the room).
    void ApplyFires(ShipManager *ship, const std::vector<FireSq> &fires)
    {
        if (fires.empty() && ship->GetFireCount() <= 0) return;
        std::vector<std::vector<Fire>> &grid = ship->fireSpreader.grid;
        std::vector<bool> found(fires.size(), false);
        for (size_t gx = 0; gx < grid.size(); ++gx)
            for (size_t gy = 0; gy < grid[gx].size(); ++gy)
            {
                Fire &sq = grid[gx][gy];
                int want = 0;
                for (size_t i = 0; i < fires.size(); ++i)
                    if (fires[i].x == (int)gx && fires[i].y == (int)gy) { want = fires[i].strength; found[i] = true; break; }
                if (want > 0)
                {
                    if (sq.fDamage <= 0.f) sq.Spread(); // lights it
                    sq.fDamage = (float)want;
                }
                else if (sq.fDamage > 0.f) sq.fDamage = 0.f;
            }
        for (size_t i = 0; i < fires.size(); ++i)
            if (!found[i] && !g_fireFallbackLogged)
            {
                g_fireFallbackLogged = true;
                char b[160];
                snprintf(b, sizeof(b), "guest: the host has a fire on grid square %d,%d and our copy of the ship has no such square", fires[i].x, fires[i].y);
                Net().Note(b);
            }
    }

    // Guest: the same rooms erode as on the host, as far and as fast. Our own
    // copies of weapons never start an erosion (their custom damage is
    // stripped), so this is the only way one starts or ends here.
    std::set<int> g_erosionNoted;
    void ApplyErosion(ShipManager *ship, int shipId, const std::vector<ErosionState> &want)
    {
        for (size_t i = 0; i < ship->ship.vRoomList.size(); ++i)
        {
            Room *room = ship->ship.vRoomList[i];
            Room_Extend *rx = room ? RM_EX(room) : nullptr;
            if (!rx) continue;
            const ErosionState *e = nullptr;
            for (const ErosionState &w : want) if (w.room == (int)i) { e = &w; break; }
            if (!e)
            {
                if (rx->erosion.timer > 0.f || rx->erosion.anim) rx->StopErosion();
                continue;
            }
            bool starting = rx->erosion.timer <= 0.f;
            rx->erosion.timer = e->timer;
            rx->erosion.speed = e->speed;
            rx->erosion.systemRepairMultiplier = e->repairMult;
            rx->erosion.amount = e->amount;
            // The look: the erosion animation of the weapon the host names
            // (see ErosionLook), else the default erosion effect's.
            if (e->anim && !rx->erosion.anim)
            {
                RoomAnimDef *def = nullptr;
                CustomWeaponDefinition *wd = !e->look.empty() && CustomWeaponManager::instance ? CustomWeaponManager::instance->GetWeaponDefinition(e->look) : nullptr;
                if (wd && wd->customDamage) def = wd->customDamage->erosionEffect.animation;
                if (!def) def = ErosionEffect::defaultErosionEffect.animation;
                if (def) rx->erosion.anim = new RoomAnim(*def, room);
            }
            if (starting && g_erosionNoted.insert(shipId * 1000 + (int)i).second)
                Net().Note("room: guest ship " + std::to_string(shipId) + " room " + std::to_string(i) + " erodes on the host - same here");
        }
    }

    // Guest: the scripts' object tables hold what the host's hold. An object
    // the host listed before and no longer lists has an empty table there.
    std::map<uint32_t, LuaVal> g_luaApplied[2]; // per local ship: (kind, owner, index) -> what we last wrote
    void ApplyLua(ShipManager *ship, int shipId, const ShipStateData &s)
    {
        std::map<uint32_t, LuaVal> &applied = g_luaApplied[shipId & 1];
        if (s.lua.empty() && applied.empty()) return;
        auto resolve = [&](uint8_t kind, uint8_t owner, uint16_t index) -> void *
        {
            if (kind == LO_SHIP) return ship;
            if (kind == LO_SYSTEM) { size_t k = 0; for (ShipSystem *sys : ship->vSystemList) if (sys && k++ == index) return sys; return nullptr; }
            if (kind == LO_ROOM) return index < ship->ship.vRoomList.size() ? ship->ship.vRoomList[index] : nullptr;
            if (kind == LO_WEAPON) return WeaponAt(ship, index < ARTILLERY_BASE ? index : -1);
            if (kind == LO_DRONE)
            {
                DroneSystem *ds = ship->droneSystem;
                Drone *d = ds && index < ds->drones.size() ? ds->drones[index] : nullptr;
                return d && !IsCrewDroneType(d->type) ? static_cast<SpaceDrone*>(d) : nullptr;
            }
            if (kind == LO_CREW)
            {
                CrewMember *c = IdsFor(Mirror(owner) & 1).Find(index);
                return c && CrewOnShip(shipId, c) && !c->IsDrone() ? c : nullptr;
            }
            return nullptr;
        };
        std::map<uint32_t, LuaVal> now;
        for (const LuaObj &o : s.lua) now[((uint32_t)o.kind << 24) | ((uint32_t)o.owner << 16) | o.index] = o.val;
        for (const auto &kv : applied)
            if (!now.count(kv.first))
            {
                LuaVal empty;
                empty.type = LV_TABLE;
                if (void *obj = resolve((uint8_t)(kv.first >> 24), (uint8_t)(kv.first >> 16), (uint16_t)kv.first)) LuaApply(obj, empty);
            }
        for (const auto &kv : now)
            if (void *obj = resolve((uint8_t)(kv.first >> 24), (uint8_t)(kv.first >> 16), (uint16_t)kv.first)) LuaApply(obj, kv.second);
        if (!now.empty() && applied.empty() && g_luaNoted < 4)
        {
            ++g_luaNoted;
            Net().Note("lua: guest ship " + std::to_string(shipId) + " takes the host's script state for " + std::to_string(now.size()) + " object(s)");
        }
        applied.swap(now);
    }

    void ApplyBreaches(ShipManager *ship, const std::vector<Point> &want)
    {
        std::vector<Repairable*> have = ship->ship.GetHullBreaches(true);
        for (Repairable *b : have)
        {
            bool keep = false;
            for (const Point &p : want) if (p.x == b->pLoc.x && p.y == b->pLoc.y) { keep = true; break; }
            if (!keep) b->fDamage = 0.f;
        }
        for (const Point &p : want)
        {
            bool exists = false;
            for (Repairable *b : have) if (p.x == b->pLoc.x && p.y == b->pLoc.y) { exists = true; break; }
            if (!exists)
            {
                // Breach positions are pixels; BreachSpecificHull wants grid
                // squares (guest never showed breaches - tested 2026-12-02).
                Point g = ShipGraph::TranslateToGrid(p.x, p.y);
                ship->ship.BreachSpecificHull(g.x, g.y);
            }
        }
    }

    // ------------------------------------------------------------ guest: crew

    bool RosterAcked(); // guest: the host has our roster (in the frame being shown)
    struct FrameCrewInfo { std::set<uint16_t> wanted[2], waiting[2]; bool hasClone[2] = { false, false }; uint16_t cloningId[2] = { 0, 0 }; }; // by local owner: listed alive by the host / waiting for the host's clone bay
    bool IsArmed(ProjectileFactory *pf);

    void GuestKillCrew(CrewMember *c, int shipId, CrewIds &ids)
    {
        ids.Forget(c);
        c->health.first = 0.f; // FTL's own crew update sees it and plays the death
        c->clone_ready = false;
        g_zombies.push_back(Zombie{c, shipId, pvp::NowMs()});
    }

    void GuestZombies()
    {
        uint64_t now = pvp::NowMs();
        for (size_t i = 0; i < g_zombies.size();)
        {
            Zombie &z = g_zombies[i];
            if (!CrewOnShip(z.shipId, z.crew)) { g_zombies.erase(g_zombies.begin() + i); continue; }
            z.crew->clone_ready = false;
            z.crew->health.first = 0.f;
            if (!z.crew->bDead && now - z.since > 300) z.crew->Kill(true);
            if (z.crew->bDead && now - z.since > 2500)
            {
                z.crew->bOutOfGame = true;
                g_zombies.erase(g_zombies.begin() + i);
                continue;
            }
            ++i;
        }
    }

    bool IsZombie(CrewMember *c)
    {
        for (const Zombie &z : g_zombies) if (z.crew == c) return true;
        return false;
    }

    // ---- guest: crew that died on the host and are coming back through its clone bay
    std::map<CrewMember*, uint64_t> g_cloneDying;   // told to die here, clone allowed
    std::set<int> g_cloneNoted;
    std::map<uint16_t, uint64_t> g_cloneLate[2];     // per local owner: host has them back, our clone bay hasn't finished
    int g_crewProblems = 0;

    bool InFactory(CrewMember *c)
    {
        CrewMemberFactory *cf = G_->GetCrewFactory();
        return cf && std::find(cf->crewMembers.begin(), cf->crewMembers.end(), c) != cf->crewMembers.end();
    }

    // Guest: a crew member is on another ship now (teleporter, boarding pod).
    // Same steps as FTL's own arrival (CompleteShip::OnLoop: SetCurrentShip +
    // ShipManager::AddCrewMember), plus the beam-in animation.
    void GuestMoveCrew(CrewMember *c, int toShip, int room)
    {
        ShipManager *from = G_->GetShipManager(c->currentShipId);
        ShipManager *to = G_->GetShipManager(toShip);
        if (!to || from == to) return;
        if (room < 0 || room >= (int)to->ship.vRoomList.size()) room = 0;
        char b[200];
        snprintf(b, sizeof(b), "crew: guest moves %s (owner ship %d) from ship %d to ship %d room %d - the host's is there", c->species.c_str(), c->iShipId,
                 c->currentShipId, toShip, room);
        Net().Note(b);
        c->EmptySlot();
        if (from) from->vCrewList.erase(std::remove(from->vCrewList.begin(), from->vCrewList.end(), c), from->vCrewList.end());
        c->SetCurrentShip(toShip);
        to->AddCrewMember(c, room);
        c->StartTeleportArrive();
    }

    // Guest: a crew member our own copy is beaming somewhere (a teleport ability
    // or the teleporter put it in a CompleteShip's leaving / arriving party: in
    // no ship's crew list until it lands). The host's frame already has it
    // aboard: take it out of the party and put it there now, keeping its
    // number. Until 0.15.1 the guest took it for lost, added a second one where
    // the host has it, and the first landed later as an extra with no number -
    // the duplicate crew of the 2026-12-03 play-test (Maxim x2, the Queen).
    bool GuestTakeFromParty(CrewMember *c, int toShip, int room)
    {
        WorldManager *world = G_->GetWorld();
        CompleteShip *cs[2] = { world ? world->playerShip : nullptr, world && world->playerShip ? world->playerShip->enemyShip : nullptr };
        bool found = false;
        for (CompleteShip *s : cs)
        {
            if (!s) continue;
            for (std::vector<CrewMember*> *party : { &s->arrivingParty, &s->leavingParty })
            {
                auto it = std::find(party->begin(), party->end(), c);
                if (it != party->end()) { party->erase(it); found = true; }
            }
        }
        // ...or nowhere at all: our copy played the host's beam-out (StartTeleport) and FTL took it off its ship
        // with no ship to go to (currentShipId -1, in no crew list - seen 2026-12-04 in a test: the guest's two
        // boarders were in the factory twice, the old ones with ship -1, and showed as extra crew boxes).
        if (!found && c->currentShipId < 0 && !CrewOnShip(0, c) && !CrewOnShip(1, c)) found = true;
        ShipManager *to = G_->GetShipManager(toShip);
        if (!found || !to) return false;
        if (room < 0 || room >= (int)to->ship.vRoomList.size()) room = 0;
        for (int s = 0; s < 2; ++s)
            if (ShipManager *sm = G_->GetShipManager(s)) sm->vCrewList.erase(std::remove(sm->vCrewList.begin(), sm->vCrewList.end(), c), sm->vCrewList.end());
        c->EmptySlot();
        c->SetCurrentShip(toShip);
        to->AddCrewMember(c, room);
        c->StartTeleportArrive();
        char b[200];
        snprintf(b, sizeof(b), "crew: guest's %s (owner ship %d) was still beaming on our copy - put aboard ship %d room %d now, where the host has it", c->species.c_str(), c->iShipId, toShip, room);
        Net().Note(b);
        return CrewOnShip(toShip, c);
    }

    // Guest: the host has a crew-shaped drone aboard `toShip` and our copy of
    // that drone hasn't put its own there. Do what FTL does when one comes
    // aboard (SetCurrentShip + ShipManager::AddCrewMember, as for any arrival).
    std::map<uint16_t, uint64_t> g_droneCrewLate[2];
    bool GuestBoardDroneCrew(CrewMember *c, int owner, int slot, int toShip, int room)
    {
        ShipManager *own = G_->GetShipManager(owner), *to = G_->GetShipManager(toShip);
        DroneSystem *ds = own ? own->droneSystem : nullptr;
        Drone *d = ds && slot >= 0 && slot < (int)ds->drones.size() ? ds->drones[slot] : nullptr;
        if (!d || !to || DroneCrewOf(d) != c) return false;
        if (room < 0 || room >= (int)to->ship.vRoomList.size()) room = 0;
        if (d->type == DT_BOARDER) static_cast<BoarderPodDrone*>(d)->bDeliveredDrone = true; // the pod has landed
        c->bDead = false;
        c->bOutOfGame = false;
        c->SetCurrentShip(toShip);
        to->AddCrewMember(c, room);
        char b[200];
        snprintf(b, sizeof(b), "crew: guest put crew drone #%u (ship %d slot %d) aboard ship %d room %d - the host's is there and our copy of the drone hadn't delivered it",
                 (unsigned)(DRONE_CREW_ID + slot), owner, slot, toShip, room);
        Net().Note(b);
        return CrewOnShip(toShip, c);
    }

    // Guest: the host no longer lists this crew member anywhere.
    void GuestCrewGone(CrewMember *c, const FrameCrewInfo &info)
    {
        CrewIds &ids = IdsFor(c->iShipId);
        auto it = ids.idOf.find(c);
        bool cloning = it != ids.idOf.end() && info.waiting[c->iShipId].count(it->second);
        uint64_t nowMs = pvp::NowMs();
        // The one the host's clone bay is finishing right now, and ours
        // finished a frame earlier: leave it alone.
        if (cloning && it->second == info.cloningId[c->iShipId] && c->health.first > 0.f && !c->bDead)
        {
            g_cloneDying.erase(c);
            return;
        }
        // With a clone bay on that ship, give the host a moment to queue the
        // dead crew member for cloning before deciding it is gone for good.
        auto dying = g_cloneDying.find(c);
        if (!cloning && info.hasClone[c->iShipId] && (dying == g_cloneDying.end() || nowMs - dying->second < 600))
        {
            c->health.first = 0.f;
            if (dying == g_cloneDying.end()) g_cloneDying[c] = nowMs;
            return;
        }
        if (!cloning)
        {
            g_cloneDying.erase(c);
            Net().Note("crew: guest's " + c->species + " (owner ship " + std::to_string(c->iShipId) + ") is gone on the host - dies here");
            GuestKillCrew(c, c->currentShipId, ids);
            return;
        }
        // Dies here too, and comes back through our copy of the clone bay
        // (FTL's own death, clone-bay animation and revival).
        c->health.first = 0.f;
        auto d = g_cloneDying.find(c);
        if (d == g_cloneDying.end()) d = g_cloneDying.insert(std::make_pair(c, nowMs)).first;
        if (g_cloneNoted.insert(it->second + (c->iShipId << 16)).second)
        {
            Net().Note("crew: guest's " + c->species + " #" + std::to_string(it->second) + " died on the host and waits for its clone bay - same here");
        }
        else if (!c->bDead && pvp::NowMs() - d->second > 300) c->Kill(false);
    }

    void GuestWriteCrew(CrewMember *c, ShipManager *ship, const RemoteCrew &rc, const ShipStateData *b, float alpha)
    {
        // The host's is another race now (an ability or effect transformed
        // it): transform ours the same way, through Hyperspace's own call.
        if (!c->IsDrone() && !rc.species.empty() && rc.species != c->species)
        {
            std::string was = c->species;
            CrewMember_Extend *tex = CM_EX(c);
            static std::set<std::pair<CrewMember*, std::string>> failed;
            if (tex && !failed.count(std::make_pair(c, rc.species)))
            {
                g_applyingState = true;
                bool ok = tex->TransformRace(rc.species);
                g_applyingState = false;
                if (!ok || c->species != rc.species) { failed.insert(std::make_pair(c, rc.species)); ++g_crewProblems; }
                Net().Note("crew: guest's #" + std::to_string(rc.id) + " " + was + " is a " + rc.species + " on the host - " + (c->species == rc.species ? "transformed here" : "COULDN'T TRANSFORM OURS"));
            }
        }
        if (!c->IsDrone()) DressCrew(c, rc);
        c->health.second = rc.maxHealth;
        c->health.first = rc.health;

        float x = rc.x, y = rc.y;
        if (b && alpha > 0.f)
            for (const RemoteCrew &rb : b->crew)
                if (rb.id == rc.id && rb.owner == rc.owner)
                {
                    // A jump (teleport, clone) is not a walk.
                    if (std::fabs(rb.x - rc.x) < 40.f && std::fabs(rb.y - rc.y) < 40.f)
                    {
                        x = rc.x + (rb.x - rc.x) * alpha;
                        y = rc.y + (rb.y - rc.y) * alpha;
                    }
                    break;
                }
        c->x = x;
        c->y = y;
        c->goal_x = x;
        c->goal_y = y;
        c->x_destination = x;
        c->y_destination = y;
        c->speed_x = 0.f;
        c->speed_y = 0.f;
        if (rc.room >= 0 && rc.room < (int)ship->ship.vRoomList.size())
        {
            // The square it is going to is a square of the room it is going
            // to. Until protocol 24 the guest only knew the room the crew
            // member was IN and put the destination square's number into that
            // room: while it walked to another room, FTL's green destination
            // square (CrewMember::OnRenderPath, FTLGame.exe 0x470c70, drawn at
            // currentSlot.worldLocation) lit a square of the room it was
            // leaving (Robert, 0.11.0).
            int dr = (rc.destRoom >= 0 && rc.destRoom < (int)ship->ship.vRoomList.size()) ? rc.destRoom : rc.room;
            c->iRoomId = rc.room;
            c->currentSlot.roomId = dr;
            c->currentSlot.slotId = rc.slot;
            // ... and the point that square is at, so "has it arrived"
            // (AtFinalGoal) means on our copy what it means on the host's.
            if (Room *rm = ship->ship.vRoomList[dr])
            {
                int rw = rm->rect.w / 35;
                if (rw > 0 && rc.slot >= 0 && rc.slot < rw * (rm->rect.h / 35))
                {
                    c->currentSlot.worldLocation.x = rm->rect.x + (rc.slot % rw) * 35 + 17;
                    c->currentSlot.worldLocation.y = rm->rect.y + (rc.slot / rw) * 35 + 17;
                }
            }
        }
        if (c->crewAnim && (rc.flags & CF_ANIM))
        {
            AnimState st;
            st.pos = Pointf(x, y);
            st.flags = rc.flags;
            st.direction = rc.direction;
            st.subDirection = rc.subDirection;
            st.moveDirection = rc.moveDirection;
            st.target = Pointf(rc.aimX, rc.aimY);
            st.exact = (rc.flags2 & CF2_EXACT) != 0;
            g_anim[c->crewAnim] = st;
        }

        bool mind = (rc.flags2 & CF2_MIND) != 0;
        if (c->bMindControlled != mind)
        {
            c->SetMindControl(mind);
            Net().Note("crew: guest shows " + c->species + " #" + std::to_string(rc.id) + (mind ? " mind controlled" : " released from mind control"));
        }
        c->fStunTime = rc.stun;

        if (!c->IsDrone())
        {
            CrewMember_Extend *ex = CM_EX(c);
            for (size_t k = 0; ex && k < rc.powers.size() && k < ex->crewPowers.size(); ++k)
            {
                ActivatedPower *pw = ex->crewPowers[k];
                if (!pw) continue;
                pw->powerCooldown.second = rc.powers[k].cdMax;
                pw->powerCooldown.first = rc.powers[k].cd;
                pw->temporaryPowerDuration.second = rc.powers[k].durMax;
                pw->temporaryPowerDuration.first = rc.powers[k].dur;
                pw->powerCharges.first = rc.powers[k].charges;
            }
        }

        // Stat boost animations (0.10). Boosts from what a ship is (augments,
        // crew auras, rooms) our copy works out itself. Timed ones a weapon
        // hit or a host-side script gave never happen here (our copies of
        // weapons carry no crew effects), so their animation is given to our
        // copy as a timed boost of the same definition, and ended when the
        // host's has ended. What the boost does to the crew member's stats
        // only matters on the host.
        CrewAnimation_Extend *aex = c->crewAnim ? CMA_EX(c->crewAnim) : nullptr;
        CrewMember_Extend *bex = CM_EX(c);
        if (aex && bex)
        {
            const std::vector<uint32_t> &want = rc.boostAnims;
            for (uint32_t id : want)
            {
                if (aex->boostAnim.count(id) || id >= StatBoostDefinition::statBoostDefs.size()) continue;
                StatBoostDefinition *def = StatBoostDefinition::statBoostDefs[id];
                if (!def || def->boostAnim.empty()) continue;
                bool have = false;
                for (const StatBoost &sb : bex->timedStatBoosts[def->stat]) if (sb.def == def) { have = true; break; }
                if (have) continue;
                StatBoost sb(def);
                sb.crewSourceId = -1;
                sb.sourceShipId = c->iShipId;
                sb.timerHelper = TimerHelper(false);
                sb.timerHelper.Start(def->duration > 0.f ? def->duration : 5.f);
                bex->timedStatBoosts[def->stat].push_back(sb);
            }
            for (auto &kv : bex->timedStatBoosts)
                kv.second.erase(std::remove_if(kv.second.begin(), kv.second.end(), [&want](const StatBoost &sb)
                                {
                                    return sb.def && !sb.def->boostAnim.empty() && std::find(want.begin(), want.end(), (uint32_t)sb.def->realBoostId) == want.end();
                                }), kv.second.end());
        }
    }

    // Guest: both ships' crew are exactly the host's. Who exists and which
    // ship they are aboard comes from the host (by owner + crew number);
    // where they stand, their health and what their animation shows are
    // written every frame.
    void GuestCrewAll(const ShipStateData *a, const ShipStateData *b, float alpha) // a, b: both ships' state, host numbering
    {
        ShipManager *ships[2] = { G_->GetShipManager(0), G_->GetShipManager(1) };
        if (!ships[0] || !ships[1]) return;
        RegisterDroneCrew(ships[0], g_ownIds);
        RegisterDroneCrew(ships[1], g_theirIds);

        std::set<CrewMember*> live;
        for (int s = 0; s < 2; ++s)
            for (CrewMember *c : ships[s]->vCrewList) if (c && !c->bOutOfGame) live.insert(c);

        FrameCrewInfo info; // by local owner
        for (int hs = 0; hs < 2; ++hs)
        {
            // (a crew member the host lists with no health is dying there, not back)
            for (const RemoteCrew &rc : a[hs].crew) if (rc.health > 0.f) info.wanted[Mirror(rc.owner) & 1].insert(rc.id);
            for (uint16_t id : a[hs].cloneWaiting) info.waiting[Mirror(hs)].insert(id);
            info.hasClone[Mirror(hs)] = a[hs].hasClone;
            info.cloningId[Mirror(hs)] = a[hs].cloningId;
        }
        // Our own crew follow the host only once it has our roster (it starts
        // from a generated crew; taking that would replace our real crew).
        bool rosterOk[2] = { RosterAcked(), true };
        uint64_t now = pvp::NowMs();
        std::set<CrewMember*> claimed;

        for (int hs = 0; hs < 2; ++hs)
        {
            int localShip = Mirror(hs);
            ShipManager *ship = ships[localShip];
            if (ship->bDestroyed) continue; // a wreck's crew die with it, locally
            const ShipStateData *nextShip = b ? &b[hs] : nullptr;
            for (const RemoteCrew &rc : a[hs].crew)
            {
                int owner = Mirror(rc.owner) & 1;
                CrewIds &ids = IdsFor(owner);
                CrewMember *c = ids.Find(rc.id);
                if (c && !live.count(c))
                {
                    // The host's is still dying (it is listed with no health
                    // until its animation ends); ours already has.
                    if (rc.health <= 0.f) continue;
                    if (IsDroneCrewId(rc.id))
                    {
                        // A crew-shaped drone (repair / battle drone, the boarder
                        // a pod delivers). Our own copy of the drone normally puts
                        // it aboard by itself (FTL's deployment, the pod landing);
                        // if it hasn't after a moment, the host's word is enough.
                        uint64_t &since = g_droneCrewLate[owner][rc.id];
                        if (!since) since = now;
                        int hostOwner = rc.owner & 1, slot = rc.id - DRONE_CREW_ID;
                        bool hostOut = slot < (int)a[hostOwner].drones.size() && !(a[hostOwner].drones[slot].flags & DF_DEAD);
                        if (now - since < 500 || !hostOut || CrewOnShip(0, c) || CrewOnShip(1, c) || !GuestBoardDroneCrew(c, owner, slot, localShip, rc.room)) continue;
                        live.insert(c);
                        goto have_crew;
                    }
                    // Ours is mid-teleport on our copy: put it where the host has it.
                    if (!c->bDead && GuestTakeFromParty(c, localShip, rc.room))
                    {
                        live.insert(c);
                        goto have_crew;
                    }
                    // Ours is dead and in our clone bay's queue: it will be
                    // back in a moment through FTL's own cloning.
                    bool pending = InFactory(c) && c->bDead && c->clone_ready;
                    if (pending)
                    {
                        auto late = g_cloneLate[owner].find(rc.id);
                        if (late == g_cloneLate[owner].end()) { g_cloneLate[owner][rc.id] = now; continue; }
                        if (now - late->second < 1500) continue;
                        Net().Note("crew: guest's clone bay didn't bring back #" + std::to_string(rc.id) + " in time - adding it like the host's");
                        c->clone_ready = false;
                        c->bOutOfGame = true;
                    }
                    g_cloneLate[owner].erase(rc.id);
                    ids.byId.erase(rc.id);
                    ids.idOf.erase(c);
                    c = nullptr;
                }
            have_crew:
                if (c && IsDroneCrewId(rc.id)) g_droneCrewLate[owner].erase(rc.id);
                if (c && (IsZombie(c) || claimed.count(c))) c = nullptr;
                if (c) g_cloneLate[owner].erase(rc.id);
                if (!c)
                {
                    if (!rosterOk[owner] || rc.health <= 0.f) continue;
                    if (IsDroneCrewId(rc.id) || (rc.flags2 & CF2_DRONE))
                    {
                        // Made by our own copy of the drone (when it deploys / its pod lands).
                        if (++g_crewProblems <= 5) Net().Note("crew: host has crew drone #" + std::to_string(rc.id) + " aboard ship " + std::to_string(hs) + ", our copy of that drone hasn't made one (yet)");
                        continue;
                    }
                    // A number we don't know yet: a crew member of ours that
                    // nobody has claimed (same owner, race, room)...
                    // (first one standing in the same room, else any of that race:
                    // FTL places a generated crew in different rooms on each copy)
                    for (int pass = 0; pass < 2 && !c; ++pass)
                        for (CrewMember *cand : ship->vCrewList)
                        {
                            if (!cand || !live.count(cand) || claimed.count(cand) || IsZombie(cand) || cand->bDead || cand->IsDrone()) continue;
                            if (cand->iShipId != owner || cand->species != rc.species || (pass == 0 && cand->iRoomId != rc.room)) continue;
                            auto it = ids.idOf.find(cand);
                            if (it != ids.idOf.end() && info.wanted[owner].count(it->second)) continue; // someone else's
                            c = cand;
                            break;
                        }
                    // ...or a new one (cloned without our clone bay, spawned by an ability or event).
                    if (!c)
                    {
                        c = ship->AddCrewMemberFromString("", rc.species, owner != localShip, rc.room, true, rc.male);
                        if (!c) continue;
                        live.insert(c);
                        char bb[200];
                        snprintf(bb, sizeof(bb), "crew: guest added %s #%u (owner ship %d) aboard ship %d - the host has one%s", rc.species.c_str(), rc.id, owner,
                                 localShip, c->iShipId != owner ? " [OWNER MISMATCH]" : "");
                        Net().Note(bb);
                    }
                    ids.Set(rc.id, c);
                }
                claimed.insert(c);
                if (c->currentShipId != localShip) GuestMoveCrew(c, localShip, rc.room);
                GuestWriteCrew(c, ship, rc, nextShip, alpha);
            }
        }

        // Anyone left over isn't on the host any more.
        for (int s = 0; s < 2; ++s)
        {
            if (ships[s]->bDestroyed) continue;
            std::vector<CrewMember*> list = ships[s]->vCrewList;
            for (CrewMember *c : list)
            {
                if (!c || c->bOutOfGame || c->bDead || claimed.count(c) || IsZombie(c) || c->IsDrone()) continue;
                if ((c->iShipId != 0 && c->iShipId != 1) || !rosterOk[c->iShipId]) continue;
                GuestCrewGone(c, info);
            }
        }
        for (auto it = g_cloneDying.begin(); it != g_cloneDying.end();)
        {
            if (claimed.count(it->first) || !InFactory(it->first)) it = g_cloneDying.erase(it);
            else ++it;
        }

        // Clone bays: bring back the one the host's is bringing back, at its pace.
        for (int hs = 0; hs < 2; ++hs)
        {
            int localShip = Mirror(hs);
            CloneSystem *cs = ships[localShip]->cloneSystem;
            const ShipStateData &st = a[hs];
            CrewMemberFactory *cf = G_->GetCrewFactory();
            if (!cs || !st.hasClone || !cf) continue;
            CrewIds &ids = IdsFor(localShip);
            // Who waits for a clone bay is "dead and clone_ready", whatever
            // bOutOfGame says (CrewMemberFactory::GetCloneReadyList, FTLGame.exe
            // 0x45d9d0: GetDead and crew+0x53c; a dead crew member is out of
            // the game either way - seen 2026-12-02: dead=1 oog=1 ready=1 on the
            // host while its bay counted). Until 0.10.0 this asked for "not out
            // of the game", so the host never listed anyone as waiting, our
            // bay never ran, and the clone arrived as a new crew member.
            bool anyBack = false, anyWait = false;
            for (int pass = 0; pass < 2; ++pass)
                for (CrewMember *c : cf->crewMembers)
                {
                    if (!c || c->iShipId != localShip || !c->bDead || c->IsDrone() || IsZombie(c)) continue;
                    auto it = ids.idOf.find(c);
                    uint16_t id = it == ids.idOf.end() ? 0 : it->second;
                    bool waits = id && info.waiting[localShip].count(id);
                    bool back = id && info.wanted[localShip].count(id);
                    if (pass == 0) { anyBack = anyBack || back; anyWait = anyWait || waits; continue; }
                    // The one the host has back comes out of ours first; else whoever waits.
                    c->clone_ready = anyBack ? back : waits;
                }
            // Our bay counts at the host's pace and never finishes before the
            // host's has (the host then lists the clone as alive: "back").
            if (anyBack && cs->fTimeToClone >= 0.f) cs->fTimeToClone = cs->fTimeGoal;
            else if (anyWait && st.cloneT >= 0.f && cs->fTimeToClone >= 0.f)
            {
                cs->fTimeGoal = st.cloneGoal;
                cs->fTimeToClone = std::min(st.cloneT, std::max(0.f, st.cloneGoal - 0.1f));
            }
        }
    }

    // ------------------------------------------------------------ guest: ship state

    std::set<int> g_droneNoted; // problems logged once per (ship, slot, kind)
    void DroneNote(int shipId, int slot, int kind, const std::string &text)
    {
        if (!g_droneNoted.insert(shipId * 10000 + slot * 10 + kind).second) return;
        Net().Note("drone: guest ship " + std::to_string(shipId) + " slot " + std::to_string(slot) + ": " + text);
    }

    // Guest: one drone is what the host's is. Powering goes through FTL's
    // own switch (so it launches / docks / spawns its crew drone with FTL's
    // animation); where it is and where it points is written every frame.
    void ApplyDrone(ShipManager *ship, int shipId, int slot, Drone *d, const DroneState &st, const DroneState *next, float alpha, bool controls)
    {
        bool hackDrone = (st.flags & DF_HACKDRONE) != 0;
        bool wantPowered = (st.flags & DF_POWERED) != 0, wantDeployed = (st.flags & DF_DEPLOYED) != 0, wantDead = (st.flags & DF_DEAD) != 0;
        if (!hackDrone && controls)
        {
            if (wantPowered && !d->powered)
            {
                // FTL's switch checks the drone system's free bars and the
                // drone parts, and both already hold the host's values from
                // after its switch (seen 2026-12-02: the second drone refused).
                // Give it room for the call, then put the host's values back.
                // The reactor's count of bars in use is the host's too (protocol 21).
                DroneSystem *dsys = ship->droneSystem;
                PowerManager *dpm = PowerManager::GetPowerManager(ship->iShipId);
                int bars = dsys ? dsys->powerState.first : 0, parts = dsys ? dsys->drone_count : 0, used = dpm ? dpm->currentPower.first : 0;
                if (dsys) { dsys->powerState.first = 0; dsys->drone_count = std::max(parts, 1); }
                if (dpm) dpm->currentPower.first = 0;
                g_applyingState = true;
                ship->PowerDrone(d, -1, false, true);
                g_applyingState = false;
                if (dsys) { dsys->powerState.first = bars; dsys->drone_count = parts; }
                if (dpm) dpm->currentPower.first = used;
                if (!d->powered) DroneNote(shipId, slot, 1, "the host's is powered, ours refuses to power up");
            }
            else if (!wantPowered && d->powered)
            {
                ship->DePowerDrone(d, false);
                // FTL's switch first takes the drone's bars off the drone system
                // (DroneSystem::DePowerDrone 0x611630) and gives up when there are
                // none: the system already holds the host's bars from after its
                // switch (seen 2026-12-03: the host's drone stayed lit on the guest).
                if (d->powered) d->SetPowered(false);
            }
        }
        if (wantDead && !d->bDead && d->deployed)
        {
            d->BlowUp(false);
            Net().Note("drone: guest ship " + std::to_string(shipId) + " slot " + std::to_string(slot) + " destroyed on the host - blown up here");
        }
        if (!wantDead && wantDeployed && !d->deployed && !hackDrone && controls) DroneNote(shipId, slot, 2, "the host's is out, ours didn't deploy");
        if (!wantDeployed && !wantPowered && !wantDead && d->deployed && !d->bDead && !hackDrone && controls)
        {
            // Ours went out (the player's click is applied here at once) but
            // the host's didn't, or the host's was taken back in.
            d->SetDeployed(false);
            Net().Note("drone: guest ship " + std::to_string(shipId) + " slot " + std::to_string(slot) + " is not out on the host - taken back in here");
        }
        d->iHackLevel = st.hack;
        if (wantDead && d->bDead) d->destroyedTimer = st.destroyed; // rebuilt when the host's is
        if (!wantDead && d->bDead && wantDeployed) DroneNote(shipId, slot, 4, "ours is destroyed, the host's isn't (FTL rebuilds ours when its timer ends)");
        if (!(st.flags & DF_SPACE) || IsCrewDroneType(d->type) || !d->deployed) return;

        SpaceDrone *sd = static_cast<SpaceDrone*>(d);
        float x = st.x, y = st.y;
        if (next && (next->flags & DF_SPACE) && next->space == st.space && alpha > 0.f && std::fabs(next->x - st.x) < 200.f && std::fabs(next->y - st.y) < 200.f)
        {
            x += (next->x - st.x) * alpha;
            y += (next->y - st.y) * alpha;
        }
        int space = Mirror(st.space);
        sd->lastLocation = sd->currentSpace == space ? sd->currentLocation : Pointf(x, y);
        sd->currentLocation = Pointf(x, y);
        sd->currentSpace = space;
        sd->destinationSpace = Mirror(st.dest);
        sd->pointTarget = Pointf(st.tx, st.ty);
        sd->aimingAngle = st.aim;
        sd->current_angle = st.angle;
        sd->weaponCooldown = st.cd;
        sd->ionStun = st.stun;
        if (d->type == DT_COMBAT) static_cast<CombatDrone*>(sd)->heading = st.heading;
        if (hackDrone)
        {
            HackingDrone *h = static_cast<HackingDrone*>(sd);
            if (st.flags & DF_ARRIVED)
            {
                // The host's has landed: ours lands there, the way FTL lands it
                // (HackingDrone::OnLoop 0x44e9ca-0x44ea52: the point it holds on to,
                // it stops where it is, and its arm starts to unfold). Until 0.10.0
                // only the flag was set: no landing point and no unfolding.
                h->finalDestination = Pointf(st.fx, st.fy);
                h->destinationLocation = h->currentLocation;
                if (!h->arrived)
                {
                    h->arrived = true;
                    h->extending.Start(true);
                    Net().Note("drone: guest ship " + std::to_string(shipId) + "'s hacking drone lands where the host's has");
                }
            }
        }
        // (after FTL's own update of our copy, which turns it by its own flight)
        sd->speedVector = Pointf(st.sx, st.sy);
        sd->lastAimingAngle = st.lastAim;
    }

    void ApplyDrones(ShipManager *ship, int shipId, const ShipStateData &s, const ShipStateData *next, float alpha, bool controls)
    {
        DroneSystem *ds = ship->droneSystem;
        HackingSystem *hs = ship->hackingSystem;
        size_t nd = ds ? ds->drones.size() : 0;
        size_t want = s.drones.size();
        size_t hostSlots = want - ((want && (s.drones.back().flags & DF_HACKDRONE)) ? 1 : 0);
        // A ship that just changed (Loadout) differs for as long as that message
        // and the frames after it take; it is a problem when it stays.
        static uint64_t differSince[2] = { 0, 0 };
        uint64_t &since = differSince[shipId == 0 ? 0 : 1];
        if (hostSlots == std::min<size_t>(nd, 32)) since = 0;
        else if (!since) since = pvp::NowMs();
        else if (pvp::NowMs() - since > 2500) DroneNote(shipId, 99, 3, "the host has " + std::to_string(hostSlots) + " drone(s) on this ship, we have " + std::to_string(nd) + " (for over 2.5 s)");
        for (size_t i = 0; i < nd && i < hostSlots; ++i)
        {
            if (!ds->drones[i]) continue;
            const DroneState *nx = next && i < next->drones.size() ? &next->drones[i] : nullptr;
            // The opponent's drones always; ours once the host has seen our
            // latest switches (so a click doesn't flicker back).
            ApplyDrone(ship, shipId, (int)i, ds->drones[i], s.drones[i], nx, alpha, controls || shipId != 0);
        }
        if (hs && want && (s.drones.back().flags & DF_HACKDRONE))
        {
            const DroneState *nx = next && next->drones.size() == want ? &next->drones.back() : nullptr;
            ApplyDrone(ship, shipId, 90, &hs->drone, s.drones.back(), nx, alpha, false);
        }
    }

    // Guest: hacking, mind control, teleporter, time dilation show what the
    // host's are doing. Each is started through the same FTL call the player's
    // click ends in, so FTL plays its own launch / effect; the numbers
    // (timers, progress) are then the host's.
    void ApplySystems(ShipManager *ship, int shipId, const ShipStateData &s)
    {
        ShipManager *other = G_->GetShipManager(shipId == 0 ? 1 : 0);
        if (HackingSystem *hs = ship->hackingSystem)
        {
            if (s.hasHack)
            {
                ShipSystem *target = (other && s.hackTarget >= 0) ? other->GetSystem(s.hackTarget) : nullptr;
                bool hostOut = !s.drones.empty() && (s.drones.back().flags & DF_HACKDRONE) && (s.drones.back().flags & DF_DEPLOYED) && !(s.drones.back().flags & DF_DEAD);
                if (target && hostOut && !hs->drone.deployed && !hs->bHacking && !hs->queuedSystem)
                {
                    // What a click on that room does (HackingSystem::StartHacking, FTLGame.exe 0x608020).
                    hs->bArmed = false;
                    hs->queuedSystem = target;
                    Net().Note("hack: guest launches ship " + std::to_string(shipId) + "'s hacking drone at system " + std::to_string(s.hackTarget) + " (the host's is out)");
                }
                // Until ours is out: FTL's launch takes a drone part, and the
                // host's count (already written over ours) may be down to none.
                if (target && hostOut && !hs->drone.deployed && ship->GetDroneCount() < 1) ship->ModifyDroneCount(1 - ship->GetDroneCount());
                if (hs->drone.deployed || !hostOut)
                {
                    if (hs->bHacking != s.hacking)
                        Net().Note("hack: guest ship " + std::to_string(shipId) + " hacking " + (s.hacking ? "starts" : "ends") + " (system " + std::to_string(s.hackTarget) + ")");
                    hs->bHacking = s.hacking;
                    if (s.hacking || !hostOut) hs->currentSystem = target;
                    hs->effectTimer.first = s.hackT1;
                    hs->effectTimer.second = s.hackT2;
                }
            }
        }
        if (MindSystem *ms = ship->mindSystem)
            if (s.hasMind) { ms->controlTimer.first = s.mindT1; ms->controlTimer.second = s.mindT2; }
        if (TeleportSystem *tp = ship->teleportSystem)
            if (s.hasTele) tp->chargeLevel = s.teleCharge;
        if (TemporalSystem_Wrapper *ts = TemporalOf(ship))
        {
            if (s.hasTemporal)
            {
                int inShip = Mirror(s.tempShip);
                if (s.tempOn && !ts->bTurnedOn && s.tempRoom >= 0 && G_->GetShipManager(inShip))
                {
                    // Our copy is already locked by the host's state (the lock is
                    // what running looks like); StartTimeDilation refuses a locked system.
                    int lock = ts->orig->iLockCount;
                    ts->orig->iLockCount = 0;
                    ts->StartTimeDilation(inShip, s.tempRoom, s.tempSpeed);
                    ts->orig->iLockCount = lock;
                    if (ts->bTurnedOn)
                        Net().Note("temporal: guest ship " + std::to_string(shipId) + " time dilation on ship " + std::to_string(inShip) + " room " + std::to_string(s.tempRoom));
                }
                else if (!s.tempOn && ts->bTurnedOn) ts->StopTimeDilation();
            }
        }
    }

    // Guest: who mans what is the host's. FTL works manning out again in every
    // update (ShipManager::UpdateCrewmembers, FTLGame.exe 0x49ee10: it clears
    // bManned / iActiveManned of every system and lets each crew member claim
    // the station it stands on, CrewMember::SetCurrentSystem 0x46e210) and
    // then uses the result in the same update: ShipManager::CheckVision
    // (0x491620) asks the sensors for GetEffectivePower (0x615390: power +
    // bonus + battery + 1 when manned) to decide whether the other ship's
    // rooms are shown. Our crew aren't run by our copy (no walking, no
    // repairs: SetCurrentSystem refuses a crew member with a repair target,
    // crew+0x68, which our copy never clears), so our own result was often
    // "unmanned" and sensors manned to level 2 didn't reveal the opponent on
    // the guest. Written after our frame only, the host's value was gone
    // again before FTL looked at it.
    std::map<std::pair<int, int>, int> g_manDiff; // (ship, system label) -> last local-vs-host difference logged
    void GuestApplyManning(ShipManager *ship, const ShipStateData &s, bool note)
    {
        for (size_t si = 0; si < s.systems.size(); ++si)
        {
            const SysState &st = s.systems[si];
            ShipSystem *sys = SysNth(ship, si, st.type);
            if (!sys) continue;
            int level = st.manned >> 1;
            if (note)
            {
                int diff = (sys->iActiveManned << 8) | level;
                int &last = g_manDiff[std::make_pair(ship->iShipId, (int)si)];
                if (sys->iActiveManned != level && last != diff)
                {
                    last = diff;
                    Net().Note("manning: guest's own copy of ship " + std::to_string(Mirror(ship->iShipId)) + " had system " + std::to_string(st.type) +
                               " manned at " + std::to_string(sys->iActiveManned) + ", the host says " + std::to_string(level) + " - the host's is used");
                }
                else if (sys->iActiveManned == level) last = 0;
            }
            sys->bManned = (st.manned & 1) != 0;
            sys->iActiveManned = level;
        }
    }

    // Guest: write a host ship's state over our copy. `controls` = also take
    // the player-controlled parts (power, weapon power/autofire, doors): always
    // for the opponent's ship; for our own only once the host has seen our
    // latest Intent, so our own clicks don't flicker back.
    void ApplyShipState(ShipManager *ship, int shipId, const ShipStateData &s, const ShipStateData *next, float alpha, bool controls, CrewIds &ids)
    {
        // A destroyed ship is past syncing: its crew die locally with it, and
        // mirroring them would re-add crew to the wreck (seen 2026-12-02).
        if (ship->bDestroyed) return;
        ship->ship.hullIntegrity.second = s.maxHull;
        ship->ship.hullIntegrity.first = s.hull;

        GuestApplyManning(ship, s, false);
        for (size_t si = 0; si < s.systems.size(); ++si)
        {
            const SysState &st = s.systems[si];
            ShipSystem *sys = SysNth(ship, si, st.type);
            if (!sys) continue;
            sys->powerState.second = st.maxPower;
            if (controls) sys->powerState.first = st.power;
            sys->healthState.second = st.maxHealth;
            sys->healthState.first = st.health;
            sys->iLockCount = st.lock;
            sys->fRepairOverTime = st.repair;
            sys->fDamageOverTime = st.damage;
            sys->iHackEffect = st.hack & 0x7f;
            sys->bUnderAttack = (st.hack & 0x80) != 0;
        }

        if (Shields *sh = ship->shieldSystem)
        {
            sh->shields.power.second = s.maxLayers;
            sh->shields.power.first = s.layers;
            sh->shields.power.super.second = s.superMax;
            sh->shields.power.super.first = s.superUp;
            sh->shields.charger = s.charge;
        }

        if (ship->oxygenSystem && ship->oxygenSystem->oxygenLevels.size() == s.o2.size())
            for (size_t i = 0; i < s.o2.size(); ++i) ship->oxygenSystem->oxygenLevels[i] = (float)s.o2[i];

        // (crew: GuestCrewAll, for both ships at once)

        // Our own cloak only ever starts from our own press (locally, at
        // once), so the host can only switch it off (refused, or its timer
        // ran out). Taking "on" from a late frame re-cloaked us for a moment
        // after our own timer ended (tested 2026-12-01).
        if (ship->cloakSystem && shipId != 0)
        {
            ship->cloakSystem->bTurnedOn = s.cloakOn;
            ship->ship.bCloaked = s.cloaked;
        }
        else if (ship->cloakSystem && controls && !s.cloakOn && ship->cloakSystem->bTurnedOn)
        {
            ship->cloakSystem->bTurnedOn = false;
            ship->ship.bCloaked = false;
        }

        std::vector<Door*> doors = AllDoors(ship);
        if (controls && doors.size() == s.doors.size())
            for (size_t i = 0; i < doors.size(); ++i)
            {
                Door *d = doors[i];
                bool open = s.doors[i] != 0;
                if (!d || d->bOpen == open) continue;
                if (open) d->Open(); else d->Close(); // plays the animation
                d->bOpen = open;
            }

        ApplyFires(ship, s.fires);
        ApplyBreaches(ship, s.breaches);
        ApplyErosion(ship, shipId, s.erosion);
        ApplyLua(ship, shipId, s);

        std::vector<ProjectileFactory*> *ws = Weapons(ship);
        if (ws)
        {
            for (size_t i = 0; i < ws->size() && i < s.weapons.size(); ++i)
            {
                ProjectileFactory *pf = (*ws)[i];
                if (!pf) continue;
                const WeaponState &st = s.weapons[i];
                if (controls)
                {
                    pf->powered = st.powered;
                    pf->autoFiring = st.autofire;
                }
                if (IsArmed(pf)) continue; // charged on purpose so it fires the host's volley now
                pf->cooldown.second = st.cdMax;
                pf->cooldown.first = std::min(st.cd, st.cdMax);
            }
        }
        for (size_t i = 0; i < ship->artillerySystems.size() && i < s.artillery.size(); ++i)
        {
            ProjectileFactory *pf = ship->artillerySystems[i] ? ship->artillerySystems[i]->projectileFactory : nullptr;
            if (!pf || IsArmed(pf)) continue;
            pf->cooldown.second = s.artillery[i].cdMax;
            pf->cooldown.first = std::min(s.artillery[i].cd, s.artillery[i].cdMax);
        }

        if (s.missiles != ship->GetMissileCount()) ship->ModifyMissileCount(s.missiles - ship->GetMissileCount());
        if (s.droneParts != ship->GetDroneCount()) ship->ModifyDroneCount(s.droneParts - ship->GetDroneCount());

        ApplyDrones(ship, shipId, s, next, alpha, controls);
        ApplySystems(ship, shipId, s);

        // 0.10: power limits, ion lock timers, weapon charges, the reactor, cloak / battery timers.
        for (size_t si = 0; si < s.systems.size() && si < s.sysMore.size(); ++si)
        {
            ShipSystem *sys = SysNth(ship, si, s.systems[si].type);
            if (!sys) continue;
            const ShipStateData::SysMore &m = s.sysMore[si];
            sys->iTempPowerCap = m.cap;
            sys->iTempPowerLoss = m.loss;
            sys->iTempDividePower = std::max(1, m.divide);
            sys->lockTimer.currTime = m.lockT;
            sys->lockTimer.currGoal = m.lockGoal;
            // Bars that aren't the reactor's: Zoltan / augment bonus power, battery power.
            // (Our own ship's while clicks are still on their way: left as our copy has them.)
            if (shipId != 0 || controls) { sys->iBonusPower = m.bonus; sys->iBatteryPower = m.battery; }
        }
        if (ws)
            for (size_t i = 0; i < ws->size() && i < s.weaponCharge.size(); ++i)
            {
                ProjectileFactory *pf = (*ws)[i];
                if (!pf || IsArmed(pf)) continue;
                pf->chargeLevel = s.weaponCharge[i].first;
                pf->boostLevel = s.weaponCharge[i].second;
                pf->weaponVisual.boostLevel = s.weaponCharge[i].second;
            }
        if (PowerManager *pm = PowerManager::GetPowerManager(shipId))
        {
            if (s.reactor > 0) pm->currentPower.second = s.reactor;
            // The bars in use (protocol 21). Our copy writes each system's power
            // straight from the host's state, which never passes the reactor's
            // own count; left alone it drifted (seen 2026-12-02: 5 of 7 shown
            // used with 6 in use, so the guest's UI offered a bar the host
            // didn't have and the host refused the drone). Our own ship's while
            // clicks are on their way: left as our copy has it, like its power.
            if (shipId != 0 || controls) pm->currentPower.first = s.pmUsed;
            pm->iTempPowerCap = s.pmCap;
            pm->iTempPowerLoss = s.pmLoss;
            pm->iTempDividePower = std::max(1, s.pmDivide);
            pm->iHacked = s.pmHacked;
            pm->batteryPower.second = s.pmBatteryMax;
            if (shipId != 0 || controls) pm->batteryPower.first = std::min(s.pmBattery, s.pmBatteryMax);
        }
        if (CloakingSystem *cs = ship->cloakSystem)
            if (cs->bTurnedOn && s.cloakOn) { cs->timer.currTime = s.cloakT; cs->timer.currGoal = s.cloakGoal; }
        if (BatterySystem *bs = ship->batterySystem)
        {
            // Like the cloak: our own battery only starts from our own press;
            // the host can end it. The opponent's is simply the host's.
            if (shipId != 0) bs->bTurnedOn = s.batteryOn;
            else if (controls && !s.batteryOn && bs->bTurnedOn) bs->bTurnedOn = false;
            if (bs->bTurnedOn && s.batteryOn) { bs->timer.currTime = s.batteryT; bs->timer.currGoal = s.batteryGoal; }
        }
        // Doors: health (boarders breaking them), hacked, ioned, held open.
        if (doors.size() == s.doorMore.size())
            for (size_t i = 0; i < doors.size(); ++i)
            {
                Door *d = doors[i];
                if (!d) continue;
                d->health = s.doorMore[i].first;
                d->iHacked = s.doorMore[i].second & 3;
                d->bIoned = (s.doorMore[i].second & 4) != 0;
                d->bFakeOpen = (s.doorMore[i].second & 8) != 0;
            }
    }

    // ------------------------------------------------------------ loadout

    // ------------------------------------------------------------ loadout

    std::vector<uint8_t> BuildLoadout(ShipManager *me)
    {
        pvp::Writer w(MsgType::Loadout);
        PowerManager *pm = PowerManager::GetPowerManager(me->iShipId); // (ship 1 too: a watched AI fight sends the AI ship's)
        w.I32(pm ? pm->currentPower.second : 0).I32(me->GetMissileCount());
        std::vector<ProjectileFactory*> *ws = Weapons(me);
        int nw = ws ? (int)ws->size() : 0;
        w.U8(Clamp8(nw));
        for (int i = 0; i < nw; ++i) w.Str((*ws)[i] && (*ws)[i]->blueprint ? (*ws)[i]->blueprint->name : std::string());
        DroneSystem *ds = me->droneSystem;
        size_t nd = ds ? std::min<size_t>(ds->drones.size(), 32) : 0;
        w.I32(me->GetDroneCount()).U8((uint8_t)nd);
        for (size_t i = 0; i < nd; ++i) w.Str(ds->drones[i] && ds->drones[i]->blueprint ? ds->drones[i]->blueprint->name : std::string());
        // Our shield bubble as we see it on our own ship, so the opponent's
        // copy of our ship has the same one (shots stop at the same place).
        Shields *sh = me->shieldSystem;
        w.U8(sh ? 1 : 0);
        if (sh) w.I32(sh->baseShield.center.x).I32(sh->baseShield.center.y).I32((int32_t)std::lround(sh->baseShield.a * 100.f)).I32((int32_t)std::lround(sh->baseShield.b * 100.f));
        // Augments (hidden ones included).
        ShipInfo *info = G_->GetShipInfo(me->iShipId);
        size_t na = info ? std::min<size_t>(info->augList.size(), 200) : 0;
        w.U8((uint8_t)na);
        size_t k = 0;
        if (info) for (const auto &a : info->augList) { if (k++ >= na) break; w.Str(a.first).U8(Clamp8(a.second)); }
        // Systems installed and their levels (a system bought or added after the blueprint).
        std::vector<ShipSystem*> systems;
        for (ShipSystem *sys : me->vSystemList) if (sys) systems.push_back(sys);
        w.U8(Clamp8((int)systems.size()));
        for (ShipSystem *sys : systems) w.U8(Clamp8(sys->iSystemType)).U8(Clamp8(sys->healthState.second));
        return w.Data();
    }

    // What our ship is made of (not what it has left): when this changes
    // during a fight, the Loadout goes out again.
    std::string g_lastComposition;
    bool g_loadoutSeen = false; // the opponent's first Loadout of this fight was applied

    // The square a medbay's or clone bay's machine stands on is nobody's to
    // stand on - on the player's ship. ShipManager::AddSystem gives that rule
    // to ship 0 only (FTLGame.exe 0x49ce27-0x49ce44: system 5 or 13 AND
    // iShipId == 0; then Ship::EmptySlots for the room, the blueprint's
    // <slot><number> - 1 when it has none, nothing when -2 - filled for crew
    // and for intruders with Ship::FillRoomSlot at 0x49d4b0 / 0x49d4cd, and
    // the crew standing in the room seated again with FindSlot / MoveToRoom,
    // 0x49cf8d). An AI ship's crew may stand on it. In a fight the opponent's
    // ship is a player's ship: on the host, which decides where the guest's
    // crew stand, the guest's crew were put ON the clone bay's pod (Robert,
    // 2026-12-02; seen in a screenshot of build e609b51: a clone standing on
    // the pod square of the guest's ship). The same steps, for the opponent's
    // ship, on both copies, whenever it gets such a system.
    std::set<std::pair<int, std::pair<int, int>>> g_machineSquares; // (system, (room, square)) blocked on the opponent's ship in this fight
    void ArenaBlockMachineSquares(ShipManager *ship)
    {
        static const int types[2] = { 5, 13 };
        for (auto it = g_machineSquares.begin(); it != g_machineSquares.end();)
            if (!ship->HasSystem(it->first)) it = g_machineSquares.erase(it); else ++it;
        for (int type : types)
        {
            if (!ship->HasSystem(type)) continue;
            int room = ship->GetSystemRoom(type), slot = -1;
            auto ti = ship->myBlueprint.systemInfo.find(type);
            if (ti != ship->myBlueprint.systemInfo.end()) slot = ti->second.slot;
            if (slot == -1) slot = 1;
            if (slot < 0 || room < 0 || room >= (int)ship->ship.vRoomList.size() || !ship->ship.vRoomList[room]) continue;
            Room *rm = ship->ship.vRoomList[room];
            if (slot >= (rm->rect.w / 35) * (rm->rect.h / 35)) continue;
            if (!g_machineSquares.insert(std::make_pair(type, std::make_pair(room, slot))).second) continue;
            std::vector<CrewMember*> inRoom;
            ship->ship.EmptySlots(room);
            for (CrewMember *c : ship->vCrewList)
                if (c && c->currentSlot.roomId == room) { c->EmptySlot(); inRoom.push_back(c); }
            ship->ship.FillRoomSlot(slot, room, false);
            ship->ship.FillRoomSlot(slot, room, true);
            // (Where crew stand is the host's to decide; the guest's copy only keeps the square free.)
            if (IsHostFight() || !PvpArenaFighting())
                for (CrewMember *c : inRoom)
                {
                    Slot to = c->FindSlot(room, -1, true);
                    c->MoveToRoom(to.roomId, to.slotId, true);
                }
            char b[200];
            snprintf(b, sizeof(b), "arena: opponent ship's %s machine stands on room %d square %d - nobody can stand there (as on a player's ship); %d crew in the room seated again",
                     type == 5 ? "medbay" : "clone bay", room, slot, (int)inRoom.size());
            Net().Note(b);
        }
    }
    std::string CompositionKey(ShipManager *me)
    {
        std::string k;
        PowerManager *pm = PowerManager::GetPowerManager(0);
        k += "r" + std::to_string(pm ? pm->currentPower.second : 0);
        if (std::vector<ProjectileFactory*> *ws = Weapons(me))
            for (ProjectileFactory *w : *ws) k += "|w" + (w && w->blueprint ? w->blueprint->name : std::string());
        if (DroneSystem *ds = me->droneSystem)
            for (Drone *d : ds->drones) k += "|d" + (d && d->blueprint ? d->blueprint->name : std::string());
        for (ShipSystem *sys : me->vSystemList) if (sys) k += "|s" + std::to_string(sys->iSystemType) + ":" + std::to_string(sys->healthState.second);
        if (ShipInfo *info = G_->GetShipInfo(0))
            for (const auto &a : info->augList) k += "|a" + a.first + ":" + std::to_string(a.second);
        return k;
    }

    // The opponent's drones as they equipped them (the blueprint's otherwise).
    void ApplyDroneLoadout(ShipManager *them, int parts, const std::vector<std::string> &names)
    {
        std::string log = "loadout: opponent drone parts " + std::to_string(parts) + ", drones";
        for (const std::string &n : names) log += " " + (n.empty() ? std::string("-") : n);
        DroneSystem *ds = them->droneSystem;
        // (the parts first: a ship without a drone system can still use them - hacking takes one per launch. They were
        // set only with a drone system, so a ship with hacking and no drones fought with 0 parts on the host's copy and
        // could not hack: 2026-12-16, a 3-copy test, and likely Robert's "hacking didn't work" of 2026-12-15)
        if (parts != them->GetDroneCount()) them->ModifyDroneCount(parts - them->GetDroneCount());
        if (!ds)
        {
            Net().Note(log + (names.empty() ? " (no drone system)" : " - THEIR COPY HAS NO DRONE SYSTEM") + "; parts now " + std::to_string(them->GetDroneCount()));
            return;
        }
        bool same = ds->drones.size() == names.size();
        for (size_t i = 0; same && i < names.size(); ++i)
            same = ds->drones[i] && ds->drones[i]->blueprint && ds->drones[i]->blueprint->name == names[i];
        if (!same)
        {
            for (int slot = (int)ds->drones.size() - 1; slot >= 0; --slot) them->RemoveDrone(slot);
            for (size_t i = 0; i < names.size() && (int)i < ds->slot_count; ++i)
            {
                if (names[i].empty()) continue;
                DroneBlueprint *bp = G_->GetBlueprints()->GetDroneBlueprint(names[i]);
                if (bp) them->AddDrone(bp, (int)i);
                else log += " [unknown " + names[i] + "]";
            }
        }
        if (parts != them->GetDroneCount()) them->ModifyDroneCount(parts - them->GetDroneCount());
        Net().Note(log + (same ? " (already matching)" : " (rebuilt)"));
    }

    void ApplyLoadout(pvp::Reader &r)
    {
        int reactor = r.I32();
        int missiles = r.I32();
        std::vector<std::string> names(r.U8());
        for (std::string &n : names) n = r.Str();
        int droneParts = r.I32();
        std::vector<std::string> drones(std::min<int>(r.U8(), 32));
        for (std::string &n : drones) n = r.Str();
        bool hasBubble = r.U8() != 0;
        int bx = 0, by = 0;
        float ba = 0.f, bb = 0.f;
        if (hasBubble) { bx = r.I32(); by = r.I32(); ba = r.I32() / 100.f; bb = r.I32() / 100.f; }
        std::map<std::string, int> augs;
        for (int i = 0, n = r.U8(); i < n; ++i) { std::string name = r.Str(); augs[name] = r.U8(); }
        std::vector<std::pair<int, int>> sysLevels(r.U8());
        for (auto &sl : sysLevels) { sl.first = r.U8(); sl.second = r.U8(); }
        if (!r.Ok()) { Net().Note("loadout: malformed"); return; }

        ShipManager *them = G_->GetShipManager(1);
        if (!them) return;
        bool first = !g_loadoutSeen; // stocks (missiles, drone parts) only once: after that the fight's state has them
        g_loadoutSeen = true;
        // Systems their real ship has and our copy of it doesn't, and levels.
        for (size_t i = 0; i < sysLevels.size(); ++i)
        {
            int type = sysLevels[i].first, level = sysLevels[i].second;
            ShipSystem *sys = SysNth(them, i, type);
            if (!sys)
            {
                int room = them->AddSystem(type);
                sys = them->GetSystem(type);
                Net().Note("loadout: opponent has system " + std::to_string(type) + ", their copy didn't - added (room " + std::to_string(room) + (sys ? ")" : ", FAILED)"));
            }
            if (sys && level > sys->healthState.second && level <= 16)
            {
                int was = sys->healthState.second;
                sys->UpgradeSystem(level - was);
                Net().Note("loadout: opponent system " + std::to_string(type) + " is level " + std::to_string(level) + ", their copy was " + std::to_string(was) + " - upgraded");
            }
        }
        ArenaBlockMachineSquares(them);
        if (hasBubble && them->shieldSystem && ba > 1.f && bb > 1.f)
        {
            Globals::Ellipse e = them->shieldSystem->baseShield;
            char sb[200];
            snprintf(sb, sizeof(sb), "loadout: opponent shield bubble %d,%d %.0fx%.0f (their copy had %d,%d %.0fx%.0f)", bx, by, ba, bb, e.center.x, e.center.y, e.a, e.b);
            Net().Note(sb);
            e.center.x = bx; e.center.y = by; e.a = ba; e.b = bb;
            them->shieldSystem->SetBaseEllipse(e);
        }
        if (ShipInfo *info = G_->GetShipInfo(1))
        {
            if (info->augList != augs)
            {
                std::string al = "loadout: opponent augments differ from their copy's - taking theirs:";
                for (const auto &a : augs) al += " " + a.first + "x" + std::to_string(a.second);
                Net().Note(al);
                info->augList = augs;
                CustomAugmentManager::GetInstance()->UpdateAugments(1);
            }
        }
        ApplyDroneLoadout(them, first ? droneParts : them->GetDroneCount(), drones);
        PowerManager *pm = PowerManager::GetPowerManager(1);
        if (pm && reactor > 0) pm->currentPower.second = reactor;
        int haveMissiles = them->GetMissileCount();
        if (first && missiles != haveMissiles) them->ModifyMissileCount(missiles - haveMissiles);

        std::string log = "loadout: opponent reactor " + std::to_string(reactor) + ", missiles " + std::to_string(missiles) + ", weapons";
        std::vector<ProjectileFactory*> *ws = Weapons(them);
        if (!ws) { Net().Note(log + " - their copy has no weapon system"); return; }
        bool same = ws->size() == names.size();
        for (size_t i = 0; same && i < names.size(); ++i)
            same = (*ws)[i] && (*ws)[i]->blueprint && (*ws)[i]->blueprint->name == names[i];
        for (const std::string &n : names) log += " " + (n.empty() ? std::string("-") : n);
        if (same) { Net().Note(log + " (already matching)"); return; }

        int slots = them->weaponSystem->slot_count;
        for (int slot = (int)ws->size() - 1; slot >= 0; --slot) them->weaponSystem->RemoveWeapon(slot);
        for (size_t i = 0; i < names.size() && (int)i < slots; ++i)
        {
            if (names[i].empty()) continue;
            WeaponBlueprint *bp = G_->GetBlueprints()->GetWeaponBlueprint(names[i]);
            if (bp) them->AddWeapon(bp, (int)i);
            else log += " [unknown " + names[i] + "]";
        }
        Net().Note(log + " (rebuilt)");
    }
    // ------------------------------------------------------------ events
    //
    // One-off things that happened in a host frame, replayed by the guest
    // when it shows that frame.
    //   EV_FIRE  a weapon queued a volley: U8 ship, U8 weapon, U8 targetShip, Str weapon name,
    //            U8 chargeLevel, aim points, U8 n; per projectile U32 id, U8 kind, pt target (beam: pt target1, pt target2), I32 entryAngle x100,
    //            look (Str flight animation, U8 frame, U8 flags)
    //   EV_CM    a projectile met a ship's shields (FTL's CollisionMoving said so): U32 id, U8 ship, U8 type,
    //            pt start, pt finish, pt point, I8 damage, I8 superDamage
    //   EV_DA    a projectile reached its aim point and FTL resolved it (DamageArea): U32 id, U8 ship, U8 hit

    //   EV_SPAWN a projectile appeared in space that no weapon volley announced (a drone's shot, a Lua-made
    //            projectile, an asteroid, a flak fragment...): U32 id, U8 type (FTL's Projectile::GetType),
    //            Str weapon blueprint, U8 owner, U8 space, U8 destinationSpace, pt position, pt target, pt target2,
    //            I32 heading x100, I32 entryAngle x100, look
    //   EV_POWER a crew member started an ability: U8 owner, U16 crew id, U8 power index

    //   EV_LOCK  a room was locked down with crystals (Ship::LockdownRoom): U8 ship, U8 room, pt where the shards start,
    //            and the lockdown's definition: I32 duration x100, I32 health, U32 colour rgba, U8 canDilate, Str animations (comma separated)
    //   EV_CREWFX a one-off crew animation: U8 owner, U16 crew id, U8 what (1 = beaming out: CrewMember::StartTeleport)
    enum : uint8_t { EV_FIRE = 1, EV_CM = 2, EV_DA = 3, EV_SPAWN = 4, EV_POWER = 5, EV_LOCK = 6, EV_CREWFX = 7,
                     EV_BEAMNEG = 8 }; // a beam's damage to a room was taken to 0 by a script (id, ship, idx = room)
    enum : uint8_t { PK_SHOT = 0, PK_BEAM = 1, PK_BOMB = 2 };

    // How a projectile looks (protocol 24): its flight animation by name, the
    // frame it stands on when the animation is stopped, and whether it is a
    // "fake" piece. A flak piece is a LaserBlast whose picture is one of the
    // weapon's <projectiles> images, on a random frame, not the weapon's own
    // projectile animation (CustomWeapons.cpp, CustomDrones.cpp): a copy made
    // from the weapon blueprint alone has no picture of its own.
    enum : uint8_t { LOOK_RUNNING = 1, LOOK_FAKE = 2 };
    struct Look { std::string anim; int frame = 0; uint8_t flags = LOOK_RUNNING; };
    Look LookOf(Projectile *p)
    {
        Look l;
        l.anim = p->flight_animation.animName;
        l.frame = p->flight_animation.currentFrame;
        l.flags = (uint8_t)((p->flight_animation.tracker.running ? LOOK_RUNNING : 0) | (p->death_animation.fScale == 0.25f ? LOOK_FAKE : 0));
        return l;
    }
    int g_looksApplied = 0;
    void ApplyLook(Projectile *p, const Look &l, uint32_t id)
    {
        if (!p || l.anim.empty()) return;
        std::string was = p->flight_animation.animName;
        if (was != l.anim) p->flight_animation = G_->GetAnimationControl()->GetAnimation(l.anim);
        if (!(l.flags & LOOK_RUNNING))
        {
            int n = p->flight_animation.info.numFrames;
            if (n > 0) p->flight_animation.SetCurrentFrame(std::max(0, l.frame) % n);
            p->flight_animation.Stop();
        }
        if (l.flags & LOOK_FAKE) p->death_animation.fScale = 0.25f;
        if (was != l.anim && g_looksApplied < 40)
        {
            ++g_looksApplied;
            char b[220];
            snprintf(b, sizeof(b), "guest: projectile #%u looks like '%s' on the host (frame %d%s), our copy was made as '%s' - given the host's picture", id, l.anim.c_str(), l.frame,
                     (l.flags & LOOK_FAKE) ? ", fake" : "", was.c_str());
            Net().Note(b);
        }
    }
    void WLook(pvp::Writer &w, const Look &l) { w.Str(l.anim).U8(Clamp8(l.frame)).U8(l.flags); }
    Look RLook(pvp::Reader &r) { Look l; l.anim = r.Str(); l.frame = r.U8(); l.flags = r.U8(); return l; }

    struct EvProj { uint32_t id = 0; int kind = PK_SHOT; Pointf t1, t2; float entryAngle = -1.f; Look look; };

    struct Ev
    {
        uint8_t kind = 0;
        uint32_t id = 0;
        int ship = 0, idx = 0, target = 0, type = 0, dmg = 0, superDmg = 0, hit = 0, charge = 0;
        Pointf start, finish, point;
        std::string weapon;
        std::vector<ShotPoint> aim;
        std::vector<EvProj> projs;
        int fin = 0, finHull = 0, finSys = 0, finIon = 0; // EV_DA: the damage as it stood after every script had its say (bit 0: given, bit 1: scripts took a hit's hull damage to 0)
        float heading = 0.f, entryAngle = -1.f; // EV_SPAWN (with id, type, ship = owner, idx = space, target = destination space, weapon, start = position, finish = target, point = target2)
        Look look;                              // EV_SPAWN
    };

    // A point that may be far outside any ship (FTL parks bombs at -2^31).
    Pointf ClampPt(const Pointf &p)
    {
        return Pointf(std::max(-100000.f, std::min(100000.f, p.x)), std::max(-100000.f, std::min(100000.f, p.y)));
    }

    void WriteEv(pvp::Writer &w, const Ev &e)
    {
        w.U8(e.kind);
        if (e.kind == EV_FIRE)
        {
            w.U8((uint8_t)e.ship).U8((uint8_t)e.idx).U8((uint8_t)e.target).Str(e.weapon).U8(Clamp8(e.charge));
            w.U8((uint8_t)std::min<size_t>(e.aim.size(), 16));
            for (size_t i = 0; i < e.aim.size() && i < 16; ++i)
                w.I32(e.aim[i].room).I32((int32_t)std::lround(e.aim[i].dx * 100.f)).I32((int32_t)std::lround(e.aim[i].dy * 100.f));
            w.U8((uint8_t)std::min<size_t>(e.projs.size(), 64));
            for (size_t i = 0; i < e.projs.size() && i < 64; ++i)
            {
                const EvProj &p = e.projs[i];
                w.U32(p.id).U8((uint8_t)p.kind);
                WPt(w, p.t1);
                if (p.kind == PK_BEAM) WPt(w, p.t2);
                w.I32((int32_t)std::lround(p.entryAngle * 100.f));
                WLook(w, p.look);
            }
        }
        else if (e.kind == EV_CM)
        {
            w.U32(e.id).U8((uint8_t)e.ship).U8((uint8_t)e.type);
            WPt(w, e.start); WPt(w, e.finish); WPt(w, e.point);
            w.U8((uint8_t)(int8_t)e.dmg).U8((uint8_t)(int8_t)e.superDmg);
        }
        else if (e.kind == EV_DA)
        {
            w.U32(e.id).U8((uint8_t)e.ship).U8((uint8_t)e.hit);
            w.U8((uint8_t)e.fin).U8((uint8_t)(int8_t)std::max(-127, std::min(127, e.finHull))).U8((uint8_t)(int8_t)std::max(-127, std::min(127, e.finSys)))
             .U8((uint8_t)(int8_t)std::max(-127, std::min(127, e.finIon)));
        }
        else if (e.kind == EV_BEAMNEG)
        {
            w.U32(e.id).U8((uint8_t)e.ship).U8((uint8_t)e.idx);
        }
        else if (e.kind == EV_SPAWN)
        {
            w.U32(e.id).U8((uint8_t)e.type).Str(e.weapon).U8((uint8_t)e.ship).U8((uint8_t)e.idx).U8((uint8_t)e.target);
            WPt(w, ClampPt(e.start)); WPt(w, ClampPt(e.finish)); WPt(w, ClampPt(e.point));
            w.I32((int32_t)std::lround(e.heading * 100.f)).I32((int32_t)std::lround(e.entryAngle * 100.f));
            WLook(w, e.look);
        }
        else if (e.kind == EV_POWER || e.kind == EV_CREWFX)
        {
            w.U8((uint8_t)e.ship).U16((uint16_t)e.id).U8((uint8_t)e.idx);
        }
        else if (e.kind == EV_LOCK)
        {
            w.U8((uint8_t)e.ship).U8((uint8_t)e.idx);
            WPt(w, ClampPt(e.start));
            w.I32((int32_t)std::lround(e.heading * 100.f)).I32(e.dmg).U32(e.id).U8((uint8_t)e.type).Str(e.weapon);
        }
    }

    bool ReadEv(pvp::Reader &r, Ev &e)
    {
        e.kind = r.U8();
        if (e.kind == EV_FIRE)
        {
            e.ship = r.U8(); e.idx = r.U8(); e.target = r.U8(); e.weapon = r.Str(); e.charge = r.U8();
            e.aim = ReadPoints(r);
            e.projs.resize(r.U8());
            for (EvProj &p : e.projs)
            {
                p.id = r.U32();
                p.kind = r.U8();
                p.t1 = RPt(r);
                if (p.kind == PK_BEAM) p.t2 = RPt(r);
                p.entryAngle = r.I32() / 100.f;
                p.look = RLook(r);
            }
        }
        else if (e.kind == EV_CM)
        {
            e.id = r.U32(); e.ship = r.U8(); e.type = r.U8();
            e.start = RPt(r); e.finish = RPt(r); e.point = RPt(r);
            e.dmg = (int8_t)r.U8(); e.superDmg = (int8_t)r.U8();
        }
        else if (e.kind == EV_DA)
        {
            e.id = r.U32(); e.ship = r.U8(); e.hit = r.U8();
            e.fin = r.U8(); e.finHull = (int8_t)r.U8(); e.finSys = (int8_t)r.U8(); e.finIon = (int8_t)r.U8();
        }
        else if (e.kind == EV_BEAMNEG)
        {
            e.id = r.U32(); e.ship = r.U8(); e.idx = r.U8();
        }
        else if (e.kind == EV_SPAWN)
        {
            e.id = r.U32(); e.type = r.U8(); e.weapon = r.Str(); e.ship = r.U8(); e.idx = r.U8(); e.target = r.U8();
            e.start = RPt(r); e.finish = RPt(r); e.point = RPt(r);
            e.heading = r.I32() / 100.f; e.entryAngle = r.I32() / 100.f;
            e.look = RLook(r);
        }
        else if (e.kind == EV_POWER || e.kind == EV_CREWFX)
        {
            e.ship = r.U8(); e.id = r.U16(); e.idx = r.U8();
        }
        else if (e.kind == EV_LOCK)
        {
            e.ship = r.U8(); e.idx = r.U8(); e.start = RPt(r);
            e.heading = r.I32() / 100.f; e.dmg = (int)r.I32(); e.id = r.U32(); e.type = r.U8(); e.weapon = r.Str();
        }
        else return false;
        return r.Ok();
    }

    struct ProjState { uint32_t id; int space; float x, y, heading; uint8_t flags; };

    void WriteEnv(pvp::Writer &w, const EnvState &e)
    {
        w.U8(e.hazard).U8(e.flashRunning ? 1 : 0);
        WF32(w, e.flashT);
        WF32(w, e.flashGoal);
        w.U8((uint8_t)e.vars.size());
        for (const auto &kv : e.vars) w.Str(kv.first).I32(kv.second);
        w.Str(e.scenery.back).Str(e.scenery.planet).I32(e.scenery.planetX).I32(e.scenery.planetY).I32(e.scenery.planetRot);
        w.U8(e.mirror ? 1 : 0);
    }
    void ReadEnv(pvp::Reader &r, EnvState &e)
    {
        e.hazard = r.U8();
        e.flashRunning = r.U8() != 0;
        e.flashT = RF32(r);
        e.flashGoal = RF32(r);
        e.vars.resize(std::min<int>(r.U8(), 32));
        for (auto &kv : e.vars) { kv.first = r.Str(); kv.second = r.I32(); if (!r.Ok()) break; }
        e.scenery.back = r.Str(); e.scenery.planet = r.Str();
        e.scenery.planetX = r.I32(); e.scenery.planetY = r.I32(); e.scenery.planetRot = r.I32();
        e.mirror = (r.U8() & 1) != 0;
    }

    uint16_t FrameSum(const std::vector<uint8_t> &b)
    {
        uint32_t a = 1, c = 0; // Fletcher-style: position matters
        for (uint8_t v : b) { a = (a + v) % 251; c = (c + a) % 251; }
        return (uint16_t)((c << 8) | a);
    }

    // ------------------------------------------------------------ shared state

    bool g_started = false;          // loadout sent for this fight

    uint64_t g_lastFrameSent = 0, g_lastIntentSent = 0;
    int g_shotsFired = 0;

    // ---- host
    struct HostShot
    {
        Projectile *proj; // compared by address + FTL's projectile number; read only while queued in its weapon or in the projectile list
        uint32_t selfId;
        uint32_t id;
        int owner, kind;
        uint64_t createdMs;
        bool launched, resulted;
    };
    std::vector<HostShot> g_hostShots;
    std::vector<Ev> g_hostEvents;    // happened since the last Frame went out
    uint32_t g_nextShotId = 1;
    uint32_t g_ackSeq = 0;
    bool g_hostRosterDone = false;
    uint32_t g_hostIntentTaken = 0; // which of the guest's Intents (its number) the starting state was taken from
    uint32_t g_framesSent = 0;
    int g_framesSkipped = 0;
    uint64_t g_bytesSent = 0;
    std::vector<uint8_t> g_hostLastBody; // previous Frame, for the delta

    HostShot *FindHostShot(Projectile *p)
    {
        if (!p) return nullptr;
        for (HostShot &s : g_hostShots) if (s.proj == p) return &s;
        return nullptr;
    }

    // ============================================================ HOST

    struct WantPower { int type, power; };
    std::vector<WantPower> g_wantPower; // guest's latest wishes for its systems
    std::vector<int> g_hostDoorWish;     // guest's door buttons as last applied

    // The guest's starting power levels, applied once when its roster arrives
    // (0.6 - 0.8 re-applied the guest's levels every frame; since 0.9 the
    // host gets the player's clicks instead, see SC_POWER).
    void HostEnforcePower()
    {
        ShipManager *ship = G_->GetShipManager(1);
        if (!ship) return;
        for (size_t wi = 0; wi < g_wantPower.size(); ++wi)
        {
            const WantPower &w = g_wantPower[wi];
            ShipSystem *sys = SysNth(ship, wi, w.type);
            if (!sys || w.type == 3 || w.type == 4) continue; // weapons/drones: per item
            bool first = ship->GetSystem(w.type) == sys; // ShipManager's calls go by type = the first of that type
            for (int guard = 0; guard < 16 && sys->powerState.first < w.power; ++guard)
                if (!(first ? ship->IncreaseSystemPower(w.type) : sys->IncreasePower(1, false))) break;
            for (int guard = 0; guard < 16 && sys->powerState.first > w.power; ++guard)
                if (!(first ? ship->ForceDecreaseSystemPower(w.type) : sys->DecreasePower(true))) break;
        }
    }

    // Doors are edge-triggered: only a door the guest actually toggled is
    // touched, so the fight (hacking, lockdown...) keeps the final say.
    void HostApplyDoors(ShipManager *ship, const std::vector<int> &wish)
    {
        std::vector<Door*> doors = AllDoors(ship);
        if (wish.size() != doors.size())
        {
            Net().Note("host: guest door list size " + std::to_string(wish.size()) + " != " + std::to_string(doors.size()));
            return;
        }
        bool first = g_hostDoorWish.size() != wish.size();
        for (size_t i = 0; i < doors.size(); ++i)
        {
            if (!first && g_hostDoorWish[i] == wish[i]) continue;
            Door *d = doors[i];
            if (!d) continue;
            bool open = wish[i] != 0;
            if (d->bOpen != open)
            {
                if (open) d->Open(); else d->Close();
                if (!first) Net().Note("host: guest door " + std::to_string(i) + (open ? " opened" : " closed") +
                                       (d->bOpen == open ? "" : " (refused)"));
            }
        }
        g_hostDoorWish = wish;
    }

    // Cloak / battery: one press of the guest's button.
    void HostPressCloak(ShipManager *ship)
    {
        CloakingSystem *cs = ship->cloakSystem;
        if (!cs) Net().Note("host: guest pressed cloak but has none");
        else if (cs->bTurnedOn) Net().Note("host: guest pressed cloak (already on)");
        else if (!cs->Ready()) Net().Note("host: guest pressed cloak (not ready - refused)");
        else
        {
            cs->SetTurnedOn(true);
            Net().Note(std::string("host: guest cloak ") + (cs->bTurnedOn ? "on" : "refused"));
        }
    }
    void HostPressBattery(ShipManager *ship)
    {
        BatterySystem *bs = ship->batterySystem;
        if (!bs) Net().Note("host: guest pressed battery but has none");
        else if (bs->bTurnedOn) Net().Note("host: guest pressed battery (already on)");
        else if (bs->GetLocked() || !bs->Functioning()) Net().Note("host: guest pressed battery (not ready - refused)");
        else
        {
            // What BatteryBox::MouseClick -> BatterySystem's switch does
            // (not exported): on, locked while running, 30 s, +2 power per bar.
            bs->bTurnedOn = true;
            bs->LockSystem(-1);
            bs->timer.Start(30);
            if (PowerManager *pm = PowerManager::GetPowerManager(ship->iShipId)) pm->SetBatteryPower(bs->GetEffectivePower() * 2);
            Net().Note(ship->iShipId == 1 ? "host: guest battery on" : "host: own battery on (after the delay)");
        }
    }

    // Drone switches are edge-triggered like doors: only a drone the guest
    // switched is touched. (Level-triggered, a drone shot down on the host
    // would be relaunched - at the cost of a drone part - by the guest's
    // stale "powered" until the news reached it.)
    std::vector<int> g_hostDroneWish;
    void HostApplyDrones(ShipManager *ship, const std::vector<int> &wish)
    {
        DroneSystem *ds = ship->droneSystem;
        if (!ds) return;
        if (g_hostDroneWish.size() != wish.size()) g_hostDroneWish.assign(wish.size(), 0);
        for (size_t i = 0; i < wish.size() && i < ds->drones.size(); ++i)
        {
            if (wish[i] == g_hostDroneWish[i]) continue;
            g_hostDroneWish[i] = wish[i];
            Drone *d = ds->drones[i];
            if (!d) continue;
            bool on = wish[i] != 0;
            if (on == d->powered) continue;
            // What DroneControl::SelectArmament / DeselectArmament call for a local player.
            if (on) ship->PowerDrone(d, -1, true, false);
            else ship->DePowerDrone(d, true);
            Net().Note("host: guest drone " + std::to_string(i) + " (" + (d->blueprint ? d->blueprint->name : std::string("?")) + ") switched " +
                       (on ? "on" : "off") + (d->powered == on ? "" : " (refused)") + ", deployed=" + std::to_string(d->deployed ? 1 : 0) +
                       ", parts left " + std::to_string(ship->GetDroneCount()));
        }
    }

    // ---- SysCmd: a guest action that isn't a level (power) but a press.
    // 7..13 are the player's clicks on things that have a level (0.9): they are
    // applied on the guest's own copy at once (so the UI answers), carry a
    // sequence number, and the guest takes the host's version of its controls
    // back only once the host has acknowledged the newest one.
    //   SC_POWER    a = which system (position in the ship's list), b = its type, c = bars added (+) / removed (-)
    //   SC_WEAPON   a = slot, b = powered      SC_AUTOFIRE a = slot, b = on
    //   SC_DRONE    a = slot, b = powered      SC_DOOR     a = door, b = open
    //   SC_CLOAK / SC_BATTERY                  the button
    //   SC_LUABOX   a script's system button (see HostLuaBox): a = which system (position in the ship's list) + 65536 * its type,
    //               b = 0 click / 1 key, + 2 if shift, + 256 * key; c = mouse position relative to the box (x + 32768) + 65536 * (y + 32768)
    enum : uint8_t { SC_TELEPORT = 1, SC_MIND = 2, SC_HACK_TARGET = 3, SC_HACK_PULSE = 4, SC_CREW_POWER = 5, SC_TEMPORAL = 6,
                     SC_POWER = 7, SC_WEAPON = 8, SC_AUTOFIRE = 9, SC_DRONE = 10, SC_DOOR = 11, SC_CLOAK = 12, SC_BATTERY = 13, SC_LUABOX = 14 };

    // ---- A script's system button, pressed by the guest (0.9.3).
    // Custom system buttons that aren't Hyperspace's own are Lua: scripts
    // listening to SYSTEM_BOX_MOUSE_CLICK / SYSTEM_BOX_KEY_DOWN, handed the
    // player's UI box (lua/InternalEvents.cpp). The host has no UI box for the
    // guest's ship, so it keeps a hidden one per system of that ship (built
    // through FTL's constructor, so scripts get their CONSTRUCT_SYSTEM_BOX and
    // can hang their buttons on it) and runs the scripts' handlers on it:
    // mouse-move to where the guest's mouse is on the box, then the press.
    // FTL's own SystemBox::MouseClick is not called (that is the power click,
    // which travels as SC_POWER).
    //
    // While those handlers run, `Hyperspace.ships.player` is the guest's ship
    // and `.enemy` the host's: the scripts are written for "the player", and
    // here the player is the guest. Explicit ship numbers (ships(0),
    // GetShipManager(0), iShipId == 0) can't be turned round from outside.
    std::map<ShipSystem*, SystemBox*> g_hiddenBoxes;
    bool g_luaViewPatched = false;

    void LuaSetGuestView(lua_State *L, bool on)
    {
        if (!g_luaViewPatched)
        {
            g_luaViewPatched = true;
            static const char *patch =
                "local mt = Hyperspace and Hyperspace.ships and getmetatable(Hyperspace.ships)\n"
                "if mt and not mt.__pvp then\n"
                "  mt.__pvp = true\n"
                "  mt.__index = function(ships, key)\n"
                "    local swap = rawget(_G, '__pvp_guest_view')\n"
                "    if key == 'player' then return Hyperspace.Global.GetInstance():GetShipManager(swap and 1 or 0)\n"
                "    elseif key == 'enemy' then return Hyperspace.Global.GetInstance():GetShipManager(swap and 0 or 1)\n"
                "    else error('Unknown ship ' .. tostring(key), 2) end\n"
                "  end\n"
                "end\n";
            if (luaL_dostring(L, patch) != 0)
            {
                Net().Note(std::string("lua: couldn't patch Hyperspace.ships for the guest's view: ") + (lua_tostring(L, -1) ? lua_tostring(L, -1) : "?"));
                lua_pop(L, 1);
            }
        }
        lua_pushboolean(L, on ? 1 : 0);
        lua_setglobal(L, "__pvp_guest_view");
    }

    void HostLuaBox(ShipManager *ship, int a, int b, int c, char *buf, size_t bufSize)
    {
        int index = a & 0xffff, type = (a >> 16) & 0xff;
        bool isKey = (b & 1) != 0, shift = (b & 2) != 0;
        int key = (b >> 8) & 0xffffff;
        int mx = (c & 0xffff) - 32768, my = ((c >> 16) & 0xffff) - 32768;
        ShipSystem *sys = SysNth(ship, (size_t)index, type);
        LuaScriptInit *ctx = G_->getLuaContext();
        lua_State *L = ctx ? ctx->GetLua() : nullptr;
        if (!sys || !L || !ctx->getLibScript() || !lua_checkstack(L, 8))
        {
            snprintf(buf, bufSize, "host: guest script button: system %d -> no such system / no Lua", type);
            return;
        }
        LuaSetGuestView(L, true);
        SystemBox *&box = g_hiddenBoxes[sys];
        if (!box) box = new SystemBox(Point(0, 0), sys, true);
        int top = lua_gettop(L);
        SWIG_NewPointerObj(L, box, ctx->getLibScript()->types.pSystemBox, 0);
        lua_pushinteger(L, mx);
        lua_pushinteger(L, my);
        ctx->getLibScript()->call_on_internal_chain_event_callbacks(InternalEvents::SYSTEM_BOX_MOUSE_MOVE, 3, 0);
        lua_settop(L, top);
        bool preempt;
        SWIG_NewPointerObj(L, box, ctx->getLibScript()->types.pSystemBox, 0);
        if (isKey)
        {
            lua_pushinteger(L, key);
            lua_pushboolean(L, shift);
            preempt = ctx->getLibScript()->call_on_internal_chain_event_callbacks(InternalEvents::SYSTEM_BOX_KEY_DOWN, 3, 0);
        }
        else
        {
            lua_pushboolean(L, shift);
            preempt = ctx->getLibScript()->call_on_internal_chain_event_callbacks(InternalEvents::SYSTEM_BOX_MOUSE_CLICK, 2, 0);
        }
        lua_settop(L, top);
        LuaSetGuestView(L, false);
        snprintf(buf, bufSize, "host: guest script button: system %d %s%s at %d,%d -> scripts ran%s", type, isKey ? "key " : "click",
                 isKey ? std::to_string(key).c_str() : "", mx, my, preempt ? " (one took it)" : "");
    }

    // ---- Host: its own player's orders wait as long as the guest's do (0.9.3).
    // The guest sees the fight one trip + its buffer late and its orders take
    // another trip to arrive: reacting to the same moment, its order lands
    // `round trip + buffer` after the host player's would. So the host's own
    // orders (weapon aim, crew orders, teleporter, mind control, hacking,
    // crew abilities, time dilation) are held for that long before FTL gets
    // them. They are caught at the same FTL functions the guest's are, and
    // performed later through the same functions. Not delayed: the level
    // controls (power bars, weapon / drone switches, doors, cloak, battery),
    // which the guest also sees answer at once on its own screen but which
    // do take effect a trip earlier for the host.
    struct Deferred { uint64_t due; std::function<void()> run; };
    std::deque<Deferred> g_hostDeferred;
    bool g_runningDeferred = false;
    int g_guestBufferMs = -1;  // from the guest's Timing message
    int g_fairDelayMs = 0;

    bool HostDefer(std::function<void()> fn, bool fromGameLoop = false)
    {
        if (!IsHostFight() || g_runningDeferred || (g_pvpInGameLoop && !fromGameLoop) || g_fairDelayMs < 10) return false;
        g_hostDeferred.push_back(Deferred{ pvp::NowMs() + (uint64_t)g_fairDelayMs, std::move(fn) });
        return true;
    }

    void HostRunDeferred()
    {
        uint64_t now = pvp::NowMs();
        // The delay follows the line: round trip (our ping) + the guest's buffer.
        if (Net().GetConfig().fairDelay && g_guestBufferMs >= 0)
        {
            int want = std::max(0, std::min(600, std::max(0, Net().LastPingMs()) + g_guestBufferMs));
            if (std::abs(want - g_fairDelayMs) >= 8)
            {
                if (g_fairDelayMs == 0) Net().Note("host: own orders are held " + std::to_string(want) + " ms (ping " + std::to_string(Net().LastPingMs()) + " + guest buffer " + std::to_string(g_guestBufferMs) + "), as long as the guest's take");
                g_fairDelayMs = want;
            }
        }
        else g_fairDelayMs = 0;
        // Time dilation is queued by the UI in the system itself: take it out.
        ShipManager *me = G_->GetShipManager(0);
        TemporalSystem_Wrapper *ts = me && !me->bDestroyed ? TemporalOf(me) : nullptr;
        if (ts && ts->queuedRoomId != -1 && ts->queuedShipId != -1)
        {
            int ship = ts->queuedShipId, room = ts->queuedRoomId;
            bool fast = ts->queuedSpeedUp;
            if (HostDefer([ship, room, fast]()
                {
                    ShipManager *m = G_->GetShipManager(0);
                    TemporalSystem_Wrapper *t = m ? TemporalOf(m) : nullptr;
                    if (t && t->IsReady()) { t->queuedShipId = ship; t->queuedRoomId = room; t->queuedSpeedUp = fast; }
                }))
            {
                ts->queuedRoomId = -1;
                ts->queuedShipId = -1;
            }
        }
        g_runningDeferred = true;
        while (!g_hostDeferred.empty() && g_hostDeferred.front().due <= now)
        {
            std::function<void()> fn = std::move(g_hostDeferred.front().run);
            g_hostDeferred.pop_front();
            if (me && !me->bDestroyed && G_->GetShipManager(1)) fn();
        }
        g_runningDeferred = false;
    }

    // A ship's controls as they stood at the end of our last tick (guest: see GuestSendClicks; host: HostCheckCtl).
    struct InputSnap
    {
        bool valid = false;
        std::vector<int> sysType, sysPower;
        std::vector<uint8_t> wPow, wAuto, drones, doors;
        bool cloak = false, battery = false;
    };
    InputSnap TakeSnap(ShipManager *me);

    // ---- Host: its own LEVEL controls wait too (0.10).
    // Power bars, weapon / drone switches, autofire, doors, cloak: each is
    // caught at the FTL function the UI's click or hotkey ends in (the same
    // functions the guest's clicks are performed with, see SC_POWER ...),
    // when it is called for the host's own ship from the input phase, and is
    // performed through that function `g_fairDelayMs` later. Until then the
    // host's screen shows the old state: the click answers late by exactly
    // the time the guest's takes to count.
    //
    // The battery's switch isn't an FTL function of its own (BatteryBox's
    // click sets the fields), so it is found the way the guest's clicks are:
    // the battery is on after the input phase and wasn't before. It is put
    // back as it was and pressed again later (HostPressBattery).
    //
    // Whatever else changes on the host's own controls during the input
    // phase without having passed one of those functions is logged once per
    // kind (`host: control changed without being held: ...`): a UI path this
    // doesn't know yet.
    struct HostCtl
    {
        InputSnap snap;
        bool battery = false;
        TimerHelper battTimer;
        int battLock = 0;
        std::pair<int, int> pmBattery;
    };
    HostCtl g_hostCtl;
    std::set<std::string> g_hostCtlNoted;
    int g_held = 0;

    bool HostOwnSystem(ShipSystem *sys)
    {
        ShipManager *me = G_->GetShipManager(0);
        return me && !me->bDestroyed && std::find(me->vSystemList.begin(), me->vSystemList.end(), sys) != me->vSystemList.end();
    }
    bool HostOwnDoor(Door *d)
    {
        ShipManager *me = G_->GetShipManager(0);
        if (!me || me->bDestroyed) return false;
        std::vector<Door*> doors = AllDoors(me);
        return std::find(doors.begin(), doors.end(), d) != doors.end();
    }
    Drone *HostOwnDrone(Drone *d)
    {
        ShipManager *me = G_->GetShipManager(0);
        DroneSystem *ds = me && !me->bDestroyed ? me->droneSystem : nullptr;
        return ds && std::find(ds->drones.begin(), ds->drones.end(), d) != ds->drones.end() ? d : nullptr;
    }
    // Is this call the host player's own doing (input phase), in a fight where orders are held?
    bool HostHolds() { return IsHostFight() && g_pvpInputPhase && !g_pvpInGameLoop && !g_runningDeferred && g_fairDelayMs >= 10 && g_link == LINK_OK; }

    void HostTakeCtl()
    {
        ShipManager *me = G_->GetShipManager(0);
        g_hostCtl = HostCtl();
        if (!me || me->bDestroyed) return;
        g_hostCtl.snap = TakeSnap(me);
        if (BatterySystem *bs = me->batterySystem)
        {
            g_hostCtl.battery = bs->bTurnedOn;
            g_hostCtl.battTimer = bs->timer;
            g_hostCtl.battLock = bs->iLockCount;
        }
        if (PowerManager *pm = PowerManager::GetPowerManager(0)) g_hostCtl.pmBattery = pm->batteryPower;
    }

    // Host, just before FTL's update: what did the input phase change?
    void HostCheckCtl()
    {
        ShipManager *me = G_->GetShipManager(0);
        if (!me || me->bDestroyed || !g_hostCtl.snap.valid || g_fairDelayMs < 10 || g_link != LINK_OK) return;
        BatterySystem *bs = me->batterySystem;
        if (bs && bs->bTurnedOn && !g_hostCtl.battery)
        {
            bs->bTurnedOn = false;
            bs->timer = g_hostCtl.battTimer;
            bs->iLockCount = g_hostCtl.battLock;
            if (PowerManager *pm = PowerManager::GetPowerManager(0)) pm->batteryPower = g_hostCtl.pmBattery;
            if (HostDefer([]() { if (ShipManager *m = G_->GetShipManager(0)) HostPressBattery(m); })) ++g_held;
        }
        InputSnap now = TakeSnap(me);
        const InputSnap &was = g_hostCtl.snap;
        if (now.sysType != was.sysType || now.wPow.size() != was.wPow.size() || now.drones.size() != was.drones.size() || now.doors.size() != was.doors.size()) return;
        auto note = [](const std::string &what)
        {
            if (g_hostCtlNoted.insert(what).second) Net().Note("host: control changed without being held: " + what + " (a UI path the fair delay doesn't catch yet)");
        };
        for (size_t i = 0; i < now.sysPower.size(); ++i)
            if (now.sysPower[i] != was.sysPower[i] && now.sysType[i] != 3 && now.sysType[i] != 4) note("power of system type " + std::to_string(now.sysType[i]));
        if (now.wPow != was.wPow) note("weapon power");
        if (now.wAuto != was.wAuto) note("weapon autofire");
        if (now.drones != was.drones) note("drone power");
        if (now.doors != was.doors) note("door");
        if (now.cloak != was.cloak) note("cloak");
    }

    void HostApplySysCmd(pvp::Reader &r)
    {
        uint32_t seq = r.U32();
        int kind = r.U8(), a = r.I32(), b = r.I32(), c = r.I32();
        if (!r.Ok()) { Net().Note("host: malformed SysCmd"); return; }
        if (seq > g_ackSeq) g_ackSeq = seq; // acknowledged whatever comes of it: the guest then takes our state of its controls
        ShipManager *ship = G_->GetShipManager(1);
        ShipManager *mine = G_->GetShipManager(0);
        WorldManager *world = G_->GetWorld();
        if (!ship || !mine || !world || ship->bDestroyed) return;
        char buf[220];
        if (kind == SC_TELEPORT)
        {
            // What CommandGui::OnLoop calls for a local player (FTLGame.exe 0x4090a0).
            CompleteShip *cs = world->playerShip ? world->playerShip->enemyShip : nullptr;
            TeleportSystem *tp = ship->teleportSystem;
            // The guest's button is only live when its copy of the teleporter
            // is charged; ours is the real one, so ask it too.
            bool have = cs && cs->shipManager == ship && tp && a >= 0;
            bool ok = have && tp->Charged() && !tp->GetLocked();
            if (ok) cs->InitiateTeleport(a, b);
            snprintf(buf, sizeof(buf), "host: guest teleporter: room %d command %d -> %s", a, b,
                     ok ? "done" : (have ? "refused (not charged / locked)" : "refused (no teleporter / ship)"));
        }
        else if (kind == SC_MIND)
        {
            MindSystem *ms = ship->mindSystem;
            int targetId = Mirror(b);
            ShipManager *target = G_->GetShipManager(targetId);
            bool ok = ms && target && a >= 0 && a < (int)target->ship.vRoomList.size() && !ms->GetLocked() && ms->Functioning();
            int n = 0;
            if (ok)
            {
                // Everyone in the room who is against the guest right now
                // (the host's crew, or the guest's own crew under the host's control).
                std::vector<CrewMember*> crew;
                for (CrewMember *cm : target->vCrewList)
                    if (cm && !cm->bDead && cm->iRoomId == a && !cm->IsDrone() && ((cm->iShipId != 1) != cm->bMindControlled)) crew.push_back(cm);
                n = (int)crew.size();
                ms->QueueMindControl(&crew, a, targetId);
            }
            snprintf(buf, sizeof(buf), "host: guest mind control: ship %d room %d -> %s (%d crew in the room)", targetId, a, ok ? "queued" : "refused", n);
        }
        else if (kind == SC_HACK_TARGET)
        {
            HackingSystem *hs = ship->hackingSystem;
            ShipSystem *sys = mine->GetSystem(a);
            bool ok = hs && sys && hs->CanHack();
            if (ok) hs->StartHacking(sys);
            snprintf(buf, sizeof(buf), "host: guest hacking: target system %d -> %s", a, ok ? (hs->queuedSystem == sys ? "queued" : "refused by the system") : "refused");
        }
        else if (kind == SC_HACK_PULSE)
        {
            HackingSystem *hs = ship->hackingSystem;
            bool ok = hs && hs->CanPulse();
            if (ok) hs->InitiatePulse();
            snprintf(buf, sizeof(buf), "host: guest hacking pulse -> %s", ok ? "started" : "refused");
        }
        else if (kind == SC_CREW_POWER)
        {
            CrewMember *cm = g_theirIds.Find((uint16_t)a);
            bool there = cm && (CrewOnShip(0, cm) || CrewOnShip(1, cm)) && !cm->bDead && cm->iShipId == 1 && !cm->IsDrone();
            CrewMember_Extend *ex = there ? CM_EX(cm) : nullptr;
            ActivatedPower *pw = ex && b >= 0 && b < (int)ex->crewPowers.size() ? ex->crewPowers[b] : nullptr;
            bool ok = pw && pw->enabled && pw->PowerReady() == PowerReadyState::POWER_READY;
            if (ok) pw->PreparePower();
            snprintf(buf, sizeof(buf), "host: guest crew #%d ability %d -> %s", a, b, ok ? "started" : (pw ? "refused (not ready)" : "refused (no such crew / ability)"));
        }
        else if (kind == SC_TEMPORAL)
        {
            TemporalSystem_Wrapper *ts = TemporalOf(ship);
            int targetId = Mirror(a);
            ShipManager *target = G_->GetShipManager(targetId);
            bool ok = ts && target && b >= 0 && b < (int)target->ship.vRoomList.size() && ts->IsReady();
            if (ok) { ts->queuedShipId = targetId; ts->queuedRoomId = b; ts->queuedSpeedUp = c != 0; }
            snprintf(buf, sizeof(buf), "host: guest time dilation: ship %d room %d %s -> %s", targetId, b, c ? "fast" : "slow", ok ? "queued" : "refused");
        }
        else if (kind == SC_POWER)
        {
            // What a click on the system's box does (SystemBox::MouseClick ->
            // ShipSystem::IncreasePower(1, true), right click -> DecreasePower(true);
            // FTLGame.exe 0x4cbf06 / 0x4cbd7d), from the level our real copy has now.
            ShipSystem *sys = (a >= 0 && b != 3 && b != 4) ? SysNth(ship, (size_t)a, b) : nullptr;
            int was = sys ? sys->powerState.first : -1;
            if (sys)
            {
                int want = std::max(0, std::min(sys->powerState.second, was + c));
                for (int guard = 0; guard < 16 && sys->powerState.first < want; ++guard) if (!sys->IncreasePower(1, true)) break;
                for (int guard = 0; guard < 16 && sys->powerState.first > want; ++guard) if (!sys->DecreasePower(true)) break;
            }
            snprintf(buf, sizeof(buf), "host: guest click: system %d power %+d -> %d to %d%s", b, c, was, sys ? sys->powerState.first : -1,
                     !sys ? " (no such system)" : (sys->powerState.first == was ? " (refused)" : ""));
        }
        else if (kind == SC_WEAPON || kind == SC_AUTOFIRE)
        {
            ProjectileFactory *pf = a < ARTILLERY_BASE ? WeaponAt(ship, a) : nullptr;
            bool on = b != 0;
            if (pf && kind == SC_WEAPON)
            {
                // What WeaponControl::SelectArmament / DeselectArmament call (FTLGame.exe 0x55155e / 0x55119a).
                if (on && !pf->powered) ship->PowerWeapon(pf, true, false);
                else if (!on && pf->powered) ship->DePowerWeapon(pf, true);
            }
            else if (pf && pf->autoFiring != on) pf->SetAutoFire(on);
            snprintf(buf, sizeof(buf), "host: guest click: weapon %d %s %s -> powered=%d autofire=%d%s", a, kind == SC_WEAPON ? "power" : "autofire", on ? "on" : "off",
                     pf && pf->powered ? 1 : 0, pf && pf->autoFiring ? 1 : 0, !pf ? " (no such weapon)" : ((kind == SC_WEAPON ? pf->powered : pf->autoFiring) == on ? "" : " (refused)"));
        }
        else if (kind == SC_DRONE)
        {
            DroneSystem *ds = ship->droneSystem;
            Drone *d = ds && a >= 0 && a < (int)ds->drones.size() ? ds->drones[a] : nullptr;
            bool on = b != 0;
            // What DroneControl::SelectArmament / DeselectArmament call for a local player.
            if (d && on && !d->powered) ship->PowerDrone(d, -1, true, false);
            else if (d && !on && d->powered) ship->DePowerDrone(d, true);
            snprintf(buf, sizeof(buf), "host: guest drone %d (%s) switched %s%s, deployed=%d, parts left %d", a, d && d->blueprint ? d->blueprint->name.c_str() : "?",
                     on ? "on" : "off", !d ? " (no such drone)" : (d->powered == on ? "" : " (refused)"), d && d->deployed ? 1 : 0, ship->GetDroneCount());
        }
        else if (kind == SC_DOOR)
        {
            std::vector<Door*> doors = AllDoors(ship);
            Door *d = a >= 0 && a < (int)doors.size() ? doors[a] : nullptr;
            bool open = b != 0;
            if (d && d->bOpen != open) { if (open) d->Open(); else d->Close(); }
            snprintf(buf, sizeof(buf), "host: guest door %d %s%s", a, open ? "opened" : "closed", !d ? " (no such door)" : (d->bOpen == open ? "" : " (refused)"));
        }
        else if (kind == SC_LUABOX) HostLuaBox(ship, a, b, c, buf, sizeof(buf));
        else if (kind == SC_CLOAK) { HostPressCloak(ship); return; }
        else if (kind == SC_BATTERY) { HostPressBattery(ship); return; }
        else snprintf(buf, sizeof(buf), "host: unknown SysCmd %d", kind);
        Net().Note(buf);
    }

    // The guest's roster, once, at the start: swap FTL's generated crew on
    // our copy of the guest's ship for the guest's real crew (race, name,
    // looks, skills, starting room). After that the host's fight decides who
    // is alive and where everyone stands.
    void HostRoster(ShipManager *ship, const std::vector<RemoteCrew> &remote)
    {
        std::vector<CrewMember*> local = OwnCrew(ship, 1);
        std::vector<CrewMember*> paired(remote.size(), nullptr);
        std::set<CrewMember*> used;
        for (size_t i = 0; i < remote.size(); ++i)
            for (CrewMember *c : local)
            {
                if (used.count(c) || c->species != remote[i].species || c->iRoomId != remote[i].room) continue;
                paired[i] = c;
                used.insert(c);
                break;
            }
        std::string removed, added;
        for (CrewMember *c : local)
            if (!used.count(c))
            {
                removed += c->species + " ";
                g_theirIds.Forget(c);
                ship->RemoveCrewmember(c);
                // RemoveCrewmember is FTL's "kill and drop": the clone bay
                // then cloned the removed crew back (seen 2026-12-02).
                c->clone_ready = false;
                c->bOutOfGame = true;
            }
        for (size_t i = 0; i < remote.size(); ++i)
        {
            if (!paired[i])
            {
                paired[i] = ship->AddCrewMemberFromString("", remote[i].species, false, remote[i].room, true, remote[i].male);
                if (paired[i]) added += remote[i].species + " ";
            }
            CrewMember *c = paired[i];
            if (!c) continue;
            g_theirIds.Set(remote[i].id, c);
            DressCrew(c, remote[i]);
            for (size_t k = 0; k < remote[i].skills.size() && k < 6; ++k)
                if (remote[i].skills[k] > 0) c->SetSkillProgress((int)k, remote[i].skills[k]);
        }
        Net().Note("crew: host took the guest's roster (" + std::to_string(remote.size()) + " crew)" +
                   (removed.empty() ? "" : ", removed " + removed) + (added.empty() ? "" : ", added " + added));
    }

    void HostApplyIntent(pvp::Reader &r)
    {
        uint32_t seq = r.U32();
        std::vector<WantPower> systems(r.U8());
        for (WantPower &w : systems) { w.type = r.U8(); w.power = r.U8(); }
        struct WantWeapon { bool powered, autofire; };
        std::vector<WantWeapon> weapons(r.U8());
        for (WantWeapon &w : weapons) { w.powered = r.U8() != 0; w.autofire = r.U8() != 0; }
        bool hasRoster = r.U8() != 0;
        std::vector<RemoteCrew> crew(hasRoster ? r.U8() : 0);
        for (RemoteCrew &c : crew)
        {
            c.id = r.U16(); c.species = r.Str(); c.room = r.I32(); c.slot = r.U8();
            ReadCrewLooks(r, c);
            c.skills.resize(r.U8());
            for (int &s : c.skills) s = r.U16();
        }
        std::vector<int> doorWish(r.U8());
        for (int &d : doorWish) d = r.U8();
        uint8_t cloakPresses = r.U8(), batteryPresses = r.U8();
        std::vector<int> droneWish(std::min<int>(r.U8(), 32));
        for (int &d : droneWish) d = r.U8();
        if (!r.Ok()) { Net().Note("host: malformed Intent"); return; }

        ShipManager *ship = G_->GetShipManager(1);
        if (!ship || ship->bDestroyed) return;
        // The guest's starting state (roster, power as it left the hangar,
        // doors, drones) is taken once. Everything after that arrives as
        // clicks (SysCmd): what the player pressed, never what the guest's
        // own copy happens to show.
        if (g_hostRosterDone || !hasRoster) return;
        g_hostIntentTaken = seq;
        (void)cloakPresses; (void)batteryPresses;

        g_wantPower = systems;
        HostEnforcePower();

        std::vector<ProjectileFactory*> *ws = Weapons(ship);
        if (ws)
        {
            for (size_t i = 0; i < ws->size() && i < weapons.size(); ++i)
            {
                ProjectileFactory *pf = (*ws)[i];
                if (!pf) continue;
                if (weapons[i].powered && !pf->powered) ship->weaponSystem->PowerWeapon(pf, true, false);
                else if (!weapons[i].powered && pf->powered) ship->weaponSystem->DePowerWeapon(pf, true);
                if (pf->autoFiring != weapons[i].autofire) pf->SetAutoFire(weapons[i].autofire);
            }
        }

        HostRoster(ship, crew);
        g_hostRosterDone = true;
        HostApplyDoors(ship, doorWish);
        HostApplyDrones(ship, droneWish);
        Net().Note("host: took the guest's starting controls (power, weapons, doors, drones) - from here on only its clicks");
    }

    void HostApplyWeaponCmd(pvp::Reader &r)
    {
        int idx = r.U8();
        int targetGuest = r.U8();
        std::vector<ShotPoint> pts = ReadPoints(r);
        if (!r.Ok()) { Net().Note("host: malformed WeaponCmd"); return; }

        ShipManager *ship = G_->GetShipManager(1);
        ProjectileFactory *pf = WeaponAt(ship, idx);
        if (!pf || idx >= ARTILLERY_BASE) { Net().Note("host: WeaponCmd for missing weapon " + std::to_string(idx)); return; }

        if (pts.empty())
        {
            pf->ClearAiming();
            Net().Note("host: guest weapon " + std::to_string(idx) + " aim cleared");
            return;
        }
        int target = Mirror(targetGuest);
        ShipManager *targetShip = G_->GetShipManager(target);
        if (!targetShip) return;
        std::vector<Pointf> points;
        for (const ShotPoint &sp : pts) points.push_back(DecodePoint(targetShip, sp));
        pf->Fire(points, target);
        pf->SelectChargeGoal();
        Net().Note("host: guest weapon " + std::to_string(idx) + " (" + (pf->blueprint ? pf->blueprint->name : std::string("?")) +
                   ") aimed at ship " + std::to_string(target) + " room " + std::to_string(pts[0].room));
    }

    // The guest ordered one of its crew somewhere: do exactly what FTL does
    // when a player right-clicks a room (it picks the square).
    void HostApplyCrewOrder(pvp::Reader &r)
    {
        uint16_t id = r.U16();
        int shipGuest = r.U8();
        int room = r.I32();
        int slot = r.I32();
        bool force = r.U8() != 0;
        if (!r.Ok()) { Net().Note("host: malformed CrewOrder"); return; }
        CrewMember *c = g_theirIds.Find(id);
        int shipId = Mirror(shipGuest);
        ShipManager *ship = G_->GetShipManager(shipId);
        char b[200];
        if (!c || !ship || !CrewOnShip(shipId, c) || c->bDead || c->iShipId != 1)
        {
            snprintf(b, sizeof(b), "host: crew order for #%u to ship %d room %d - no such crew member there", id, shipId, room);
            Net().Note(b);
            return;
        }
        if (room < 0 || room >= (int)ship->ship.vRoomList.size()) return;
        bool ok = c->MoveToRoom(room, slot, force);
        snprintf(b, sizeof(b), "host: guest crew #%u (%s) ordered to ship %d room %d slot %d -> %s, going to room %d square %d", id,
                 c->species.c_str(), shipId, room, slot, ok ? "ok" : "refused", CrewDestRoom(c), CrewDestSlot(c));
        Net().Note(b);
    }

    // A weapon just queued a volley (FTL made its projectiles; they leave the
    // barrel one by one as its fire animation plays).
    void HostVolley(ProjectileFactory *pf, int idx, const std::vector<Pointf> &aim, int chargeLevel)
    {
        if (pf->queuedProjectiles.empty() || !pf->blueprint) return;
        int target = pf->queuedProjectiles[0]->destinationSpace;
        ShipManager *targetShip = G_->GetShipManager(target);
        if (!targetShip) return;
        Ev e;
        e.kind = EV_FIRE;
        e.ship = pf->iShipId;
        e.idx = idx;
        e.target = target;
        e.weapon = pf->blueprint->name;
        e.charge = chargeLevel;
        for (const Pointf &p : aim) e.aim.push_back(EncodePoint(targetShip, p));
        int kind = pf->blueprint->typeName == "BEAM" ? PK_BEAM : (pf->blueprint->typeName == "BOMB" ? PK_BOMB : PK_SHOT);
        uint64_t now = pvp::NowMs();
        for (Projectile *p : pf->queuedProjectiles)
        {
            if (!p || FindHostShot(p)) continue;
            EvProj ep;
            ep.id = g_nextShotId++;
            ep.kind = kind;
            ep.entryAngle = p->entryAngle;
            if (kind == PK_BEAM)
            {
                BeamWeapon *beam = static_cast<BeamWeapon*>(p);
                ep.t1 = beam->target1;
                ep.t2 = beam->target2;
            }
            else ep.t1 = p->target;
            ep.look = LookOf(p);
            e.projs.push_back(ep);
            g_hostShots.push_back(HostShot{p, p->selfId, ep.id, pf->iShipId, kind, now, false, false});
            ++g_shotsFired;
        }
        if (e.projs.empty()) return;
        if (e.aim.empty()) e.aim.push_back(EncodePoint(targetShip, e.projs[0].t1));
        char b[220];
        snprintf(b, sizeof(b), "host: ship %d weapon %d (%s) fires %d projectile(s) #%u.. at ship %d room %d", e.ship, idx, e.weapon.c_str(),
                 (int)e.projs.size(), e.projs[0].id, target, e.aim[0].room);
        Net().Note(b);
        g_hostEvents.push_back(e);
    }

    int KindOfType(int type) { return type == 5 ? PK_BEAM : (type == 4 ? PK_BOMB : PK_SHOT); }
    int g_spawnsLogged = 0;

    // Host: `p` (in the projectile list right now) was announced by no weapon
    // volley: a drone's shot, a projectile made by a script, an asteroid, a
    // fragment... Tell the guest to make the same one. This is the one path
    // for every projectile that doesn't leave a weapon's barrel.
    HostShot *HostAnnounce(Projectile *p)
    {
        int type = p->GetType();
        if (type == 0) return nullptr; // shots between crew inside a ship: each copy draws its own
        Ev e;
        e.kind = EV_SPAWN;
        e.id = g_nextShotId++;
        e.type = type;
        Projectile_Extend *ex = PR_EX(p);
        if (ex) e.weapon = ex->name;
        e.ship = p->ownerId;
        e.idx = p->currentSpace;
        e.target = p->destinationSpace;
        e.start = p->position;
        e.finish = p->target;
        if (type == 5)
        {
            BeamWeapon *beam = static_cast<BeamWeapon*>(p);
            e.finish = beam->target1;
            e.point = beam->target2;
        }
        e.heading = p->heading;
        e.entryAngle = p->entryAngle;
        e.look = LookOf(p);
        g_hostEvents.push_back(e);
        g_hostShots.push_back(HostShot{p, p->selfId, e.id, p->ownerId, KindOfType(type), pvp::NowMs(), true, false});
        ++g_shotsFired;
        if (g_spawnsLogged < 200)
        {
            ++g_spawnsLogged;
            char b[220];
            snprintf(b, sizeof(b), "host: projectile #%u appeared outside a volley: type %d (%s) owner %d space %d -> %d", e.id, type, e.weapon.c_str(),
                     p->ownerId, p->currentSpace, p->destinationSpace);
            Net().Note(b);
        }
        return &g_hostShots.back();
    }

    // Host, every frame after FTL's update: every projectile in space is
    // either a weapon volley's (already numbered) or gets announced now.
    void HostScanProjectiles()
    {
        const std::vector<Projectile*> *live = LiveProjectiles();
        if (!live) return;
        for (Projectile *p : *live)
        {
            if (!p) continue;
            HostShot *s = FindHostShot(p);
            // (selfId is only compared once the shot was seen flying: it is read
            // then, not when the weapon queued it.)
            if (s && (!s->launched || s->selfId == p->selfId)) continue;
            if (s) g_hostShots.erase(g_hostShots.begin() + (s - &g_hostShots[0])); // an older projectile had this address
            HostAnnounce(p);
        }
    }

    // Host, from a collision hook: the projectile FTL is resolving right now.
    HostShot *HostShotFor(Projectile *p)
    {
        HostShot *s = FindHostShot(p);
        if (s || !p) return s;
        const std::vector<Projectile*> *live = LiveProjectiles();
        if (!live || !InList(*live, p)) return nullptr;
        return HostAnnounce(p); // hit something in the frame it appeared in
    }

    void HostTrackShots()
    {
        const std::vector<Projectile*> *live = LiveProjectiles();
        if (!live) return;
        uint64_t now = pvp::NowMs();
        for (size_t i = 0; i < g_hostShots.size();)
        {
            HostShot &s = g_hostShots[i];
            bool present = InList(*live, s.proj);
            if (present && !s.launched) { s.launched = true; s.selfId = s.proj->selfId; }
            if ((s.launched && !present) || (!s.launched && now - s.createdMs > 20000)) g_hostShots.erase(g_hostShots.begin() + i);
            else ++i;
        }
    }

    bool FrameSelfCheck(const std::vector<uint8_t> &body, std::string &why);
    int g_selfCheckFails = 0;
    bool g_selfCheckLogged = false;

    void HostSendFrame()
    {
        ShipManager *s0 = G_->GetShipManager(0);
        ShipManager *s1 = G_->GetShipManager(1);
        if (!s0 || !s1) return;
        pvp::Writer w(MsgType::Frame);
        w.U64(pvp::NowMs()).U32(g_ackSeq).U8(g_hostRosterDone ? 1 : 0).U32(g_hostIntentTaken).U32(g_cmdSeen).U32(g_fightId);
        WriteEnv(w, HostEnv());
        RegisterDroneCrew(s0, g_ownIds);
        RegisterDroneCrew(s1, g_theirIds);
        WriteShipState(w, s0, 0, g_ownIds);
        WriteShipState(w, s1, 1, g_theirIds);

        std::vector<ProjState> ps;
        const std::vector<Projectile*> *live = LiveProjectiles();
        if (live)
            for (const HostShot &s : g_hostShots)
                if (s.launched && s.kind == PK_SHOT && InList(*live, s.proj) && ps.size() < 255)
                {
                    Projectile *p = s.proj;
                    ps.push_back(ProjState{s.id, p->currentSpace, p->position.x, p->position.y, p->heading,
                                           (uint8_t)((p->startedDeath || p->dead) ? 1 : 0)});
                }
        w.U8((uint8_t)ps.size());
        for (const ProjState &p : ps)
        {
            w.U32(p.id).U8((uint8_t)p.space);
            WFix(w, p.x);
            WFix(w, p.y);
            w.I32((int32_t)std::lround(p.heading * 100.f)).U8(p.flags);
        }
        // Events last: they come and go, and everything before them then
        // keeps its place from frame to frame (see the delta below).
        w.U8((uint8_t)std::min<size_t>(g_hostEvents.size(), 255));
        for (size_t i = 0; i < g_hostEvents.size() && i < 255; ++i) WriteEv(w, g_hostEvents[i]);
        g_hostEvents.clear();

        // On the wire: type, U8 mode (0 = whole frame, 1 = changes against
        // the previous frame), payload. A whole frame goes out once a second
        // so a decoding problem can't last.
        std::vector<uint8_t> body(w.Data().begin() + 1, w.Data().end());
        std::vector<uint8_t> msg;
        msg.push_back((uint8_t)MsgType::Frame);
        bool whole = g_hostLastBody.empty() || g_framesSent % 60 == 0;
        if (!whole)
        {
            std::vector<uint8_t> d = pvp::DeltaEncode(g_hostLastBody, body);
            if (d.size() + 2 < body.size())
            {
                // + a check of the result, so a guest that missed a frame
                // (it drops frames while it isn't in the fight yet) notices.
                uint16_t sum = FrameSum(body);
                msg.push_back(1);
                msg.push_back((uint8_t)sum);
                msg.push_back((uint8_t)(sum >> 8));
                msg.insert(msg.end(), d.begin(), d.end());
            }
            else whole = true;
        }
        if (whole)
        {
            msg.push_back(0);
            msg.insert(msg.end(), body.begin(), body.end());
            // Once a second: read our own frame back the way the guest will.
            std::string why;
            bool ok = FrameSelfCheck(body, why);
            if (!ok && ++g_selfCheckFails <= 5) Net().Note("host: FRAME SELF-CHECK FAILED (" + why + ") - the guest can't read this frame");
            if (ok && !g_selfCheckLogged)
            {
                g_selfCheckLogged = true;
                Net().Note("host: frame self-check ok (" + std::to_string(body.size()) + " bytes read back exactly)");
            }
        }
        g_bytesSent += msg.size();
        g_hostLastBody.swap(body);
        if (AiRec()) PvpSpectateSend(msg); // (an AI fight has no guest: only the spectators get it)
        else Net().SendGame(msg);
        ++g_framesSent;
        if (g_framesSent % 1200 == 0)
            Net().Note("host: " + std::to_string(g_framesSent) + " frames sent, " + std::to_string((int)(g_bytesSent / g_framesSent)) +
                       " bytes per frame on average (a whole frame is " + std::to_string(g_hostLastBody.size()) + ")");
        g_anim.clear(); // recorded again during the next game frame
    }

    // ============================================================ GUEST

    struct FrameData
    {
        uint64_t hostMs = 0;
        uint32_t ack = 0;      // newest click (SysCmd sequence number) the host had applied
        bool rosterDone = false; // the host has our roster and starting controls
        uint32_t intentTaken = 0; // ... taken from our Intent with this number
        uint32_t cmdSeen = 0;     // newest of our numbered commands the host has done
        uint32_t fightId = 0;
        EnvState env;
        std::vector<Ev> events;
        ShipStateData ship[2]; // host numbering
        std::vector<ProjState> projs;
    };

    // A host projectile's copy on our screen.
    struct Ghost
    {
        Projectile *proj;
        uint32_t id;
        ProjectileFactory *weapon;
        int kind;
        bool launched, seen;
        uint64_t createdMs;
        uint64_t flyingSince; // first seen in our projectile list (0 = not yet)
    };

    std::deque<FrameData> g_frames;  // received, not yet due
    FrameData g_shown;               // newest frame that is due (what's on screen)
    bool g_haveShown = false;
    std::vector<Ghost> g_ghosts;
    std::map<ProjectileFactory*, Ev> g_pendingVolley;    // told to fire, FTL hasn't queued its projectiles yet
    std::map<ProjectileFactory*, uint64_t> g_armedUntil; // weapon may fire until this local time
    std::map<uint32_t, bool> g_results;                  // projectile id -> hit (from EV_DA, known as soon as it arrives)
    bool g_applyingShot = false;
    int64_t g_clockOffset = 0;      // local - host, smallest seen
    bool g_haveOffset = false;
    uint32_t g_intentSeq = 0;
    std::vector<uint8_t> g_lastIntentBody;
    InputSnap g_snap;
    // The starting state travels as Intent until the host has taken one; the
    // host says which (its number). What the player changed after that one
    // was built goes out as clicks the moment we hear (GuestHandover), so no
    // click is lost in between (until 0.9.2 one made in that ~0.3 s was).
    std::map<uint32_t, InputSnap> g_intentSnaps; // Intent number -> our controls when it was built
    bool g_handover = false;
    InputSnap TakeSnap(ShipManager *me);
    void SendDiffAsClicks(const InputSnap &was, const InputSnap &now);
    uint32_t g_lastAck = 0;
    bool g_rosterAcked = false;
    bool RosterAcked() { return g_rosterAcked; }
    uint32_t g_clickSeq = 0;      // guest: clicks sent so far (each SysCmd that changes a control carries its number)
    int g_framesShown = 0, g_resultsLate = 0, g_replayMismatch = 0, g_shotsLost = 0;
    uint64_t g_lastFrameAt = 0;

    // The impact being replayed right now (see GuestImpact and the hooks).
    struct Replay { Ghost *ghost = nullptr; const Ev *ev = nullptr; ShipManager *ship = nullptr; };
    Replay g_replay;

    Ghost *FindGhost(Projectile *p)
    {
        if (!p) return nullptr;
        for (Ghost &g : g_ghosts) if (g.proj == p) return &g;
        return nullptr;
    }
    Ghost *FindGhostById(uint32_t id)
    {
        for (Ghost &g : g_ghosts) if (g.id == id) return &g;
        return nullptr;
    }

    // ---- Guest: when to show which host frame (jitter buffer, 0.9.3).
    // Every frame carries the host's clock. `arrival - host clock` is the
    // clock difference plus that frame's travel time; its smallest value over
    // the last few seconds is the fastest trip, and how far the others lie
    // above it is the jitter the buffer has to cover. We show the host moment
    // `now - g_lag`, with g_lag = fastest + spread (98th percentile, so one
    // resent packet doesn't set it) + a margin. Until 0.9.2 this was the
    // smallest difference ever seen + a fixed 150 ms: far more than a good
    // line needs, and never corrected when the route got slower or the two
    // PCs' clocks drifted apart.
    // g_lag moves towards its target gently (the fight runs at most 5 %
    // faster or 50 % slower while it does), so the picture never jumps.
    struct Arrival { uint64_t at; int64_t diff; };
    std::deque<Arrival> g_arrivals;
    double g_lag = 0;            // local clock - host moment on screen
    double g_lagTarget = 0;
    int g_bufferMs = GUEST_DELAY_START_MS, g_spreadMs = 0;
    uint64_t g_lagUpdated = 0, g_lagMeasured = 0, g_timingSent = 0;
    const uint64_t ARRIVAL_WINDOW_MS = 8000;

    void GuestSeeHostTime(uint64_t hostMs)
    {
        uint64_t now = pvp::NowMs();
        int64_t diff = (int64_t)now - (int64_t)hostMs;
        g_arrivals.push_back(Arrival{ now, diff });
        while (!g_arrivals.empty() && now - g_arrivals.front().at > ARRIVAL_WINDOW_MS) g_arrivals.pop_front();
        if (!g_haveOffset)
        {
            g_haveOffset = true;
            g_clockOffset = diff;
            g_lagTarget = g_lag = (double)diff + GUEST_DELAY_START_MS;
            g_lagUpdated = now;
        }
        if (now - g_lagMeasured < 250 && g_lagMeasured != 0) return;
        g_lagMeasured = now;
        std::vector<int64_t> d;
        d.reserve(g_arrivals.size());
        for (const Arrival &a : g_arrivals) d.push_back(a.diff);
        std::sort(d.begin(), d.end());
        g_clockOffset = d.front();
        int64_t high = d[std::min(d.size() - 1, (size_t)(d.size() * 98 / 100))];
        g_spreadMs = (int)std::min<int64_t>(2000, high - d.front());
        // The first second has too few frames to trust a small spread.
        int want = g_spreadMs + GUEST_DELAY_MARGIN_MS;
        if (d.size() < 60) want = std::max(want, GUEST_DELAY_START_MS);
        g_bufferMs = std::max(GUEST_DELAY_MIN_MS, std::min(GUEST_DELAY_MAX_MS, want));
        g_lagTarget = (double)g_clockOffset + g_bufferMs;
    }

    // The host moment to show now.
    int64_t GuestShowTime(uint64_t now)
    {
        double dt = (double)(now - g_lagUpdated);
        g_lagUpdated = now;
        if (dt > 0 && dt < 1000)
        {
            if (g_lagTarget > g_lag) g_lag = std::min(g_lagTarget, g_lag + dt * 0.5);
            else g_lag = std::max(g_lagTarget, g_lag - dt * 0.05);
        }
        else g_lag = g_lagTarget;
        return (int64_t)now - (int64_t)g_lag;
    }

    std::vector<uint8_t> g_guestLastBody; // previous Frame as decoded, for the delta
    bool g_deltaBroken = false;

    // `body` = a whole frame without the message type byte.
    bool ParseFrame(const std::vector<uint8_t> &body, FrameData &f)
    {
        std::vector<uint8_t> raw;
        raw.push_back((uint8_t)MsgType::Frame);
        raw.insert(raw.end(), body.begin(), body.end());
        pvp::Reader r(raw);
        r.Type();
        f.hostMs = r.U64();
        f.ack = r.U32();
        f.rosterDone = r.U8() != 0;
        f.intentTaken = r.U32();
        f.cmdSeen = r.U32();
        f.fightId = r.U32();
        ReadEnv(r, f.env);
        ReadShipState(r, f.ship[0]);
        ReadShipState(r, f.ship[1]);
        f.projs.resize(r.U8());
        for (ProjState &p : f.projs)
        {
            p.id = r.U32();
            p.space = r.U8();
            p.x = RFix(r);
            p.y = RFix(r);
            p.heading = r.I32() / 100.f;
            p.flags = r.U8();
        }
        f.events.resize(r.U8());
        for (Ev &e : f.events) if (!ReadEv(r, e)) return false;
        return r.Ok();
    }

    bool FrameSelfCheck(const std::vector<uint8_t> &body, std::string &why)
    {
        std::vector<uint8_t> raw;
        raw.push_back((uint8_t)MsgType::Frame);
        raw.insert(raw.end(), body.begin(), body.end());
        pvp::Reader r(raw);
        r.Type();
        r.U64(); r.U32(); r.U8(); r.U32(); r.U32(); r.U32();
        EnvState env;
        ReadEnv(r, env);
        if (!r.Ok()) { why = "header / environment runs past the end"; return false; }
        ShipStateData a, b;
        ReadShipState(r, a);
        if (!r.Ok()) { why = "ship 0 state runs past the end"; return false; }
        ReadShipState(r, b);
        if (!r.Ok()) { why = "ship 1 state runs past the end"; return false; }
        int np = r.U8();
        for (int i = 0; i < np; ++i) { r.U32(); r.U8(); r.U16(); r.U16(); r.I32(); r.U8(); }
        int ne = r.U8();
        for (int i = 0; i < ne; ++i) { Ev e; if (!ReadEv(r, e)) { why = "event " + std::to_string(i) + " unreadable"; return false; } }
        if (!r.Ok()) { why = "projectiles / events run past the end"; return false; }
        if (r.Left() != 0) { why = std::to_string(r.Left()) + " bytes left over"; return false; }
        return true;
    }

    void GuestReceiveFrame(const std::vector<uint8_t> &raw)
    {
        if (raw.size() < 3) return;
        std::vector<uint8_t> body;
        if (raw[1] == 0) body.assign(raw.begin() + 2, raw.end());
        else if (raw.size() < 5 || g_guestLastBody.empty() || !pvp::DeltaDecode(g_guestLastBody, raw.data() + 4, raw.size() - 4, body) ||
                 FrameSum(body) != (uint16_t)(raw[2] | (raw[3] << 8)))
        {
            // Wait for the next whole frame (one a second).
            if (!g_deltaBroken) Net().Note("guest: can't decode a Frame delta - waiting for the next whole frame");
            g_deltaBroken = true;
            g_guestLastBody.clear();
            return;
        }
        g_deltaBroken = false;
        g_guestLastBody = body;
        FrameData f;
        if (!ParseFrame(body, f)) { Net().Note("guest: malformed Frame"); return; }
        GuestSeeHostTime(f.hostMs);
        while (!g_unacked.empty() && g_unacked.front().first <= f.cmdSeen) g_unacked.pop_front();
        if (f.fightId != 0 && f.fightId != g_fightId)
        {
            g_fightId = f.fightId;
            Net().SetFight(2, g_fightId);
            Net().Note("guest: this is fight #" + std::to_string(g_fightId));
        }
        if (g_awaitResume)
        {
            g_awaitResume = false;
            LinkResume("the host's frames are back");
        }
        if (f.rosterDone && !g_handover && Net().Spectating()) { g_handover = true; g_rosterAcked = true; g_intentSnaps.clear(); }
        if (f.rosterDone && !g_handover)
        {
            // Heard as the frame arrives, not when it is shown a buffer later.
            g_handover = true;
            g_rosterAcked = true;
            ShipManager *me = G_->GetShipManager(0);
            auto it = g_intentSnaps.find(f.intentTaken);
            if (me && !me->bDestroyed && it != g_intentSnaps.end())
            {
                InputSnap now = TakeSnap(me);
                uint32_t before = g_clickSeq;
                SendDiffAsClicks(it->second, now);
                g_snap = now;
                Net().Note("guest: the host took our starting controls from Intent #" + std::to_string(f.intentTaken) + "; " +
                           std::to_string(g_clickSeq - before) + " click(s) made since then sent now");
            }
            else Net().Note("guest: the host took our starting controls from Intent #" + std::to_string(f.intentTaken) + " (no record of it here)");
            g_intentSnaps.clear();
        }
        for (const Ev &e : f.events)
        {
            if (e.kind == EV_DA)
            {
                g_results[e.id] = e.hit != 0;
                if (e.fin & 1) { FinalDmg fd; fd.has = true; fd.negated = (e.fin & 2) != 0; fd.hull = e.finHull; fd.sys = e.finSys; fd.ion = e.finIon; g_final[e.id] = fd; }
            }
            else if (e.kind == EV_BEAMNEG) g_beamNeg.insert(((uint64_t)e.id << 8) | (uint64_t)(e.idx & 0xff));
        }
        if (g_final.size() > 4000) g_final.erase(g_final.begin(), std::next(g_final.begin(), 2000));
        if (g_beamNeg.size() > 4000) g_beamNeg.clear();
        g_frames.push_back(std::move(f));
        if (g_frames.size() > 2000) g_frames.pop_front();
    }

    std::vector<uint8_t> BuildIntentBody(ShipManager *me)
    {
        pvp::Writer w(MsgType::Intent); // type byte + body; seq is prepended when sending
        std::vector<ShipSystem*> systems;
        for (ShipSystem *sys : me->vSystemList) if (sys) systems.push_back(sys);
        w.U8(Clamp8((int)systems.size()));
        for (ShipSystem *sys : systems) w.U8(Clamp8(sys->iSystemType)).U8(Clamp8(sys->powerState.first));
        std::vector<ProjectileFactory*> *ws = Weapons(me);
        int nw = ws ? (int)ws->size() : 0;
        w.U8(Clamp8(nw));
        for (int i = 0; i < nw; ++i) w.U8((*ws)[i] && (*ws)[i]->powered ? 1 : 0).U8((*ws)[i] && (*ws)[i]->autoFiring ? 1 : 0);
        // The roster always travels: this message is only sent until the host has it.
        {
            std::vector<CrewMember*> crew = OwnCrew(me, 0);
            w.U8(1).U8(Clamp8((int)crew.size()));
            for (CrewMember *c : crew)
            {
                w.U16(g_ownIds.Get(c)).Str(c->species).I32(c->iRoomId).U8(Clamp8(CrewDestSlot(c)));
                WriteCrewLooks(w, c);
                w.U8(6);
                for (int k = 0; k < 6; ++k) w.U16((uint16_t)std::max(0, std::min(65535, c->GetSkillProgress(k).first)));
            }
        }
        const std::vector<Door*> doors = AllDoors(me);
        w.U8(Clamp8((int)doors.size()));
        for (size_t i = 0; i < doors.size() && i < 255; ++i) w.U8(doors[i] && doors[i]->bOpen ? 1 : 0);
        w.U8(0).U8(0); // (were the cloak / battery press counters; presses are SysCmds since 0.9)
        DroneSystem *ds = me->droneSystem;
        size_t nd = ds ? std::min<size_t>(ds->drones.size(), 32) : 0;
        w.U8((uint8_t)nd);
        for (size_t i = 0; i < nd; ++i) w.U8(ds->drones[i] && ds->drones[i]->powered ? 1 : 0);
        return w.Data();
    }

    void GuestSendIntent(bool force)
    {
        ShipManager *me = G_->GetShipManager(0);
        if (!me || g_rosterAcked || Net().Spectating()) return; // only the starting state; after that the host gets clicks (SysCmd)
        std::vector<uint8_t> body = BuildIntentBody(me);
        bool changed = body != g_lastIntentBody;
        uint64_t now = pvp::NowMs();
        if (!changed && !force && now - g_lastIntentSent < INTENT_EVERY_MS) return;
        if (changed)
        {
            ++g_intentSeq;
            g_lastIntentBody = body;
            g_intentSnaps[g_intentSeq] = TakeSnap(me);
            while (g_intentSnaps.size() > 64) g_intentSnaps.erase(g_intentSnaps.begin());
        }
        g_lastIntentSent = now;
        pvp::Writer w(MsgType::Intent);
        w.U32(g_intentSeq);
        std::vector<uint8_t> frame = w.Data();
        frame.insert(frame.end(), body.begin() + 1, body.end()); // skip body's type byte
        Net().SendGame(frame);
    }

    // The host's weapon queued a volley: fire our copy of that weapon. FTL
    // then queues the same projectiles here (bound to the host's by
    // GuestBindVolley) and plays the same fire animation.
    void GuestFire(const Ev &e)
    {
        int owner = Mirror(e.ship), target = Mirror(e.target);
        ShipManager *ship = G_->GetShipManager(owner);
        ShipManager *targetShip = G_->GetShipManager(target);
        ProjectileFactory *pf = WeaponAt(ship, e.idx);
        char b[240];
        if (!pf || !targetShip || e.projs.empty())
        {
            snprintf(b, sizeof(b), "guest: volley #%u for missing weapon %d of our ship %d", e.projs.empty() ? 0 : e.projs[0].id, e.idx, owner);
            Net().Note(b);
            return;
        }
        if (!pf->blueprint || pf->blueprint->name != e.weapon)
            Net().Note("guest: volley weapon mismatch: host " + e.weapon + ", ours " + (pf->blueprint ? pf->blueprint->name : std::string("?")));
        if (g_pendingVolley.count(pf))
        {
            ++g_shotsLost;
            Net().Note("guest: our copy of the weapon never fired the previous volley (" + e.weapon + ")");
        }
        g_pendingVolley[pf] = e;

        std::vector<Pointf> points;
        for (const ShotPoint &sp : e.aim) points.push_back(DecodePoint(targetShip, sp));
        // FTL only fires once it has one aim point per shot
        // (NumTargetsRequired, FTLGame.exe 0x40c7d0).
        int need = pf->NumTargetsRequired();
        for (int k = 0; !points.empty() && (int)points.size() < need && k < 16; ++k) points.push_back(points[k % points.size()]);
        g_applyingShot = true;
        pf->powered = true;
        if (pf->blueprint && pf->iAmmo < pf->blueprint->missiles) pf->iAmmo = pf->blueprint->missiles; // see the FireNextShot hook
        pf->Fire(points, target);
        g_applyingShot = false;
        // FTL fires only with a stored charge (FireNextShot checks
        // chargeLevel > 0, FTLGame.exe 0x40c140), not just a full bar.
        pf->cooldown.first = pf->cooldown.second;
        pf->chargeLevel = std::max(1, e.charge);
        g_armedUntil[pf] = pvp::NowMs() + 1500;
        snprintf(b, sizeof(b), "guest: firing our ship %d weapon %d (%s) for host volley #%u (%d projectile(s)) at ship %d room %d", owner, e.idx,
                 e.weapon.c_str(), e.projs[0].id, (int)e.projs.size(), target, e.aim.empty() ? -1 : e.aim[0].room);
        Net().Note(b);
    }

    // Our copy of the weapon queued its projectiles: they are the host's.
    void GuestBindVolley(ProjectileFactory *pf)
    {
        auto pv = g_pendingVolley.find(pf);
        if (pv == g_pendingVolley.end() || pf->queuedProjectiles.empty()) return;
        const Ev &e = pv->second;
        size_t n = std::min(pf->queuedProjectiles.size(), e.projs.size());
        uint64_t now = pvp::NowMs();
        for (size_t i = 0; i < n; ++i)
        {
            Projectile *p = pf->queuedProjectiles[i];
            const EvProj &ep = e.projs[i];
            if (!p || FindGhost(p)) continue;
            if (ep.kind == PK_BEAM)
            {
                // A beam sweeps from target1 towards target2: the point it has
                // reached is Projectile::target (and final_end), which
                // BeamWeapon::OnUpdate moves on every frame (FTLGame.exe
                // 0x435ec1) until it is a beam length from target1 (0x435f33).
                // Our copy of the weapon was fired with the aim points as the
                // host's weapon had them stored, and FTL's Fire turns a beam's
                // two points round, so our beam was built from the far end:
                // target1 / target2 were put right here, but the point it had
                // "reached" stayed at the far end, a whole beam length from
                // target1 - so it was over in its first frame. That is the beam
                // that "appears very briefly, without its trace" on the guest
                // (Robert, 0.11.0; seen in the film of build 3f4202e: host
                // final_end 105 -> 275 over 18 frames, guest 275 in frame 0,
                // gone in frame 1). The sweep starts where the host's does.
                BeamWeapon *beam = static_cast<BeamWeapon*>(p);
                bool turned = std::fabs(p->target.x - ep.t1.x) > 1.f || std::fabs(p->target.y - ep.t1.y) > 1.f;
                beam->target1 = ep.t1;
                beam->target2 = ep.t2;
                p->target = ep.t1;
                beam->final_end = ep.t1;
                static int noted = 0;
                if (turned && noted < 6)
                {
                    ++noted;
                    char b[200];
                    snprintf(b, sizeof(b), "guest: beam #%u: our copy was built starting at the far end - its sweep now starts at the host's first point (%.0f,%.0f) -> (%.0f,%.0f)", ep.id,
                             ep.t1.x, ep.t1.y, ep.t2.x, ep.t2.y);
                    Net().Note(b);
                }
            }
            else p->target = ep.t1;
            p->entryAngle = ep.entryAngle;
            ApplyLook(p, ep.look, ep.id);
            SafeDamage(p->damage);
            // A beam or bomb copy runs on FTL's own clock here, not at a
            // replayed moment. It keeps its damage so FTL shows the damage
            // numbers and room flashes (0.7 zeroed it and the guest saw no
            // numbers for beams); whatever it changes is overwritten by the
            // host's state before the frame is drawn, and it can never
            // destroy a ship: see the hook on ShipManager::OnLoop.
            PR_EX(p)->customDamage.Clear();
            g_ghosts.push_back(Ghost{p, ep.id, pf, ep.kind, false, false, now});
            ++g_shotsFired;
        }
        if (pf->queuedProjectiles.size() != e.projs.size())
        {
            char b[200];
            snprintf(b, sizeof(b), "guest: volley #%u: host made %d projectile(s), our copy made %d", e.projs[0].id, (int)e.projs.size(),
                     (int)pf->queuedProjectiles.size());
            Net().Note(b);
        }
        g_pendingVolley.erase(pv);
        g_armedUntil.erase(pf);
    }

    void AuditShot(const char *who, int hostShip, uint32_t id, const char *what, int value)
    {
        char b[120];
        snprintf(b, sizeof(b), "sync: %s ship %d shot %u %s = %d", who, hostShip, id, what, value);
        Net().Note(b);
    }

    int g_spawnProblems = 0, g_strays = 0, g_pdsImpactsLogged = 0;

    // The host announced a projectile that no weapon volley made: make the
    // same one from its blueprint. From here on it is a copy like any other
    // (follows the host's positions, impacts replayed).
    void GuestSpawn(const Ev &e)
    {
        WorldManager *world = G_->GetWorld();
        if (!world) return;
        auto s8 = [](int v) { return v >= 128 ? v - 256 : v; };
        int owner = Mirror(s8(e.ship)), space = Mirror(s8(e.idx)), dest = Mirror(s8(e.target));
        WeaponBlueprint *bp = e.weapon.empty() ? nullptr : G_->GetBlueprints()->GetWeaponBlueprint(e.weapon);
        SpaceManager &sm = world->space;
        Projectile *p = nullptr;
        switch (e.type)
        {
        case 1: if (bp) p = sm.CreateLaserBlast(bp, e.start, space, owner, e.finish, dest, e.heading); break;
        case 2: p = sm.CreateAsteroid(e.start, space, owner, e.finish, dest, e.heading); break;
        case 3: if (bp) p = sm.CreateMissile(bp, e.start, space, owner, e.finish, dest, e.heading); break;
        case 4: if (bp) p = sm.CreateBomb(bp, owner, e.finish, dest); break;
        case 5: if (bp) p = sm.CreateBeam(bp, e.start, space, owner, e.finish, e.point, dest, bp->length, e.heading); break;
        case 6: if (bp) p = sm.CreatePDSFire(bp, Point((int)e.start.x, (int)e.start.y), e.finish, dest, false); break;
        default: break;
        }
        char b[220];
        if (!p)
        {
            ++g_spawnProblems;
            snprintf(b, sizeof(b), "guest: can't make a copy of host projectile #%u: type %d, blueprint '%s'%s", e.id, e.type, e.weapon.c_str(),
                     bp ? "" : " (unknown here)");
            Net().Note(b);
            return;
        }
        p->entryAngle = e.entryAngle;
        ApplyLook(p, e.look, e.id);
        SafeDamage(p->damage);
        if (Projectile_Extend *ex = PR_EX(p)) ex->customDamage.Clear();
        g_ghosts.push_back(Ghost{p, e.id, nullptr, KindOfType(e.type), true, false, pvp::NowMs()});
        // A drone's shot: FTL plays the weapon's launch sound when the drone
        // fires, and our drones don't fire (the shot is this copy).
        ShipManager *ownerShip = (owner == 0 || owner == 1) ? G_->GetShipManager(owner) : nullptr;
        if (bp && !bp->effects.launchSounds.empty() && ownerShip && ownerShip->droneSystem)
            for (Drone *d : ownerShip->droneSystem->drones)
                if (d && d->deployed && d->blueprint && d->blueprint->weaponBlueprint == e.weapon)
                {
                    G_->GetSoundControl()->PlaySoundMix(bp->effects.launchSounds[random32() % bp->effects.launchSounds.size()], -1.f, false);
                    break;
                }
        ++g_shotsFired;
        if (g_spawnsLogged < 200)
        {
            ++g_spawnsLogged;
            snprintf(b, sizeof(b), "guest: made a copy of host projectile #%u: type %d (%s) owner %d space %d -> %d", e.id, e.type, e.weapon.c_str(), owner, space, dest);
            Net().Note(b);
        }
    }

    // Nothing flies on the guest's screen that the host doesn't have: a
    // projectile our own simulation made (a drone of ours firing, a script
    // reacting to a replayed shot) is taken out before it is drawn.
    void GuestDropStrays()
    {
        WorldManager *world = G_->GetWorld();
        if (!world) return;
        std::vector<Projectile*> &list = world->space.projectiles;
        for (size_t i = 0; i < list.size();)
        {
            Projectile *p = list[i];
            if (p && (FindGhost(p) || p->GetType() == 0)) { ++i; continue; }
            list.erase(list.begin() + i); // not freed: whatever made it may still hold it
            if (!p) continue;
            if (++g_strays <= 20)
            {
                Projectile_Extend *ex = PR_EX(p);
                char b[160];
                snprintf(b, sizeof(b), "guest: removed a projectile only our copy made: type %d (%s) owner %d", p->GetType(), ex ? ex->name.c_str() : "?", p->ownerId);
                Net().Note(b);
            }
        }
    }

    // Replay one impact of a host projectile on its copy here, through FTL's
    // own collision code, with the host's outcome forced (see the hooks on
    // Projectile::CollisionCheck, ShipManager::CollisionMoving and GetDodged).
    void GuestImpact(const Ev &e)
    {
        AuditShot("guest", e.ship, e.id, e.kind == EV_CM ? "shield" : "hit", e.kind == EV_CM ? e.type : e.hit);
        Ghost *g = FindGhostById(e.id);
        const std::vector<Projectile*> *live = LiveProjectiles();
        ShipManager *ship = G_->GetShipManager(Mirror(e.ship));
        if (!g || !live || !ship)
        {
            ++g_shotsLost;
            Net().Note("guest: impact of shot #" + std::to_string(e.id) + " but we have no copy of it");
            return;
        }
        if (g->kind != PK_SHOT) return; // bombs and beams run on our own copy's timer; the result is forced
        Projectile *p = g->proj;
        if (!InList(*live, p))
        {
            ++g_shotsLost;
            Net().Note("guest: impact of shot #" + std::to_string(e.id) + " but our copy hasn't left its weapon");
            return;
        }
        p->currentSpace = ship->iShipId;
        if (e.kind == EV_CM)
        {
            p->last_position = e.start;
            p->position = e.finish;
        }
        else
        {
            p->position = p->target;
            p->last_position = p->target;
            p->missed = false;
        }
        // A battery (PDS) shot has its own CollisionCheck (FTLGame.exe 0x44f6a0, read 2026-12-04): it hits only
        // if other->GetSelfId() == targetId, it is within a step of its aim point, destinationSpace == currentSpace,
        // neither Projectile::missed nor its OWN passedTarget (PDSFire shadows it) is set - then it sets that
        // passedTarget, calls DamageArea, and on a hit starts explosionAnimation and plays hitSolidSound. It never
        // sets startedDeath. The copy is put in exactly that state, so the impact shows when the host's did.
        PDSFire *pds = p->GetType() == 6 ? static_cast<PDSFire*>(p) : nullptr;
        char pdsWas[120] = "";
        if (pds && e.kind == EV_DA)
        {
            int selfId = ship->_collideable.GetSelfId();
            snprintf(pdsWas, sizeof(pdsWas), " [pds before: targetId %d/%d space %d->%d passed %d]", pds->targetId, selfId, pds->currentSpace,
                     pds->destinationSpace, pds->PDSFire::passedTarget ? 1 : 0);
            pds->targetId = selfId;
            pds->destinationSpace = ship->iShipId;
            pds->PDSFire::passedTarget = false;
            pds->PDSFire::missed = false;
        }
        bool wasDying = p->startedDeath;
        // The replayed hit shows its damage number, but only the host's state
        // (written right after this) may bring a hull to zero.
        ship->ship.hullIntegrity.first += 1000;
        g_replay.ghost = g;
        g_replay.ev = &e;
        g_replay.ship = ship;
        p->HS_CollisionCheck(&ship->_collideable);
        g_replay = Replay();
        ship->ship.hullIntegrity.first -= 1000;
        if (ship->ship.hullIntegrity.first < 1) ship->ship.hullIntegrity.first = 1;
        // Did FTL show what the host saw?
        bool ok = true;
        if (pds && e.kind == EV_DA) ok = pds->PDSFire::passedTarget && (!e.hit || pds->explosionAnimation.tracker.running);
        else if (e.kind == EV_DA) ok = e.hit ? (p->startedDeath && !wasDying) : p->missed;
        else if (e.type == 2) ok = p->hitTarget;
        if (!ok)
        {
            ++g_replayMismatch;
            char b[360];
            snprintf(b, sizeof(b), "guest: REPLAY MISMATCH shot #%u %s: host %d, our copy: dying=%d missed=%d hitTarget=%d%s", e.id,
                     e.kind == EV_CM ? "shield" : "hit", e.kind == EV_CM ? e.type : e.hit, p->startedDeath ? 1 : 0, p->missed ? 1 : 0, p->hitTarget ? 1 : 0, pdsWas);
            Net().Note(b);
        }
        else if (pds && e.kind == EV_DA && g_pdsImpactsLogged < 6)
        {
            ++g_pdsImpactsLogged;
            Net().Note("guest: battery shot #" + std::to_string(e.id) + " impact shown" + pdsWas);
        }
    }

    // Projectile copies follow the host's projectiles point for point.
    void GuestSlaveGhosts(const FrameData &a, const FrameData *b, float alpha)
    {
        const std::vector<Projectile*> *live = LiveProjectiles();
        if (!live) return;
        uint64_t now = pvp::NowMs();
        for (size_t i = 0; i < g_ghosts.size();)
        {
            Ghost &g = g_ghosts[i];
            bool present = InList(*live, g.proj);
            if (!present)
            {
                bool queued = false;
                if (!g.launched)
                {
                    ShipManager *owner = G_->GetShipManager(0);
                    for (int s = 0; s < 2 && !queued; ++s)
                    {
                        owner = G_->GetShipManager(s);
                        if (FactoryIndex(owner, g.weapon) >= 0)
                            queued = std::find(g.weapon->queuedProjectiles.begin(), g.weapon->queuedProjectiles.end(), g.proj) != g.weapon->queuedProjectiles.end();
                    }
                }
                if (g.launched || !queued || now - g.createdMs > 8000)
                {
                    if (!g.launched)
                    {
                        // A weapon switched off in the middle of its volley drops
                        // the rest of it, on the host too: not a lost shot.
                        bool off = false;
                        for (int sh = 0; sh < 2 && !off; ++sh)
                            if (FactoryIndex(G_->GetShipManager(sh), g.weapon) >= 0) off = !g.weapon->powered;
                        if (!off) ++g_shotsLost;
                        Net().Note("guest: shot #" + std::to_string(g.id) + (off ? " dropped - its weapon was switched off mid-volley" : " never left our copy of the weapon"));
                    }
                    g_ghosts.erase(g_ghosts.begin() + i);
                    continue;
                }
                ++i;
                continue;
            }
            g.launched = true;
            if (!g.flyingSince) g.flyingSince = now;
            if (g.kind != PK_SHOT) { ++i; continue; }
            Projectile *p = g.proj;
            const ProjState *pa = nullptr, *pb = nullptr;
            for (const ProjState &s : a.projs) if (s.id == g.id) { pa = &s; break; }
            if (!pa)
            {
                // The host's is gone (flew off, shot down): so is ours. One
                // the host never listed at all (gone in the frame it
                // appeared) would otherwise fly on here for ever.
                if ((g.seen || now - g.flyingSince > 1000) && !p->startedDeath && !p->dead) p->Kill();
                ++i;
                continue;
            }
            g.seen = true;
            if (b) for (const ProjState &s : b->projs) if (s.id == g.id) { pb = &s; break; }
            float x = pa->x, y = pa->y;
            if (pb && pb->space == pa->space && alpha > 0.f)
            {
                x += (pb->x - pa->x) * alpha;
                y += (pb->y - pa->y) * alpha;
            }
            if (!p->startedDeath)
            {
                int space = Mirror(pa->space);
                p->last_position = p->currentSpace == space ? p->position : Pointf(x, y);
                p->position = Pointf(x, y);
                p->currentSpace = space;
                p->heading = pa->heading;
            }
            ++i;
        }
    }

    void GuestShowFrame(const FrameData &a, const FrameData *b, float alpha)
    {
        g_lastAck = a.ack;
        g_rosterAcked = g_rosterAcked || a.rosterDone;
        g_anim.clear();
        ShipManager *mine = G_->GetShipManager(0);
        ShipManager *theirs = G_->GetShipManager(1);
        // Our own ship: take controls only when the host has applied our
        // latest wishes, otherwise our click would flicker back for a moment.
        // (a spectator has no wishes of its own: always the host's)
        bool ownControls = Net().Spectating() || (a.rosterDone && a.ack >= g_clickSeq);
        // (the host's ship numbers -> ours: Mirror, so a spectator watching the host keeps them as they are)
        int h0 = Mirror(0) & 1, h1 = Mirror(1) & 1;
        if (mine) ApplyShipState(mine, 0, a.ship[h0], b ? &b->ship[h0] : nullptr, alpha, ownControls, g_ownIds);
        if (theirs) ApplyShipState(theirs, 1, a.ship[h1], b ? &b->ship[h1] : nullptr, alpha, true, g_theirIds);
        GuestCrewAll(a.ship, b ? b->ship : nullptr, alpha);
        GuestSlaveGhosts(a, b, alpha);
        GuestZombies();
    }

    // Guest: the arena's environment is the host's (see EnvState).
    void GuestApplyEnv(const EnvState &e)
    {
        if ((int)e.hazard != g_envApplied) ApplyHazard(e.hazard, "guest: the host's");
        PvpArenaSetScenery(e.scenery);
        PvpArenaSetMirror(e.mirror, "guest: the host's setting");
        if (WorldManager *world = G_->GetWorld())
        {
            // FTL's sun / pulsar flash runs on this timer: ours shows the host's.
            world->space.flashTimer.running = e.flashRunning;
            world->space.flashTimer.currTime = e.flashT;
            world->space.flashTimer.currGoal = e.flashGoal;
        }
        for (auto &kv : playerVariables)
            if (kv.second != 0 && IsEnvVar(kv.first)) kv.second = 0;
        for (const auto &kv : e.vars) playerVariables[kv.first] = kv.second;
    }

    void SendSysCmd(uint8_t kind, int a, int b, int c, const char *what)
    {
        pvp::Writer w(MsgType::SysCmd);
        w.U32(g_clickSeq).U8(kind).I32(a).I32(b).I32(c);
        GuestSendCmd(w.Data());
        char buf[160];
        snprintf(buf, sizeof(buf), "guest: %s (%d, %d, %d) sent to the host", what, a, b, c);
        Net().Note(buf);
    }

    // ---- Guest: what the player clicked (0.9).
    // Player input reaches FTL between the end of our tick and the start of
    // FTL's next update (CApp::OnExecute: events, then OnLoop). So whatever
    // differs on our own ship between a snapshot taken at the end of the tick
    // and the moment just before the update is the player's doing - a click, a
    // hotkey, any UI path, with no need to know which FTL function it went
    // through - and nothing our own simulation or the host's state changed can
    // be mistaken for it. Each difference goes to the host as one click.
    InputSnap TakeSnap(ShipManager *me)
    {
        InputSnap s;
        s.valid = true;
        for (ShipSystem *sys : me->vSystemList) if (sys) { s.sysType.push_back(sys->iSystemType); s.sysPower.push_back(sys->powerState.first); }
        if (std::vector<ProjectileFactory*> *ws = Weapons(me))
            for (ProjectileFactory *pf : *ws) { s.wPow.push_back(pf && pf->powered ? 1 : 0); s.wAuto.push_back(pf && pf->autoFiring ? 1 : 0); }
        if (DroneSystem *ds = me->droneSystem)
            for (Drone *d : ds->drones) s.drones.push_back(d && d->powered ? 1 : 0);
        for (Door *d : AllDoors(me)) s.doors.push_back(d && d->bOpen ? 1 : 0);
        s.cloak = me->cloakSystem && me->cloakSystem->bTurnedOn;
        s.battery = me->batterySystem && me->batterySystem->bTurnedOn;
        return s;
    }

    void SendClick(uint8_t kind, int a, int b, int c, const char *what)
    {
        ++g_clickSeq;
        SendSysCmd(kind, a, b, c, what);
    }

    void SendDiffAsClicks(const InputSnap &was, const InputSnap &now)
    {
        if (now.sysType != was.sysType || now.wPow.size() != was.wPow.size() || now.drones.size() != was.drones.size() || now.doors.size() != was.doors.size()) return;
        for (size_t i = 0; i < now.sysPower.size(); ++i)
            if (now.sysPower[i] != was.sysPower[i] && now.sysType[i] != 3 && now.sysType[i] != 4) // weapons / drones: per item, below
                SendClick(SC_POWER, (int)i, now.sysType[i], now.sysPower[i] - was.sysPower[i], "click: system power");
        for (size_t i = 0; i < now.wPow.size(); ++i)
        {
            if (now.wPow[i] != was.wPow[i]) SendClick(SC_WEAPON, (int)i, now.wPow[i], 0, "click: weapon power");
            if (now.wAuto[i] != was.wAuto[i]) SendClick(SC_AUTOFIRE, (int)i, now.wAuto[i], 0, "click: weapon autofire");
        }
        for (size_t i = 0; i < now.drones.size(); ++i)
            if (now.drones[i] != was.drones[i]) SendClick(SC_DRONE, (int)i, now.drones[i], 0, "click: drone");
        for (size_t i = 0; i < now.doors.size(); ++i)
            if (now.doors[i] != was.doors[i]) SendClick(SC_DOOR, (int)i, now.doors[i], 0, "click: door");
        if (now.cloak && !was.cloak) SendClick(SC_CLOAK, 0, 0, 0, "click: cloak");
        if (now.battery && !was.battery) SendClick(SC_BATTERY, 0, 0, 0, "click: battery");
    }

    void GuestSendClicks()
    {
        if (Net().Spectating()) return; // (read only)
        ShipManager *me = G_->GetShipManager(0);
        if (!me || me->bDestroyed || !g_snap.valid) return;
        InputSnap now = TakeSnap(me);
        const InputSnap &was = g_snap;
        // The ship itself changed (a system / weapon / drone added): nothing to compare.
        bool same = now.sysType == was.sysType && now.wPow.size() == was.wPow.size() && now.drones.size() == was.drones.size() && now.doors.size() == was.doors.size();
        // Before the host has our starting state, that state (still being
        // sent) carries the change.
        if (same && g_rosterAcked) SendDiffAsClicks(was, now);
        g_snap = now;
    }

    // The host's crew member started an ability: start it on our copy, so
    // Hyperspace plays the same animation / sound / effect here. Whatever it
    // changes in the fight is the host's state a frame later anyway.
    void GuestPower(const Ev &e)
    {
        int owner = Mirror(e.ship) & 1;
        CrewMember *c = IdsFor(owner).Find((uint16_t)e.id);
        bool there = c && (CrewOnShip(0, c) || CrewOnShip(1, c)) && !c->IsDrone();
        CrewMember_Extend *ex = there ? CM_EX(c) : nullptr;
        ActivatedPower *pw = ex && e.idx < (int)ex->crewPowers.size() ? ex->crewPowers[e.idx] : nullptr;
        char buf[160];
        snprintf(buf, sizeof(buf), "sync: guest ship %d ability %u power %d = %d", e.ship, e.id, e.idx, pw ? 1 : 0);
        Net().Note(buf);
        if (!pw) { ++g_crewProblems; return; }
        g_applyingState = true;
        pw->PreparePower();
        g_applyingState = false;
    }

    // The host's crew member started beaming out: the same animation here
    // (it only animates: status and the teleport strip, FTLGame.exe 0x472d40).
    // The crew member changes ship when the host's state lists it there.
    void GuestCrewFx(const Ev &e)
    {
        int owner = Mirror(e.ship) & 1;
        CrewMember *c = IdsFor(owner).Find((uint16_t)e.id);
        bool there = c && (CrewOnShip(0, c) || CrewOnShip(1, c)) && !c->bDead;
        char buf[160];
        snprintf(buf, sizeof(buf), "sync: guest ship %d crewfx %u beamout = %d", e.ship, e.id, there ? 1 : 0);
        Net().Note(buf);
        if (!there || e.idx != 1) return;
        g_applyingState = true;
        c->StartTeleport();
        g_applyingState = false;
    }

    // Guest, before FTL's update: catch what the player queued this frame.
    // A room is locked down on the host: the same lockdown here, through the
    // same call, with the host's definition (how long, how strong, its look).
    bool g_replayLockdown = false;
    void GuestLockdown(const Ev &e)
    {
        ShipManager *ship = G_->GetShipManager(Mirror(e.ship));
        if (!ship || e.idx < 0 || e.idx >= (int)ship->ship.vRoomList.size()) return;
        CustomLockdownDefinition def;
        def.duration = e.heading;
        def.health = e.dmg;
        def.color = GL_Color(((e.id >> 24) & 255) / 255.f, ((e.id >> 16) & 255) / 255.f, ((e.id >> 8) & 255) / 255.f, (e.id & 255) / 255.f);
        def.canDilate = e.type != 0;
        def.anims.clear();
        size_t from = 0;
        while (from < e.weapon.size())
        {
            size_t to = e.weapon.find(',', from);
            if (to == std::string::npos) to = e.weapon.size();
            if (to > from) def.anims.push_back(e.weapon.substr(from, to - from));
            from = to + 1;
        }
        CustomLockdownDefinition *oldDef = CustomLockdownDefinition::currentLockdown;
        CustomDamage *oldDmg = CustomDamageManager::currentWeaponDmg;
        CustomLockdownDefinition::currentLockdown = &def;
        CustomDamageManager::currentWeaponDmg = nullptr;
        g_replayLockdown = true;
        ship->ship.LockdownRoom(e.idx, e.start);
        g_replayLockdown = false;
        CustomDamageManager::currentWeaponDmg = oldDmg;
        CustomLockdownDefinition::currentLockdown = oldDef;
        char b[160];
        snprintf(b, sizeof(b), "sync: guest ship %d lockdown %d room = 1", e.ship, e.idx);
        Net().Note(b);
    }

    void GuestPreUpdate()
    {
        GuestSendClicks();
        TemporalSystem_Wrapper *ts = TemporalOf(G_->GetShipManager(0));
        if (ts && ts->queuedRoomId != -1 && ts->queuedShipId != -1)
        {
            SendSysCmd(SC_TEMPORAL, ts->queuedShipId, ts->queuedRoomId, ts->queuedSpeedUp ? 1 : 0, "time dilation");
            ts->queuedRoomId = -1;
            ts->queuedShipId = -1;
        }
    }

    void GuestTick()
    {
        uint64_t now = pvp::NowMs();
        // First: anything the player just changed on our own ship goes out
        // (and bumps the Intent number), so the frame shown below doesn't
        // write the host's older value back over a fresh click.
        GuestSendIntent(false);
        if (g_haveOffset && now - g_timingSent >= 250) // (also the guest's sign of life: the host pauses the fight when it hears nothing)
        {
            g_timingSent = now;
            pvp::Writer w(MsgType::Timing);
            w.U16((uint16_t)g_bufferMs).U16((uint16_t)std::min(65535, g_spreadMs));
            Net().SendGame(w.Data());
        }
        GuestDropStrays();
        if (g_haveOffset)
        {
            // The host moment we show now.
            int64_t show = GuestShowTime(now);
            while (!g_frames.empty() && (int64_t)g_frames.front().hostMs <= show)
            {
                g_shown = std::move(g_frames.front());
                g_frames.pop_front();
                g_haveShown = true;
                ++g_framesShown;
                g_lastFrameAt = now;
                for (const Ev &e : g_shown.events)
                {
                    if (e.kind == EV_FIRE) GuestFire(e);
                    else if (e.kind == EV_SPAWN) GuestSpawn(e);
                    else if (e.kind == EV_POWER) GuestPower(e);
                    else if (e.kind == EV_LOCK) GuestLockdown(e);
                    else if (e.kind == EV_CREWFX) GuestCrewFx(e);
                    else if (e.kind == EV_BEAMNEG) {} // (used from the moment it arrived, see g_beamNeg)
                    else GuestImpact(e);
                }
                g_shown.events.clear();
            }
            if (g_haveShown)
            {
                const FrameData *next = g_frames.empty() ? nullptr : &g_frames.front();
                float alpha = 0.f;
                if (next && next->hostMs > g_shown.hostMs)
                    alpha = std::max(0.f, std::min(1.f, (float)(show - (int64_t)g_shown.hostMs) / (float)(next->hostMs - g_shown.hostMs)));
                GuestApplyEnv(g_shown.env);
                GuestShowFrame(g_shown, next, alpha);
            }
        }
        GuestDropStrays(); // whatever a replay just made on its own is never drawn
        // Last thing in the tick: from here until FTL's next update only the player changes our controls.
        ShipManager *me = G_->GetShipManager(0);
        g_snap = (me && !me->bDestroyed) ? TakeSnap(me) : InputSnap();
    }

    // ---- the connection under the fight (see the top of the shared state)
    void LinkWait(const std::string &why, bool stall)
    {
        if (g_link != LINK_OK) return;
        g_link = LINK_WAIT;
        g_linkStall = stall;
        g_linkSince = pvp::NowMs();
        g_linkWhy = why;
        PvpArenaLinkPause(true);
        Net().Note("link: fight PAUSED - " + why + (stall ? " (the connection is still there)" : "; looking for the opponent again, for up to " +
                   std::to_string(Net().GetConfig().reconnectSeconds) + " s"));
    }

    void LinkResume(const char *why)
    {
        if (g_link != LINK_WAIT) return;
        g_link = LINK_OK;
        g_awaitResume = false;
        PvpArenaLinkPause(false);
        Net().Note(std::string("link: fight GOES ON (") + why + ") after " + std::to_string((int)(pvp::NowMs() - g_linkSince)) + " ms paused");
    }

    void LinkOver(const std::string &why, bool won)
    {
        if (g_link == LINK_OVER) return;
        g_link = LINK_OVER;
        g_linkWon = won;
        g_linkWhy = why;
        g_awaitResume = false;
        PvpArenaLinkPause(false);
        Net().SetFight(0, 0);
        Net().Note("link: fight OVER - " + why + (won ? " - ours by forfeit" : ""));
    }

    // A new connection that continues this fight (pvp::Session::Resumed).
    void BeginResume()
    {
        ++g_reconnects;
        g_awaitResume = true;
        g_linkStall = false;
        if (g_link == LINK_OK) LinkWait("reconnected", false); // (the drop itself went unnoticed: it was that quick)
        ShipManager *me = G_->GetShipManager(0);
        if (me) Net().SendGame(BuildLoadout(me));
        if (IsHost())
        {
            g_hostLastBody.clear(); // the next Frame is a whole one
            Net().Note("link: reconnected into fight #" + std::to_string(g_fightId) + " - waiting for the guest to say where it is");
            return;
        }
        // Guest: everything that belonged to the old stream goes; what we
        // show stays on screen until the host's frames are back.
        g_frames.clear();
        g_guestLastBody.clear();
        g_deltaBroken = false;
        g_arrivals.clear();
        g_haveOffset = false;
        g_lagMeasured = 0;
        g_results.clear();
        g_pendingVolley.clear();
        g_armedUntil.clear();
        g_replay = Replay();
        // Copies of the host's projectiles: the host announces every one
        // that is still flying again (HostResume), so ours start afresh.
        g_ghosts.clear();
        if (WorldManager *world = G_->GetWorld())
        {
            std::vector<Projectile*> &list = world->space.projectiles;
            list.erase(std::remove_if(list.begin(), list.end(), [](Projectile *pr) { return !pr || pr->GetType() != 0; }), list.end());
        }
        pvp::Writer w(MsgType::Resume);
        w.U32(g_fightId).U64(g_haveShown ? g_shown.hostMs : 0).U32((uint32_t)g_unacked.size());
        Net().SendGame(w.Data());
        for (const auto &c : g_unacked) Net().SendGame(c.second);
        Net().Note("link: reconnected into fight #" + std::to_string(g_fightId) + " - told the host, " + std::to_string(g_unacked.size()) +
                   " order(s) it hadn't confirmed sent again");
    }

    void HostResume(pvp::Reader &r)
    {
        uint32_t fight = r.U32();
        uint64_t lastShown = r.U64();
        uint32_t pending = r.U32();
        if (!r.Ok() || fight != g_fightId)
        {
            Net().Note("link: the guest wants to carry on fight #" + std::to_string(fight) + ", ours is #" + std::to_string(g_fightId));
            LinkOver("the opponent is in another fight", false);
            return;
        }
        // Every projectile is announced again as it flies now (the guest threw its copies away).
        g_hostShots.clear();
        g_hostLastBody.clear();
        Net().Note("link: the guest is back (it last showed host time " + std::to_string((unsigned long long)lastShown) + ", " + std::to_string(pending) +
                   " order(s) coming again); whole frame and every flying projectile sent afresh");
        LinkResume("the guest is back");
    }

    bool IsArmed(ProjectileFactory *pf)
    {
        auto it = g_armedUntil.find(pf);
        return it != g_armedUntil.end() && pvp::NowMs() <= it->second;
    }

    bool IsGuestFight() { return PvpArenaFighting() && !IsHost(); }
    bool IsHostFight() { return PvpArenaFighting() && IsHost(); }
    bool AiRec() { return g_aiRec && PvpArenaAiFighting(); }
    bool HostSide() { return IsHostFight() || AiRec(); }
    bool InFight() { return PvpArenaFighting() || AiRec(); }

    // ---- sync audit (host numbering on both sides): every change of a watched
    // value is logged by both games; pvp/tools/sync_report.py pairs them up.
    // ---- sync audit (host numbering on both sides)
    struct AuditShip
    {
        std::map<std::string, int> crewRoom, crewSlot, crewRepair;
        std::map<int, int> power, health, manned;
        std::map<int, int> fires;
        int view = -1;
        int shields = -1, hull = -1, cloak = -1, battery = -1;
        std::vector<int> doors;
        std::map<int, int> drones, misc; // drone slot -> flags; misc: see AuditMisc
    };
    AuditShip g_audit[2];

    void AuditShipNow(ShipManager *ship, int localId, const char *who)
    {
        if (!ship) return;
        int hostId = IsHost() ? localId : Mirror(localId);
        AuditShip &a = g_audit[localId];
        char b[200];
        // Crew are named by race + count (the two games may list them in a
        // different order).
        // Crew are named by their crew number (the same on both sides).
        CrewIds &ids = (localId == 0) ? g_ownIds : g_theirIds;
        for (CrewMember *c : OwnCrew(ship, localId))
        {
            auto idIt = ids.idOf.find(c);
            if (idIt == ids.idOf.end() || idIt->second >= 0x8000) continue;
            // Host ship 1's crew carry the guest's numbers and vice versa: tell them apart.
            int k = idIt->second;
            std::string key = std::to_string(k);
            auto it = a.crewRoom.find(key);
            if (it == a.crewRoom.end() || it->second != c->iRoomId)
            {
                a.crewRoom[key] = c->iRoomId;
                snprintf(b, sizeof(b), "sync: %s ship %d crew %d %s room = %d", who, hostId, k, c->species.c_str(), c->iRoomId);
                Net().Note(b);
            }
            // What the animation shows them doing.
            int repairing = 0;
            bool moving = false;
            auto an = c->crewAnim ? g_anim.find(c->crewAnim) : g_anim.end();
            if (an != g_anim.end())
            {
                repairing = (an->second.flags & CF_REPAIRING) ? 1 : 0;
                moving = (an->second.flags & CF_MOVING) != 0;
                auto rp = a.crewRepair.find(key);
                if (rp == a.crewRepair.end() || rp->second != repairing)
                {
                    a.crewRepair[key] = repairing;
                    snprintf(b, sizeof(b), "sync: %s ship %d crew %d %s repairing = %d", who, hostId, k, c->species.c_str(), repairing);
                    Net().Note(b);
                }
            }
            // Which square they stand on (only once they've stopped walking).
            bool still = an != g_anim.end() && !moving;
            Room *rm = (c->iRoomId >= 0 && c->iRoomId < (int)ship->ship.vRoomList.size()) ? ship->ship.vRoomList[c->iRoomId] : nullptr;
            int slot = -1;
            if (rm && rm->rect.w >= 35)
                slot = (int)std::floor((c->y - rm->rect.y + 1.f) / 35.f) * (rm->rect.w / 35) + (int)std::floor((c->x - rm->rect.x + 1.f) / 35.f);
            auto st = a.crewSlot.find(key);
            if (still && (st == a.crewSlot.end() || st->second != slot))
            {
                a.crewSlot[key] = slot;
                snprintf(b, sizeof(b), "sync: %s ship %d crew %d %s square = %d", who, hostId, k, c->species.c_str(), slot);
                Net().Note(b);
            }
        }
        for (ShipSystem *sys : ship->vSystemList)
        {
            if (!sys) continue;
            int label = SysLabel(ship, sys);
            auto it = a.power.find(label);
            if (it == a.power.end() || it->second != sys->powerState.first)
            {
                a.power[label] = sys->powerState.first;
                snprintf(b, sizeof(b), "sync: %s ship %d system %d power = %d", who, hostId, label, sys->powerState.first);
                Net().Note(b);
            }
        }
        for (ShipSystem *sys : ship->vSystemList)
        {
            if (!sys) continue;
            int label = SysLabel(ship, sys);
            auto it = a.health.find(label);
            if (it == a.health.end() || it->second != sys->healthState.first)
            {
                a.health[label] = sys->healthState.first;
                snprintf(b, sizeof(b), "sync: %s ship %d system %d health = %d", who, hostId, label, sys->healthState.first);
                Net().Note(b);
            }
        }
        for (ShipSystem *sys : ship->vSystemList)
        {
            if (!sys) continue;
            int label = SysLabel(ship, sys);
            auto it = a.manned.find(label);
            if (it == a.manned.end() || it->second != sys->iActiveManned)
            {
                a.manned[label] = sys->iActiveManned;
                snprintf(b, sizeof(b), "sync: %s ship %d system %d manned = %d", who, hostId, label, sys->iActiveManned);
                Net().Note(b);
            }
        }
        // What this player sees of the other ship (each player's own sensors
        // decide, so the two copies differ by design: not a "sync:" line).
        if (localId == 1)
        {
            int hidden = 0, rooms = (int)ship->ship.vRoomList.size();
            for (Room *rm : ship->ship.vRoomList) if (rm && rm->bBlackedOut) ++hidden;
            ShipManager *me = G_->GetShipManager(0);
            ShipSystem *sens = me ? me->GetSystem(7) : nullptr;
            int key = hidden * 1000 + (sens ? sens->GetEffectivePower() * 10 + sens->iActiveManned : 999);
            if (key != a.view)
            {
                a.view = key;
                snprintf(b, sizeof(b), "view: %s sees %d of %d rooms of the other ship (own sensors: effective power %d, manned %d)", who, rooms - hidden, rooms,
                         sens ? sens->GetEffectivePower() : -1, sens ? sens->iActiveManned : -1);
                Net().Note(b);
            }
        }
        {
            int fires = ship->GetFireCount();
            auto it = a.fires.find(0);
            if (it == a.fires.end() || it->second != fires)
            {
                a.fires[0] = fires;
                snprintf(b, sizeof(b), "sync: %s ship %d fire 0 squares = %d", who, hostId, fires);
                Net().Note(b);
            }
        }
        if (ship->shieldSystem && ship->shieldSystem->shields.power.first != a.shields)
        {
            a.shields = ship->shieldSystem->shields.power.first;
            snprintf(b, sizeof(b), "sync: %s ship %d shield 0 layers = %d", who, hostId, a.shields);
            Net().Note(b);
        }
        const std::vector<Door*> doors = AllDoors(ship);
        a.doors.resize(doors.size(), -1);
        for (size_t i = 0; i < doors.size(); ++i)
        {
            int open = doors[i] && doors[i]->bOpen ? 1 : 0;
            if (open == a.doors[i]) continue;
            a.doors[i] = open;
            snprintf(b, sizeof(b), "sync: %s ship %d door %d open = %d", who, hostId, (int)i, open);
            Net().Note(b);
        }
        int cloak = ship->cloakSystem && ship->cloakSystem->bTurnedOn ? 1 : 0;
        if (ship->cloakSystem && cloak != a.cloak)
        {
            a.cloak = cloak;
            snprintf(b, sizeof(b), "sync: %s ship %d cloak 0 on = %d", who, hostId, cloak);
            Net().Note(b);
        }
        int battery = ship->batterySystem && ship->batterySystem->bTurnedOn ? 1 : 0;
        if (ship->batterySystem && battery != a.battery)
        {
            a.battery = battery;
            snprintf(b, sizeof(b), "sync: %s ship %d battery 0 on = %d", who, hostId, battery);
            Net().Note(b);
        }
        // Drones (slot 90 = the hacking system's): 1 powered, 2 out, 4 destroyed.
        auto drone = [&](int slot, Drone *d)
        {
            int v = (d->powered ? 1 : 0) | (d->deployed ? 2 : 0) | (d->bDead ? 4 : 0);
            auto it = a.drones.find(slot);
            if (it != a.drones.end() && it->second == v) return;
            a.drones[slot] = v;
            snprintf(b, sizeof(b), "sync: %s ship %d drone %d state = %d", who, hostId, slot, v);
            Net().Note(b);
        };
        if (ship->droneSystem)
            for (size_t i = 0; i < ship->droneSystem->drones.size() && i < 32; ++i)
                if (ship->droneSystem->drones[i]) drone((int)i, ship->droneSystem->drones[i]);
        if (ship->hackingSystem) drone(90, &ship->hackingSystem->drone);
        // One number each: who is aboard, who is controlled, what is being hacked, stocks.
        auto misc = [&](int key, const char *kind, const char *what, int v)
        {
            auto it = a.misc.find(key);
            if (it != a.misc.end() && it->second == v) return;
            a.misc[key] = v;
            snprintf(b, sizeof(b), "sync: %s ship %d %s 0 %s = %d", who, hostId, kind, what, v);
            Net().Note(b);
        };
        int boarders = 0, controlled = 0, crewDrones = 0, aboard = 0;
        for (CrewMember *c : ship->vCrewList)
        {
            if (!c || c->bDead || c->bOutOfGame) continue;
            if (c->IsDrone()) { ++crewDrones; continue; }
            ++aboard;
            if (c->iShipId != localId) ++boarders;
            if (c->bMindControlled) ++controlled;
        }
        misc(1, "aboard", "crew", aboard);
        misc(2, "aboard", "boarders", boarders);
        misc(3, "aboard", "mindcontrolled", controlled);
        misc(4, "aboard", "crewdrones", crewDrones);
        if (HackingSystem *hs = ship->hackingSystem)
        {
            misc(5, "hack", "active", hs->bHacking ? 1 : 0);
            misc(6, "hack", "target", hs->bHacking && hs->currentSystem ? hs->currentSystem->iSystemType : -1);
        }
        int hacked = 0;
        for (ShipSystem *sys : ship->vSystemList) if (sys && sys->iHackEffect > 0) hacked += 1 + sys->iSystemType * 10;
        misc(7, "hack", "hackedsystems", hacked);
        misc(8, "stock", "missiles", ship->GetMissileCount());
        misc(9, "stock", "droneparts", ship->GetDroneCount());
        if (TemporalSystem_Wrapper *ts = TemporalOf(ship)) misc(10, "temporal", "on", ts->bTurnedOn ? 1 : 0);
        // How many of this ship's crew are dead and waiting for / in its clone bay.
        // (Until 0.10.0 this line was `busy` = fTimeToClone >= 0, which says nothing:
        // CloneSystem::OnLoop, FTLGame.exe 0x61e850 / 0x61e88e, sets an idle bay's
        // timer to -1 and then to 0 in the same update, and a starting one to -1
        // for one update. The host logged single-frame flips the guest never had.)
        if (ship->cloneSystem)
        {
            int waiting = 0;
            if (CrewMemberFactory *cf = G_->GetCrewFactory())
                for (CrewMember *c : cf->crewMembers)
                    if (c && c->iShipId == localId && c->bDead && c->clone_ready && !c->IsDrone()) ++waiting;
            misc(11, "clone", "waiting", waiting);
        }
        int eroding = 0;
        for (Room *room : ship->ship.vRoomList) { Room_Extend *rx = room ? RM_EX(room) : nullptr; if (rx && rx->erosion.timer > 0.f) ++eroding; }
        misc(12, "room", "eroding", eroding);

        if (ship->ship.hullIntegrity.first != a.hull)
        {
            a.hull = ship->ship.hullIntegrity.first;
            snprintf(b, sizeof(b), "sync: %s ship %d hull 0 points = %d", who, hostId, a.hull);
            Net().Note(b);
        }
    }

    void Audit()
    {
        const char *who = IsHost() ? "host" : "guest";
        AuditShipNow(G_->GetShipManager(0), 0, who);
        AuditShipNow(G_->GetShipManager(1), 1, who);
    }

}

// Set by PvpHooks.cpp while FTL's own game update runs (CApp::OnLoop).
// Player input arrives outside it, which is how the guest tells a player's
// crew order from FTL moving crew on its own.
bool g_pvpInGameLoop = false;
bool g_pvpInputPhase = false;

// ============================================================ public

bool PvpLinkPaused() { return g_link == LINK_WAIT; }

// Spectating (PvpSpectate.cpp): which way round the watched fight is shown, and the host making its next Frame
// a whole one (somebody has just begun watching: they can't read changes against frames they never had).
void PvpCombatSpectateSide(bool hostOnLeft, bool applyLoadouts) { g_specHostSide = hostOnLeft; g_specLoadouts = applyLoadouts; }
void PvpCombatWholeFrameNext() { g_hostLastBody.clear(); }

std::string PvpCombatStatus()
{
    if (!PvpArenaFighting()) return std::string();
    if (g_link == LINK_OVER) return (g_linkWon ? "VICTORY BY FORFEIT - " : "FIGHT OVER - ") + g_linkWhy + " (Esc > Hangar for a new fight)";
    if (g_link == LINK_WAIT)
    {
        int left = Net().GetConfig().reconnectSeconds - (int)((pvp::NowMs() - g_linkSince) / 1000);
        return "PAUSED - " + g_linkWhy + (g_awaitResume ? " - catching up" : " - waiting " + std::to_string(std::max(0, left)) + " s");
    }
    if (IsHost())
        return "HOST | shots " + std::to_string(g_shotsFired) + (g_fairDelayMs ? " | own orders +" + std::to_string(g_fairDelayMs) + " ms" : "") + " | frames " + std::to_string(g_framesSent) + " | " +
               std::to_string(g_framesSent ? (int)(g_bytesSent / g_framesSent) : 0) + " B/frame" + (g_selfCheckFails ? " | FRAME SELF-CHECK FAILED" : "");
    std::string s = "GUEST | shots " + std::to_string(g_shotsFired);
    uint64_t now = pvp::NowMs();
    if (g_haveShown)
    {
        int64_t behind = (int64_t)now - g_clockOffset - (int64_t)g_shown.hostMs;
        s += " | " + std::to_string((int)behind) + " ms behind (buffer " + std::to_string(g_bufferMs) + ", jitter " + std::to_string(g_spreadMs) + "), " + std::to_string((int)g_frames.size()) + " queued";
    }
    else s += " | waiting for host";
    if (g_haveShown && now - g_lastFrameAt > 1000) s += " | NO FRAMES for " + std::to_string((int)((now - g_lastFrameAt) / 1000)) + " s";
    if (g_replayMismatch || g_shotsLost || g_resultsLate || g_spawnProblems)
        s += " | SYNC PROBLEMS: replay " + std::to_string(g_replayMismatch) + ", lost shots " + std::to_string(g_shotsLost + g_spawnProblems) + ", late " + std::to_string(g_resultsLate);
    if (g_crewProblems || !g_droneNoted.empty())
        s += " | crew/drone problems " + std::to_string(g_crewProblems + (int)g_droneNoted.size());
    if (g_strays) s += " | local-only shots removed " + std::to_string(g_strays);
    return s;
}

void PvpCombatReset()
{
    g_started = false;
    g_fightId = 0;
    if (g_link == LINK_WAIT) PvpArenaLinkPause(false);
    g_link = LINK_OK; g_linkStall = g_linkWon = g_awaitResume = false; g_linkSince = 0; g_linkWhy.clear(); g_reconnects = 0;
    g_cmdNo = g_cmdSeen = 0; g_unacked.clear();
    g_envApplied = -1; g_framesSkipped = 0;
    PvpGetSession().SetFight(0, 0);
    g_loadoutSeen = false;
    g_machineSquares.clear();
    g_lastComposition.clear();
    g_lastFrameSent = g_lastIntentSent = 0;
    g_shotsFired = 0;
    g_hostShots.clear();
    g_spawnsLogged = 0;
    g_looksApplied = 0;
    g_hostEvents.clear();
    g_ackSeq = 0;
    g_framesSent = 0;
    g_bytesSent = 0;
    g_hostLastBody.clear();
    g_guestLastBody.clear();
    g_deltaBroken = false;
    g_ownIds.Clear();
    g_theirIds.Clear();
    g_anim.clear();
    g_zombies.clear();
    g_hostRosterDone = false;
    g_wantPower.clear();
    g_hostDoorWish.clear();
    g_frames.clear();
    g_shown = FrameData();
    g_haveShown = false;
    g_ghosts.clear();
    g_pendingVolley.clear();
    g_armedUntil.clear();
    g_results.clear();
    g_replay = Replay();
    g_haveOffset = false;
    g_arrivals.clear(); g_lag = g_lagTarget = 0; g_bufferMs = GUEST_DELAY_START_MS; g_spreadMs = 0; g_lagUpdated = g_lagMeasured = g_timingSent = 0;
    g_intentSnaps.clear(); g_handover = false; g_hostIntentTaken = 0;
    g_hostDeferred.clear(); g_guestBufferMs = -1; g_fairDelayMs = 0;
    g_hostCtl = HostCtl(); g_hostCtlNoted.clear(); g_held = 0;
    g_final.clear(); g_beamNeg.clear(); g_ctxShot = 0; g_ctxRoom = -1; g_luaFn.clear(); g_luaNotedFiles.clear(); g_luaSkips = 0;
    LuaInstallFilter();
    g_clockOffset = 0;
    g_intentSeq = 0;
    g_lastIntentBody.clear();
    g_lastAck = 0;
    g_rosterAcked = false;
    g_clickSeq = 0;
    g_snap = InputSnap();
    g_framesShown = g_resultsLate = g_replayMismatch = g_shotsLost = 0;
    g_spawnProblems = g_strays = 0;
    g_selfCheckFails = 0;
    g_selfCheckLogged = false;
    g_crewProblems = 0;
    g_cloneDying.clear();
    g_cloneNoted.clear();
    g_cloneLate[0].clear();
    g_angleNoted.clear();
    g_cloneLate[1].clear();
    g_droneCrewLate[0].clear();
    g_droneCrewLate[1].clear();
    g_droneNoted.clear();
    g_hiddenBoxes.clear(); // (the boxes themselves are left: scripts may still hold them)
    g_manDiff.clear();
    g_hostDroneWish.clear();
    g_applyingState = false;
    g_lastFrameAt = 0;
    g_fireFallbackLogged = false;
    g_erosionNoted.clear();
    g_luaApplied[0].clear();
    g_luaApplied[1].clear();
    g_luaTruncNoted = false;
    g_luaNoted = 0;
    g_audit[0] = AuditShip();
    g_audit[1] = AuditShip();
    std::vector<uint8_t> drop;
    while (PvpGetSession().PopGame(drop)) PvpLobbyHandle(drop); // (the lobby's messages are not the fight's to throw away)
}

// Every frame (even paused), from CApp::OnLoop, after FTL's own update and
// before drawing.
namespace
{
    // A watched AI (or ghost) fight on this copy (g_aiRec, see AiRec): the host's recording and its frames,
    // nothing else. The spectator also needs the AI ship itself (it isn't in the organiser's state): its
    // blueprint (an ArenaShip message) and its Loadout go out with the frames every two seconds.
    bool g_aiRecOn = false;
    unsigned g_aiRecFight = 0;
    uint64_t g_aiShipSent = 0;
    void AiRecTick()
    {
        if (!AiRec()) return;
        ShipManager *s0 = G_->GetShipManager(0), *s1 = G_->GetShipManager(1);
        if (!s0 || !s1) return;
        if (!g_aiRecOn || g_aiRecFight != PvpArenaFightNo())
        {
            PvpCombatReset(); // (the combat code's own records only: the fight itself is FTL's, untouched)
            g_aiRecOn = true;
            g_aiRecFight = PvpArenaFightNo();
            g_fightId = (uint32_t)(pvp::NowMs() ^ ((uint64_t)std::rand() << 16)) | 1u;
            g_hostRosterDone = true; // (no guest roster to wait for: a spectator takes the crew as they are)
            g_aiShipSent = 0;
            Net().Note("AI fight: somebody watches it - recording it and sending it as a fight's host does (fight #" + std::to_string(g_fightId) + ")");
        }
        uint64_t now = pvp::NowMs();
        if (now - g_aiShipSent >= 2000)
        {
            g_aiShipSent = now;
            PvpSpectateSend(pvp::Writer(MsgType::ArenaShip).Str(s1->myBlueprint.blueprintName).Data());
            PvpSpectateSend(BuildLoadout(s1));
        }
        HostTrackShots();
        HostScanProjectiles();
        if (now - g_lastFrameSent >= FRAME_MIN_MS)
        {
            g_lastFrameSent = now;
            HostSendFrame();
        }
    }
}

void PvpCombatAiRecord(bool on)
{
    if (on && !g_aiRec) g_hostLastBody.clear(); // (somebody new: a whole Frame first)
    g_aiRec = on;
    if (!on && g_aiRecOn && !PvpArenaAiFighting()) g_aiRecOn = false;
}

void PvpCombatTick()
{
    pvp::Session &session = PvpGetSession();
    std::vector<uint8_t> frame;

    // The opponent's Loadout can arrive a moment before our own fight has
    // started (they spawned us first); it is kept for when it does.
    static std::vector<uint8_t> pendingLoadout;
    if (!PvpArenaFighting())
    {
        while (session.PopGame(frame))
        {
            if (PvpLobbyHandle(frame)) continue;
            if (!frame.empty() && pvp::Reader(frame).Type() == MsgType::Loadout) pendingLoadout = frame;
        }
        AiRecTick();
        return;
    }

    if (!g_started)
    {
        g_started = true;
        g_linkConn = session.ConnectionNo();
        if (IsHost())
        {
            g_fightId = (uint32_t)(pvp::NowMs() ^ ((uint64_t)std::rand() << 16)) | 1u;
            session.SetFight(1, g_fightId);
            session.Note("host: this is fight #" + std::to_string(g_fightId));
        }
        // The arena is open space unless the host's pvp_config.txt names a
        // hazard; the guest follows the host's frames (GuestApplyEnv).
        ZeroEnvVars();
        ApplyHazard(IsHost() ? HazardFromName(session.GetConfig().hazard) : HZ_NONE, IsHost() ? "host:" : "guest (until the host says otherwise):");
        // The same for the opponent drawn mirrored (mirror_opponent=): the host's
        // setting counts. Until its first Frame is here the guest shows its own.
        PvpArenaSetMirror(session.GetConfig().mirrorOpponent, IsHost() ? "host: pvp_config.txt mirror_opponent" : "guest: its own pvp_config.txt, until the host's setting is here");
        ShipManager *me = G_->GetShipManager(0);
        if (me) { session.SendGame(BuildLoadout(me)); g_lastComposition = CompositionKey(me); }
        session.Note(std::string("combat: fight started as ") + (IsHost() ? "HOST (runs the real fight)" : "GUEST (plays back the host's fight, ") +
                     (IsHost() ? "" : "a jitter buffer behind)"));
        if (!pendingLoadout.empty() && (!session.Spectating() || g_specLoadouts))
        {
            pvp::Reader pr(pendingLoadout);
            pr.Type();
            ApplyLoadout(pr);
            pendingLoadout.clear();
        }
    }

    // ---- The connection under the fight. (A spectator has none: the feed just stops when that fight is over.)
    if (g_link != LINK_OVER && !session.Spectating())
    {
        const pvp::Config &cfg = session.GetConfig();
        uint64_t t = pvp::NowMs();
        ShipManager *m0 = G_->GetShipManager(0), *m1 = G_->GetShipManager(1);
        bool decided = !m0 || !m1 || m0->bDestroyed || m1->bDestroyed; // a fight that has a winner needs no line
        if (decided) {} // (a fight that has a winner needs no line; whoever leaves now has not forfeited anything)
        else if (session.PeerLeft()) LinkOver("the opponent " + (session.PeerLeftWhy().empty() ? std::string("left") : "left (" + session.PeerLeftWhy() + ")"), true);
        else if (!session.IsReady())
        {
            if (g_link == LINK_OK && !decided) LinkWait("connection lost", false);
            g_linkStall = false;
            g_awaitResume = false;
        }
        else if (session.ConnectionNo() != g_linkConn)
        {
            g_linkConn = session.ConnectionNo();
            if (session.Resumed()) BeginResume();
            else if (!decided) LinkOver("the opponent is no longer in this fight", false);
        }
        else if (!g_awaitResume)
        {
            // Flowing = the fight's own traffic has started (the guest's Timing, the host's frames).
            bool flowing = IsHost() ? g_guestBufferMs >= 0 : g_haveShown;
            bool silent = cfg.stallPauseMs > 0 && flowing && session.MsSinceHeard() > (uint64_t)cfg.stallPauseMs;
            if (silent && g_link == LINK_OK && !decided) LinkWait("nothing heard from the opponent for " + std::to_string(cfg.stallPauseMs) + " ms", true);
            else if (!silent && g_link == LINK_WAIT && g_linkStall) LinkResume("the line is back");
        }
        if (g_link == LINK_WAIT && t - g_linkSince > (uint64_t)cfg.reconnectSeconds * 1000)
            LinkOver("the connection did not come back within " + std::to_string(cfg.reconnectSeconds) + " s (no result: nobody can tell from here whose line it was)", false);
    }
    if (g_link == LINK_OVER)
    {
        while (session.PopGame(frame)) PvpLobbyHandle(frame);
        return;
    }

    while (session.PopGame(frame))
    {
        if (PvpLobbyHandle(frame)) continue;
        pvp::Reader r(frame);
        MsgType type = r.Type();
        // (a spectator built both ships from the organiser's loadouts; the host's Loadout describes ITS ship,
        // which is a spectator's left one when it watches the host)
        if (type == MsgType::Loadout) { if (!session.Spectating() || g_specLoadouts) ApplyLoadout(r); }
        else if (IsHost())
        {
            if (type == MsgType::WeaponCmd || type == MsgType::CrewOrder || type == MsgType::SysCmd)
            {
                // Numbered: one that arrives again after a reconnect was already done.
                uint32_t no = r.U32();
                if (!r.Ok() || no <= g_cmdSeen) continue;
                g_cmdSeen = no;
            }
            if (type == MsgType::Intent) HostApplyIntent(r);
            else if (type == MsgType::Resume) HostResume(r);
            else if (type == MsgType::WeaponCmd) HostApplyWeaponCmd(r);
            else if (type == MsgType::CrewOrder) HostApplyCrewOrder(r);
            else if (type == MsgType::SysCmd) HostApplySysCmd(r);
            else if (type == MsgType::Timing) { int b = r.U16(); r.U16(); if (r.Ok()) g_guestBufferMs = b; }
        }
        else if (type == MsgType::Frame) GuestReceiveFrame(frame);
    }

    uint64_t now = pvp::NowMs();
    {
        // Our ship changed (a weapon, drone, system, upgrade or augment was
        // added or removed): the opponent's copy of it is rebuilt to match.
        static uint64_t lastCheck = 0;
        ShipManager *me = G_->GetShipManager(0);
        if (me && !me->bDestroyed && now - lastCheck >= 500)
        {
            lastCheck = now;
            std::string key = CompositionKey(me);
            if (key != g_lastComposition)
            {
                g_lastComposition = key;
                session.SendGame(BuildLoadout(me));
                session.Note("loadout: our ship changed - sent again");
            }
        }
    }
    if (IsHost())
    {
        HostTrackShots();
        HostScanProjectiles();
        Audit();
        if (g_framesSent % 32 == 0)
        {
            // Scripts set these from the beacon's event; the arena's own rule stands.
            ZeroEnvVars();
        }
        if (now - g_lastFrameSent >= FRAME_MIN_MS)
        {
            g_lastFrameSent = now;
            // A line that has stopped taking data gets no more piled on: the
            // state waits (the next Frame carries the newest), events are kept.
            if (session.SendBacklog() > 96 * 1024 && g_hostEvents.size() < 200) { if (++g_framesSkipped == 1) session.Note("host: the line is backed up - frames held back until it drains"); }
            else HostSendFrame();
        }
        HostTakeCtl(); // last thing in the tick: from here until FTL's next update only the player changes our controls
    }
    else
    {
        GuestTick();
        Audit();
    }
}

namespace
{
    // Guest: one of our weapons aimed and ready for a while with no shot from the host - logged once, with what
    // our copy shows (Robert, 2026-12-06: "my flak got stuck targeting but not firing" - the guest's log had no way
    // to say which weapon, its charge, or whether the target was cloaked).
    void GuestWatchAimed(ProjectileFactory *pf)
    {
        struct Watch { uint64_t since = 0; bool logged = false; };
        static std::map<ProjectileFactory*, Watch> watch;
        Watch &w = watch[pf];
        bool charged = pf->blueprint && pf->blueprint->chargeLevels > 1 ? (pf->chargeLevel > 0 && pf->chargeLevel >= std::max(1, pf->goalChargeLevel))
                                                                         : pf->cooldown.first >= pf->cooldown.second;
        bool ready = pf->powered && !pf->targets.empty() && charged;
        if (!ready) { w.since = 0; w.logged = false; return; }
        uint64_t now = pvp::NowMs();
        if (!w.since) { w.since = now; return; }
        if (w.logged || now - w.since < 4000) return;
        w.logged = true;
        int idx = WeaponIndex(G_->GetShipManager(0), pf);
        bool cloaked = pf->cloakingSystem && pf->cloakingSystem->bTurnedOn;
        char b[260];
        snprintf(b, sizeof(b), "guest: our weapon %d (%s) has been aimed and ready for 4 s and the host hasn't fired it: charge %d of goal %d, cooldown %.1f/%.1f, autofire %d, target cloaked %d",
                 idx, pf->blueprint ? pf->blueprint->name.c_str() : "?", pf->chargeLevel, pf->goalChargeLevel, pf->cooldown.first, pf->cooldown.second, pf->autoFiring ? 1 : 0, cloaked ? 1 : 0);
        Net().Note(b);
    }
}

// ============================================================ hooks: weapons and projectiles

// Host: a weapon that just queued projectiles started a volley.
// Guest: our copy of a weapon the host fired has queued the same projectiles.
HOOK_METHOD(ProjectileFactory, Update, () -> void)
{
    LOG_HOOK("HOOK_METHOD -> ProjectileFactory::Update -> Begin (PvpCombat.cpp)\n")
    if (!InFight() || (iShipId != 0 && iShipId != 1)) return super();
    size_t before = queuedProjectiles.size();
    std::vector<Pointf> aim = targets;
    int charge = chargeLevel;
    // Guest, last missile: WeaponSystem::OnLoop has just copied the ship's
    // missile count into iAmmo (FTLGame.exe 0x611256), and that count is the
    // host's from after its shot. With iAmmo below the shot's cost this
    // update takes FTL's "no ammunition" branch (0x40cd15) and never fires.
    if (!HostSide() && blueprint && iAmmo < blueprint->missiles && IsArmed(this)) iAmmo = blueprint->missiles;
    super();
    if (IsGuestFight() && iShipId == 0) GuestWatchAimed(this);
    if (queuedProjectiles.size() <= before) return;
    if (HostSide())
    {
        int idx = FactoryIndex(G_->GetShipManager(iShipId), this);
        if (idx < 0) return;
        if (aim.empty()) aim = lastTargets;
        HostVolley(this, idx, aim, charge);
    }
    else GuestBindVolley(this);
}

// Guest: a weapon only fires when the host's copy of it did.
HOOK_METHOD(ProjectileFactory, FireNextShot, () -> bool)
{
    LOG_HOOK("HOOK_METHOD -> ProjectileFactory::FireNextShot -> Begin (PvpCombat.cpp)\n")
    if (!IsGuestFight() || (iShipId != 0 && iShipId != 1)) return super();
    // Not disarmed here: FireNextShot is also asked by other code (it's a
    // query); the weapon is disarmed once it has queued its projectiles.
    if (!IsArmed(this)) return false;
    // FTL refuses when the weapon's ammunition count is below what a shot
    // costs (iAmmo < blueprint->missiles, FTLGame.exe 0x40c157), and our
    // ship's missile count is already the host's from after it fired - zero
    // if that was its last missile. The host fired, so ours fires.
    if (blueprint && iAmmo < blueprint->missiles) iAmmo = blueprint->missiles;
    return super();
}

// Guest: aiming our own weapon -> tell the host (it does the real firing).
HOOK_METHOD(ProjectileFactory, Fire, (std::vector<Pointf> &points, int target) -> void)
{
    LOG_HOOK("HOOK_METHOD -> ProjectileFactory::Fire -> Begin (PvpCombat.cpp)\n")
    if (iShipId == 0 && IsHostFight() && !g_pvpInGameLoop && !g_runningDeferred)
    {
        ProjectileFactory *pf = this;
        std::vector<Pointf> pts = points;
        if (HostDefer([pf, pts, target]()
            {
                std::vector<Pointf> p = pts;
                if (WeaponIndex(G_->GetShipManager(0), pf) >= 0 && G_->GetShipManager(target)) pf->Fire(p, target);
            })) return;
    }
    super(points, target);
    ArenaFiringAngle(this);
    if (!IsGuestFight() || g_applyingShot || iShipId != 0) return;
    ShipManager *me = G_->GetShipManager(0);
    ShipManager *targetShip = G_->GetShipManager(target);
    int idx = WeaponIndex(me, this);
    if (idx < 0 || !targetShip) return;
    if (!g_pvpInGameLoop) GuestSendClicks(); // the weapon was powered / set to autofire just before being aimed: that goes first
    pvp::Writer w(MsgType::WeaponCmd);
    w.U8((uint8_t)idx).U8((uint8_t)target);
    WritePoints(w, targetShip, points);
    GuestSendCmd(w.Data());
    Net().Note("guest: aimed our weapon " + std::to_string(idx) + " (" + (blueprint ? blueprint->name : std::string("?")) + ", charge " + std::to_string(chargeLevel) + ") at ship " + std::to_string(target) + " - sent to the host");
}

HOOK_METHOD(ProjectileFactory, ClearAiming, () -> void)
{
    LOG_HOOK("HOOK_METHOD -> ProjectileFactory::ClearAiming -> Begin (PvpCombat.cpp)\n")
    bool hadTargets = !targets.empty() || fireWhenReady;
    if (iShipId == 0 && hadTargets && IsHostFight() && !g_pvpInGameLoop && !g_runningDeferred)
    {
        ProjectileFactory *pf = this;
        if (HostDefer([pf]() { if (WeaponIndex(G_->GetShipManager(0), pf) >= 0) pf->ClearAiming(); })) return;
    }
    super();
    if (!IsGuestFight() || g_applyingShot || iShipId != 0 || !hadTargets || !targets.empty()) return;
    int idx = WeaponIndex(G_->GetShipManager(0), this);
    if (idx < 0) return;
    pvp::Writer w(MsgType::WeaponCmd);
    w.U8((uint8_t)idx).U8(1).U8(0);
    GuestSendCmd(w.Data());
    Net().Note("guest: cleared the aim of our weapon " + std::to_string(idx) + " - sent to the host");
}

// The same for PDS shots (0.9.4): PDSFire has its own CollisionCheck
// (FTLGame.exe 0x44f6a0: when the shot is at its target point it calls the
// ship's DamageArea itself), which the hook below never saw, so a copy of a
// PDS shot decided its own hit on the guest.
HOOK_METHOD_PRIORITY(PDSFire, CollisionCheck, -1000, (Collideable *other) -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> PDSFire::CollisionCheck -> Begin (PvpCombat.cpp)\n")
    if (IsGuestFight())
    {
        Ghost *g = FindGhost(this);
        if (!g || g_replay.ghost != g) return;
    }
    super(other);
}

// Guest: a copy of a host projectile touches nothing on its own. Its
// collision code only runs when the host's impact is replayed.
HOOK_METHOD_PRIORITY(Projectile, CollisionCheck, -1000, (Collideable *other) -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> Projectile::CollisionCheck -> Begin (PvpCombat.cpp)\n")
    if (IsGuestFight() && GetType() != 0)
    {
        // Only the impact being replayed right now runs. A copy outside its
        // replay touches nothing, and neither does anything that isn't a copy
        // of a host projectile at all (it is removed before it is drawn).
        // (Beam and bomb copies have their own collision functions and run on
        // FTL's clock; if those come through here, they are let through.)
        Ghost *g = FindGhost(this);
        if (!g || (g->kind == PK_SHOT && g_replay.ghost != g)) return;
    }
    super(other);
}

// Guest: nothing in space is hit by anything on this copy's say-so. Drones are
// destroyed and projectiles shot down when the host's are (state); a beam or
// bomb copy, which runs on FTL's own clock here, would otherwise decide that
// for itself (seen 2026-12-02: a drone killed by a beam copy on the guest only).
static CollisionResponse PvpNoCollision()
{
    CollisionResponse none;
    none.collision_type = 0;
    none.point = Pointf(0.f, 0.f);
    none.damage = 0;
    none.superDamage = 0;
    return none;
}

HOOK_METHOD_PRIORITY(SpaceDrone, CollisionMoving, -1000, (Pointf start, Pointf finish, Damage damage, bool raytrace) -> CollisionResponse)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> SpaceDrone::CollisionMoving -> Begin (PvpCombat.cpp)\n")
    if (PvpArenaFighting() && !PvpGetSession().IsHost()) return PvpNoCollision();
    return super(start, finish, damage, raytrace);
}

HOOK_METHOD_PRIORITY(BoarderPodDrone, CollisionMoving, -1000, (Pointf start, Pointf finish, Damage damage, bool raytrace) -> CollisionResponse)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> BoarderPodDrone::CollisionMoving -> Begin (PvpCombat.cpp)\n")
    if (PvpArenaFighting() && !PvpGetSession().IsHost()) return PvpNoCollision();
    return super(start, finish, damage, raytrace);
}

HOOK_METHOD_PRIORITY(HackingDrone, CollisionMoving, -1000, (Pointf start, Pointf finish, Damage damage, bool raytrace) -> CollisionResponse)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> HackingDrone::CollisionMoving -> Begin (PvpCombat.cpp)\n")
    if (PvpArenaFighting() && !PvpGetSession().IsHost()) return PvpNoCollision();
    return super(start, finish, damage, raytrace);
}

HOOK_METHOD_PRIORITY(Projectile, CollisionMoving, -1000, (Pointf start, Pointf finish, Damage damage, bool raytrace) -> CollisionResponse)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> Projectile::CollisionMoving -> Begin (PvpCombat.cpp)\n")
    if (PvpArenaFighting() && !PvpGetSession().IsHost()) return PvpNoCollision();
    return super(start, finish, damage, raytrace);
}

// Host: FTL says a projectile met a ship's shields -> event for the guest.
// Guest: during a replay, give FTL the host's shield state and outcome.
HOOK_METHOD_PRIORITY(ShipManager, CollisionMoving, -1000, (Pointf start, Pointf finish, Damage damage, bool raytrace) -> CollisionResponse)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> ShipManager::CollisionMoving -> Begin (PvpCombat.cpp)\n")
    if (!InFight()) return super(start, finish, damage, raytrace);
    Projectile *p = CustomDamageManager::currentProjectile;

    if (HostSide())
    {
        CollisionResponse r = super(start, finish, damage, raytrace);
        HostShot *s = r.collision_type != 0 ? HostShotFor(p) : nullptr;
        if (s && s->kind == PK_SHOT)
        {
            Ev e;
            e.kind = EV_CM;
            e.id = s->id;
            e.ship = iShipId;
            e.type = r.collision_type;
            e.start = start;
            e.finish = finish;
            e.point = r.point;
            e.dmg = r.damage;
            e.superDmg = r.superDamage;
            g_hostEvents.push_back(e);
            AuditShot("host", iShipId, s->id, "shield", r.collision_type);
        }
        return r;
    }

    Ghost *g = FindGhost(p);
    if (!g || g->kind != PK_SHOT) return super(start, finish, damage, raytrace);
    CollisionResponse none;
    none.collision_type = 0;
    none.point = Pointf(0.f, 0.f);
    none.damage = 0;
    none.superDamage = 0;
    if (g_replay.ghost != g || !g_replay.ev || g_replay.ev->kind != EV_CM || g_replay.ship != this) return none;

    const Ev &e = *g_replay.ev;
    // Hyperspace rolls evasion at the shield bubble too (CollisionShield): a
    // dodged shot comes back as type 3 with no damage and "MISS" is shown there.
    bool viaShield = e.type == 2 || e.type == 3;
    if (viaShield && shieldSystem)
    {
        // The shields as the host's shot found them.
        if (e.superDmg > 0) shieldSystem->shields.power.super.first = std::max(shieldSystem->shields.power.super.first, e.superDmg);
        else shieldSystem->shields.power.first = std::max(1, std::max(e.dmg, e.type == 3 ? shieldSystem->shields.power.first : 0));
    }
    CollisionResponse r = none;
    if (viaShield) r = super(e.start, e.finish, damage, raytrace); // FTL draws the shield hit / the miss
    if (viaShield && r.collision_type == 0 && shieldSystem && p)
    {
        // Our bubble isn't where the host's is (the opponent's ship is drawn
        // with a re-centred bubble on each copy), so the host's step doesn't
        // cross ours. Find where the same flight path crosses our bubble.
        Pointf c((float)shieldSystem->baseShield.center.x, (float)shieldSystem->baseShield.center.y);
        Pointf dir(e.finish.x - e.start.x, e.finish.y - e.start.y);
        float len = std::sqrt(dir.x * dir.x + dir.y * dir.y);
        Pointf in = e.finish, out = e.start;
        if (len < 0.01f) { dir = Pointf(e.finish.x - c.x, e.finish.y - c.y); len = std::sqrt(dir.x * dir.x + dir.y * dir.y); }
        if (len >= 0.01f)
        {
            dir.x /= len; dir.y /= len;
            bool inside = shieldSystem->CollisionTest(e.finish.x, e.finish.y, damage).collision_type != 0;
            if (inside) out = Pointf(e.finish.x - dir.x * 2000.f, e.finish.y - dir.y * 2000.f); // the host's point is inside ours: back out along the path
            else
            {
                // outside ours: on along the path, towards the ship
                in = Pointf(e.finish.x + dir.x * 2000.f, e.finish.y + dir.y * 2000.f);
                out = e.finish;
                bool found = false;
                for (int k = 1; k <= 100 && !found; ++k)
                {
                    Pointf t(e.finish.x + dir.x * 20.f * k, e.finish.y + dir.y * 20.f * k);
                    if (shieldSystem->CollisionTest(t.x, t.y, damage).collision_type != 0) { in = t; out = Pointf(t.x - dir.x * 20.f, t.y - dir.y * 20.f); found = true; }
                }
                if (!found) in = out; // the path never meets our bubble
            }
            for (int k = 0; k < 12 && (in.x != out.x || in.y != out.y); ++k)
            {
                Pointf mid((in.x + out.x) * 0.5f, (in.y + out.y) * 0.5f);
                if (shieldSystem->CollisionTest(mid.x, mid.y, damage).collision_type != 0) in = mid; else out = mid;
            }
            if (in.x != out.x || in.y != out.y)
            {
                p->last_position = out;
                p->position = in;
                r = super(out, in, damage, raytrace);
            }
        }
        static int noted = 0;
        if (noted < 8)
        {
            ++noted;
            char b[260];
            snprintf(b, sizeof(b), "guest: shot #%u shield replay: host's step (%.0f,%.0f)->(%.0f,%.0f) doesn't cross our bubble (centre %d,%d %.0fx%.0f) - replayed at (%.0f,%.0f): FTL says %d",
                     e.id, e.start.x, e.start.y, e.finish.x, e.finish.y, shieldSystem->baseShield.center.x, shieldSystem->baseShield.center.y,
                     shieldSystem->baseShield.a, shieldSystem->baseShield.b, in.x, in.y, r.collision_type);
            Net().Note(b);
        }
    }
    if (r.collision_type != e.type)
    {
        char b[160];
        snprintf(b, sizeof(b), "guest: shot #%u shield replay: FTL said %d here, host said %d - using the host's", e.id, r.collision_type, e.type);
        Net().Note(b);
    }
    r.collision_type = e.type;
    r.point = e.point;
    r.damage = e.dmg;
    r.superDamage = e.superDmg;
    return r;
}

// Host: a projectile reached its aim point and FTL resolved it -> event.
// Damage as FTL finally applies it, after every Hyperspace hook and every
// script (DAMAGE_AREA callbacks may change it: Multiverse's reduction armor).
// Host: noted here (the innermost hook) and sent with the impact. Guest: the
// replayed impact is given the host's numbers here, whatever its own copies
// of those hooks and scripts made of it.
namespace
{
    struct DmgNote { bool seen = false; int hull = 0, sys = 0, ion = 0; };
    DmgNote g_daNote[8], g_dbNote[8];
    int g_daDepth = 0, g_dbDepth = 0; // DamageArea / DamageBeam calls in progress (scripts call them from inside one another)
    std::set<uint64_t> g_hostBeamNeg;
}

HOOK_METHOD_PRIORITY(ShipManager, DamageArea, 10000, (Pointf location, Damage dmg, bool forceHit) -> bool)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> ShipManager::DamageArea -> Begin (PvpCombat.cpp)\n")
    if (InFight() && g_daDepth >= 1 && g_daDepth <= 8)
    {
        if (HostSide())
        {
            DmgNote &n = g_daNote[g_daDepth - 1];
            n.seen = true; n.hull = dmg.iDamage; n.sys = dmg.iSystemDamage; n.ion = dmg.iIonDamage;
        }
        else if (g_daDepth == 1 && g_replay.ev && g_replay.ev->kind == EV_DA && (g_replay.ev->fin & 1) && g_replay.ship == this)
        {
            dmg.iDamage = g_replay.ev->finHull;
            dmg.iSystemDamage = g_replay.ev->finSys;
            dmg.iIonDamage = g_replay.ev->finIon;
        }
    }
    return super(location, dmg, forceHit);
}

HOOK_METHOD_PRIORITY(ShipManager, DamageArea, -1100, (Pointf location, Damage dmg, bool forceHit) -> bool)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> ShipManager::DamageArea -> Begin (PvpCombat.cpp)\n")
    if (!InFight()) return super(location, dmg, forceHit);
    int depth = g_daDepth++;
    if (depth < 8) g_daNote[depth] = DmgNote();
    uint32_t ctxWas = g_ctxShot;
    if (!HostSide() && depth == 0)
    {
        // Guest: which copy is this (for a script that rolls, see LP_HOSTROLL)?
        Ghost *g = FindGhost(CustomDamageManager::currentProjectile);
        g_ctxShot = g ? g->id : 0;
    }
    int pre = dmg.iDamage;
    bool ret = super(location, dmg, forceHit);
    --g_daDepth;
    g_ctxShot = ctxWas;
    if (!HostSide()) return ret;
    HostShot *s = HostShotFor(CustomDamageManager::currentProjectile);
    if (s && s->kind != PK_BEAM && !s->resulted && depth == 0)
    {
        s->resulted = true;
        Ev e;
        e.kind = EV_DA;
        e.id = s->id;
        e.ship = iShipId;
        e.hit = ret ? 1 : 0;
        if (depth < 8 && g_daNote[depth].seen)
        {
            const DmgNote &n = g_daNote[depth];
            e.fin = 1 | ((pre > 0 && n.hull == 0) ? 2 : 0);
            e.finHull = n.hull; e.finSys = n.sys; e.finIon = n.ion;
        }
        g_hostEvents.push_back(e);
        AuditShot("host", iShipId, s->id, "hit", e.hit);
    }
    return ret;
}

// Beams run on the guest's own copy. A script that rolls for each room the
// beam enters (reduction armor) must roll there what it rolled on the host:
// the host says for which rooms the beam's damage was taken to 0.
HOOK_METHOD_PRIORITY(ShipManager, DamageBeam, 10000, (Pointf location1, Pointf location2, Damage dmg) -> bool)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> ShipManager::DamageBeam -> Begin (PvpCombat.cpp)\n")
    if (HostSide() && g_dbDepth >= 1 && g_dbDepth <= 8)
    {
        DmgNote &n = g_dbNote[g_dbDepth - 1];
        n.seen = true; n.hull = dmg.iDamage;
    }
    return super(location1, location2, dmg);
}

HOOK_METHOD_PRIORITY(ShipManager, DamageBeam, -1100, (Pointf location1, Pointf location2, Damage dmg) -> bool)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> ShipManager::DamageBeam -> Begin (PvpCombat.cpp)\n")
    if (!InFight()) return super(location1, location2, dmg);
    int depth = g_dbDepth++;
    if (depth < 8) g_dbNote[depth] = DmgNote();
    int room = ship.GetSelectedRoomId((int)location1.x, (int)location1.y, true);
    uint32_t ctxWas = g_ctxShot;
    int roomWas = g_ctxRoom;
    if (!HostSide() && depth == 0)
    {
        Ghost *g = FindGhost(CustomDamageManager::currentProjectile);
        g_ctxShot = g ? g->id : 0;
        g_ctxRoom = room;
    }
    int pre = dmg.iDamage;
    bool ret = super(location1, location2, dmg);
    --g_dbDepth;
    g_ctxShot = ctxWas;
    g_ctxRoom = roomWas;
    if (HostSide() && depth == 0 && depth < 8 && g_dbNote[depth].seen && pre > 0 && g_dbNote[depth].hull == 0 && room >= 0)
    {
        HostShot *s = HostShotFor(CustomDamageManager::currentProjectile);
        if (s && g_hostBeamNeg.insert(((uint64_t)s->id << 8) | (uint64_t)(room & 0xff)).second)
        {
            Ev e;
            e.kind = EV_BEAMNEG;
            e.id = s->id;
            e.ship = iShipId;
            e.idx = room;
            g_hostEvents.push_back(e);
            if (g_hostBeamNeg.size() > 4000) g_hostBeamNeg.clear();
        }
    }
    return ret;
}

// Evasion: the host rolls it; the guest shows the host's roll.
HOOK_METHOD(ShipManager, GetDodged, () -> bool)
{
    LOG_HOOK("HOOK_METHOD -> ShipManager::GetDodged -> Begin (PvpCombat.cpp)\n")
    if (HostSide())
    {
        // A bomb's evasion is rolled when it arrives in the room, well before
        // it goes off (BombProjectile::CollisionCheck, FTLGame.exe 0x44a5c0):
        // that roll is its result.
        bool dodged = super();
        HostShot *s = FindHostShot(CustomDamageManager::currentProjectile);
        if (s && s->kind == PK_BOMB && !s->resulted)
        {
            s->resulted = true;
            Ev e;
            e.kind = EV_DA;
            e.id = s->id;
            e.ship = iShipId;
            e.hit = dodged ? 0 : 1;
            g_hostEvents.push_back(e);
            AuditShot("host", iShipId, s->id, "hit", e.hit);
        }
        return dodged;
    }
    if (!IsGuestFight()) return super();
    Ghost *g = FindGhost(CustomDamageManager::currentProjectile);
    if (!g) return false; // nothing on the guest's screen dodges on its own
    // Asked at the shield bubble during a replay: the host's answer is the event's type.
    if (g_replay.ghost == g && g_replay.ev && g_replay.ev->kind == EV_CM) return g_replay.ev->type == 3 && g_replay.ev->superDmg <= 0;
    auto res = g_results.find(g->id);
    if (res != g_results.end()) return !res->second;
    ++g_resultsLate;
    Net().Note("guest: shot #" + std::to_string(g->id) + " reached its target before the host's result - shown as a hit");
    return false;
}

// Guest: nothing here may destroy a ship before the host says its hull is gone.
HOOK_METHOD_PRIORITY(ShipManager, DamageHull, -1000, (int dmg, bool force) -> int)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> ShipManager::DamageHull -> Begin (PvpCombat.cpp)\n")
    if (IsGuestFight() && dmg > 0 && ship.hullIntegrity.first - dmg <= 0) ship.hullIntegrity.first = dmg + 1;
    return super(dmg, force);
}

// ============================================================ hooks: crew

// Host: record what FTL's animation code is told about every crew member.
// Guest: tell it what the host's was told instead (where they are, walking /
// fighting / repairing / on fire, which way they face).
HOOK_METHOD_PRIORITY(CrewAnimation, OnUpdate, -1000, (Pointf position, bool moving, bool fighting, bool repairing, bool dying, bool onFire) -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CrewAnimation::OnUpdate -> Begin (PvpCombat.cpp)\n")
    if (!InFight()) return super(position, moving, fighting, repairing, dying, onFire);
    if (HostSide())
    {
        super(position, moving, fighting, repairing, dying, onFire);
        AnimState st;
        st.pos = position;
        st.flags = (uint8_t)(CF_ANIM | (moving ? CF_MOVING : 0) | (fighting ? CF_FIGHTING : 0) | (repairing ? CF_REPAIRING : 0) |
                             (dying ? CF_DYING : 0) | (onFire ? CF_ONFIRE : 0) | (bTyping ? CF_TYPING : 0));
        st.direction = direction;
        st.subDirection = sub_direction;
        st.moveDirection = moveDirection;
        st.target = target;
        st.exact = bExactShooting;
        g_anim[this] = st;
        return;
    }
    auto it = g_anim.find(this);
    if (it == g_anim.end()) return super(position, moving, fighting, repairing, dying, onFire);
    const AnimState &st = it->second;
    direction = st.direction;
    sub_direction = st.subDirection;
    moveDirection = st.moveDirection;
    bTyping = (st.flags & CF_TYPING) != 0;
    // The host's shooting target: FTL's own UpdateShooting (called from the
    // OnUpdate below) then fires the crew member's shots at it, as it does
    // for crew fighting crew.
    if (st.flags & CF_FIGHTING) { target = st.target; bExactShooting = st.exact; }
    super(st.pos, (st.flags & CF_MOVING) != 0, (st.flags & CF_FIGHTING) != 0, (st.flags & CF_REPAIRING) != 0,
          dying || (st.flags & CF_DYING) != 0, (st.flags & CF_ONFIRE) != 0);
    direction = st.direction;
    sub_direction = st.subDirection;
}

// Guest: crew don't walk on their own - they are where the host's are.
HOOK_METHOD_PRIORITY(CrewMember, UpdateMovement, -1000, () -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CrewMember::UpdateMovement -> Begin (PvpCombat.cpp)\n")
    if (IsGuestFight()) return;
    super();
}

// Guest: no repairing (or sabotage) of our own; progress comes from the host.
HOOK_METHOD_PRIORITY(CrewMember, UpdateRepair, -1000, () -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CrewMember::UpdateRepair -> Begin (PvpCombat.cpp)\n")
    if (IsGuestFight()) return;
    super();
}

// Guest: crew health only changes when the host's does.
HOOK_METHOD_PRIORITY(CrewMember, DirectModifyHealth, -1000, (float healthMod) -> bool)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CrewMember::DirectModifyHealth -> Begin (PvpCombat.cpp)\n")
    if (IsGuestFight()) return false;
    return super(healthMod);
}

HOOK_METHOD_PRIORITY(CrewMember, ModifyHealth, -1000, (float healthMod) -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CrewMember::ModifyHealth -> Begin (PvpCombat.cpp)\n")
    if (IsGuestFight()) return;
    super(healthMod);
}

// Guest: a crew order from the player goes to the host, which moves the
// real crew member; ours follows the host's. FTL moving crew on its own
// (inside its game update) does nothing here.
HOOK_METHOD_PRIORITY(CrewMember, MoveToRoom, -2000, (int roomId, int slotId, bool bForceMove) -> bool)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CrewMember::MoveToRoom -> Begin (PvpCombat.cpp)\n")
    if (iShipId == 0 && !bDead && IsHostFight() && !g_pvpInGameLoop && !g_runningDeferred)
    {
        CrewMember *c = this;
        if (HostDefer([c, roomId, slotId, bForceMove]()
            {
                if ((CrewOnShip(0, c) || CrewOnShip(1, c)) && !c->bDead) c->MoveToRoom(roomId, slotId, bForceMove);
            })) return true;
    }
    if (!IsGuestFight()) return super(roomId, slotId, bForceMove);
    if (g_pvpInGameLoop) return false;
    if (iShipId != 0 || bDead) return false;
    auto it = g_ownIds.idOf.find(this);
    if (it == g_ownIds.idOf.end()) return false;
    // Hyperspace's square-by-square movement sends the chosen square, then
    // FTL's own click handling sends "any square of that room" for the same
    // crew member; on the host the second undid the first (play-test
    // 2026-12-03: "I move to the right room but have to spam the square").
    // Same click = same frame: the "any square" order then adds nothing.
    {
        static std::map<uint16_t, std::pair<int, uint64_t>> lastSquare; // crew -> (room, when a square was ordered)
        uint64_t nowMs = pvp::NowMs();
        if (slotId >= 0) lastSquare[it->second] = std::make_pair(roomId, nowMs);
        else
        {
            auto ls = lastSquare.find(it->second);
            if (ls != lastSquare.end() && ls->second.first == roomId && nowMs - ls->second.second < 250) return true;
        }
    }
    pvp::Writer w(MsgType::CrewOrder);
    w.U16(it->second).U8((uint8_t)currentShipId).I32(roomId).I32(slotId).U8(bForceMove ? 1 : 0);
    GuestSendCmd(w.Data());
    char b[160];
    snprintf(b, sizeof(b), "guest: ordered crew #%u (%s) to room %d slot %d", it->second, species.c_str(), roomId, slotId);
    Net().Note(b);
    return true;
}

// Guest: no crew brain at all (it starts repairs and fights and walks crew).
HOOK_METHOD_PRIORITY(CrewAI, OnLoop, -2000, () -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CrewAI::OnLoop -> Begin (PvpCombat.cpp)\n")
    if (IsGuestFight()) return;
    super();
}

// Guest: systems are repaired / damaged over time only by the host.
HOOK_METHOD_PRIORITY(ShipSystem, PartialRepair, -1000, (float speed, bool autoRepair) -> bool)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> ShipSystem::PartialRepair -> Begin (PvpCombat.cpp)\n")
    if (IsGuestFight()) return false;
    return super(speed, autoRepair);
}

HOOK_METHOD_PRIORITY(ShipSystem, PartialDamage, -1000, (float amount) -> bool)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> ShipSystem::PartialDamage -> Begin (PvpCombat.cpp)\n")
    if (IsGuestFight()) return false;
    return super(amount);
}

// ---- Host: the guest's crew (on our ship 1) behave like a player's crew.
// FTL's crew brain treats every crew member whose ship isn't ship 0 as AI
// crew (CrewAI::UpdateCrewMember and AttemptToAssign test iShipId == 0,
// FTLGame.exe 0x6034a8 / 0x602f61): it hands them tasks and walks them
// there, fighting the guest's orders. For the guest's crew we run what FTL
// runs for a player's crew instead (0x603665): repair what's in your room,
// otherwise report what you're doing - and never walk anywhere unasked.
namespace
{
    struct CrewDiag { int repairing = -1, manning = -1, task = -1, room = -1; };
    std::map<CrewMember*, CrewDiag> g_crewDiag;

    void HostPlayerBrain(CrewAI *ai, CrewMember *c)
    {
        ShipManager *ship = ai->ship;
        if (!c->Repairing()) ai->SelectRepair(c);

        int room = c->iRoomId;
        ShipSystem *sys = ship->GetSystemInRoom(room);
        CrewTask task;
        task.taskId = 4; // nothing
        task.room = room;
        task.system = sys ? sys->iSystemType : -1;
        int intruders = 0;
        for (CrewMember *o : ship->vCrewList)
            if (o && o != c && !o->bDead && o->iRoomId == room && o->GetIntruder()) ++intruders;
        if (intruders > 0) task.taskId = 7;                                         // boarders
        else if (room >= 0 && ship->GetFireCount(room) > 0) task.taskId = 2;        // fire
        else if ((sys && sys->NeedsRepairing()) || c->Repairing()) task.taskId = 1; // repairing
        else if (c->bActiveManning) task.taskId = 0;                                // manning
        c->SetTask(task);

        CrewDiag &d = g_crewDiag[c];
        int rep = c->Repairing() ? 1 : 0, man = c->bActiveManning ? 1 : 0;
        if (d.repairing != rep || d.manning != man || d.task != task.taskId || d.room != room)
        {
            d.repairing = rep; d.manning = man; d.task = task.taskId; d.room = room;
            char b[200];
            snprintf(b, sizeof(b), "host: guest crew %s in room %d: repairing=%d manning=%d task=%d (system %d%s)", c->species.c_str(), room, rep, man,
                     task.taskId, task.system, sys && sys->NeedsRepairing() ? ", needs repair" : "");
            Net().Note(b);
        }
    }
}

HOOK_METHOD_PRIORITY(CrewAI, UpdateCrewMember, -1000, (int crewId) -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CrewAI::UpdateCrewMember -> Begin (PvpCombat.cpp)\n")
    if (IsHostFight() && ship && ship->iShipId == 1 && crewId >= 0 && crewId < (int)crewList.size())
    {
        CrewMember *c = crewList[crewId];
        if (c && c->iShipId == 1 && c->currentShipId == 1 && !c->bDead && !c->bMindControlled && !c->IsDrone())
        {
            HostPlayerBrain(this, c);
            return;
        }
    }
    super(crewId);
}

HOOK_METHOD_PRIORITY(CrewAI, AttemptToAssign, -1000, (CrewTask task) -> bool)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CrewAI::AttemptToAssign -> Begin (PvpCombat.cpp)\n")
    if (IsHostFight() && ship && ship->iShipId == 1) return false;
    return super(task);
}

// The AI also opens doors to vent rooms; the guest's doors are the guest's.
HOOK_METHOD_PRIORITY(CrewAI, SafeBlowoutOxygen, -1000, (int roomId) -> bool)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CrewAI::SafeBlowoutOxygen -> Begin (PvpCombat.cpp)\n")
    if (IsHostFight() && ship && ship->iShipId == 1) return false;
    return super(roomId);
}

// Guest: fires don't die down or spread on their own; the burning squares
// are the host's (the guest's own copy put fires out a moment early and they
// were lit again from the host's state - seen in the log, 2026-12-02).
HOOK_METHOD_PRIORITY(Fire, UpdateDeathTimer, -1000, (int connectedFires) -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> Fire::UpdateDeathTimer -> Begin (PvpCombat.cpp)\n")
    if (IsGuestFight()) return;
    super(connectedFires);
}

HOOK_METHOD_PRIORITY(Fire, UpdateStartTimer, -1000, (int doorLevel) -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> Fire::UpdateStartTimer -> Begin (PvpCombat.cpp)\n")
    if (IsGuestFight()) return;
    super(doorLevel);
}

// ============================================================ hooks: drones, hull

// Guest: before FTL's update (see PvpHooks.cpp).
void PvpCombatPreUpdate()
{
    if (g_link == LINK_OVER) return;
    // (While the fight is paused for the line FTL still takes orders, as it
    // does in any pause. The guest's are numbered and queued: they reach the
    // host when the line is back. The host's own are not held meanwhile.)
    if (IsGuestFight()) GuestPreUpdate();
    else if (IsHostFight())
    {
        HostCheckCtl();
        HostRunDeferred();
    }
}

// ============================================================ hooks: the host's own level controls (held like its other orders)

HOOK_METHOD_PRIORITY(ShipSystem, IncreasePower, -1000, (int amount, bool force) -> bool)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> ShipSystem::IncreasePower -> Begin (PvpCombat.cpp)\n")
    // (Weapons and drones too: a click on their system box powers the next
    // weapon / drone through ForceIncreasePower, not through PowerWeapon /
    // PowerDrone. Seen 2026-12-02: `control changed without being held: drone power`.)
    if (_shipObj.iShipId == 0 && HostHolds())
    {
        ShipSystem *sys = this;
        if (HostDefer([sys, amount, force]() { if (HostOwnSystem(sys)) sys->IncreasePower(amount, force); })) { ++g_held; return true; }
    }
    return super(amount, force);
}

HOOK_METHOD_PRIORITY(ShipSystem, DecreasePower, -1000, (bool force) -> bool)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> ShipSystem::DecreasePower -> Begin (PvpCombat.cpp)\n")
    if (_shipObj.iShipId == 0 && HostHolds())
    {
        ShipSystem *sys = this;
        if (HostDefer([sys, force]() { if (HostOwnSystem(sys)) sys->DecreasePower(force); })) { ++g_held; return true; }
    }
    return super(force);
}

HOOK_METHOD_PRIORITY(ShipManager, PowerWeapon, -1000, (ProjectileFactory *weapon, bool userDriven, bool force) -> bool)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> ShipManager::PowerWeapon -> Begin (PvpCombat.cpp)\n")
    if (iShipId == 0 && weapon && HostHolds())
    {
        if (HostDefer([weapon, userDriven, force]()
            {
                ShipManager *me = G_->GetShipManager(0);
                if (WeaponIndex(me, weapon) >= 0 && !weapon->powered) me->PowerWeapon(weapon, userDriven, force);
            })) { ++g_held; return true; }
    }
    return super(weapon, userDriven, force);
}

HOOK_METHOD_PRIORITY(ShipManager, DePowerWeapon, -1000, (ProjectileFactory *weapon, bool userDriven) -> bool)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> ShipManager::DePowerWeapon -> Begin (PvpCombat.cpp)\n")
    if (iShipId == 0 && weapon && HostHolds())
    {
        if (HostDefer([weapon, userDriven]()
            {
                ShipManager *me = G_->GetShipManager(0);
                if (WeaponIndex(me, weapon) >= 0 && weapon->powered) me->DePowerWeapon(weapon, userDriven);
            })) { ++g_held; return true; }
    }
    return super(weapon, userDriven);
}

HOOK_METHOD_PRIORITY(ShipManager, PowerDrone, -1000, (Drone *drone, int roomId, bool userDriven, bool force) -> bool)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> ShipManager::PowerDrone -> Begin (PvpCombat.cpp)\n")
    if (iShipId == 0 && drone && HostHolds())
    {
        if (HostDefer([drone, roomId, userDriven, force]()
            {
                ShipManager *me = G_->GetShipManager(0);
                if (HostOwnDrone(drone) && !drone->powered) me->PowerDrone(drone, roomId, userDriven, force);
            })) { ++g_held; return true; }
    }
    return super(drone, roomId, userDriven, force);
}

HOOK_METHOD_PRIORITY(ShipManager, DePowerDrone, -1000, (Drone *drone, bool userDriven) -> bool)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> ShipManager::DePowerDrone -> Begin (PvpCombat.cpp)\n")
    if (iShipId == 0 && drone && HostHolds())
    {
        if (HostDefer([drone, userDriven]()
            {
                ShipManager *me = G_->GetShipManager(0);
                if (HostOwnDrone(drone) && drone->powered) me->DePowerDrone(drone, userDriven);
            })) { ++g_held; return true; }
    }
    return super(drone, userDriven);
}

HOOK_METHOD_PRIORITY(ProjectileFactory, SetAutoFire, -1000, (bool autoFire) -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> ProjectileFactory::SetAutoFire -> Begin (PvpCombat.cpp)\n")
    if (iShipId == 0 && autoFiring != autoFire && HostHolds())
    {
        ProjectileFactory *pf = this;
        if (HostDefer([pf, autoFire]() { if (WeaponIndex(G_->GetShipManager(0), pf) >= 0) pf->SetAutoFire(autoFire); })) { ++g_held; return; }
    }
    super(autoFire);
}

HOOK_METHOD_PRIORITY(Door, Open, -1000, () -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> Door::Open -> Begin (PvpCombat.cpp)\n")
    if (iShipId == 0 && !bOpen && HostHolds())
    {
        Door *d = this;
        if (HostDefer([d]() { if (HostOwnDoor(d) && !d->bOpen) d->Open(); })) { ++g_held; return; }
    }
    super();
}

HOOK_METHOD_PRIORITY(Door, Close, -1000, () -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> Door::Close -> Begin (PvpCombat.cpp)\n")
    if (iShipId == 0 && bOpen && HostHolds())
    {
        Door *d = this;
        if (HostDefer([d]() { if (HostOwnDoor(d) && d->bOpen) d->Close(); })) { ++g_held; return; }
    }
    super();
}

// A click on one door ends in Door::Manipulate (FTLGame.exe 0x4661f0, from
// CrewControl::RButton 0x4f21c3 / LButtonUp 0x4f2434): it flips bOpen itself
// and never passes Open / Close. Held as the toggle it is, so two clicks are
// two toggles. (Seen 2026-12-02: `control changed without being held: door`.)
HOOK_METHOD_PRIORITY(Door, Manipulate, -1000, () -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> Door::Manipulate -> Begin (PvpCombat.cpp)\n")
    if (iShipId == 0 && HostHolds())
    {
        Door *d = this;
        if (HostDefer([d]() { if (HostOwnDoor(d)) d->Manipulate(); })) { ++g_held; return; }
    }
    super();
}

HOOK_METHOD_PRIORITY(CloakingSystem, SetTurnedOn, -1000, (bool val) -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CloakingSystem::SetTurnedOn -> Begin (PvpCombat.cpp)\n")
    if (val && !bTurnedOn && _shipObj.iShipId == 0 && HostHolds())
    {
        if (HostDefer([]()
            {
                ShipManager *me = G_->GetShipManager(0);
                CloakingSystem *cs = me ? me->cloakSystem : nullptr;
                if (cs && !cs->bTurnedOn && cs->Ready()) cs->SetTurnedOn(true);
            })) { ++g_held; return; }
    }
    super(val);
}

// Guest: no asteroids of its own in an asteroid-field arena; the host's are
// announced like every other projectile (SpaceManager::OnLoop takes "none"
// for an answer: FTLGame.exe 0x41cc14).
HOOK_METHOD_PRIORITY(AsteroidGenerator, GetNextAsteroid, -1000, () -> Projectile*)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> AsteroidGenerator::GetNextAsteroid -> Begin (PvpCombat.cpp)\n")
    if (IsGuestFight()) return nullptr;
    return super();
}

// Game speed: one speed for both players. Hyperspace's speed setting (its
// hotkey, the console's SPEED, Multiverse's speed buttons) changes
// CFPS::speedLevel; in an arena fight the frame is timed as if it were 0.
// Innermost, so it also overrides Hyperspace's own hook on this function.
HOOK_METHOD_PRIORITY(CFPS, OnLoop, 10000, () -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CFPS::OnLoop -> Begin (PvpCombat.cpp)\n")
    if (!PvpArenaFighting()) return super();
    int was = speedLevel;
    speedLevel = 0;
    super();
    speedLevel = was;
}

// Guest: drones don't fire on their own; their shots are the host's
// (announced like every other projectile that no weapon volley made).
HOOK_METHOD_PRIORITY(SpaceDrone, GetNextProjectile, -1000, () -> Projectile*)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> SpaceDrone::GetNextProjectile -> Begin (PvpCombat.cpp)\n")
    if (IsGuestFight()) return nullptr;
    // Host: a combat drone waits with its shot until it is outside its
    // target's shield bubble. A shot that starts inside the bubble is never
    // tested against the shield (ShipManager::CollisionShield, FTLGame.exe
    // 0x498830, only sees a shot cross the bubble's edge), and a drone flies
    // across the ship between its orbit points: with FTL's own geometry about
    // one shot in ten was fired on the way, from inside, and went through a
    // shield that was up (measured on 8bc8f50, the same for both ships: 4 of
    // 36 at ship 0, 1 of 33 at ship 1). In a fight between players every
    // drone shot meets the shield (Robert, 0.12). Beam drones are left alone:
    // a beam is tested against the shield along its whole length.
    if (IsHostFight() && type == 1 && weaponBlueprint && weaponBlueprint->type != 2 && movementTarget && (currentSpace == 0 || currentSpace == 1))
    {
        ShipManager *target = G_->GetShipManager(currentSpace);
        if (target && target->shieldSystem && movementTarget == &target->_targetable)
        {
            const Globals::Ellipse &e = target->shieldSystem->baseShield;
            if (e.a > 1.f && e.b > 1.f)
            {
                float dx = (currentLocation.x - e.center.x) / e.a, dy = (currentLocation.y - e.center.y) / e.b;
                if (dx * dx + dy * dy < 1.06f) return nullptr; // (a little outside the edge, so the shot's first step crosses it)
            }
        }
    }
    return super();
}

// Guest: a ship is only destroyed when the host says its hull is gone.
// Whatever our own copies of beams and bombs did to the hull since the last
// host frame can't start the explosion.
HOOK_METHOD_PRIORITY(ShipManager, OnLoop, 1000, () -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> ShipManager::OnLoop -> Begin (PvpCombat.cpp)\n")
    if (IsGuestFight() && (iShipId == 0 || iShipId == 1) && !bDestroyed && ship.hullIntegrity.first <= 0 &&
        (!g_haveShown || g_shown.ship[Mirror(iShipId)].hull > 0))
        ship.hullIntegrity.first = 1;
    super();
}

// Guest: see GuestApplyManning. Everything FTL does with manning later in
// this update (sensors / CheckVision, and whatever else asks a system for its
// effective power) gets the host's.
HOOK_METHOD_PRIORITY(ShipManager, UpdateCrewmembers, -1000, () -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> ShipManager::UpdateCrewmembers -> Begin (PvpCombat.cpp)\n")
    super();
    if (IsGuestFight() && g_haveShown && (iShipId == 0 || iShipId == 1) && !bDestroyed)
        GuestApplyManning(this, g_shown.ship[Mirror(iShipId)], true);
}

// ============================================================ hooks: system buttons (guest -> host)

// Guest: a script's system button (see HostLuaBox). Only when a script
// listens at all: these two run for every click on / key press over a system
// box. Our own scripts run too (the button answers on our screen); what they
// change in the fight is the host's a frame later.
static void PvpForwardLuaBox(SystemBox *box, bool isKey, int key, bool shift)
{
    if (!IsGuestFight() || !box || !box->pSystem || !box->bPlayerUI) return;
    ShipManager *me = G_->GetShipManager(0);
    LuaScriptInit *ctx = G_->getLuaContext();
    if (!me || !ctx || !ctx->getLibScript()) return;
    if (!ctx->getLibScript()->has_internal_event_callbacks(isKey ? InternalEvents::SYSTEM_BOX_KEY_DOWN : InternalEvents::SYSTEM_BOX_MOUSE_CLICK)) return;
    int index = -1, n = 0;
    for (ShipSystem *sys : me->vSystemList) { if (!sys) continue; if (sys == box->pSystem) { index = n; break; } ++n; }
    if (index < 0) return;
    // A click only counts on the box under the mouse; keys go to every box, as in FTL.
    if (!isKey && !box->mouseHover) return;
    MouseControl *mouse = G_->GetMouseControl();
    int mx = mouse ? mouse->position.x - box->location.x : 0, my = mouse ? mouse->position.y - box->location.y : 0;
    mx = std::max(-32768, std::min(32767, mx)); my = std::max(-32768, std::min(32767, my));
    SendSysCmd(SC_LUABOX, index | (box->pSystem->iSystemType << 16), (isKey ? 1 : 0) | (shift ? 2 : 0) | ((key & 0xffffff) << 8),
               (mx + 32768) | ((my + 32768) << 16), isKey ? "script button key" : "script button click");
}

HOOK_METHOD_PRIORITY(SystemBox, MouseClick, 2000, (bool shift) -> bool)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> SystemBox::MouseClick -> Begin (PvpCombat.cpp)\n")
    PvpForwardLuaBox(this, false, 0, shift);
    return super(shift);
}

HOOK_METHOD_PRIORITY(SystemBox, KeyDown, 2000, (SDLKey key, bool shift) -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> SystemBox::KeyDown -> Begin (PvpCombat.cpp)\n")
    PvpForwardLuaBox(this, true, (int)key, shift);
    super(key, shift);
}



// Teleporter: the player's click ends here (from CommandGui::OnLoop). The
// host teleports the real crew; ours change ship when the host's have.
HOOK_METHOD_PRIORITY(CompleteShip, InitiateTeleport, -1000, (int targetRoom, int command) -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CompleteShip::InitiateTeleport -> Begin (PvpCombat.cpp)\n")
    if (iShipId == 0 && command != 0 && IsHostFight() && !g_runningDeferred)
    {
        CompleteShip *cs = this;
        if (HostDefer([cs, targetRoom, command]()
            {
                WorldManager *world = G_->GetWorld();
                TeleportSystem *tp = cs->shipManager ? cs->shipManager->teleportSystem : nullptr;
                if (world && world->playerShip == cs && tp && tp->Charged() && !tp->GetLocked()) cs->InitiateTeleport(targetRoom, command);
            }, true)) return;
    }
    if (!IsGuestFight()) return super(targetRoom, command);
    // FTL calls this every frame; command 0 = no button was pressed.
    if (iShipId == 0 && command != 0) SendSysCmd(SC_TELEPORT, targetRoom, command, 0, "teleporter");
}

HOOK_METHOD_PRIORITY(MindSystem, QueueMindControl, -1000, (std::vector<CrewMember*> *crew, int roomId, int shipId) -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> MindSystem::QueueMindControl -> Begin (PvpCombat.cpp)\n")
    if (IsHostFight() && !g_pvpInGameLoop && !g_runningDeferred && G_->GetShipManager(0) && G_->GetShipManager(0)->mindSystem == this)
    {
        MindSystem *ms = this;
        if (HostDefer([ms, roomId, shipId]()
            {
                ShipManager *me = G_->GetShipManager(0), *target = G_->GetShipManager(shipId);
                if (!me || me->mindSystem != ms || !target || ms->GetLocked() || !ms->Functioning()) return;
                // Everyone in the room who is against us at that moment.
                std::vector<CrewMember*> list;
                for (CrewMember *cm : target->vCrewList)
                    if (cm && !cm->bDead && cm->iRoomId == roomId && !cm->IsDrone() && ((cm->iShipId != 0) != cm->bMindControlled)) list.push_back(cm);
                ms->QueueMindControl(&list, roomId, shipId);
            }))
        {
            iArmed = 0;
            return;
        }
    }
    if (!IsGuestFight()) return super(crew, roomId, shipId);
    ShipManager *me = G_->GetShipManager(0);
    if (me && me->mindSystem == this) SendSysCmd(SC_MIND, roomId, shipId, 0, "mind control");
    iArmed = 0;
}

HOOK_METHOD_PRIORITY(HackingSystem, StartHacking, -1000, (ShipSystem *sys) -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> HackingSystem::StartHacking -> Begin (PvpCombat.cpp)\n")
    if (sys && IsHostFight() && !g_pvpInGameLoop && !g_runningDeferred && G_->GetShipManager(0) && G_->GetShipManager(0)->hackingSystem == this)
    {
        HackingSystem *hs = this;
        int type = sys->iSystemType;
        if (HostDefer([hs, type]()
            {
                ShipManager *me = G_->GetShipManager(0), *them = G_->GetShipManager(1);
                ShipSystem *target = them ? them->GetSystem(type) : nullptr;
                if (me && me->hackingSystem == hs && target && hs->CanHack()) hs->StartHacking(target);
            }))
        {
            bArmed = false;
            return;
        }
    }
    if (!IsGuestFight()) return super(sys);
    ShipManager *me = G_->GetShipManager(0);
    if (me && me->hackingSystem == this && sys) SendSysCmd(SC_HACK_TARGET, sys->iSystemType, 0, 0, "hacking target");
    bArmed = false;
}

HOOK_METHOD_PRIORITY(HackingSystem, InitiatePulse, -1000, () -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> HackingSystem::InitiatePulse -> Begin (PvpCombat.cpp)\n")
    if (IsHostFight() && !g_pvpInGameLoop && !g_runningDeferred && G_->GetShipManager(0) && G_->GetShipManager(0)->hackingSystem == this)
    {
        HackingSystem *hs = this;
        if (HostDefer([hs]() { ShipManager *me = G_->GetShipManager(0); if (me && me->hackingSystem == hs && hs->CanPulse()) hs->InitiatePulse(); })) return;
    }
    if (!IsGuestFight()) return super();
    ShipManager *me = G_->GetShipManager(0);
    if (me && me->hackingSystem == this) SendSysCmd(SC_HACK_PULSE, 0, 0, 0, "hacking pulse");
}

// Beaming out. Host: tell the guest, so the crew member fades out there too
// before it turns up on the other ship (until 0.8.7 only the beam-in showed).
HOOK_METHOD_PRIORITY(CrewMember, StartTeleport, -1000, () -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CrewMember::StartTeleport -> Begin (PvpCombat.cpp)\n")
    if (HostSide() && (iShipId == 0 || iShipId == 1))
    {
        CrewIds &ids = IdsFor(iShipId);
        auto it = ids.idOf.find(this);
        if (it != ids.idOf.end())
        {
            Ev e;
            e.kind = EV_CREWFX;
            e.ship = iShipId;
            e.id = it->second;
            e.idx = 1;
            g_hostEvents.push_back(e);
            char b[160];
            snprintf(b, sizeof(b), "sync: host ship %d crewfx %u beamout = 1", iShipId, (unsigned)it->second);
            Net().Note(b);
        }
    }
    super();
}

// Lockdown crystals. Host: tell the guest, with the definition Hyperspace is
// about to use. Guest: only the host's lockdowns happen (our own copies of
// crystal weapons and abilities would otherwise lock rooms a second time).
HOOK_METHOD_PRIORITY(Ship, LockdownRoom, -2000, (int roomId, Pointf pos) -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> Ship::LockdownRoom -> Begin (PvpCombat.cpp)\n")
    if (IsGuestFight() && (iShipId == 0 || iShipId == 1) && !g_replayLockdown) return;
    if (HostSide() && (iShipId == 0 || iShipId == 1))
    {
        const CustomLockdownDefinition *def = CustomDamageManager::currentWeaponDmg && CustomDamageManager::currentWeaponDmg->def
                                                  ? &CustomDamageManager::currentWeaponDmg->def->customLockdown
                                                  : CustomLockdownDefinition::currentLockdown;
        Ev e;
        e.kind = EV_LOCK;
        e.ship = iShipId;
        e.idx = roomId;
        e.start = pos;
        if (def)
        {
            e.heading = def->duration;
            e.dmg = def->health;
            auto c8 = [](float v) { return (uint32_t)std::max(0, std::min(255, (int)std::lround(v * 255.f))); };
            e.id = (c8(def->color.r) << 24) | (c8(def->color.g) << 16) | (c8(def->color.b) << 8) | c8(def->color.a);
            e.type = def->canDilate ? 1 : 0;
            for (size_t i = 0; i < def->anims.size(); ++i) e.weapon += (i ? "," : "") + def->anims[i];
        }
        g_hostEvents.push_back(e);
        char b[160];
        snprintf(b, sizeof(b), "sync: host ship %d lockdown %d room = 1", iShipId, roomId);
        Net().Note(b);
    }
    super(roomId, pos);
}

// Host: boarders are moved by their player's orders, not by FTL's intruder
// AI (which walks every boarder aboard a ship). Mind-controlled crew have no
// player giving them orders, so they keep FTL's AI.
HOOK_METHOD_PRIORITY(CrewAI, UpdateIntruders, -1000, () -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CrewAI::UpdateIntruders -> Begin (PvpCombat.cpp)\n")
    if (!IsHostFight() || !ship || (ship->iShipId != 0 && ship->iShipId != 1)) return super();
    std::vector<CrewMember*> all = intruderList;
    intruderList.clear();
    for (CrewMember *c : all) if (c && (c->bMindControlled || c->IsDrone())) intruderList.push_back(c);
    super();
    intruderList = all;
}

bool PvpCrewIsGuestPlayers(CrewMember *crew)
{
    return crew && IsHostFight() && crew->GetPowerOwner() == 1;
}

// Crew abilities (Hyperspace): called from ActivatedPower::PreparePower.
bool PvpInterceptPower(ActivatedPower *power)
{
    if (!InFight() || !power || !power->crew) return false;
    CrewMember *c = power->crew;
    if (c->iShipId != 0 && c->iShipId != 1) return false;
    CrewMember_Extend *ex = CM_EX(c);
    int idx = -1;
    for (size_t i = 0; ex && i < ex->crewPowers.size(); ++i) if (ex->crewPowers[i] == power) { idx = (int)i; break; }
    CrewIds &ids = IdsFor(c->iShipId);
    auto it = ids.idOf.find(c);
    bool known = idx >= 0 && it != ids.idOf.end();
    if (HostSide())
    {
        if (!known) return false;
        // Our own player's press waits like the guest's (see HostDefer). (Not in a watched AI fight: it is only recorded.)
        if (IsHostFight() && c->iShipId == 0 && !g_pvpInGameLoop && !g_runningDeferred)
        {
            int crewId = it->second;
            if (HostDefer([crewId, idx]()
                {
                    CrewMember *cm = g_ownIds.Find((uint16_t)crewId);
                    bool there = cm && (CrewOnShip(0, cm) || CrewOnShip(1, cm)) && !cm->bDead && !cm->IsDrone();
                    CrewMember_Extend *cex = there ? CM_EX(cm) : nullptr;
                    ActivatedPower *pw = cex && idx < (int)cex->crewPowers.size() ? cex->crewPowers[idx] : nullptr;
                    if (pw && pw->enabled && pw->PowerReady() == PowerReadyState::POWER_READY) pw->PreparePower();
                })) return true;
        }
        Ev e;
        e.kind = EV_POWER;
        e.ship = c->iShipId;
        e.id = it->second;
        e.idx = idx;
        g_hostEvents.push_back(e);
        char buf[160];
        snprintf(buf, sizeof(buf), "sync: host ship %d ability %u power %d = 1", c->iShipId, it->second, idx);
        Net().Note(buf);
        return false;
    }
    if (g_applyingState) return false; // the host's crew member started it
    // The player's own press (input arrives outside FTL's update) goes to the
    // host; anything our own simulation wants to start on its own doesn't.
    if (known && c->iShipId == 0 && !g_pvpInGameLoop) SendSysCmd(SC_CREW_POWER, it->second, idx, 0, "crew ability");
    return true;
}

// ============================================================ test interface (PvpTestApi.cpp)
// Read-only looks into the fight for the test interface: nothing here
// changes anything. (Crew numbers are the ones both copies use on the wire.)
void PvpTestGetInfo(PvpTestInfo &o)
{
    o = PvpTestInfo();
    o.fighting = PvpArenaFighting();
    o.host = IsHost();
    o.fightId = g_fightId;
    o.link = g_link;
    o.linkWhy = g_linkWhy;
    o.awaitResume = g_awaitResume;
    o.reconnects = g_reconnects;
    o.shotsFired = g_shotsFired;
    o.started = g_started;
    if (o.host)
    {
        o.fairDelayMs = g_fairDelayMs;
        o.guestBufferMs = g_guestBufferMs;
        o.framesSent = g_framesSent;
        o.bytesPerFrame = g_framesSent ? (int)(g_bytesSent / g_framesSent) : 0;
        o.selfCheckFails = g_selfCheckFails;
        o.rosterDone = g_hostRosterDone;
        o.ordersSeen = g_cmdSeen;
        o.held = g_held;
        o.heldWaiting = (int)g_hostDeferred.size();
        o.liveShots = (int)g_hostShots.size();
    }
    else
    {
        o.bufferMs = g_bufferMs;
        o.jitterMs = g_spreadMs;
        o.haveShown = g_haveShown;
        o.behindMs = g_haveShown ? (int)((int64_t)pvp::NowMs() - g_clockOffset - (int64_t)g_shown.hostMs) : -1;
        o.framesQueued = (int)g_frames.size();
        o.framesShown = g_framesShown;
        o.msSinceFrame = g_lastFrameAt ? (int)(pvp::NowMs() - g_lastFrameAt) : -1;
        o.replayMismatch = g_replayMismatch;
        o.shotsLost = g_shotsLost;
        o.resultsLate = g_resultsLate;
        o.spawnProblems = g_spawnProblems;
        o.crewProblems = g_crewProblems;
        o.droneProblems = (int)g_droneNoted.size();
        o.strays = g_strays;
        o.rosterDone = g_rosterAcked;
        o.ordersSent = g_cmdNo;
        o.ordersUnconfirmed = (int)g_unacked.size();
        o.clicksSent = g_clickSeq;
        o.liveShots = (int)g_ghosts.size();
    }
}

int PvpTestCrewId(CrewMember *c)
{
    if (!c || (c->iShipId != 0 && c->iShipId != 1)) return -1;
    CrewIds &ids = IdsFor(c->iShipId);
    auto it = ids.idOf.find(c);
    return it == ids.idOf.end() ? -1 : (int)it->second;
}

CrewMember *PvpTestCrewById(int localOwner, int id)
{
    if ((localOwner != 0 && localOwner != 1) || id < 0 || id > 0xffff) return nullptr;
    return IdsFor(localOwner).Find((uint16_t)id);
}

// The number both copies know a projectile by (0 = not one the fight tracks).
unsigned PvpTestProjectileId(Projectile *p)
{
    if (!p) return 0;
    if (IsHost()) { HostShot *s = FindHostShot(p); return s ? s->id : 0; }
    for (const auto &g : g_ghosts) if (g.proj == p) return g.id;
    return 0;
}

std::vector<Door*> PvpTestDoors(ShipManager *ship) { return ship ? AllDoors(ship) : std::vector<Door*>(); }
