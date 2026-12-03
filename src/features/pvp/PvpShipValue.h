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
// Nothing here is tuned per ship. What the formula cannot see (a ship's room
// layout, a free augment that costs 0 in the data, an artillery system's real
// worth) is what pvp/ship_values.csv is for: outliers are listed there.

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
    int capped = 0; // how many prices were over SHIP_VALUE_PRICE_CAP (and counted as the cap)
    int Total() const { return weapons + drones + augments + systems + reactor + crew + hull + consumables; }
};

inline int ShipValuePrice(int cost, int &capped)
{
    if (cost <= 0) return 0;
    if (cost > SHIP_VALUE_PRICE_CAP) { ++capped; return SHIP_VALUE_PRICE_CAP; }
    return cost;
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
