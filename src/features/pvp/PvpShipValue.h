#pragma once

// FTL PvP - what a ship is worth as it leaves the hangar (0.14), in scrap, at
// the game's own store prices. Used to balance the starting scrap after the
// ship draft (MULTIPLAYER_PLAN.md "Ship value"): a stronger ship starts the
// shop with less.
//
// Pure arithmetic over numbers the game side reads from the blueprints
// (PvpOrgGame.cpp, ShipValueOf), so the formula can be tested without FTL
// (pvp/tests/organiser_test.cpp).
//
//   weapons, drones, augments   their blueprint's cost
//   systems                     the system's buy price (which pays for the level it is sold at) + every level
//                               above that at the blueprint's upgrade cost
//   reactor                     every bar at the price the upgrade screen asks for it on this ship
//   crew                        the race's store price
//   hull                        (hull - 30) x HULL_POINT: 30 is FTL's usual hull; a bigger or smaller one counts
//   missiles, drone parts, fuel at the store's item price
//
// Two things on top of the store prices (decided with Robert 2026-12-03):
//   - an augment that does nothing in a single fight (scrap, fuel, jumps,
//     beacons, the map, trade goods: ShipValueAugmentCounts) counts 0;
//   - a short hand-made table of ships whose loadout prices high but which
//     start weak (ShipValueCorrection): a small amount off their value. All
//     ships stay in the draft; the table only nudges the starting scrap.
// What the formula still cannot see (a ship's room layout, an artillery
// system's real worth) is what pvp/ship_values.csv is for.

#include <string>
#include <vector>

namespace pvp
{

static const int SHIP_VALUE_HULL_BASE = 30;
static const int SHIP_VALUE_HULL_POINT = 3; // scrap per hull point (a store's repair price in the middle sectors)
// No single thing counts for more than this. Game data marks what a store never sells with a price like 999,
// 9999 or 2147483647 (Multiverse: unique crew, a cloaking level that cannot be bought, ...): such a thing is
// counted as "one very expensive item", not at the marker's face value.
static const int SHIP_VALUE_PRICE_CAP = 300;

struct ShipValueSystem
{
    std::string name;
    int buyCost = 0;                // the system blueprint's price
    int soldAtLevel = 1;            // the level it has when bought (its blueprint's start power, at least 1)
    int level = 0;                  // the level this ship has it at
    std::vector<int> upgradeCosts;  // [l - 1] = the price of going from level l to l + 1
};

struct ShipValueInput
{
    std::vector<int> weaponCosts, droneCosts, augmentCosts, crewCosts;
    std::vector<ShipValueSystem> systems;
    std::vector<int> reactorBarCosts; // one per bar the ship starts with
    int hull = SHIP_VALUE_HULL_BASE;
    int missiles = 0, droneParts = 0, fuel = 0;
    int missilePrice = 6, dronePartPrice = 8, fuelPrice = 3;
};

struct ShipValue
{
    int weapons = 0, drones = 0, augments = 0, systems = 0, reactor = 0, crew = 0, hull = 0, consumables = 0;
    int correction = 0; // ShipValueCorrection (0 or below)
    int capped = 0; // how many prices were over SHIP_VALUE_PRICE_CAP (and counted as the cap)
    int Total() const { int t = weapons + drones + augments + systems + reactor + crew + hull + consumables + correction; return t < 0 ? 0 : t; }
};

inline int ShipValuePrice(int cost, int &capped)
{
    if (cost <= 0) return 0;
    if (cost > SHIP_VALUE_PRICE_CAP) { ++capped; return SHIP_VALUE_PRICE_CAP; }
    return cost;
}

// Augments with no effect in one PvP fight: they pay off over a run (scrap, fuel, jumps, beacons, the map,
// stores, trade goods and crates that only open in the storage). Their price is not counted.
inline bool ShipValueAugmentCounts(const std::string &aug)
{
    static const char *const none[] = {
        "CRATE_SCRAP_HUGE", "CRATE_SCRAP", "CRATE_FUEL", "NEBULA_GASSES", "ORCHID_KIDS", "SPORE_SHIPMENT", "ATM_MACHINE",
        "GAMBLING_MACHINE", "INFINITE_BEANS", "MULTIVERSE_DRIVE", "MULTIVERSE_DRIVE_GOOD", "EMERGENCY_DRIVE", "FTL_JUMPER_SCANNER",
        "PRE_SCANNER", "ASTROMETRICS", "ADV_SCANNERS", "LOOT_COMPASS", "FLEET_LURE", "DISTRACTION_BUOY", "STORE_BEACON",
        "STORE_BEACON_SYLVAN", "STORE_BEACON_SUPER", "MODULAR_STORE", "EX_FTL_JAMMER", "EX_FTL_BOOSTER", "SCRAP_COLLECTOR",
        "MAGNET_ARM", "REPAIR_ARM", "REPAIR_HULL", "DRONE_RECOVERY", "RECYCLER", "SOLAR_PANELS", "ZOLTAN_SPAWNER", "GHOST_SPAWNER",
        "MVBOSS_SPAWNER", "EQUINOID_DUPLICATOR", "LOCKED_PROTON_PACK", "EX_PAYLOAD_CREATOR",
    };
    for (const char *n : none) if (aug == n) return false;
    return true;
}

// Ships whose loadout the formula prices higher than they play at the start of a fight, by their own
// description or loadout (little reactor, no proper weapons, a handicap by design). Value points off: at
// 1 scrap per 2 points, 100 off is 50 more starting scrap. Kept small on purpose: a nudge, not a rating.
inline int ShipValueCorrection(const std::string &ship)
{
    static const struct { const char *ship; int off; } table[] = {
        { "ELITE_SHIP_REBEL_2", 150 },        // Tenere Lineam: 4 reactor, "a very sporadic defense system", artillery needs time
        { "PLAYER_SHIP_MFK_3", 150 },         // Menagerie Menace: 3 reactor, no weapons, "their budget is poor"
        { "PLAYER_SHIP_LIMIT", 150 },         // The Limit (all four): challenge ships, systems upgrade to lower caps
        { "PLAYER_SHIP_LIMIT_2", 150 },
        { "PLAYER_SHIP_LIMIT_3", 150 },
        { "PLAYER_SHIP_LIMIT_4", 150 },
        { "PLAYER_SHIP_CULTIVATOR_3", 100 },  // Cash Crop: 5 reactor, "ill-equipped for combat", its spores hurt its own crew
        { "PLAYER_SHIP_PEACEKEEPER_2", 100 }, // Tesla: 3 reactor, "lacks sufficient power"
        { "ELITE_SHIP_MILITIA", 100 },        // Big Chonker: budget cuts, "doesn't have the most glorious start"
        { "PLAYER_SHIP_STUPIDGHOST", 100 },   // The Crapbucket: "literal piece of junk"
        { "PLAYER_SHIP_STUPIDGHOST_2", 100 }, // P.O.S.
        { "PLAYER_SHIP_PALADIN_3", 100 },     // Dolly-96: no airlocks, cannot install a Medbay
        { "ELITE_SHIP_FED", 100 },            // The Albatross: "lacking in standard defenses"
        { "PLAYER_SHIP_GOLD_2", 100 },        // Loan Shark: "not really up to par for a military vessel"
    };
    for (const auto &t : table) if (ship == t.ship) return -t.off;
    return 0;
}

inline ShipValue ComputeShipValue(const ShipValueInput &in)
{
    ShipValue v;
    for (int c : in.weaponCosts) v.weapons += ShipValuePrice(c, v.capped);
    for (int c : in.droneCosts) v.drones += ShipValuePrice(c, v.capped);
    for (int c : in.augmentCosts) v.augments += ShipValuePrice(c, v.capped);
    for (int c : in.crewCosts) v.crew += ShipValuePrice(c, v.capped);
    for (const ShipValueSystem &s : in.systems)
    {
        if (s.level <= 0) continue;
        v.systems += ShipValuePrice(s.buyCost, v.capped);
        for (int l = s.soldAtLevel < 1 ? 1 : s.soldAtLevel; l < s.level; ++l)
            if (l - 1 < (int)s.upgradeCosts.size()) v.systems += ShipValuePrice(s.upgradeCosts[l - 1], v.capped);
    }
    for (int c : in.reactorBarCosts) v.reactor += c > 0 ? c : 0;
    v.hull = (in.hull - SHIP_VALUE_HULL_BASE) * SHIP_VALUE_HULL_POINT;
    v.consumables = in.missiles * in.missilePrice + in.droneParts * in.dronePartPrice + in.fuel * in.fuelPrice;
    return v;
}

} // namespace pvp
