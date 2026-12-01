// FTL PvP - live combat (milestone 4/5, first slice: weapons + hull).
//
// Ownership rule (pvp/DESIGN.md): each game owns its own ship. So:
//   * When YOU fire at the opponent's copy, your game doesn't resolve the hit.
//     The shot still flies on your screen (with its damage zeroed) and a Fire
//     message goes to the opponent. THEIR game spawns the same weapon's shot
//     from your copy at the same room of their real ship, and resolves it
//     normally: shields, evasion, defense drones, damage.
//   * Every 250 ms each game sends its real ship's hull. The other game copies
//     it onto the puppet, so you see the damage you dealt (as decided by them).
//
// Rooms, not raw coordinates, are sent: both games have the same room layout
// for the same ship, so "room 4 + offset" lands in the same place on both.

#include "Global.h"
#include "Projectile_Extend.h"
#include "features/pvp/PvpGame.h"

#include <cmath>

using pvp::MsgType;

namespace
{
    const uint64_t STATE_EVERY_MS = 250;
    uint64_t g_lastStateSent = 0;
    int g_shotsSent = 0;
    int g_shotsReceived = 0;
    int g_lastRemoteHull = -1;

    struct ShotPoint
    {
        int room;
        float dx, dy;
    };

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

    void SpawnIncomingShot(const std::string &weaponName, const std::string &type, const std::vector<ShotPoint> &pts)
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
        Pointf origin = them->GetRoomCenter(0); // leaves from the opponent's copy (enemy space)
        Pointf t1 = DecodePoint(me, pts[0]);
        const float heading = 180.f;
        const int fromSpace = 1, owner = 1, toSpace = 0;

        if (type == "MISSILES")
            space.CreateMissile(bp, origin, fromSpace, owner, t1, toSpace, heading);
        else if (type == "BOMB")
            space.CreateBomb(bp, owner, t1, toSpace);
        else if (type == "BEAM")
        {
            Pointf t2 = pts.size() > 1 ? DecodePoint(me, pts[1]) : t1;
            space.CreateBeam(bp, origin, fromSpace, owner, t1, t2, toSpace, bp->length, heading);
        }
        else // LASER, BURST (flak fragments) and anything else: a laser-style shot
            space.CreateLaserBlast(bp, origin, fromSpace, owner, t1, toSpace, heading);

        ++g_shotsReceived;
        session.Note("combat: incoming " + type + " " + weaponName + " -> room " + std::to_string(pts[0].room));
    }

    void HandleFire(pvp::Reader &r)
    {
        std::string weapon = r.Str();
        std::string type = r.Str();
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
        SpawnIncomingShot(weapon, type, pts);
    }

    void HandleShipState(pvp::Reader &r)
    {
        int hull = r.I32();
        int maxHull = r.I32();
        if (!r.Ok()) return;

        ShipManager *them = G_->GetShipManager(1);
        if (!them) return;

        if (hull > them->ship.hullIntegrity.second) hull = them->ship.hullIntegrity.second;
        them->ship.hullIntegrity.first = hull;

        if (hull != g_lastRemoteHull)
        {
            PvpGetSession().Note("combat: opponent hull " + std::to_string(hull) + "/" + std::to_string(maxHull));
            g_lastRemoteHull = hull;
        }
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

    while (session.PopGame(frame))
    {
        pvp::Reader r(frame);
        MsgType type = r.Type();
        if (type == MsgType::Fire) HandleFire(r);
        else if (type == MsgType::ShipState) HandleShipState(r);
    }

    uint64_t now = pvp::NowMs();
    if (now - g_lastStateSent >= STATE_EVERY_MS)
    {
        g_lastStateSent = now;
        ShipManager *me = G_->GetShipManager(0);
        if (me)
        {
            session.SendGame(pvp::Writer(MsgType::ShipState)
                                 .I32(me->ship.hullIntegrity.first)
                                 .I32(me->ship.hullIntegrity.second)
                                 .Data());
        }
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

    pvp::Writer w(MsgType::Fire);
    w.Str(blueprint->name).Str(blueprint->typeName).U8((uint8_t)pts.size());
    for (const ShotPoint &p : pts) w.I32(p.room).I32((int32_t)std::lround(p.dx * 100.f)).I32((int32_t)std::lround(p.dy * 100.f));
    PvpGetSession().SendGame(w.Data());

    // The opponent's game decides what this shot does. Ours just shows it.
    // Clear both FTL's damage and Hyperspace's extra effects (used by
    // Multiverse weapons).
    ZeroDamage(proj->damage);
    PR_EX(proj)->customDamage.Clear();
    ++g_shotsSent;
    return proj;
}
