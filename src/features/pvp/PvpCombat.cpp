// FTL PvP - live combat as a frame stream (0.7+).
//
// The host (the copy that accepted the connection) runs the one real fight:
// its own ship is ship 0, the guest's ship is ship 1, and FTL resolves
// everything for both. The guest's game decides nothing. It is a player of
// the host's fight, shown GUEST_DELAY_MS late:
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
#include "features/pvp/PvpGame.h"

#include <algorithm>
#include <cmath>
#include <deque>
#include <map>
#include <set>

using pvp::MsgType;

namespace
{
    const uint64_t FRAME_MIN_MS = 10;    // host: never more than 100 frames a second
    const uint64_t INTENT_EVERY_MS = 100;
    const uint64_t GUEST_DELAY_MS = 150; // guest shows the host's fight this far behind

    pvp::Session &Net() { return PvpGetSession(); }
    bool IsHost() { return PvpGetSession().IsHost(); }
    int Mirror(int shipId) { return shipId == 0 ? 1 : (shipId == 1 ? 0 : shipId); }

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

    ProjectileFactory *WeaponAt(ShipManager *ship, int idx)
    {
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
            int tx = (int)std::floor((c->x_destination - r->rect.x) / 35.f);
            int ty = (int)std::floor((c->y_destination - r->rect.y) / 35.f);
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

    // ------------------------------------------------------------ crew on the wire

    enum : uint8_t
    {
        CF_MOVING = 1, CF_FIGHTING = 2, CF_REPAIRING = 4, CF_DYING = 8, CF_ONFIRE = 16,
        CF_TYPING = 32, CF_ANIM = 64, // CF_ANIM: the animation fields below are valid
    };

    struct RemoteCrew
    {
        uint16_t id = 0; // the owner's number for this crew member
        std::string species;
        int room = 0;
        int slot = 0;
        float x = 0.f, y = 0.f;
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

    // What FTL's animation code was last told about each crew member.
    // Host: recorded every frame and sent. Guest: what the host sent, fed to
    // the animation code instead of the guest's own idea.
    struct AnimState
    {
        Pointf pos;
        uint8_t flags = 0;
        int direction = 0, subDirection = 0, moveDirection = 0;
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

    // ------------------------------------------------------------ ship state
    //
    // Per ship: I32 hull, I32 maxHull
    //   U8 nSystems; per system U8 type, power, maxPower, health, maxHealth, ionLock,
    //     U16 repair x10, U16 damage x10, U8 manned (bit 0 manned, bits 1.. active level)
    //   U8 shieldLayers, shieldMax, super, superMax; U16 charge x1000
    //   U8 nRooms; U8 oxygen % per room
    //   U8 nCrew; per crew U16 id, Str species, I8 room, U8 slot, fix x, fix y, U16 hp x10, U16 maxHp x10,
    //     looks (Str name, U8 male, U8 n, U8 colour pick each), U8 flags, I8 direction, I8 subDirection, I8 moveDirection
    //   U8 cloakOn, U8 cloaked, U8 batteryOn
    //   U8 nDoors; U8 open per door
    //   U8 nFires; per burning square I16 x, I16 y, U8 strength
    //   U8 nBreaches; I32 x, I32 y each
    //   U8 nWeapons; per weapon U8 powered, U8 autofire, U16 cooldown x100, U16 cooldownMax x100

    struct SysState { int type, power, maxPower, health, maxHealth, lock, manned; float repair, damage; };
    struct WeaponState { bool powered, autofire; float cd, cdMax; };
    struct FireSq { int x, y, strength; };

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
    };

    void WriteShipState(pvp::Writer &w, ShipManager *me, int shipId, CrewIds &ids)
    {
        w.I32(me->ship.hullIntegrity.first).I32(me->ship.hullIntegrity.second);

        std::vector<ShipSystem*> systems;
        for (ShipSystem *sys : me->vSystemList) if (sys) systems.push_back(sys);
        w.U8(Clamp8((int)systems.size()));
        for (ShipSystem *sys : systems)
            w.U8(Clamp8(sys->iSystemType)).U8(Clamp8(sys->powerState.first)).U8(Clamp8(sys->powerState.second))
             .U8(Clamp8(sys->healthState.first)).U8(Clamp8(sys->healthState.second)).U8(Clamp8(sys->iLockCount))
             .U16((uint16_t)std::min(6000.f, std::max(0.f, sys->fRepairOverTime) * 10.f))
             .U16((uint16_t)std::min(6000.f, std::max(0.f, sys->fDamageOverTime) * 10.f))
             .U8((uint8_t)((sys->bManned ? 1 : 0) | (Clamp8(sys->iActiveManned) << 1)));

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

        std::vector<CrewMember*> crew = OwnCrew(me, shipId);
        w.U8(Clamp8((int)crew.size()));
        for (CrewMember *c : crew)
        {
            w.U16(ids.Get(c)).Str(c->species).U8((uint8_t)(int8_t)c->iRoomId).U8(Clamp8(CrewDestSlot(c)));
            WFix(w, c->x);
            WFix(w, c->y);
            w.U16((uint16_t)(std::max(0.f, c->health.first) * 10.f)).U16((uint16_t)(c->health.second * 10.f));
            WriteCrewLooks(w, c);
            AnimState a;
            auto it = c->crewAnim ? g_anim.find(c->crewAnim) : g_anim.end();
            if (it != g_anim.end()) a = it->second;
            w.U8(a.flags).U8((uint8_t)(int8_t)a.direction).U8((uint8_t)(int8_t)a.subDirection).U8((uint8_t)(int8_t)a.moveDirection);
        }

        w.U8(me->cloakSystem && me->cloakSystem->bTurnedOn ? 1 : 0).U8(me->ship.bCloaked ? 1 : 0)
         .U8(me->batterySystem && me->batterySystem->bTurnedOn ? 1 : 0);

        const std::vector<Door*> &doors = me->ship.vDoorList;
        w.U8(Clamp8((int)doors.size()));
        for (size_t i = 0; i < doors.size() && i < 255; ++i) w.U8(doors[i] && doors[i]->bOpen ? 1 : 0);

        std::vector<FireSq> fires;
        int rooms = (int)me->ship.vRoomList.size();
        for (int room = 0; room < rooms && fires.size() < 255; ++room)
        {
            if (me->GetFireCount(room) <= 0) continue;
            for (Repairable *f : me->fireSpreader.GetSquares(room))
                if (f && f->fDamage > 0.f && fires.size() < 255)
                    fires.push_back(FireSq{f->pLoc.x, f->pLoc.y, std::max(1, std::min(255, (int)std::ceil(f->fDamage)))});
        }
        w.U8((uint8_t)fires.size());
        for (const FireSq &f : fires) w.U16((uint16_t)(int16_t)f.x).U16((uint16_t)(int16_t)f.y).U8((uint8_t)f.strength);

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
    }

    void ReadShipState(pvp::Reader &r, ShipStateData &s)
    {
        s.hull = r.I32();
        s.maxHull = r.I32();
        s.systems.resize(r.U8());
        for (SysState &st : s.systems)
        {
            st.type = r.U8(); st.power = r.U8(); st.maxPower = r.U8();
            st.health = r.U8(); st.maxHealth = r.U8(); st.lock = r.U8();
            st.repair = r.U16() / 10.f; st.damage = r.U16() / 10.f;
            st.manned = r.U8();
        }
        s.layers = r.U8(); s.maxLayers = r.U8(); s.superUp = r.U8(); s.superMax = r.U8();
        s.charge = r.U16() / 1000.f;
        s.o2.resize(r.U8());
        for (int &v : s.o2) v = r.U8();
        s.crew.resize(r.U8());
        for (RemoteCrew &rc : s.crew)
        {
            rc.id = r.U16();
            rc.species = r.Str();
            rc.room = (int8_t)r.U8();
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
        }
        s.cloakOn = r.U8() != 0;
        s.cloaked = r.U8() != 0;
        s.batteryOn = r.U8() != 0;
        s.doors.resize(r.U8());
        for (int &d : s.doors) d = r.U8();
        s.fires.resize(r.U8());
        for (FireSq &f : s.fires) { f.x = (int16_t)r.U16(); f.y = (int16_t)r.U16(); f.strength = r.U8(); }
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
    }

    bool g_fireFallbackLogged = false;

    // Guest: the same squares burn as on the host.
    void ApplyFires(ShipManager *ship, const std::vector<FireSq> &fires)
    {
        int rooms = (int)ship->ship.vRoomList.size();
        std::vector<bool> found(fires.size(), false);
        bool anyLocal = ship->GetFireCount() > 0;
        if (fires.empty() && !anyLocal) return;
        for (int room = 0; room < rooms; ++room)
        {
            for (Repairable *sq : ship->fireSpreader.GetSquares(room))
            {
                if (!sq) continue;
                int want = 0;
                for (size_t i = 0; i < fires.size(); ++i)
                    if (fires[i].x == sq->pLoc.x && fires[i].y == sq->pLoc.y) { want = fires[i].strength; found[i] = true; break; }
                if (want > 0)
                {
                    if (sq->fDamage <= 0.f) static_cast<Fire*>(sq)->Spread(); // lights it
                    sq->fDamage = (float)want;
                }
                else if (sq->fDamage > 0.f) sq->fDamage = 0.f;
            }
        }
        // A burning square we couldn't find by position: at least have the
        // right number of fires in that room.
        for (size_t i = 0; i < fires.size(); ++i)
        {
            if (found[i]) continue;
            int room = ship->GetSelectedRoom(fires[i].x + 17, fires[i].y + 17, true);
            if (room < 0) continue;
            int want = 0;
            for (const FireSq &f : fires) if (ship->GetSelectedRoom(f.x + 17, f.y + 17, true) == room) ++want;
            int have = ship->GetFireCount(room);
            if (have < want) ship->fireSpreader.StartInRoom(room, want - have);
            if (!g_fireFallbackLogged)
            {
                g_fireFallbackLogged = true;
                char b[160];
                snprintf(b, sizeof(b), "guest: fire square %d,%d not found by position (room %d) - matching the room's fire count instead", fires[i].x, fires[i].y, room);
                Net().Note(b);
            }
        }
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

    uint32_t LastAck(); // guest: newest Intent the host had applied in the frame being shown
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

    // Guest: make `ship`'s crew exactly the host's. Who exists comes from the
    // host (by crew number); where they stand, their health and what their
    // animation shows are written every frame.
    void GuestCrew(ShipManager *ship, int shipId, const ShipStateData &a, const ShipStateData *b, float alpha, bool roster, CrewIds &ids)
    {
        std::vector<CrewMember*> local;
        for (CrewMember *c : OwnCrew(ship, shipId)) if (!IsZombie(c)) local.push_back(c);
        std::set<CrewMember*> localSet(local.begin(), local.end());
        const std::vector<RemoteCrew> &remote = a.crew;
        std::vector<CrewMember*> paired(remote.size(), nullptr);
        std::set<CrewMember*> used;
        std::set<uint16_t> wanted;
        for (const RemoteCrew &rc : remote) wanted.insert(rc.id);

        for (size_t i = 0; i < remote.size(); ++i)
        {
            CrewMember *c = ids.Find(remote[i].id);
            if (c && localSet.count(c) && !used.count(c)) { paired[i] = c; used.insert(c); }
        }

        if (roster)
        {
            // New numbers: claim a local crew member nobody else owns, of the
            // same race, in the same room.
            for (size_t i = 0; i < remote.size(); ++i)
            {
                if (paired[i]) continue;
                for (CrewMember *c : local)
                {
                    if (used.count(c) || c->species != remote[i].species || c->iRoomId != remote[i].room) continue;
                    auto it = ids.idOf.find(c);
                    if (it != ids.idOf.end() && wanted.count(it->second)) continue; // someone else's
                    paired[i] = c;
                    used.insert(c);
                    ids.Set(remote[i].id, c);
                    break;
                }
            }

            std::string removed, added;
            for (CrewMember *c : local)
                if (!used.count(c))
                {
                    removed += c->species + " ";
                    GuestKillCrew(c, shipId, ids);
                }
            for (size_t i = 0; i < remote.size(); ++i)
            {
                if (paired[i]) continue;
                // The host lists a dying crew member (health 0) until its
                // death animation ends; ours is already dead - don't make
                // a new one for it.
                if (remote[i].health <= 0.f) continue;
                CrewMember *c = ship->AddCrewMemberFromString("", remote[i].species, false, remote[i].room, true, remote[i].male);
                if (!c) continue;
                paired[i] = c;
                ids.Set(remote[i].id, c);
                added += remote[i].species + " ";
            }
            if (!removed.empty() || !added.empty())
                Net().Note("crew: guest ship " + std::to_string(shipId) + " roster follows host" +
                           (removed.empty() ? "" : ", died/removed " + removed) + (added.empty() ? "" : ", added " + added));
        }

        for (size_t i = 0; i < remote.size(); ++i)
        {
            CrewMember *c = paired[i];
            if (!c) continue;
            const RemoteCrew &rc = remote[i];
            DressCrew(c, rc);
            c->health.second = rc.maxHealth;
            c->health.first = rc.health;

            float x = rc.x, y = rc.y;
            if (b && alpha > 0.f)
                for (const RemoteCrew &rb : b->crew)
                    if (rb.id == rc.id)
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
                c->iRoomId = rc.room;
                c->currentSlot.roomId = rc.room;
                c->currentSlot.slotId = rc.slot;
            }
            if (c->crewAnim && (rc.flags & CF_ANIM))
            {
                AnimState st;
                st.pos = Pointf(x, y);
                st.flags = rc.flags;
                st.direction = rc.direction;
                st.subDirection = rc.subDirection;
                st.moveDirection = rc.moveDirection;
                g_anim[c->crewAnim] = st;
            }
        }
    }

    // ------------------------------------------------------------ guest: ship state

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

        for (const SysState &st : s.systems)
        {
            ShipSystem *sys = ship->GetSystem(st.type);
            if (!sys) continue;
            sys->powerState.second = st.maxPower;
            if (controls) sys->powerState.first = st.power;
            sys->healthState.second = st.maxHealth;
            sys->healthState.first = st.health;
            sys->iLockCount = st.lock;
            sys->fRepairOverTime = st.repair;
            sys->fDamageOverTime = st.damage;
            sys->bManned = (st.manned & 1) != 0;
            sys->iActiveManned = st.manned >> 1;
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

        // Our own roster only once the host has our crew (it starts from a
        // generated crew; taking that would replace our real crew).
        bool roster = shipId != 0 || LastAck() >= 1;
        GuestCrew(ship, shipId, s, next, alpha, roster, ids);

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

        std::vector<Door*> &doors = ship->ship.vDoorList;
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
    }

    // ------------------------------------------------------------ loadout

    // ------------------------------------------------------------ loadout

    std::vector<uint8_t> BuildLoadout(ShipManager *me)
    {
        pvp::Writer w(MsgType::Loadout);
        PowerManager *pm = PowerManager::GetPowerManager(0);
        w.I32(pm ? pm->currentPower.second : 0).I32(me->GetMissileCount());
        std::vector<ProjectileFactory*> *ws = Weapons(me);
        int nw = ws ? (int)ws->size() : 0;
        w.U8(Clamp8(nw));
        for (int i = 0; i < nw; ++i) w.Str((*ws)[i] && (*ws)[i]->blueprint ? (*ws)[i]->blueprint->name : std::string());
        return w.Data();
    }

    void ApplyLoadout(pvp::Reader &r)
    {
        int reactor = r.I32();
        int missiles = r.I32();
        std::vector<std::string> names(r.U8());
        for (std::string &n : names) n = r.Str();
        if (!r.Ok()) { Net().Note("loadout: malformed"); return; }

        ShipManager *them = G_->GetShipManager(1);
        if (!them) return;
        PowerManager *pm = PowerManager::GetPowerManager(1);
        if (pm && reactor > 0) pm->currentPower.second = reactor;
        int haveMissiles = them->GetMissileCount();
        if (missiles != haveMissiles) them->ModifyMissileCount(missiles - haveMissiles);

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
    //            U8 chargeLevel, aim points, U8 n; per projectile U32 id, U8 kind, pt target (beam: pt target1, pt target2), I32 entryAngle x100
    //   EV_CM    a projectile met a ship's shields (FTL's CollisionMoving said so): U32 id, U8 ship, U8 type,
    //            pt start, pt finish, pt point, I8 damage, I8 superDamage
    //   EV_DA    a projectile reached its aim point and FTL resolved it (DamageArea): U32 id, U8 ship, U8 hit

    enum : uint8_t { EV_FIRE = 1, EV_CM = 2, EV_DA = 3 };
    enum : uint8_t { PK_SHOT = 0, PK_BEAM = 1, PK_BOMB = 2 };

    struct EvProj { uint32_t id = 0; int kind = PK_SHOT; Pointf t1, t2; float entryAngle = -1.f; };

    struct Ev
    {
        uint8_t kind = 0;
        uint32_t id = 0;
        int ship = 0, idx = 0, target = 0, type = 0, dmg = 0, superDmg = 0, hit = 0, charge = 0;
        Pointf start, finish, point;
        std::string weapon;
        std::vector<ShotPoint> aim;
        std::vector<EvProj> projs;
    };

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
        }
        else return false;
        return r.Ok();
    }

    struct ProjState { uint32_t id; int space; float x, y, heading; uint8_t flags; };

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
        Projectile *proj; // compared by address; read only while queued in its weapon or in the projectile list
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
    uint32_t g_framesSent = 0;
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
    uint8_t g_hostCloakSeen = 0, g_hostBatterySeen = 0;

    // Something in FTL re-powers an AI ship's systems on its own (seen: the
    // guest turns engines down to 1 and the host's copy is back at 2 within a
    // frame). So the guest's wishes are re-applied every frame, after FTL's
    // update and before the World snapshot goes out.
    void HostEnforcePower()
    {
        ShipManager *ship = G_->GetShipManager(1);
        if (!ship) return;
        for (const WantPower &w : g_wantPower)
        {
            ShipSystem *sys = ship->GetSystem(w.type);
            if (!sys || w.type == 3 || w.type == 4) continue; // weapons/drones: per item
            for (int guard = 0; guard < 16 && sys->powerState.first < w.power; ++guard)
                if (!ship->IncreaseSystemPower(w.type)) break;
            for (int guard = 0; guard < 16 && sys->powerState.first > w.power; ++guard)
                if (!ship->ForceDecreaseSystemPower(w.type)) break;
        }
    }

    // Doors are edge-triggered: only a door the guest actually toggled is
    // touched, so the fight (hacking, lockdown...) keeps the final say.
    void HostApplyDoors(ShipManager *ship, const std::vector<int> &wish)
    {
        std::vector<Door*> &doors = ship->ship.vDoorList;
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

    // Cloak / battery: the guest counts its presses; each new one is a press here.
    void HostApplyPresses(ShipManager *ship, uint8_t cloak, uint8_t battery)
    {
        if (cloak != g_hostCloakSeen)
        {
            g_hostCloakSeen = cloak;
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
        if (battery != g_hostBatterySeen)
        {
            g_hostBatterySeen = battery;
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
                if (PowerManager *pm = PowerManager::GetPowerManager(1)) pm->SetBatteryPower(bs->GetEffectivePower() * 2);
                Net().Note("host: guest battery on");
            }
        }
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
        if (!r.Ok()) { Net().Note("host: malformed Intent"); return; }

        ShipManager *ship = G_->GetShipManager(1);
        if (!ship || ship->bDestroyed) return;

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

        if (!g_hostRosterDone)
        {
            if (!hasRoster) return; // not acknowledged: the guest sends it again
            HostRoster(ship, crew);
            g_hostRosterDone = true;
        }

        HostApplyDoors(ship, doorWish);
        HostApplyPresses(ship, cloakPresses, batteryPresses);
        g_ackSeq = seq;
    }

    void HostApplyWeaponCmd(pvp::Reader &r)
    {
        int idx = r.U8();
        int targetGuest = r.U8();
        std::vector<ShotPoint> pts = ReadPoints(r);
        if (!r.Ok()) { Net().Note("host: malformed WeaponCmd"); return; }

        ShipManager *ship = G_->GetShipManager(1);
        ProjectileFactory *pf = WeaponAt(ship, idx);
        if (!pf) { Net().Note("host: WeaponCmd for missing weapon " + std::to_string(idx)); return; }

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
            e.projs.push_back(ep);
            g_hostShots.push_back(HostShot{p, ep.id, pf->iShipId, kind, now, false, false});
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

    void HostTrackShots()
    {
        const std::vector<Projectile*> *live = LiveProjectiles();
        if (!live) return;
        uint64_t now = pvp::NowMs();
        for (size_t i = 0; i < g_hostShots.size();)
        {
            HostShot &s = g_hostShots[i];
            bool present = InList(*live, s.proj);
            if (present) s.launched = true;
            if ((s.launched && !present) || (!s.launched && now - s.createdMs > 20000)) g_hostShots.erase(g_hostShots.begin() + i);
            else ++i;
        }
    }

    void HostSendFrame()
    {
        ShipManager *s0 = G_->GetShipManager(0);
        ShipManager *s1 = G_->GetShipManager(1);
        if (!s0 || !s1) return;
        pvp::Writer w(MsgType::Frame);
        w.U64(pvp::NowMs()).U32(g_ackSeq);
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
        if (whole) { msg.push_back(0); msg.insert(msg.end(), body.begin(), body.end()); }
        g_bytesSent += msg.size();
        g_hostLastBody.swap(body);
        Net().SendGame(msg);
        ++g_framesSent;
        g_anim.clear(); // recorded again during the next game frame
    }

    // ============================================================ GUEST

    struct FrameData
    {
        uint64_t hostMs = 0;
        uint32_t ack = 0;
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
    uint8_t g_cloakPresses = 0, g_batteryPresses = 0; // guest: button presses so far (wrap at 256)
    std::vector<uint8_t> g_lastIntentBody;
    uint32_t g_lastAck = 0;
    uint32_t LastAck() { return g_lastAck; }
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

    void GuestSeeHostTime(uint64_t hostMs)
    {
        int64_t off = (int64_t)pvp::NowMs() - (int64_t)hostMs;
        if (!g_haveOffset || off < g_clockOffset)
        {
            g_clockOffset = off;
            g_haveOffset = true;
        }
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
        for (const Ev &e : f.events) if (e.kind == EV_DA) g_results[e.id] = e.hit != 0;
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
        // The roster travels until the host has it.
        if (g_lastAck == 0)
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
        else w.U8(0);
        const std::vector<Door*> &doors = me->ship.vDoorList;
        w.U8(Clamp8((int)doors.size()));
        for (size_t i = 0; i < doors.size() && i < 255; ++i) w.U8(doors[i] && doors[i]->bOpen ? 1 : 0);
        w.U8(g_cloakPresses).U8(g_batteryPresses);
        return w.Data();
    }

    void GuestSendIntent(bool force)
    {
        ShipManager *me = G_->GetShipManager(0);
        if (!me) return;
        std::vector<uint8_t> body = BuildIntentBody(me);
        bool changed = body != g_lastIntentBody;
        uint64_t now = pvp::NowMs();
        if (!changed && !force && now - g_lastIntentSent < INTENT_EVERY_MS) return;
        if (changed)
        {
            ++g_intentSeq;
            g_lastIntentBody = body;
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
                BeamWeapon *beam = static_cast<BeamWeapon*>(p);
                beam->target1 = ep.t1;
                beam->target2 = ep.t2;
            }
            else p->target = ep.t1;
            p->entryAngle = ep.entryAngle;
            SafeDamage(p->damage);
            // A beam or bomb copy runs on FTL's own clock here, not at a
            // replayed moment, so it must not touch the hull at all: it
            // destroyed the guest's copy of a ship one hit before the host's
            // fight did (tested 2026-12-02). The hull follows the host's.
            if (ep.kind != PK_SHOT) { p->damage.iDamage = 0; p->damage.bHullBuster = false; }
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
        if (e.kind == EV_DA) ok = e.hit ? (p->startedDeath && !wasDying) : p->missed;
        else if (e.type == 2) ok = p->hitTarget;
        if (!ok)
        {
            ++g_replayMismatch;
            char b[220];
            snprintf(b, sizeof(b), "guest: REPLAY MISMATCH shot #%u %s: host %d, our copy: dying=%d missed=%d hitTarget=%d", e.id,
                     e.kind == EV_CM ? "shield" : "hit", e.kind == EV_CM ? e.type : e.hit, p->startedDeath ? 1 : 0, p->missed ? 1 : 0, p->hitTarget ? 1 : 0);
            Net().Note(b);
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
                        if (WeaponIndex(owner, g.weapon) >= 0)
                            queued = std::find(g.weapon->queuedProjectiles.begin(), g.weapon->queuedProjectiles.end(), g.proj) != g.weapon->queuedProjectiles.end();
                    }
                }
                if (g.launched || !queued || now - g.createdMs > 8000)
                {
                    if (!g.launched)
                    {
                        ++g_shotsLost;
                        Net().Note("guest: shot #" + std::to_string(g.id) + " never left our copy of the weapon");
                    }
                    g_ghosts.erase(g_ghosts.begin() + i);
                    continue;
                }
                ++i;
                continue;
            }
            g.launched = true;
            if (g.kind != PK_SHOT) { ++i; continue; }
            Projectile *p = g.proj;
            const ProjState *pa = nullptr, *pb = nullptr;
            for (const ProjState &s : a.projs) if (s.id == g.id) { pa = &s; break; }
            if (!pa)
            {
                // The host's is gone (flew off, shot down): so is ours.
                if (g.seen && !p->startedDeath && !p->dead) p->Kill();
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
        g_anim.clear();
        ShipManager *mine = G_->GetShipManager(0);
        ShipManager *theirs = G_->GetShipManager(1);
        // Our own ship: take controls only when the host has applied our
        // latest wishes, otherwise our click would flicker back for a moment.
        bool ownControls = g_intentSeq > 0 && a.ack >= g_intentSeq;
        if (mine) ApplyShipState(mine, 0, a.ship[1], b ? &b->ship[1] : nullptr, alpha, ownControls, g_ownIds);
        if (theirs) ApplyShipState(theirs, 1, a.ship[0], b ? &b->ship[0] : nullptr, alpha, true, g_theirIds);
        GuestSlaveGhosts(a, b, alpha);
        GuestZombies();
    }

    void GuestTick()
    {
        uint64_t now = pvp::NowMs();
        // First: anything the player just changed on our own ship goes out
        // (and bumps the Intent number), so the frame shown below doesn't
        // write the host's older value back over a fresh click.
        GuestSendIntent(false);
        if (g_haveOffset)
        {
            // The host moment we show now.
            int64_t show = (int64_t)now - g_clockOffset - (int64_t)GUEST_DELAY_MS;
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
                GuestShowFrame(g_shown, next, alpha);
            }
        }
    }

    bool IsArmed(ProjectileFactory *pf)
    {
        auto it = g_armedUntil.find(pf);
        return it != g_armedUntil.end() && pvp::NowMs() <= it->second;
    }

    bool IsGuestFight() { return PvpArenaFighting() && !IsHost(); }
    bool IsHostFight() { return PvpArenaFighting() && IsHost(); }

    // ---- sync audit (host numbering on both sides): every change of a watched
    // value is logged by both games; pvp/tools/sync_report.py pairs them up.
    // ---- sync audit (host numbering on both sides)
    struct AuditShip
    {
        std::map<std::string, int> crewRoom, crewSlot, crewRepair;
        std::map<int, int> power, health;
        std::map<int, int> fires;
        int shields = -1, hull = -1, cloak = -1, battery = -1;
        std::vector<int> doors;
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
            auto it = a.power.find(sys->iSystemType);
            if (it == a.power.end() || it->second != sys->powerState.first)
            {
                a.power[sys->iSystemType] = sys->powerState.first;
                snprintf(b, sizeof(b), "sync: %s ship %d system %d power = %d", who, hostId, sys->iSystemType, sys->powerState.first);
                Net().Note(b);
            }
        }
        for (ShipSystem *sys : ship->vSystemList)
        {
            if (!sys) continue;
            auto it = a.health.find(sys->iSystemType);
            if (it == a.health.end() || it->second != sys->healthState.first)
            {
                a.health[sys->iSystemType] = sys->healthState.first;
                snprintf(b, sizeof(b), "sync: %s ship %d system %d health = %d", who, hostId, sys->iSystemType, sys->healthState.first);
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
        const std::vector<Door*> &doors = ship->ship.vDoorList;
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

// ============================================================ public

std::string PvpCombatStatus()
{
    if (!PvpArenaFighting()) return std::string();
    if (IsHost())
        return "HOST | shots " + std::to_string(g_shotsFired) + " | frames " + std::to_string(g_framesSent) + " | " +
               std::to_string(g_framesSent ? (int)(g_bytesSent / g_framesSent) : 0) + " B/frame";
    std::string s = "GUEST | shots " + std::to_string(g_shotsFired);
    uint64_t now = pvp::NowMs();
    if (g_haveShown)
    {
        int64_t behind = (int64_t)now - g_clockOffset - (int64_t)g_shown.hostMs;
        s += " | " + std::to_string((int)behind) + " ms behind, " + std::to_string((int)g_frames.size()) + " queued";
    }
    else s += " | waiting for host";
    if (g_haveShown && now - g_lastFrameAt > 1000) s += " | NO FRAMES for " + std::to_string((int)((now - g_lastFrameAt) / 1000)) + " s";
    if (g_replayMismatch || g_shotsLost || g_resultsLate)
        s += " | SYNC PROBLEMS: replay " + std::to_string(g_replayMismatch) + ", lost shots " + std::to_string(g_shotsLost) + ", late " + std::to_string(g_resultsLate);
    return s;
}

void PvpCombatReset()
{
    g_started = false;
    g_lastFrameSent = g_lastIntentSent = 0;
    g_shotsFired = 0;
    g_hostShots.clear();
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
    g_hostCloakSeen = g_hostBatterySeen = 0;
    g_cloakPresses = g_batteryPresses = 0;
    g_frames.clear();
    g_shown = FrameData();
    g_haveShown = false;
    g_ghosts.clear();
    g_pendingVolley.clear();
    g_armedUntil.clear();
    g_results.clear();
    g_replay = Replay();
    g_haveOffset = false;
    g_clockOffset = 0;
    g_intentSeq = 0;
    g_lastIntentBody.clear();
    g_lastAck = 0;
    g_framesShown = g_resultsLate = g_replayMismatch = g_shotsLost = 0;
    g_lastFrameAt = 0;
    g_fireFallbackLogged = false;
    g_audit[0] = AuditShip();
    g_audit[1] = AuditShip();
    std::vector<uint8_t> drop;
    while (PvpGetSession().PopGame(drop)) {}
}

// Every frame (even paused), from CApp::OnLoop, after FTL's own update and
// before drawing.
void PvpCombatTick()
{
    pvp::Session &session = PvpGetSession();
    std::vector<uint8_t> frame;

    if (!PvpArenaFighting())
    {
        while (session.PopGame(frame)) {}
        return;
    }

    if (!g_started)
    {
        g_started = true;
        ShipManager *me = G_->GetShipManager(0);
        if (me) session.SendGame(BuildLoadout(me));
        session.Note(std::string("combat: fight started as ") + (IsHost() ? "HOST (runs the real fight)" : "GUEST (plays back the host's fight, ") +
                     (IsHost() ? "" : std::to_string((int)GUEST_DELAY_MS) + " ms behind)"));
    }

    while (session.PopGame(frame))
    {
        pvp::Reader r(frame);
        MsgType type = r.Type();
        if (type == MsgType::Loadout) ApplyLoadout(r);
        else if (IsHost())
        {
            if (type == MsgType::Intent) HostApplyIntent(r);
            else if (type == MsgType::WeaponCmd) HostApplyWeaponCmd(r);
            else if (type == MsgType::CrewOrder) HostApplyCrewOrder(r);
        }
        else if (type == MsgType::Frame) GuestReceiveFrame(frame);
    }

    uint64_t now = pvp::NowMs();
    if (IsHost())
    {
        HostTrackShots();
        HostEnforcePower();
        Audit();
        if (now - g_lastFrameSent >= FRAME_MIN_MS)
        {
            g_lastFrameSent = now;
            HostSendFrame();
        }
    }
    else
    {
        GuestTick();
        Audit();
    }
}

// ============================================================ hooks: weapons and projectiles

// Host: a weapon that just queued projectiles started a volley.
// Guest: our copy of a weapon the host fired has queued the same projectiles.
HOOK_METHOD(ProjectileFactory, Update, () -> void)
{
    LOG_HOOK("HOOK_METHOD -> ProjectileFactory::Update -> Begin (PvpCombat.cpp)\n")
    if (!PvpArenaFighting() || (iShipId != 0 && iShipId != 1)) return super();
    size_t before = queuedProjectiles.size();
    std::vector<Pointf> aim = targets;
    int charge = chargeLevel;
    super();
    if (queuedProjectiles.size() <= before) return;
    if (IsHost())
    {
        int idx = WeaponIndex(G_->GetShipManager(iShipId), this);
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
    return super();
}

// Guest: aiming our own weapon -> tell the host (it does the real firing).
HOOK_METHOD(ProjectileFactory, Fire, (std::vector<Pointf> &points, int target) -> void)
{
    LOG_HOOK("HOOK_METHOD -> ProjectileFactory::Fire -> Begin (PvpCombat.cpp)\n")
    super(points, target);
    if (!IsGuestFight() || g_applyingShot || iShipId != 0) return;
    ShipManager *me = G_->GetShipManager(0);
    ShipManager *targetShip = G_->GetShipManager(target);
    int idx = WeaponIndex(me, this);
    if (idx < 0 || !targetShip) return;
    pvp::Writer w(MsgType::WeaponCmd);
    w.U8((uint8_t)idx).U8((uint8_t)target);
    WritePoints(w, targetShip, points);
    Net().SendGame(w.Data());
    GuestSendIntent(true); // power/autofire changes travel with it
}

HOOK_METHOD(ProjectileFactory, ClearAiming, () -> void)
{
    LOG_HOOK("HOOK_METHOD -> ProjectileFactory::ClearAiming -> Begin (PvpCombat.cpp)\n")
    bool hadTargets = !targets.empty() || fireWhenReady;
    super();
    if (!IsGuestFight() || g_applyingShot || iShipId != 0 || !hadTargets || !targets.empty()) return;
    int idx = WeaponIndex(G_->GetShipManager(0), this);
    if (idx < 0) return;
    pvp::Writer w(MsgType::WeaponCmd);
    w.U8((uint8_t)idx).U8(1).U8(0);
    Net().SendGame(w.Data());
}

// Guest: a copy of a host projectile touches nothing on its own. Its
// collision code only runs when the host's impact is replayed.
HOOK_METHOD_PRIORITY(Projectile, CollisionCheck, -1000, (Collideable *other) -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> Projectile::CollisionCheck -> Begin (PvpCombat.cpp)\n")
    if (IsGuestFight())
    {
        Ghost *g = FindGhost(this);
        if (g && g->kind == PK_SHOT && g_replay.ghost != g) return;
    }
    super(other);
}

// Host: FTL says a projectile met a ship's shields -> event for the guest.
// Guest: during a replay, give FTL the host's shield state and outcome.
HOOK_METHOD_PRIORITY(ShipManager, CollisionMoving, -1000, (Pointf start, Pointf finish, Damage damage, bool raytrace) -> CollisionResponse)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> ShipManager::CollisionMoving -> Begin (PvpCombat.cpp)\n")
    if (!PvpArenaFighting()) return super(start, finish, damage, raytrace);
    Projectile *p = CustomDamageManager::currentProjectile;

    if (IsHost())
    {
        CollisionResponse r = super(start, finish, damage, raytrace);
        HostShot *s = r.collision_type != 0 ? FindHostShot(p) : nullptr;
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
    if (e.type == 2 && shieldSystem)
    {
        // The shields as the host's shot found them.
        if (e.superDmg > 0) shieldSystem->shields.power.super.first = std::max(shieldSystem->shields.power.super.first, e.superDmg);
        else shieldSystem->shields.power.first = std::max(1, e.dmg);
    }
    CollisionResponse r = none;
    if (e.type == 2) r = super(e.start, e.finish, damage, raytrace); // FTL draws the shield hit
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
HOOK_METHOD_PRIORITY(ShipManager, DamageArea, -1100, (Pointf location, Damage dmg, bool forceHit) -> bool)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> ShipManager::DamageArea -> Begin (PvpCombat.cpp)\n")
    bool ret = super(location, dmg, forceHit);
    if (!IsHostFight()) return ret;
    HostShot *s = FindHostShot(CustomDamageManager::currentProjectile);
    if (s && s->kind != PK_BEAM && !s->resulted)
    {
        s->resulted = true;
        Ev e;
        e.kind = EV_DA;
        e.id = s->id;
        e.ship = iShipId;
        e.hit = ret ? 1 : 0;
        g_hostEvents.push_back(e);
        AuditShot("host", iShipId, s->id, "hit", e.hit);
    }
    return ret;
}

// Evasion: the host rolls it; the guest shows the host's roll.
HOOK_METHOD(ShipManager, GetDodged, () -> bool)
{
    LOG_HOOK("HOOK_METHOD -> ShipManager::GetDodged -> Begin (PvpCombat.cpp)\n")
    if (!IsGuestFight()) return super();
    Ghost *g = FindGhost(CustomDamageManager::currentProjectile);
    if (!g) return false; // nothing on the guest's screen dodges on its own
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

// ============================================================ hooks: cloak / battery buttons

// Guest: cloak / battery buttons on our own ship. FTL switches them on
// locally right away (so the bar and the extra power feel instant); the
// press also goes to the host, which runs the real one.
static void GuestCountPress(bool battery, bool wasOn)
{
    if (!IsGuestFight()) return;
    ShipManager *me = G_->GetShipManager(0);
    if (!me) return;
    bool nowOn = battery ? (me->batterySystem && me->batterySystem->bTurnedOn) : (me->cloakSystem && me->cloakSystem->bTurnedOn);
    if (wasOn || !nowOn) return;
    if (battery) ++g_batteryPresses; else ++g_cloakPresses;
    Net().Note(std::string("guest: pressed ") + (battery ? "battery" : "cloak"));
    GuestSendIntent(true);
}

HOOK_METHOD(CloakingBox, MouseClick, (bool force) -> bool)
{
    LOG_HOOK("HOOK_METHOD -> CloakingBox::MouseClick -> Begin (PvpCombat.cpp)\n")
    ShipManager *me = G_->GetShipManager(0);
    bool wasOn = me && me->cloakSystem && me->cloakSystem->bTurnedOn;
    bool ret = super(force);
    GuestCountPress(false, wasOn);
    return ret;
}

HOOK_METHOD(BatteryBox, MouseClick, (bool force) -> bool)
{
    LOG_HOOK("HOOK_METHOD -> BatteryBox::MouseClick -> Begin (PvpCombat.cpp)\n")
    ShipManager *me = G_->GetShipManager(0);
    bool wasOn = me && me->batterySystem && me->batterySystem->bTurnedOn;
    bool ret = super(force);
    GuestCountPress(true, wasOn);
    return ret;
}

// ============================================================ hooks: crew

// Host: record what FTL's animation code is told about every crew member.
// Guest: tell it what the host's was told instead (where they are, walking /
// fighting / repairing / on fire, which way they face).
HOOK_METHOD_PRIORITY(CrewAnimation, OnUpdate, -1000, (Pointf position, bool moving, bool fighting, bool repairing, bool dying, bool onFire) -> void)
{
    LOG_HOOK("HOOK_METHOD_PRIORITY -> CrewAnimation::OnUpdate -> Begin (PvpCombat.cpp)\n")
    if (!PvpArenaFighting()) return super(position, moving, fighting, repairing, dying, onFire);
    if (IsHost())
    {
        super(position, moving, fighting, repairing, dying, onFire);
        AnimState st;
        st.pos = position;
        st.flags = (uint8_t)(CF_ANIM | (moving ? CF_MOVING : 0) | (fighting ? CF_FIGHTING : 0) | (repairing ? CF_REPAIRING : 0) |
                             (dying ? CF_DYING : 0) | (onFire ? CF_ONFIRE : 0) | (bTyping ? CF_TYPING : 0));
        st.direction = direction;
        st.subDirection = sub_direction;
        st.moveDirection = moveDirection;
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
    if (!IsGuestFight()) return super(roomId, slotId, bForceMove);
    if (g_pvpInGameLoop) return false;
    if (iShipId != 0 || bDead) return false;
    auto it = g_ownIds.idOf.find(this);
    if (it == g_ownIds.idOf.end()) return false;
    pvp::Writer w(MsgType::CrewOrder);
    w.U16(it->second).U8((uint8_t)currentShipId).I32(roomId).I32(slotId).U8(bForceMove ? 1 : 0);
    Net().SendGame(w.Data());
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
