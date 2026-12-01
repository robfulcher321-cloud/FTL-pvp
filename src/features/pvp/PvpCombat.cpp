// FTL PvP - live combat, host-authoritative (0.6+).
//
// The host (the copy that accepted the connection) runs the one real fight:
// its own ship is ship 0, the guest's ship is ship 1, and FTL resolves
// everything for both - shots, shields, evasion, damage, fires, crew. The
// guest's game never decides anything:
//
//   guest -> host   Intent     every 100 ms: wanted power per system, weapon
//                              power/autofire, crew destinations (+ seq no.)
//                   WeaponCmd  weapon N aimed at these points / aim cleared
//   host -> guest   World      every 50 ms: both ships' full state
//                   Shot       a weapon fired projectile #id at these points
//                   ShotResult projectile #id hit / was dodged, at host time T
//   both ways       Loadout    at fight start: weapons per slot, reactor, missiles
//
// The guest shows the host's timeline GUEST_DELAY_MS late, so that by the
// time a shot lands on the guest's screen the host has already decided it:
// World and Shot messages are applied at hostTime + clockOffset + delay.
// Shots are shown by firing the guest's own copy of the weapon (correct
// mount, animation and sound) with damage zeroed; the copy's flight is then
// re-timed to land when the host's did, and evasion is forced to the host's
// result. Hull, systems, crew etc. come from World.
//
// Ship numbering: host ship 0 = guest ship 1 and vice versa (Mirror()).
// Rooms, not coordinates, are sent: both games have the same layout for the
// same ship, so "room 4 + offset" is the same spot in both.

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
    const uint64_t WORLD_EVERY_MS = 50;
    const uint64_t INTENT_EVERY_MS = 100;
    const uint64_t GUEST_DELAY_MS = 150;
    const int DEFAULT_FLIGHT_MS = 1000;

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

    void ZeroDamage(Damage &d)
    {
        d.iDamage = 0;
        d.iShieldPiercing = 0;
        d.fireChance = 0;
        d.breachChance = 0;
        d.stunChance = 0;
        d.iIonDamage = 0;
        d.iSystemDamage = 0;
        d.iPersDamage = 0;
        d.bHullBuster = false;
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
        return c && !c->bDead && !c->bOutOfGame && c->iShipId == shipId && c->currentShipId == shipId;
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

    // ------------------------------------------------------------ crew mirroring

    struct RemoteCrew
    {
        uint16_t id = 0; // the owner's number for this crew member
        std::string species;
        int room;
        int slot;
        float health, maxHealth;
        // Looks: name, gender, colour picks (from the hangar's Customize).
        std::string name;
        bool male = true;
        std::vector<int> colors;
        uint8_t action = 0; // bit 0: repairing (host -> guest only)
    };

    enum : uint8_t { ACT_REPAIR = 1 };

    // Looks travel with every crew entry (both directions).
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

    // Guest: what each crew member is doing on the host (by animation).
    std::map<CrewAnimation*, uint8_t> g_crewAction;
    bool g_loggedRepairShow = false;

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
    // (numbers it has to make up itself start at 0x8000). Pairing by race in
    // list order mixed up two crew of the same race: they kept swapping
    // spots, so their repairs kept restarting (Robert, 2026-12-02).
    struct CrewIds
    {
        std::map<uint16_t, CrewMember*> byId;
        std::map<CrewMember*, uint16_t> idOf;
        uint16_t first, next;
        explicit CrewIds(uint16_t start) : first(start), next(start) {}
        void Clear() { byId.clear(); idOf.clear(); next = first; }
        CrewMember *Find(uint16_t id) const { auto it = byId.find(id); return it == byId.end() ? nullptr : it->second; }
        bool Has(CrewMember *c) const { return idOf.count(c) != 0; }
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

    CrewIds g_ownIds(1); // our own crew (both sides)

    // Makes `ship`'s crew match `remote` by crew number: first sight pairs a
    // number with an unclaimed local crew member of the same race in the same
    // room (else makes a new one there); removes crew the other side no
    // longer has; walks crew whose wanted room/slot changed. One per ship we
    // mirror.
    struct CrewMirror
    {
        CrewIds own;
        CrewIds *ids;
        std::map<uint16_t, std::pair<int, int>> orders;

        explicit CrewMirror(CrewIds *shared = nullptr) : own(0x8000), ids(shared ? shared : &own) {}
        void Clear() { own.Clear(); orders.clear(); }

        void Apply(ShipManager *ship, int shipId, const std::vector<RemoteCrew> &remote, bool applyHealth, bool applyMoves,
                   bool applyRoster, const char *who)
        {
            std::vector<CrewMember*> local = OwnCrew(ship, shipId);
            std::set<CrewMember*> localSet(local.begin(), local.end());
            std::vector<CrewMember*> paired(remote.size(), nullptr);
            std::set<CrewMember*> used;
            std::set<uint16_t> wanted;
            for (const RemoteCrew &rc : remote) wanted.insert(rc.id);

            for (size_t i = 0; i < remote.size(); ++i)
            {
                CrewMember *c = ids->Find(remote[i].id);
                if (c && localSet.count(c) && !used.count(c)) { paired[i] = c; used.insert(c); }
            }

            if (applyRoster)
            {
                // New numbers: claim a local crew member nobody else owns, of the
                // same race, standing in the same room (no walking across the ship).
                for (size_t i = 0; i < remote.size(); ++i)
                {
                    if (paired[i]) continue;
                    for (CrewMember *c : local)
                    {
                        if (used.count(c) || c->species != remote[i].species || c->iRoomId != remote[i].room) continue;
                        auto it = ids->idOf.find(c);
                        if (it != ids->idOf.end() && wanted.count(it->second)) continue; // someone else's
                        paired[i] = c;
                        used.insert(c);
                        ids->Set(remote[i].id, c);
                        break;
                    }
                }

                std::string removed, added;
                for (CrewMember *c : local)
                    if (!used.count(c))
                    {
                        removed += c->species + " ";
                        ids->Forget(c);
                        ship->RemoveCrewmember(c);
                        // RemoveCrewmember is FTL's "kill and drop": the clone bay
                        // then cloned the removed crew back (seen 2026-12-02: two
                        // extra crew appeared in the clone bay on the host).
                        c->clone_ready = false;
                        c->bOutOfGame = true;
                    }
                for (size_t i = 0; i < remote.size(); ++i)
                {
                    if (paired[i]) continue;
                    CrewMember *c = ship->AddCrewMemberFromString("", remote[i].species, false, remote[i].room, true, remote[i].male);
                    if (!c) continue;
                    paired[i] = c;
                    ids->Set(remote[i].id, c);
                    added += remote[i].species + " ";
                }
                if (!removed.empty() || !added.empty())
                    Net().Note(std::string("crew: ") + who + " ship " + std::to_string(shipId) + " roster fixed" +
                               (removed.empty() ? "" : ", removed " + removed) + (added.empty() ? "" : ", added " + added));
            }

            for (size_t i = 0; i < remote.size(); ++i)
            {
                CrewMember *c = paired[i];
                if (!c) continue;
                const RemoteCrew &rc = remote[i];
                DressCrew(c, rc);
                if (c->crewAnim) g_crewAction[c->crewAnim] = rc.action;
                if (applyHealth)
                {
                    c->health.second = rc.maxHealth;
                    c->health.first = rc.health;
                }
                if (!applyMoves) continue;
                // A new order (room or slot) is followed once; being in the
                // wrong room is always corrected.
                std::pair<int, int> want(rc.room, rc.slot);
                auto it = orders.find(rc.id);
                bool newOrder = it == orders.end() || it->second != want;
                if ((newOrder && (CrewDestRoom(c) != rc.room || CrewDestSlot(c) != rc.slot)) || CrewDestRoom(c) != rc.room)
                {
                    c->MoveToRoom(rc.room, rc.slot, true);
                    int got = CrewDestSlot(c);
                    if (got != rc.slot || CrewDestRoom(c) != rc.room)
                        Net().Note(std::string("crew: ") + who + " ship " + std::to_string(shipId) + " crew #" + std::to_string(rc.id) +
                                   " asked for room " + std::to_string(rc.room) + " square " + std::to_string(rc.slot) +
                                   ", FTL gave room " + std::to_string(CrewDestRoom(c)) + " square " + std::to_string(got));
                }
                orders[rc.id] = want;
            }
        }
    };

    // ------------------------------------------------------------ ship state
    //
    // Per ship: I32 hull, I32 maxHull
    //   U8 nSystems; per system U8 type, power, maxPower, health, maxHealth, ionLock, U16 repair x10, U16 damage x10
    //   U8 shieldLayers, shieldMax, super, superMax; U16 charge x1000
    //   U8 nRooms; U8 oxygen % per room
    //   U8 nCrew; per crew U16 id, Str species, I32 room, U8 slot, U16 hp x10, U16 maxHp x10,
    //     looks (Str name, U8 male, U8 n, U8 colour pick each), U8 action
    //   U8 cloakOn, U8 cloaked, U8 batteryOn
    //   U8 nDoors; U8 open per door
    //   U8 nRooms; U8 fires per room
    //   U8 nBreaches; I32 x, I32 y each
    //   U8 nWeapons; per weapon U8 powered, U8 autofire, U16 cooldown x100, U16 cooldownMax x100

    struct SysState { int type, power, maxPower, health, maxHealth, lock; float repair, damage; };
    struct WeaponState { bool powered, autofire; float cd, cdMax; };

    struct ShipStateData
    {
        int hull = 0, maxHull = 0;
        std::vector<SysState> systems;
        int layers = 0, maxLayers = 0, superUp = 0, superMax = 0;
        float charge = 0.f;
        std::vector<int> o2;
        std::vector<RemoteCrew> crew;
        bool cloakOn = false, cloaked = false, batteryOn = false;
        std::vector<int> doors, fires;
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
             .U16((uint16_t)std::min(6000.f, std::max(0.f, sys->fDamageOverTime) * 10.f));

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
            w.U16(ids.Get(c)).Str(c->species).I32(CrewDestRoom(c)).U8(Clamp8(CrewDestSlot(c)))
             .U16((uint16_t)(std::max(0.f, c->health.first) * 10.f)).U16((uint16_t)(c->health.second * 10.f));
            WriteCrewLooks(w, c);
            w.U8(c->Repairing() ? ACT_REPAIR : 0);
        }

        w.U8(me->cloakSystem && me->cloakSystem->bTurnedOn ? 1 : 0).U8(me->ship.bCloaked ? 1 : 0)
         .U8(me->batterySystem && me->batterySystem->bTurnedOn ? 1 : 0);

        const std::vector<Door*> &doors = me->ship.vDoorList;
        w.U8(Clamp8((int)doors.size()));
        for (size_t i = 0; i < doors.size() && i < 255; ++i) w.U8(doors[i] && doors[i]->bOpen ? 1 : 0);

        int rooms = (int)me->ship.vRoomList.size();
        w.U8(Clamp8(rooms));
        for (int i = 0; i < rooms && i < 255; ++i) w.U8(Clamp8(me->GetFireCount(i)));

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
            rc.room = r.I32();
            rc.slot = r.U8();
            rc.health = r.U16() / 10.f;
            rc.maxHealth = r.U16() / 10.f;
            ReadCrewLooks(r, rc);
            rc.action = r.U8();
        }
        s.cloakOn = r.U8() != 0;
        s.cloaked = r.U8() != 0;
        s.batteryOn = r.U8() != 0;
        s.doors.resize(r.U8());
        for (int &d : s.doors) d = r.U8();
        s.fires.resize(r.U8());
        for (int &f : s.fires) f = r.U8();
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

    void ApplyFires(ShipManager *ship, const std::vector<int> &fires)
    {
        int rooms = (int)ship->ship.vRoomList.size();
        for (int room = 0; room < rooms && room < (int)fires.size(); ++room)
        {
            int have = ship->GetFireCount(room);
            int want = fires[room];
            if (want > have) ship->fireSpreader.StartInRoom(room, want - have);
            else if (want < have)
            {
                int excess = have - want;
                for (Repairable *f : ship->fireSpreader.GetSquares(room))
                {
                    if (excess <= 0) break;
                    if (f && f->fDamage > 0.f) { f->fDamage = 0.f; --excess; }
                }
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

    bool IsArmed(ProjectileFactory *pf); // guest: about to fire a host shot
    uint32_t LastAck();                  // guest: newest Intent the host has applied

    // Guest: copy a host ship's state onto our ship. `controls` = also take
    // the player-controlled parts (power, weapon power/autofire): always for
    // the opponent's ship; for our own only once the host has seen our
    // latest Intent, so our own clicks don't flicker back.
    void ApplyShipState(ShipManager *ship, int shipId, const ShipStateData &s, bool controls, CrewMirror &crew)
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
            // Repair / fire-damage progress bars come from the host too (our
            // own copy filled them up and then snapped back - Robert, 2026-12-02).
            sys->fRepairOverTime = st.repair;
            sys->fDamageOverTime = st.damage;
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
        // generated crew; taking that would move/replace our real crew).
        bool roster = shipId != 0 || LastAck() >= 1;
        crew.Apply(ship, shipId, s.crew, true, controls, roster, "guest");

        // Cloak and doors on our own ship are our own buttons: like power,
        // take the host's word only once it has seen our latest Intent.
        // Our own cloak only ever starts from our own press (locally, at
        // once), so the host can only switch it off (refused, or its timer
        // ran out). Taking "on" from a 150 ms old snapshot re-cloaked us for
        // a moment after our own timer ended (tested 2026-12-01).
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
                if (IsArmed(pf)) continue; // charged on purpose so it fires the host's shot now
                pf->cooldown.second = st.cdMax;
                pf->cooldown.first = std::min(st.cd, st.cdMax);
            }
        }
    }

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

    // ------------------------------------------------------------ shared state

    bool g_started = false;          // loadout sent for this fight
    uint64_t g_lastWorldSent = 0, g_lastIntentSent = 0;
    int g_shotsFired = 0, g_resultsLate = 0;

    // ---- host
    struct HostShot
    {
        Projectile *proj; // compared by address; dereferenced only while in the projectile list
        uint32_t id;
        int owner;
        std::string weapon;
        uint64_t createdMs;
        bool resulted;
    };
    std::vector<HostShot> g_hostShots;
    uint32_t g_nextShotId = 1;
    std::map<std::string, int> g_flightMs;              // weapon@owner -> measured host flight time
    std::map<ProjectileFactory*, uint64_t> g_lastShotMs; // volley detection
    uint32_t g_ackSeq = 0;
    CrewMirror g_hostCrew;  // guest's crew on our ship 1
    bool g_hostRosterDone = false;

    // ---- guest
    struct Ghost
    {
        Projectile *proj;
        uint32_t id;           // 0 = not matched to a host shot yet
        ProjectileFactory *weapon;
        uint64_t hostFireMs;   // host time the shot was fired (from Shot)
        int flightMs;          // host's predicted flight time
        bool placed, replaced;
        Pointf lastPos;
        uint64_t lastPosMs;
        float speed;           // px/ms, measured
        bool beamOrBomb;
        uint64_t createdMs;
        float baseMag;         // the projectile's own speed_magnitude
        bool sped;             // flying faster while still in its own ship's space
    };
    std::vector<Ghost> g_ghosts;
    struct PendingId { uint32_t id; uint64_t hostFireMs; int flightMs; };
    std::map<ProjectileFactory*, std::deque<PendingId>> g_pendingIds;
    std::map<ProjectileFactory*, uint64_t> g_armedUntil; // weapon may fire until this local time
    std::set<ProjectileFactory*> g_armDebug, g_updateDebug;
    std::map<ProjectileFactory*, int> g_trace;      // frames left to trace after arming
    std::map<ProjectileFactory*, int> g_getProjCalls;
    struct Result { bool dodged; uint64_t hostMs; };
    std::map<uint32_t, Result> g_results;
    // Guest: host flight time (fire -> impact) seen per weapon, from results.
    // Predicts a shot's landing better than the host's own guess, which
    // doesn't know whether the shields will stop it early.
    std::map<ProjectileFactory*, int> g_seenFlightMs;
    // Guest: speed factor for a weapon's shots while still in their own
    // ship's space, learned so the whole flight is evenly faster/slower
    // instead of a sudden change at the end (host and guest fly the same shot
    // over different distances: the guest's ship 0 is the host's ship 1).
    std::map<ProjectileFactory*, float> g_srcFactor;
    bool g_applyingShot = false;
    int64_t g_clockOffset = 0;      // local - host, smallest seen
    bool g_haveOffset = false;
    struct Timed { uint64_t hostMs; std::vector<uint8_t> frame; };
    std::deque<Timed> g_worldBuf, g_shotBuf;
    uint32_t g_intentSeq = 0;
    uint8_t g_cloakPresses = 0, g_batteryPresses = 0; // guest: button presses so far (wrap at 256)
    std::vector<uint8_t> g_lastIntentBody;
    uint32_t g_lastAck = 0;
    uint32_t LastAck() { return g_lastAck; }
    CrewMirror g_guestOwnCrew(&g_ownIds), g_guestTheirCrew;

    // ---- sync audit (host numbering on both sides)
    struct AuditShip
    {
        std::map<std::string, int> crewRoom, crewSlot;
        std::map<int, int> power;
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
        std::map<std::string, int> seen;
        for (CrewMember *c : OwnCrew(ship, localId))
        {
            int k = seen[c->species]++;
            std::string key = c->species + "#" + std::to_string(k);
            auto it = a.crewRoom.find(key);
            if (it == a.crewRoom.end() || it->second != c->iRoomId)
            {
                a.crewRoom[key] = c->iRoomId;
                snprintf(b, sizeof(b), "sync: %s ship %d crew %d %s room = %d", who, hostId, k, c->species.c_str(), c->iRoomId);
                Net().Note(b);
            }
            // Which square they end up on (only once they've stopped walking).
            bool still = std::fabs(c->x - c->x_destination) < 1.f && std::fabs(c->y - c->y_destination) < 1.f;
            int slot = CrewDestSlot(c);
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

    // ============================================================ HOST

    std::string FlightKey(const std::string &weapon, int owner) { return weapon + "@" + std::to_string(owner); }

    void HostSendWorld()
    {
        ShipManager *s0 = G_->GetShipManager(0);
        ShipManager *s1 = G_->GetShipManager(1);
        if (!s0 || !s1) return;
        pvp::Writer w(MsgType::World);
        w.U64(pvp::NowMs()).U32(g_ackSeq);
        WriteShipState(w, s0, 0, g_ownIds);
        WriteShipState(w, s1, 1, *g_hostCrew.ids);
        Net().SendGame(w.Data());
    }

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

    void HostApplyIntent(pvp::Reader &r)
    {
        uint32_t seq = r.U32();
        std::vector<WantPower> systems(r.U8());
        for (WantPower &w : systems) { w.type = r.U8(); w.power = r.U8(); }
        struct WantWeapon { bool powered, autofire; };
        std::vector<WantWeapon> weapons(r.U8());
        for (WantWeapon &w : weapons) { w.powered = r.U8() != 0; w.autofire = r.U8() != 0; }
        std::vector<RemoteCrew> crew(r.U8());
        for (RemoteCrew &c : crew) { c.id = r.U16(); c.species = r.Str(); c.room = r.I32(); c.slot = r.U8(); c.health = c.maxHealth = 0.f; ReadCrewLooks(r, c); }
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

        // The guest's roster only counts once, at the start (it swaps the
        // generated crew for the real ones). After that the host's fight
        // decides who's alive - a late Intent must never revive anyone.
        g_hostCrew.Apply(ship, 1, crew, false, true, !g_hostRosterDone, "host");
        g_hostRosterDone = true;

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

    void HostTrackShots()
    {
        WorldManager *world = G_->GetWorld();
        if (!world) return;
        const std::vector<Projectile*> &live = world->space.projectiles;
        uint64_t now = pvp::NowMs();
        for (size_t i = 0; i < g_hostShots.size();)
        {
            HostShot &s = g_hostShots[i];
            bool present = std::find(live.begin(), live.end(), s.proj) != live.end();
            bool ended = !present || s.proj->dead;
            if (ended || now - s.createdMs > 15000)
            {
                if (!s.resulted)
                {
                    // Ended without an evasion roll (beam, bomb, shot down,
                    // missed off-screen): tell the guest it wasn't a dodge.
                    pvp::Writer w(MsgType::ShotResult);
                    w.U64(now).U32(s.id).U8(2);
                    Net().SendGame(w.Data());
                }
                g_hostShots.erase(g_hostShots.begin() + i);
            }
            else ++i;
        }
    }

    // ============================================================ GUEST

    uint64_t GuestShowAt(uint64_t hostMs) { return (uint64_t)((int64_t)hostMs + g_clockOffset) + GUEST_DELAY_MS; }

    void GuestSeeHostTime(uint64_t hostMs)
    {
        int64_t off = (int64_t)pvp::NowMs() - (int64_t)hostMs;
        if (!g_haveOffset || off < g_clockOffset)
        {
            g_clockOffset = off;
            g_haveOffset = true;
        }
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
        std::vector<CrewMember*> crew = OwnCrew(me, 0);
        w.U8(Clamp8((int)crew.size()));
        for (CrewMember *c : crew) { w.U16(g_ownIds.Get(c)).Str(c->species).I32(CrewDestRoom(c)).U8(Clamp8(CrewDestSlot(c))); WriteCrewLooks(w, c); }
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

    void GuestApplyWorld(const std::vector<uint8_t> &frame)
    {
        pvp::Reader r(frame);
        r.Type();
        r.U64();
        uint32_t ack = r.U32();
        ShipStateData hostShip, guestShip;
        ReadShipState(r, hostShip);
        ReadShipState(r, guestShip);
        if (!r.Ok()) { Net().Note("guest: malformed World"); return; }
        g_lastAck = ack;
        g_crewAction.clear();

        ShipManager *mine = G_->GetShipManager(0);
        ShipManager *theirs = G_->GetShipManager(1);
        // Our own ship: take controls only when the host has applied our
        // latest wishes, otherwise our click would flicker back for a moment.
        bool ownControls = g_intentSeq > 0 && ack >= g_intentSeq;
        if (mine) ApplyShipState(mine, 0, guestShip, ownControls, g_guestOwnCrew);
        if (theirs) ApplyShipState(theirs, 1, hostShip, true, g_guestTheirCrew);
    }

    void GuestApplyShot(const std::vector<uint8_t> &frame)
    {
        pvp::Reader r(frame);
        r.Type();
        uint64_t hostMs = r.U64();
        uint32_t id = r.U32();
        int ownerHost = r.U8();
        int idx = r.U8();
        bool startsVolley = r.U8() != 0;
        int flightMs = r.U16();
        std::string weapon = r.Str();
        int targetHost = r.U8();
        std::vector<ShotPoint> pts = ReadPoints(r);
        if (!r.Ok()) { Net().Note("guest: malformed Shot"); return; }

        int owner = Mirror(ownerHost), target = Mirror(targetHost);
        ShipManager *ship = G_->GetShipManager(owner);
        ShipManager *targetShip = G_->GetShipManager(target);
        ProjectileFactory *pf = WeaponAt(ship, idx);
        if (!pf || !targetShip)
        {
            Net().Note("guest: shot #" + std::to_string(id) + " for missing weapon " + std::to_string(idx) + " of ship " + std::to_string(owner));
            return;
        }
        if (!pf->blueprint || pf->blueprint->name != weapon)
            Net().Note("guest: shot #" + std::to_string(id) + " weapon mismatch: host " + weapon + ", ours " +
                       (pf->blueprint ? pf->blueprint->name : std::string("?")));

        // Hand the id to the next projectile this weapon makes (or to one it
        // already made that's still waiting for its id).
        bool matched = false;
        for (Ghost &g : g_ghosts)
            if (g.weapon == pf && g.id == 0)
            {
                g.id = id;
                g.hostFireMs = hostMs;
                g.flightMs = flightMs;
                matched = true;
                break;
            }
        if (!matched) g_pendingIds[pf].push_back(PendingId{id, hostMs, flightMs});

        if (startsVolley)
        {
            std::vector<Pointf> points;
            for (const ShotPoint &sp : pts) points.push_back(DecodePoint(targetShip, sp));
            // FTL only fires once it has one aim point per shot
            // (NumTargetsRequired = numShots, FTLGame.exe 0x40c7d0); the
            // host sends this projectile's point, so repeat it.
            int need = pf->NumTargetsRequired();
            for (int k = 0; !points.empty() && (int)points.size() < need && k < 16; ++k) points.push_back(points[k % points.size()]);
            g_applyingShot = true;
            pf->powered = true;
            pf->Fire(points, target);
            g_applyingShot = false;
            // FTL fires only with a stored charge (FireNextShot checks
            // chargeLevel > 0, read from FTLGame.exe 0x40c140), not just a
            // full bar.
            pf->cooldown.first = pf->cooldown.second;
            if (pf->chargeLevel < 1) pf->chargeLevel = 1;
            g_armedUntil[pf] = pvp::NowMs() + 1500;
            g_armDebug.insert(pf);
            char b[200];
            snprintf(b, sizeof(b), "guest: replaying shot #%u on our ship %d weapon %d (%s) at ship %d room %d",
                     id, owner, idx, weapon.c_str(), target, pts.empty() ? -1 : pts[0].room);
            Net().Note(b);
        }
    }

    void GuestApplyShotResult(pvp::Reader &r)
    {
        uint64_t hostMs = r.U64();
        uint32_t id = r.U32();
        int kind = r.U8();
        if (!r.Ok()) return;
        g_results[id] = Result{kind == 1, hostMs};
    }

    // How far the projectile still has to fly before it hits something: the
    // target ship's shield bubble if its shields are up (that's where FTL
    // resolves a laser - and where the host's GetDodged fired), else its aim
    // point. Ray-ellipse found by bisection with the game's own shield test.
    float DistanceToImpact(Projectile *p)
    {
        float dx = p->position.x - p->target.x, dy = p->position.y - p->target.y;
        float len = std::sqrt(dx * dx + dy * dy);
        ShipManager *ship = G_->GetShipManager(p->destinationSpace);
        if (len < 1.f || !ship || !ship->shieldSystem) return len;
        float ux = dx / len, uy = dy / len;
        Damage dmg = p->damage;
        Shields *sh = ship->shieldSystem;
        auto inside = [&](float s) {
            return sh->CollisionTest(p->target.x + ux * s, p->target.y + uy * s, dmg).collision_type != 0;
        };
        if (!inside(0.f)) return len;  // shields down
        if (inside(len)) return 0.f;   // already inside the bubble
        float lo = 0.f, hi = len;
        for (int i = 0; i < 14; ++i)
        {
            float mid = 0.5f * (lo + hi);
            if (inside(mid)) lo = mid; else hi = mid;
        }
        return len - hi;
    }

    // Re-time a ghost so it lands when the host's shot did (+ our delay).
    // FTL moves a projectile toward its target at speed_magnitude every frame
    // (Projectile::OnUpdate1, FTLGame.exe 0x44eed0), so changing that speed
    // re-times it without any visible jump.
    void PlaceGhost(Ghost &g, uint64_t now)
    {
        Projectile *p = g.proj;
        uint64_t landAt;
        auto res = g_results.find(g.id);
        if (g.id && res != g_results.end())
        {
            landAt = GuestShowAt(res->second.hostMs);
            if (res->second.hostMs > g.hostFireMs) g_seenFlightMs[g.weapon] = (int)(res->second.hostMs - g.hostFireMs);
        }
        else if (g.id)
        {
            auto seen = g_seenFlightMs.find(g.weapon);
            int flight = seen != g_seenFlightMs.end() ? seen->second : g.flightMs;
            landAt = GuestShowAt(g.hostFireMs + (uint64_t)flight);
        }
        else return;
        if (g.speed <= 0.f || g.baseMag <= 0.f) return;

        float dist = DistanceToImpact(p);
        float remaining = landAt > now ? (float)(landAt - now) : 1.f;
        float ratio = (dist / remaining) / g.speed;
        float clamped = std::max(0.35f, std::min(ratio, 3.5f));
        p->speed_magnitude = g.baseMag * clamped;
        if (!g.placed && (res != g_results.end() || g_seenFlightMs.count(g.weapon)))
        {
            // Learn: next time spend this correction in the shot's own space.
            float &f = g_srcFactor.insert(std::make_pair(g.weapon, g.weapon->iShipId == 1 ? 1.8f : 1.f)).first->second;
            f = std::max(0.4f, std::min(f * clamped, 3.f));
        }

        char b[240];
        snprintf(b, sizeof(b), "guest: time ghost #%u (%s): %.0f px to impact in %.0f ms -> speed x%.2f%s",
                 g.id, res != g_results.end() ? "host result" : "predicted", dist, remaining, clamped,
                 clamped != ratio ? " (limited)" : "");
        Net().Note(b);
    }

    void GuestTrackGhosts()
    {
        WorldManager *world = G_->GetWorld();
        if (!world) return;
        const std::vector<Projectile*> &live = world->space.projectiles;
        uint64_t now = pvp::NowMs();
        for (size_t i = 0; i < g_ghosts.size();)
        {
            Ghost &g = g_ghosts[i];
            bool present = std::find(live.begin(), live.end(), g.proj) != live.end();
            bool ended = !present || g.proj->dead || g.proj->hitTarget || g.proj->missed || g.proj->startedDeath;
            if (ended || now - g.createdMs > 15000)
            {
                auto res = g_results.find(g.id);
                char b[200];
                if (g.id && res != g_results.end())
                    snprintf(b, sizeof(b), "guest: ghost #%u landed %+d ms vs host (+%d delay), host %s", g.id,
                             (int)((int64_t)now - (int64_t)GuestShowAt(res->second.hostMs)), (int)GUEST_DELAY_MS,
                             res->second.dodged ? "dodged" : "hit");
                else
                    snprintf(b, sizeof(b), "guest: ghost #%u ended with no host result yet", g.id);
                Net().Note(b);
                g_ghosts.erase(g_ghosts.begin() + i);
                continue;
            }

            // Still leaving its own ship: go fast. The guest replays every shot
            // late (our delay + the weapon's fire animation), so this is where
            // the time is made back; the shot is re-timed exactly once it's in
            // the target's space.
            if (!g.beamOrBomb && g.proj->currentSpace != g.proj->destinationSpace && !g.sped && g.baseMag > 0.f)
            {
                auto f = g_srcFactor.find(g.weapon);
                float factor = f != g_srcFactor.end() ? f->second : (g.weapon->iShipId == 1 ? 1.8f : 1.f);
                g.proj->speed_magnitude = g.baseMag * factor;
                g.sped = true;
            }

            if (!g.beamOrBomb && g.proj->currentSpace == g.proj->destinationSpace)
            {
                Projectile *p = g.proj;
                if (g.sped && g.speed <= 0.f && g.lastPosMs == 0) p->speed_magnitude = g.baseMag; // back to normal to measure
                if (g.speed <= 0.f)
                {
                    // Measure speed over a couple of frames in the target's space.
                    if (g.lastPosMs == 0 || now == g.lastPosMs) { g.lastPos = p->position; g.lastPosMs = now; }
                    else
                    {
                        float mx = p->position.x - g.lastPos.x, my = p->position.y - g.lastPos.y;
                        float moved = std::sqrt(mx * mx + my * my);
                        if (moved > 1.f && now - g.lastPosMs >= 8) g.speed = moved / (float)(now - g.lastPosMs);
                        else { g.lastPos = p->position; g.lastPosMs = now; }
                    }
                }
                if (g.speed > 0.f && !g.placed && g.id) { PlaceGhost(g, now); g.placed = true; }
                if (g.speed > 0.f && g.placed && !g.replaced && g.id && g_results.count(g.id))
                {
                    PlaceGhost(g, now);
                    g.replaced = true;
                }
            }
            ++i;
        }

        // Drop ids that never found a projectile.
        for (auto &kv : g_pendingIds)
            while (!kv.second.empty() && GuestShowAt(kv.second.front().hostFireMs) + 3000 < now)
            {
                Net().Note("guest: shot #" + std::to_string(kv.second.front().id) + " never appeared on our side");
                kv.second.pop_front();
            }
    }

    void GuestTrace()
    {
        for (auto it = g_trace.begin(); it != g_trace.end();)
        {
            ProjectileFactory *pf = it->first;
            ShipManager *ship = G_->GetShipManager(pf->iShipId);
            bool functioning = ship && ship->weaponSystem && ship->weaponSystem->Functioning();
            char b[220];
            snprintf(b, sizeof(b), "guest: trace weapon (ship %d): queued=%d firing=%d fireShot=%d sysFunctioning=%d getProjCalls=%d cd=%.2f charge=%d powered=%d",
                     pf->iShipId, (int)pf->queuedProjectiles.size(), pf->weaponVisual.bFiring ? 1 : 0, pf->weaponVisual.bFireShot ? 1 : 0,
                     functioning ? 1 : 0, g_getProjCalls[pf], pf->cooldown.first, pf->chargeLevel, pf->powered ? 1 : 0);
            Net().Note(b);
            if (--it->second <= 0) it = g_trace.erase(it);
            else ++it;
        }
    }

    void GuestTick()
    {
        GuestTrace();
        uint64_t now = pvp::NowMs();
        // Apply everything that's due, oldest first.
        while (!g_shotBuf.empty() && GuestShowAt(g_shotBuf.front().hostMs) <= now)
        {
            GuestApplyShot(g_shotBuf.front().frame);
            g_shotBuf.pop_front();
        }
        const Timed *latest = nullptr;
        while (!g_worldBuf.empty() && GuestShowAt(g_worldBuf.front().hostMs) <= now)
        {
            if (g_worldBuf.size() == 1 || GuestShowAt(g_worldBuf[1].hostMs) > now) { latest = &g_worldBuf.front(); break; }
            g_worldBuf.pop_front();
        }
        if (latest)
        {
            GuestApplyWorld(latest->frame);
            g_worldBuf.pop_front();
        }
        GuestTrackGhosts();
        GuestSendIntent(false);
    }

    bool IsArmed(ProjectileFactory *pf)
    {
        auto it = g_armedUntil.find(pf);
        return it != g_armedUntil.end() && pvp::NowMs() <= it->second;
    }

    bool IsGuestFight() { return PvpArenaFighting() && !IsHost(); }

}

// ============================================================ public

std::string PvpCombatStatus()
{
    if (!PvpArenaFighting()) return std::string();
    if (IsHost()) return "HOST | shots " + std::to_string(g_shotsFired);
    return "GUEST | shots seen " + std::to_string(g_shotsFired) + (g_resultsLate ? " | late results " + std::to_string(g_resultsLate) : "");
}

void PvpCombatReset()
{
    g_started = false;
    g_lastWorldSent = g_lastIntentSent = 0;
    g_shotsFired = g_resultsLate = 0;
    g_hostShots.clear();
    g_lastShotMs.clear();
    g_ackSeq = 0;
    g_hostCrew.Clear();
    g_ownIds.Clear();
    g_hostRosterDone = false;
    g_wantPower.clear();
    g_hostDoorWish.clear();
    g_hostCloakSeen = g_hostBatterySeen = 0;
    g_cloakPresses = g_batteryPresses = 0;
    g_ghosts.clear();
    g_pendingIds.clear();
    g_armedUntil.clear();
    g_armDebug.clear();
    g_trace.clear();
    g_getProjCalls.clear();
    g_updateDebug.clear();
    g_results.clear();
    g_seenFlightMs.clear();
    g_srcFactor.clear();
    g_haveOffset = false;
    g_clockOffset = 0;
    g_worldBuf.clear();
    g_shotBuf.clear();
    g_intentSeq = 0;
    g_lastIntentBody.clear();
    g_lastAck = 0;
    g_guestOwnCrew.Clear();
    g_crewAction.clear();
    g_loggedRepairShow = false;
    g_guestTheirCrew.Clear();
    g_audit[0] = AuditShip();
    g_audit[1] = AuditShip();
    std::vector<uint8_t> drop;
    while (PvpGetSession().PopGame(drop)) {}
}

// Every frame (even paused), from CApp::OnLoop.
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
        session.Note(std::string("combat: fight started as ") + (IsHost() ? "HOST (runs the real fight)" : "GUEST (shows the host's fight, ") +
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
        }
        else
        {
            if (type == MsgType::World || type == MsgType::Shot)
            {
                uint64_t hostMs = r.U64();
                GuestSeeHostTime(hostMs);
                (type == MsgType::World ? g_worldBuf : g_shotBuf).push_back(Timed{hostMs, frame});
            }
            else if (type == MsgType::ShotResult) GuestApplyShotResult(r);
        }
    }

    uint64_t now = pvp::NowMs();
    if (IsHost())
    {
        HostTrackShots();
        HostEnforcePower();
        if (now - g_lastWorldSent >= WORLD_EVERY_MS)
        {
            g_lastWorldSent = now;
            HostSendWorld();
        }
    }
    else
    {
        GuestTick();
    }
    Audit();
}

// ============================================================ hooks

// Every projectile a weapon makes passes through here.
HOOK_METHOD(ProjectileFactory, GetProjectile, () -> Projectile*)
{
    LOG_HOOK("HOOK_METHOD -> ProjectileFactory::GetProjectile -> Begin (PvpCombat.cpp)\n")
    Projectile *proj = super();
    if (!IsHost() && g_trace.count(this)) ++g_getProjCalls[this];
    if (!proj || !PvpArenaFighting() || !blueprint || (iShipId != 0 && iShipId != 1)) return proj;

    ShipManager *owner = G_->GetShipManager(iShipId);
    int idx = WeaponIndex(owner, this);
    if (idx < 0) return proj;
    bool beamOrBomb = blueprint->typeName == "BEAM" || blueprint->typeName == "BOMB";

    if (IsHost())
    {
        int target = proj->destinationSpace;
        ShipManager *targetShip = G_->GetShipManager(target);
        if (!targetShip || target == iShipId) return proj; // only attacks on the other ship are mirrored

        uint64_t now = pvp::NowMs();
        auto last = g_lastShotMs.find(this);
        bool startsVolley = last == g_lastShotMs.end() || now - last->second > 400;
        g_lastShotMs[this] = now;

        std::vector<Pointf> pts;
        if (blueprint->typeName == "BEAM")
        {
            BeamWeapon *beam = static_cast<BeamWeapon*>(proj);
            pts.push_back(beam->target1);
            pts.push_back(beam->target2);
        }
        else pts.push_back(proj->target);

        uint32_t id = g_nextShotId++;
        auto fl = g_flightMs.find(FlightKey(blueprint->name, iShipId));
        int flightMs = fl != g_flightMs.end() ? fl->second : DEFAULT_FLIGHT_MS;

        pvp::Writer w(MsgType::Shot);
        w.U64(now).U32(id).U8((uint8_t)iShipId).U8((uint8_t)idx).U8(startsVolley ? 1 : 0).U16((uint16_t)flightMs)
         .Str(blueprint->name).U8((uint8_t)target);
        WritePoints(w, targetShip, pts);
        Net().SendGame(w.Data());
        g_hostShots.push_back(HostShot{proj, id, iShipId, blueprint->name, now, false});
        ++g_shotsFired;
        return proj;
    }

    // Guest: everything on screen is a copy of the host's fight. Our weapons
    // only fire when the host's did (see FireNextShot), and what they make
    // does no damage here - the host already applied it.
    ZeroDamage(proj->damage);
    PR_EX(proj)->customDamage.Clear();

    Ghost g;
    g.proj = proj;
    g.id = 0;
    g.weapon = this;
    g.hostFireMs = 0;
    g.flightMs = DEFAULT_FLIGHT_MS;
    g.placed = g.replaced = false;
    g.lastPos = proj->position;
    g.lastPosMs = 0;
    g.speed = 0.f;
    g.beamOrBomb = beamOrBomb;
    g.baseMag = proj->speed_magnitude;
    g.sped = false;
    g.createdMs = pvp::NowMs();
    std::deque<PendingId> &q = g_pendingIds[this];
    if (!q.empty())
    {
        g.id = q.front().id;
        g.hostFireMs = q.front().hostFireMs;
        g.flightMs = q.front().flightMs;
        q.pop_front();
    }
    g_ghosts.push_back(g);
    ++g_shotsFired;
    return proj;
}

// Guest: a weapon only fires when the host's copy of it did.
HOOK_METHOD(ProjectileFactory, FireNextShot, () -> bool)
{
    LOG_HOOK("HOOK_METHOD -> ProjectileFactory::FireNextShot -> Begin (PvpCombat.cpp)\n")
    if (!IsGuestFight() || (iShipId != 0 && iShipId != 1)) return super();
    auto it = g_armedUntil.find(this);
    if (it == g_armedUntil.end() || pvp::NowMs() > it->second) return false;
    bool fire = super();
    if (g_armDebug.count(this))
    {
        // First check after arming: say why it does / doesn't fire.
        g_armDebug.erase(this);
        char b[240];
        snprintf(b, sizeof(b), "guest: armed weapon (ship %d) check: fire=%d charge=%d powered=%d auto=%d whenReady=%d targets=%d cd=%.2f/%.2f ammo=%d",
                 iShipId, fire ? 1 : 0, chargeLevel, powered ? 1 : 0, autoFiring ? 1 : 0, fireWhenReady ? 1 : 0, (int)targets.size(),
                 cooldown.first, cooldown.second, iAmmo);
        Net().Note(b);
    }
    // Don't disarm here: FireNextShot is also asked by other code (it's a
    // query), and a "yes" given to them was eating the shot (2026-12-01 trace:
    // fire=1 but nothing queued). Update() below disarms once it really fired.
    return fire;
}

// Guest: is FTL updating the weapons we arm at all?
HOOK_METHOD(ProjectileFactory, Update, () -> void)
{
    LOG_HOOK("HOOK_METHOD -> ProjectileFactory::Update -> Begin (PvpCombat.cpp)\n")
    if (IsGuestFight() && g_updateDebug.count(this))
    {
        g_updateDebug.erase(this);
        Net().Note("guest: armed weapon (ship " + std::to_string(iShipId) + ") is being updated");
    }
    super();
    if (IsGuestFight())
    {
        auto it = g_armedUntil.find(this);
        if (it != g_armedUntil.end() && (!queuedProjectiles.empty() || cooldown.first < cooldown.second))
            g_armedUntil.erase(it); // it fired
    }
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

// Evasion: the host rolls it and reports it; the guest shows the host's roll.
HOOK_METHOD(ShipManager, GetDodged, () -> bool)
{
    LOG_HOOK("HOOK_METHOD -> ShipManager::GetDodged -> Begin (PvpCombat.cpp)\n")
    if (!PvpArenaFighting()) return super();
    Projectile *p = CustomDamageManager::currentProjectile;

    if (IsHost())
    {
        bool dodged = super();
        for (HostShot &s : g_hostShots)
            if (s.proj == p && !s.resulted)
            {
                s.resulted = true;
                uint64_t now = pvp::NowMs();
                g_flightMs[FlightKey(s.weapon, s.owner)] = (int)(now - s.createdMs);
                pvp::Writer w(MsgType::ShotResult);
                w.U64(now).U32(s.id).U8(dodged ? 1 : 0);
                Net().SendGame(w.Data());
                break;
            }
        return dodged;
    }

    for (const Ghost &g : g_ghosts)
        if (g.proj == p)
        {
            auto res = g.id ? g_results.find(g.id) : g_results.end();
            if (res != g_results.end()) return res->second.dodged;
            ++g_resultsLate;
            Net().Note("guest: ghost #" + std::to_string(g.id) + " reached its target before the host's result - shown as a hit");
            return false;
        }
    return false; // nothing on the guest's screen dodges on its own
}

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

// Guest: crew show the repair work the host's crew are doing, whatever the
// guest's own copy of the fight thinks (Robert saw no repairing, 2026-12-02).
HOOK_METHOD(CrewAnimation, OnUpdate, (Pointf position, bool moving, bool fighting, bool repairing, bool dying, bool onFire) -> void)
{
    LOG_HOOK("HOOK_METHOD -> CrewAnimation::OnUpdate -> Begin (PvpCombat.cpp)\n")
    if (IsGuestFight())
    {
        auto it = g_crewAction.find(this);
        if (it != g_crewAction.end())
        {
            bool want = !moving && !fighting && (it->second & ACT_REPAIR);
            if (want && !repairing && !g_loggedRepairShow)
            {
                g_loggedRepairShow = true;
                Net().Note("guest: showing a crew member repairing because the host says so (first time this fight)");
            }
            repairing = want;
        }
    }
    super(position, moving, fighting, repairing, dying, onFire);
}
