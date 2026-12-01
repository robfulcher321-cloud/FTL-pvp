// FTL PvP - live combat (milestone 4/5, first slice: weapons + hull).
//
// Ownership rule (pvp/DESIGN.md): each game owns its own ship. So:
//   * When YOU fire at the opponent's copy, your game doesn't resolve the hit.
//     The shot still flies on your screen (with its damage zeroed) and a Fire
//     message goes to the opponent. THEIR game spawns the same weapon's shot
//     from your copy at the same room of their real ship, and resolves it
//     normally: shields, evasion, defense drones, damage.
//   * Every 150 ms each game sends its real ship's state: hull, every system's
//     power/level/damage/ion, shields, oxygen per room and crew (race, room,
//     health). The other game copies it onto the puppet, so you see exactly
//     what your shots did (as decided by them) and where their crew are.
//
// Rooms, not raw coordinates, are sent: both games have the same room layout
// for the same ship, so "room 4 + offset" lands in the same place on both.

#include "Global.h"
#include "Projectile_Extend.h"
#include "features/pvp/PvpGame.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <set>

using pvp::MsgType;

namespace
{
    const uint64_t STATE_EVERY_MS = 150;
    uint64_t g_lastStateSent = 0;
    int g_shotsSent = 0;
    int g_shotsReceived = 0;
    int g_lastRemoteHull = -1;

    struct ShotPoint
    {
        int room;
        float dx, dy;
    };

    // ---------------------------------------------------------- flight timing
    // A shot should land at the same moment in both games. The attacker times
    // how long each weapon's (cosmetic) shot takes to land on their own
    // screen and sends that with every Fire. The defender starts its real shot
    // at the distance that makes it arrive after the same time.
    const int DEFAULT_FLIGHT_MS = 1000; // first shot of a weapon, before we've measured it
    std::map<std::string, int> g_learnedFlightMs;

    struct TrackedShot
    {
        Projectile *proj;   // compared by address only; never dereferenced unless still in the projectile list
        std::string weapon;
        uint64_t startMs;
        int shotNo;
        bool outgoing;      // true: our cosmetic shot; false: real shot spawned for the opponent
        // Incoming only: land at landAtMs. We can't know the projectile's
        // speed when it's created, so it starts far away and, once it has
        // moved, gets placed at exactly speed x remaining-time from target.
        Pointf start;
        Pointf target;
        uint64_t landAtMs;
        bool calibrated;
    };
    std::vector<TrackedShot> g_tracked;
    int g_shotCounter = 0;

    // Incoming shots start this far from their target, inside our own space.
    // (Starting 1200 px out put them off-screen and FTL deleted them at once.)
    const float START_DISTANCE = 450.f;
    // Defender side: measured speed of each weapon's shots, px per ms.
    std::map<std::string, float> g_learnedSpeed;
    // Speed assumed for a weapon we haven't measured yet. Deliberately faster
    // than real FTL shots (lasers measure ~0.94 px/ms): the shot then spawns
    // a little late and CalibrateIncoming() moves it closer so it still lands
    // on time. Guessing too slow would spawn it early with no way to push it
    // back further than START_DISTANCE - that's what made the first shot of
    // each weapon land ~0.7 s early in the 2026-12-01 test.
    const float GUESS_SPEED = 1.5f;
    float SpeedFor(const std::string &weapon)
    {
        auto sp = g_learnedSpeed.find(weapon);
        return (sp != g_learnedSpeed.end() && sp->second > 0.f) ? sp->second : GUESS_SPEED;
    }

    struct PendingShot
    {
        std::string weapon, type;
        std::vector<ShotPoint> pts;
        int flightMs, shotNo;
        uint64_t spawnAtMs, landAtMs;
    };
    std::vector<PendingShot> g_pending;

    void CalibrateIncoming(TrackedShot &t, uint64_t now)
    {
        Projectile *p = t.proj;
        float mx = p->position.x - t.start.x, my = p->position.y - t.start.y;
        float moved = std::sqrt(mx * mx + my * my);
        uint64_t dt = now - t.startMs;
        if (moved < 2.f || dt < 8)
        {
            if (dt > 500)
            {
                t.calibrated = true;
                PvpGetSession().Note("combat: their shot #" + std::to_string(t.shotNo) + " never moved - not retimed");
            }
            return;
        }

        float pxPerMs = moved / (float)dt;
        g_learnedSpeed[t.weapon] = pxPerMs;
        float remainingMs = t.landAtMs > now ? (float)(t.landAtMs - now) : 0.f;
        float dx = t.start.x - t.target.x, dy = t.start.y - t.target.y;
        float len = std::sqrt(dx * dx + dy * dy);
        if (len < 1.f) { t.calibrated = true; return; }
        float d = std::min(pxPerMs * remainingMs, START_DISTANCE); // never move it off-screen
        Pointf pos(t.target.x + dx / len * d, t.target.y + dy / len * d);
        p->position = pos;
        p->last_position = pos;
        t.calibrated = true;

        char buf[160];
        snprintf(buf, sizeof(buf), "combat: their shot #%d speed %.3f px/ms, placed %.0f px out to land in %.0f ms",
                 t.shotNo, pxPerMs, d, remainingMs);
        PvpGetSession().Note(buf);
    }

    void TrackShots()
    {
        WorldManager *world = G_->GetWorld();
        if (!world || g_tracked.empty()) return;
        uint64_t now = pvp::NowMs();
        const std::vector<Projectile*> &live = world->space.projectiles;

        for (size_t i = 0; i < g_tracked.size();)
        {
            TrackedShot &t = g_tracked[i];
            bool present = std::find(live.begin(), live.end(), t.proj) != live.end();
            bool landed = !present || t.proj->hitTarget || t.proj->missed || t.proj->startedDeath || t.proj->dead;
            bool stale = now - t.startMs > 10000;

            if (present && !landed && !t.outgoing && !t.calibrated) CalibrateIncoming(t, now);

            if (landed || stale)
            {
                int ms = (int)(now - t.startMs);
                if (landed && t.outgoing && ms > 50) g_learnedFlightMs[t.weapon] = ms;
                PvpGetSession().Note(std::string("combat: ") + (t.outgoing ? "my shot #" : "their shot #") +
                                     std::to_string(t.shotNo) + " " + t.weapon + (landed ? " landed after " : " lost after ") +
                                     std::to_string(ms) + " ms");
                g_tracked.erase(g_tracked.begin() + i);
            }
            else
            {
                ++i;
            }
        }
    }

    bool EncodePoint(ShipManager *ship, const Pointf &p, ShotPoint &out)
    {
        int room = ship->GetSelectedRoom((int)p.x, (int)p.y, true);
        if (room < 0) room = 0; // aimed between rooms: anchor to room 0, keep the offset
        Pointf c = ship->GetRoomCenter(room);
        out.room = room;
        out.dx = p.x - c.x;
        out.dy = p.y - c.y;
        return true;
    }

    Pointf DecodePoint(ShipManager *ship, const ShotPoint &sp)
    {
        Pointf c = ship->GetRoomCenter(sp.room);
        return Pointf(c.x + sp.dx, c.y + sp.dy);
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

    // Start point for an incoming shot: `dist` px out on the right-hand side
    // (where the opponent is), +/-15 degrees.
    Pointf StartPoint(const Pointf &target, float dist)
    {
        float angle = ((random32() % 31) - 15) * 0.01745329f;
        return Pointf(target.x + dist * std::cos(angle), target.y + dist * std::sin(angle));
    }

    void SpawnIncomingShot(const std::string &weaponName, const std::string &type, const std::vector<ShotPoint> &pts,
                           uint64_t landAtMs, float startDist, int shotNo)
    {
        pvp::Session &session = PvpGetSession();
        WorldManager *world = G_->GetWorld();
        ShipManager *me = G_->GetShipManager(0);
        ShipManager *them = G_->GetShipManager(1);
        if (!world || !me || !them || pts.empty())
        {
            session.Note("combat: incoming shot dropped (no ships)");
            return;
        }

        WeaponBlueprint *bp = G_->GetBlueprints()->GetWeaponBlueprint(weaponName);
        if (!bp)
        {
            session.Note("combat: unknown weapon " + weaponName);
            return;
        }

        SpaceManager &space = world->space;
        Pointf origin = them->GetRoomCenter(0);
        Pointf t1 = DecodePoint(me, pts[0]);
        const float heading = 180.f;
        const int owner = 1, toSpace = 0;
        Projectile *proj = nullptr;

        if (type == "BOMB")
        {
            proj = space.CreateBomb(bp, owner, t1, toSpace); // bombs teleport in; no flight to match
        }
        else if (type == "BEAM")
        {
            Pointf t2 = pts.size() > 1 ? DecodePoint(me, pts[1]) : t1;
            proj = space.CreateBeam(bp, origin, 1, owner, t1, t2, toSpace, bp->length, heading);
        }
        else
        {
            // Lasers, flak fragments, missiles: spawn in our own space, far
            // out, then CalibrateIncoming() places them to land when the
            // attacker saw theirs land.
            Pointf start = StartPoint(t1, startDist);
            if (type == "MISSILES")
                proj = space.CreateMissile(bp, start, toSpace, owner, t1, toSpace, heading);
            else
                proj = space.CreateLaserBlast(bp, start, toSpace, owner, t1, toSpace, heading);
            if (proj) proj->ComputeHeading();
            if (proj)
            {
                uint64_t now = pvp::NowMs();
                g_tracked.push_back({proj, weaponName, now, shotNo, false, start, t1, landAtMs, false});
            }
        }

        ++g_shotsReceived;
        uint64_t now2 = pvp::NowMs();
        session.Note("combat: incoming #" + std::to_string(shotNo) + " " + type + " " + weaponName + " -> room " +
                     std::to_string(pts[0].room) + ", start " + std::to_string((int)startDist) + " px, due in " +
                     std::to_string(landAtMs > now2 ? (int)(landAtMs - now2) : 0) + " ms");
    }

    void HandleFire(pvp::Reader &r)
    {
        std::string weapon = r.Str();
        std::string type = r.Str();
        int shotNo = (int)r.U32();
        int flightMs = r.U16();
        int n = r.U8();
        std::vector<ShotPoint> pts;
        for (int i = 0; i < n && i < 8; ++i)
        {
            ShotPoint sp;
            sp.room = r.I32();
            sp.dx = r.I32() / 100.f;
            sp.dy = r.I32() / 100.f;
            pts.push_back(sp);
        }
        if (!r.Ok())
        {
            PvpGetSession().Note("combat: malformed Fire message");
            return;
        }
        if (flightMs <= 0) flightMs = DEFAULT_FLIGHT_MS;
        uint64_t now = pvp::NowMs();
        PendingShot ps{weapon, type, pts, flightMs, shotNo, now, now + (uint64_t)flightMs};

        // Lasers/flak/missiles: if we know this weapon's speed, wait so that a
        // shot starting START_DISTANCE out lands exactly on time.
        if (type != "BEAM" && type != "BOMB")
        {
            int travelMs = (int)(START_DISTANCE / SpeedFor(weapon));
            if (flightMs > travelMs) ps.spawnAtMs = now + (uint64_t)(flightMs - travelMs);
        }
        g_pending.push_back(ps);
    }

    // ---------------------------------------------------------- ship state
    //
    // ShipState layout (all little-endian, see pvp::Writer):
    //   I32 hull, I32 maxHull
    //   U8 nSystems, then per system: U8 type, U8 power, U8 maxPower,
    //       U8 health, U8 maxHealth, U8 ionLock
    //   U8 shieldLayers, U8 shieldMax, U8 superShield, U8 superShieldMax,
    //   U16 shieldCharge (x1000)
    //   U8 nRooms, then U8 oxygen percent per room
    //   U8 nCrew, then per crew: Str species, I32 room, U8 slot,
    //       U16 health (x10), U16 maxHealth (x10)
    //   U8 cloakOn, U8 cloaked
    //   U8 nDoors, then U8 open per door
    //   U8 nRooms, then U8 fire count per room
    //   U8 nBreaches, then I32 x, I32 y per breach (hull grid location)
    // Only crew standing on their own ship are sent; boarders come later.

    struct RemoteCrew
    {
        std::string species;
        int room;
        int slot;
        float health, maxHealth;
    };

    // Per puppet-crew index: where we last told it to walk, so we only issue
    // a new MoveToRoom when the real crew member actually moved.
    std::vector<std::pair<int, int>> g_crewOrders;
    // Puppet crew paired with real crew index i (for the sync audit).
    std::vector<CrewMember*> g_puppetCrew;
    std::set<CrewMember*> g_placedCrew;

    // ---- Sync audit: both games log the moment something changes - the
    // owner when it really happens, the copy when it shows it - so the
    // latency of each mechanic can be read straight from pvp_netlog.txt
    // (both copies on one PC share the clock).
    std::vector<int> g_auditMyCrewRoom, g_auditPuppetRoom;
    std::map<int, int> g_auditMyPower, g_auditPuppetPower;
    int g_auditMyShields = -1, g_auditPuppetShields = -1;

    void AuditNote(const char *who, const char *what, int index, const std::string &extra, int value)
    {
        char b[160];
        snprintf(b, sizeof(b), "sync: %s %s %d%s%s = %d", who, what, index,
                 extra.empty() ? "" : " ", extra.c_str(), value);
        PvpGetSession().Note(b);
    }

    uint8_t Clamp8(int v) { return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v)); }

    bool IsOwnCrewAboard(CrewMember *c, int shipId)
    {
        return c && !c->bDead && !c->bOutOfGame && c->iShipId == shipId && c->currentShipId == shipId;
    }

    std::vector<uint8_t> BuildShipState(ShipManager *me)
    {
        pvp::Writer w(MsgType::ShipState);
        w.I32(me->ship.hullIntegrity.first).I32(me->ship.hullIntegrity.second);

        std::vector<ShipSystem*> systems;
        for (ShipSystem *sys : me->vSystemList) if (sys) systems.push_back(sys);
        w.U8(Clamp8((int)systems.size()));
        for (ShipSystem *sys : systems)
        {
            w.U8(Clamp8(sys->iSystemType))
             .U8(Clamp8(sys->powerState.first)).U8(Clamp8(sys->powerState.second))
             .U8(Clamp8(sys->healthState.first)).U8(Clamp8(sys->healthState.second))
             .U8(Clamp8(sys->iLockCount));
        }

        Shields *sh = me->shieldSystem;
        if (sh)
        {
            w.U8(Clamp8(sh->shields.power.first)).U8(Clamp8(sh->shields.power.second))
             .U8(Clamp8(sh->shields.power.super.first)).U8(Clamp8(sh->shields.power.super.second))
             .U16((uint16_t)(sh->shields.charger * 1000.f));
        }
        else
        {
            w.U8(0).U8(0).U8(0).U8(0).U16(0);
        }

        if (me->oxygenSystem)
        {
            const std::vector<float> &o2 = me->oxygenSystem->oxygenLevels;
            w.U8(Clamp8((int)o2.size()));
            for (size_t i = 0; i < o2.size() && i < 255; ++i) w.U8(Clamp8((int)(o2[i])));
        }
        else
        {
            w.U8(0);
        }

        std::vector<CrewMember*> crew;
        for (CrewMember *c : me->vCrewList) if (IsOwnCrewAboard(c, 0)) crew.push_back(c);
        w.U8(Clamp8((int)crew.size()));
        for (CrewMember *c : crew)
        {
            // Destination (where they're walking to), not the room they're
            // passing through - otherwise the copy trails a room behind.
            int room = c->currentSlot.roomId >= 0 ? c->currentSlot.roomId : c->iRoomId;
            w.Str(c->species).I32(room).U8(Clamp8(c->currentSlot.slotId))
             .U16((uint16_t)(c->health.first * 10.f)).U16((uint16_t)(c->health.second * 10.f));
        }

        // Cloak
        w.U8(me->cloakSystem && me->cloakSystem->bTurnedOn ? 1 : 0).U8(me->ship.bCloaked ? 1 : 0);

        // Doors
        const std::vector<Door*> &doors = me->ship.vDoorList;
        w.U8(Clamp8((int)doors.size()));
        for (size_t i = 0; i < doors.size() && i < 255; ++i) w.U8(doors[i] && doors[i]->bOpen ? 1 : 0);

        // Fires per room
        int rooms = (int)me->ship.vRoomList.size();
        w.U8(Clamp8(rooms));
        for (int i = 0; i < rooms && i < 255; ++i) w.U8(Clamp8(me->GetFireCount(i)));

        // Hull breaches
        std::vector<Repairable*> breaches = me->ship.GetHullBreaches(true);
        w.U8(Clamp8((int)breaches.size()));
        for (size_t i = 0; i < breaches.size() && i < 255; ++i) w.I32(breaches[i]->pLoc.x).I32(breaches[i]->pLoc.y);

        return w.Data();
    }

    void ApplyCrew(ShipManager *them, const std::vector<RemoteCrew> &remote)
    {
        // Match the puppet's crew to the real roster. Only change what differs:
        // pair puppet crew with real crew of the same race (in order), remove
        // unpaired puppet crew, add unpaired real crew. At the start this
        // swaps the generated crew for the real ones.
        std::vector<CrewMember*> puppet;
        for (CrewMember *c : them->vCrewList) if (IsOwnCrewAboard(c, 1)) puppet.push_back(c);

        std::vector<CrewMember*> paired(remote.size(), nullptr);
        std::vector<bool> used(puppet.size(), false);
        for (size_t i = 0; i < remote.size(); ++i)
            for (size_t j = 0; j < puppet.size(); ++j)
                if (!used[j] && puppet[j]->species == remote[i].species) { paired[i] = puppet[j]; used[j] = true; break; }

        // A generated crew member paired for the first time but standing in
        // another room would walk there across the ship (seen in the
        // 2026-12-01 test: 5.4 s for the orchid). Re-create it in place.
        for (size_t i = 0; i < remote.size(); ++i)
        {
            CrewMember *c = paired[i];
            if (c && !g_placedCrew.count(c) && c->iRoomId != remote[i].room)
            {
                for (size_t j = 0; j < puppet.size(); ++j) if (puppet[j] == c) used[j] = false;
                paired[i] = nullptr;
            }
        }

        std::string removed, added;
        for (size_t j = 0; j < puppet.size(); ++j)
            if (!used[j]) { removed += puppet[j]->species + " "; g_placedCrew.erase(puppet[j]); them->RemoveCrewmember(puppet[j]); }
        for (size_t i = 0; i < remote.size(); ++i)
            if (!paired[i])
            {
                paired[i] = them->AddCrewMemberFromString("", remote[i].species, false, remote[i].room, true, true);
                added += remote[i].species + " ";
            }

        if (!removed.empty() || !added.empty())
        {
            g_crewOrders.assign(remote.size(), std::make_pair(-1, -1));
            PvpGetSession().Note("combat: puppet crew fixed - puppet had " + std::to_string(puppet.size()) +
                                 ", real " + std::to_string(remote.size()) +
                                 (removed.empty() ? "" : ", removed " + removed) +
                                 (added.empty() ? "" : ", added " + added));
        }
        if (g_crewOrders.size() != remote.size()) g_crewOrders.assign(remote.size(), std::make_pair(-1, -1));
        g_puppetCrew = paired;
        for (CrewMember *c : paired) if (c) g_placedCrew.insert(c);

        for (size_t i = 0; i < remote.size(); ++i)
        {
            CrewMember *c = paired[i];
            if (!c) continue;
            const RemoteCrew &rc = remote[i];
            c->health.second = rc.maxHealth;
            c->health.first = rc.health;

            if (g_crewOrders[i].first != rc.room || g_crewOrders[i].second != rc.slot)
            {
                c->MoveToRoom(rc.room, rc.slot, true);
                g_crewOrders[i] = std::make_pair(rc.room, rc.slot);
            }
        }
    }

    bool g_warnedNoCloak = false;

    void ApplyCloak(ShipManager *them, bool on, bool cloaked)
    {
        if (!them->cloakSystem)
        {
            if (on && !g_warnedNoCloak)
            {
                PvpGetSession().Note("combat: opponent cloaked but their copy has no cloaking system - can't show it");
                g_warnedNoCloak = true;
            }
            return;
        }
        them->cloakSystem->bTurnedOn = on;
        them->ship.bCloaked = cloaked;
    }

    void ApplyDoors(ShipManager *them, const std::vector<int> &open)
    {
        std::vector<Door*> &doors = them->ship.vDoorList;
        if (doors.size() != open.size()) return; // different layout: skip
        for (size_t i = 0; i < doors.size(); ++i) if (doors[i]) doors[i]->bOpen = open[i] != 0;
    }

    void ApplyFires(ShipManager *them, const std::vector<int> &fires)
    {
        int rooms = (int)them->ship.vRoomList.size();
        for (int room = 0; room < rooms && room < (int)fires.size(); ++room)
        {
            int have = them->GetFireCount(room);
            int want = fires[room];
            if (want > have)
            {
                them->fireSpreader.StartInRoom(room, want - have);
            }
            else if (want < have)
            {
                // Put out the extra fires.
                int excess = have - want;
                for (Repairable *f : them->fireSpreader.GetSquares(room))
                {
                    if (excess <= 0) break;
                    if (f && f->fDamage > 0.f) { f->fDamage = 0.f; --excess; }
                }
            }
        }
    }

    void ApplyBreaches(ShipManager *them, const std::vector<Point> &want)
    {
        std::vector<Repairable*> have = them->ship.GetHullBreaches(true);
        // Close breaches the real ship doesn't have.
        for (Repairable *b : have)
        {
            bool keep = false;
            for (const Point &p : want) if (p.x == b->pLoc.x && p.y == b->pLoc.y) { keep = true; break; }
            if (!keep) b->fDamage = 0.f;
        }
        // Open the ones it does.
        for (const Point &p : want)
        {
            bool exists = false;
            for (Repairable *b : have) if (p.x == b->pLoc.x && p.y == b->pLoc.y) { exists = true; break; }
            if (!exists && !them->ship.BreachSpecificHull(p.x, p.y))
                PvpGetSession().Note("combat: couldn't open breach at " + std::to_string(p.x) + "," + std::to_string(p.y));
        }
    }

    bool IsLiveCrew(ShipManager *ship, CrewMember *c)
    {
        return c && std::find(ship->vCrewList.begin(), ship->vCrewList.end(), c) != ship->vCrewList.end();
    }

    void AuditSync()
    {
        ShipManager *me = G_->GetShipManager(0);
        ShipManager *them = G_->GetShipManager(1);
        if (me)
        {
            std::vector<CrewMember*> crew;
            for (CrewMember *c : me->vCrewList) if (IsOwnCrewAboard(c, 0)) crew.push_back(c);
            g_auditMyCrewRoom.resize(crew.size(), -2);
            for (size_t i = 0; i < crew.size(); ++i)
                if (crew[i]->iRoomId != g_auditMyCrewRoom[i])
                {
                    g_auditMyCrewRoom[i] = crew[i]->iRoomId;
                    AuditNote("mine", "crew", (int)i, crew[i]->species + " room", crew[i]->iRoomId);
                }
            for (ShipSystem *sys : me->vSystemList)
            {
                if (!sys) continue;
                auto it = g_auditMyPower.find(sys->iSystemType);
                if (it == g_auditMyPower.end() || it->second != sys->powerState.first)
                {
                    g_auditMyPower[sys->iSystemType] = sys->powerState.first;
                    AuditNote("mine", "system", sys->iSystemType, "power", sys->powerState.first);
                }
            }
            if (me->shieldSystem && me->shieldSystem->shields.power.first != g_auditMyShields)
            {
                g_auditMyShields = me->shieldSystem->shields.power.first;
                AuditNote("mine", "shield", 0, "layers", g_auditMyShields);
            }
        }
        if (them)
        {
            g_auditPuppetRoom.resize(g_puppetCrew.size(), -2);
            for (size_t i = 0; i < g_puppetCrew.size(); ++i)
            {
                CrewMember *c = g_puppetCrew[i];
                if (!IsLiveCrew(them, c)) continue;
                if (c->iRoomId != g_auditPuppetRoom[i])
                {
                    g_auditPuppetRoom[i] = c->iRoomId;
                    AuditNote("copy", "crew", (int)i, c->species + " room", c->iRoomId);
                }
            }
            for (ShipSystem *sys : them->vSystemList)
            {
                if (!sys) continue;
                auto it = g_auditPuppetPower.find(sys->iSystemType);
                if (it == g_auditPuppetPower.end() || it->second != sys->powerState.first)
                {
                    g_auditPuppetPower[sys->iSystemType] = sys->powerState.first;
                    AuditNote("copy", "system", sys->iSystemType, "power", sys->powerState.first);
                }
            }
            if (them->shieldSystem && them->shieldSystem->shields.power.first != g_auditPuppetShields)
            {
                g_auditPuppetShields = them->shieldSystem->shields.power.first;
                AuditNote("copy", "shield", 0, "layers", g_auditPuppetShields);
            }
        }
    }

    void HandleShipState(pvp::Reader &r)
    {
        int hull = r.I32();
        int maxHull = r.I32();

        struct SysState { int type, power, maxPower, health, maxHealth, lock; };
        std::vector<SysState> systems(r.U8());
        for (SysState &st : systems)
        {
            st.type = r.U8(); st.power = r.U8(); st.maxPower = r.U8();
            st.health = r.U8(); st.maxHealth = r.U8(); st.lock = r.U8();
        }

        int layers = r.U8(), maxLayers = r.U8(), superUp = r.U8(), superMax = r.U8();
        float charge = r.U16() / 1000.f;

        std::vector<int> o2(r.U8());
        for (int &v : o2) v = r.U8();

        std::vector<RemoteCrew> crew(r.U8());
        for (RemoteCrew &rc : crew)
        {
            rc.species = r.Str();
            rc.room = r.I32();
            rc.slot = r.U8();
            rc.health = r.U16() / 10.f;
            rc.maxHealth = r.U16() / 10.f;
        }

        bool cloakOn = r.U8() != 0;
        bool cloaked = r.U8() != 0;

        std::vector<int> doorsOpen(r.U8());
        for (int &d : doorsOpen) d = r.U8();

        std::vector<int> fires(r.U8());
        for (int &f : fires) f = r.U8();

        std::vector<Point> breaches(r.U8());
        for (Point &b : breaches) { b.x = r.I32(); b.y = r.I32(); }

        if (!r.Ok())
        {
            PvpGetSession().Note("combat: malformed ShipState");
            return;
        }

        ShipManager *them = G_->GetShipManager(1);
        if (!them) return;

        // Hull
        them->ship.hullIntegrity.second = maxHull;
        them->ship.hullIntegrity.first = hull;
        if (hull != g_lastRemoteHull)
        {
            PvpGetSession().Note("combat: opponent hull " + std::to_string(hull) + "/" + std::to_string(maxHull));
            g_lastRemoteHull = hull;
        }

        // Systems: power, level, damage, ion lock
        for (const SysState &st : systems)
        {
            ShipSystem *sys = them->GetSystem(st.type);
            if (!sys) continue; // the copy doesn't have this system
            sys->powerState.second = st.maxPower;
            sys->powerState.first = st.power;
            sys->healthState.second = st.maxHealth;
            sys->healthState.first = st.health;
            sys->iLockCount = st.lock;
        }

        // Shields
        if (them->shieldSystem)
        {
            Shields *sh = them->shieldSystem;
            sh->shields.power.second = maxLayers;
            sh->shields.power.first = layers;
            sh->shields.power.super.second = superMax;
            sh->shields.power.super.first = superUp;
            sh->shields.charger = charge;
        }

        // Oxygen
        if (them->oxygenSystem && them->oxygenSystem->oxygenLevels.size() == o2.size())
        {
            for (size_t i = 0; i < o2.size(); ++i) them->oxygenSystem->oxygenLevels[i] = (float)o2[i];
        }

        ApplyCrew(them, crew);
        ApplyCloak(them, cloakOn, cloaked);
        ApplyDoors(them, doorsOpen);
        ApplyFires(them, fires);
        ApplyBreaches(them, breaches);
    }
}

std::string PvpCombatStatus()
{
    if (!PvpArenaFighting()) return std::string();
    return "Shots sent " + std::to_string(g_shotsSent) + " / received " + std::to_string(g_shotsReceived);
}

void PvpCombatReset()
{
    g_shotsSent = g_shotsReceived = 0;
    g_lastRemoteHull = -1;
    g_crewOrders.clear();
    g_puppetCrew.clear();
    g_placedCrew.clear();
    g_auditMyCrewRoom.clear(); g_auditPuppetRoom.clear();
    g_auditMyPower.clear(); g_auditPuppetPower.clear();
    g_auditMyShields = g_auditPuppetShields = -1;
    g_tracked.clear();
    g_pending.clear();
    g_warnedNoCloak = false;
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
        // Not fighting: discard anything that arrives so stale shots don't
        // fire later.
        while (session.PopGame(frame)) {}
        return;
    }

    TrackShots();

    {
        uint64_t now = pvp::NowMs();
        for (size_t i = 0; i < g_pending.size();)
        {
            if (g_pending[i].spawnAtMs <= now)
            {
                PendingShot ps = g_pending[i];
                g_pending.erase(g_pending.begin() + i);
                // Distance it can cover in the time left (capped on-screen).
                float dist = START_DISTANCE;
                if (ps.landAtMs > now)
                    dist = std::min(START_DISTANCE, SpeedFor(ps.weapon) * (float)(ps.landAtMs - now));
                SpawnIncomingShot(ps.weapon, ps.type, ps.pts, ps.landAtMs, dist, ps.shotNo);
            }
            else
            {
                ++i;
            }
        }
    }

    while (session.PopGame(frame))
    {
        pvp::Reader r(frame);
        MsgType type = r.Type();
        if (type == MsgType::Fire) HandleFire(r);
        else if (type == MsgType::ShipState) HandleShipState(r);
    }

    AuditSync();

    uint64_t now = pvp::NowMs();
    if (now - g_lastStateSent >= STATE_EVERY_MS)
    {
        g_lastStateSent = now;
        ShipManager *me = G_->GetShipManager(0);
        if (me) session.SendGame(BuildShipState(me));
    }
}

// Outgoing: every projectile our weapons create passes through here.
HOOK_METHOD(ProjectileFactory, GetProjectile, () -> Projectile*)
{
    LOG_HOOK("HOOK_METHOD -> ProjectileFactory::GetProjectile -> Begin (PvpCombat.cpp)\n")
    Projectile *proj = super();

    if (!proj || !PvpArenaFighting() || iShipId != 0 || proj->destinationSpace != 1 || !blueprint) return proj;

    ShipManager *them = G_->GetShipManager(1);
    if (!them) return proj;

    std::vector<ShotPoint> pts;
    ShotPoint sp;
    if (blueprint->typeName == "BEAM")
    {
        BeamWeapon *beam = static_cast<BeamWeapon*>(proj);
        EncodePoint(them, beam->target1, sp); pts.push_back(sp);
        EncodePoint(them, beam->target2, sp); pts.push_back(sp);
    }
    else
    {
        EncodePoint(them, proj->target, sp); pts.push_back(sp);
    }

    int shotNo = ++g_shotCounter;
    auto learned = g_learnedFlightMs.find(blueprint->name);
    int flightMs = learned != g_learnedFlightMs.end() ? learned->second : DEFAULT_FLIGHT_MS;

    pvp::Writer w(MsgType::Fire);
    w.Str(blueprint->name).Str(blueprint->typeName).U32((uint32_t)shotNo).U16((uint16_t)flightMs).U8((uint8_t)pts.size());
    for (const ShotPoint &p : pts) w.I32(p.room).I32((int32_t)std::lround(p.dx * 100.f)).I32((int32_t)std::lround(p.dy * 100.f));
    PvpGetSession().SendGame(w.Data());

    // The opponent's game decides what this shot does. Ours just shows it.
    // Clear both FTL's damage and Hyperspace's extra effects (used by
    // Multiverse weapons).
    ZeroDamage(proj->damage);
    PR_EX(proj)->customDamage.Clear();
    ++g_shotsSent;
    if (blueprint->typeName != "BEAM" && blueprint->typeName != "BOMB")
        g_tracked.push_back({proj, blueprint->name, pvp::NowMs(), shotNo, true, Pointf(0.f, 0.f), Pointf(0.f, 0.f), 0, true});
    return proj;
}
