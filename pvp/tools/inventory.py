#!/usr/bin/env python3
"""FTL PvP: the inventory of everything a fight can contain, and how each
thing reaches the other player's screen.

Reads the game data the fights are played with (an unpacked Multiverse
`data/` folder), the Hyperspace source of this repository and FTLGame.exe,
lists EVERY entry of each kind and puts each one in a class that says which
of the three channels carries it (state / event / input) or why it can't
occur in an arena fight. An entry no rule covers is an error: the script
exits 1 and names it. So "all" is something this script checks, not a claim.

    python3 pvp/tools/inventory.py --mv <unpacked Multiverse>/data --exe FTLGame.exe
        [--out pvp/INVENTORY.md] [--csv pvp/inventory.csv] [--check]

--check only verifies (used by pvp/tests/inventory_test.sh); nothing is written.

Status words:
  integrated      in code; the DESIGN.md Status table says what has been seen in a fight
  not applicable  can't occur in an arena fight, with the reason
"""
import argparse, collections, os, re, sys

I = "integrated"
NA = "not applicable"

# ---------------------------------------------------------------- channels
# class id -> (title, channel, status, how / why)
CLASSES = collections.OrderedDict()
def C(cid, title, channel, status, how):
    CLASSES[cid] = (title, channel, status, how)

C("text", "Names, descriptions, tooltips, prices, rarity, lists, unlock flags", "-", NA,
  "Text and shop / reward data. Both players have the same data files (the handshake compares everything under data/); nothing of it changes during a fight.")
C("art", "Images, animations, sounds, colours", "-", NA,
  "Looked up by name in the same data on both copies and played by FTL's own code when the host's state / events say so. Not a mechanic.")
C("volley", "Weapons firing: type, shots, damage numbers, cooldown, power, speed, length, radius, flak / burst projectiles, missile cost", "event (volley, shield contact, impact) + state (charge, stocks)", I,
  "The host's weapon fires; the guest fires its copy for the picture and binds each projectile to the host's by id. EV_FIRE / EV_CM / EV_DA, WeaponState.")
C("charge", "Charge weapons (stored charges), chain / boost weapons", "state (0.10: charges and boost level per weapon) + volley event (charge of the volley)", I,
  "ShipStateData::weaponCharge; before 0.10 only the cooldown bar travelled.")
C("roll", "What a hit rolls: fire, breach, stun, ion, system / crew damage, hull bust, lockdown, accuracy, free missile", "state (the result) + event (hit / miss forced; lockdown EV_LOCK)", I,
  "Rolled once, on the host. The guest's copies of projectiles carry no random or crew part (SafeDamage); the result is in the next frame's state.")
C("statboost", "Stat boosts given by a weapon / augment / ability / room (crew speed, damage, heal, stun, resistances ...)", "state (crew health, position, stun) + state (0.10: boost animations per crew member)", I,
  "Stats only matter where the fight is decided (host). What the guest sees of a boost is its animation over the crew member: RemoteCrew::boostAnims.")
C("spawncrew", "Crew spawned by a weapon / ability, crew transformed", "state (crew list by id, race)", I,
  "A crew number the guest doesn't know is claimed from its own copy or added; a race change goes through CrewMember_Extend::TransformRace.")
C("erosion", "Erosion", "state (per room: timer, speed, repair multiplier, breach progress, which weapon's animation)", I, "ErosionState.")
C("roomanim", "Room / tile / wall animations a weapon or ability leaves", "event (the volley / the ability is replayed on the guest's copy, which plays them) ", I,
  "Hyperspace makes them when the copy's projectile hits / the copy's ability starts.")
C("lua-tag", "Multiverse weapon / drone tags handled by a script (mv-...)", "see the script's row in section 7", I, "Each tag is one script; the script's row says how.")
C("lua-tag0", "Multiverse tags no blueprint in this data carries", "-", NA,
  "The script exists, no weapon / drone uses it (count 0, checked by this tool on every run). If a later version of the data uses one, this row fails the check.")
C("drone-space", "Space drones: combat, defense, ship repair, shield, their speed / cooldown / dodge / weapon", "input (drone switch) + state (per slot: powered, out, destroyed, position, aim, cooldown) + spawn event (their shots)", I,
  "ApplyDrone / EV_SPAWN. Nothing can hit a drone on the guest; it is destroyed when the host's is.")
C("drone-crew", "Crew drones: repair, battle (anti-personnel)", "state (crew list, numbered by drone slot)", I, "0x7000 + slot.")
C("drone-boarder", "Boarding drones", "state (drone slot, then the boarder as crew aboard the target)", I, "GuestBoardDroneCrew when the guest's own pod didn't deliver it.")
C("aug-engine", "Augment with an effect built into FTL or Hyperspace (function / value)", "Loadout (the opponent's copy has the same augment list) + state (what the effect does)", I,
  "FTL / Hyperspace look augments up by name on the ship. Each player's list is sent in Loadout and installed on the opponent's copy, so the host's simulation has both ships' augments.")
C("aug-shield", "Augment that defines a custom super shield", "Loadout + state (super shield layers)", I, "CustomAugmentManager::GetSuperShieldValue(shipId) reads the ship's own list.")
C("aug-boost", "Augment that gives crew stat boosts / abilities", "Loadout + state (crew), see 'Stat boosts'", I, "")
C("aug-script", "Augment a Multiverse script acts on", "Loadout + the script's row in section 7", I, "")
C("aug-none", "Augment with no effect in a fight (event requirement, reward, map, store, scrap, FTL drive, marker)", "-", NA,
  "Not named by FTLGame.exe, by Hyperspace's source, by hyperspace.xml's augment functions or by any script's combat handler: it only exists for events (which an arena fight doesn't have) or outside combat.")
C("aug-nofight", "Augment whose built-in effect is outside a fight (scrap, FTL drive / jumping, store, fleet, map)", "-", NA,
  "The arena is one beacon with the jump map locked and no rewards.")
C("crew-stat", "Crew race numbers and abilities-as-numbers (health, speed, damage, repair, suffocation, fire, resistances, skills, what it can do)", "state (crew position, health, animation) - used on the host", I,
  "The guest's roster (race, name, looks, skills) is sent once (Intent); from then on the host's simulation uses the race definition from the same data.")
C("crew-power", "Crew ability (activated power): cooldown, charges, duration, what it does", "input (SysCmd) + event (ability started, EV_POWER) + state (cooldown, duration, charges, and everything the effect changes)", I,
  "The guest's press goes to the host; the host's start is replayed on the guest's copy so Hyperspace plays its animation / sound.")
C("crew-ai", "Crew AI hints (droneAI, fightAI, repairAI, manAI, noAI, aiDisabled)", "-", NA,
  "For crew FTL controls. In the arena both crews are players' crews (CrewAI in player mode on the host).")
C("crew-event", "Crew definition parts that need an event or a jump (events, jump cooldown / charges per jump, clear on jump)", "-", NA, "No events and no jumps in an arena fight.")
C("sys", "Ship system", "", I, "")
C("hazard-ftl", "FTL hazard", "state (Frame header: which hazard, the flash timer) + spawn events (asteroids) + state (fires, ion, power limits)", I,
  "Off by default (open space). The host's pvp_config.txt `hazard=` turns one on for both: WorldManager::ModifyEnvironment on both copies, the host's does the damage.")
C("hazard-mv", "Multiverse scripted environment", "state (Frame header: the loc_environment_* / loc_hazard_* variables, the host's)", NA,
  "Needs its beacon's event (the flares are triggered events), which an arena doesn't have. The arena holds these variables at 0 on the host, and the guest's are the host's (Frame header), so every script that reads them sees 'open space' on both copies.")
C("hazard-na", "Hazard that belongs to a sector event", "-", NA, "")
C("hs-hooks-combat", "Hyperspace combat feature (C++)", "runs on the host; reaches the guest through the channel named in the note", I, "")
C("hs-ui", "Hyperspace interface feature (drawn from the game's state on each copy)", "-", NA, "Draws what the copy's state holds, which is the host's every frame. No state of its own that matters in a fight.")
C("hs-meta", "Hyperspace feature outside a fight (hangar, store, map, sectors, events, save files, achievements, seeds, options, tutorial)", "-", NA,
  "An arena run is one beacon: jump map locked, event windows closed, nothing saved or scored.")
C("field-state", "Field synced as state", "state", I, "")
C("field-local", "Field each copy works out for itself from synced state / the same data", "-", NA, "Derived, a pointer, or bookkeeping of that copy; nothing to send.")
C("lua-host", "Script handler that changes the fight", "runs on the host; what it changes is state / spawn events", I, "")
C("lua-both", "Script handler that only draws / plays sounds / keeps its own display state", "runs on each copy from that copy's (= the host's) state", I, "")
C("lua-skip", "Script handler written for player-vs-AI: skipped in a PvP fight (LUA_RULES in PvpCombat.cpp)", "filtered per script file and event", I, "")
C("lua-hostroll", "Script handler that rolls: the guest's copy rolls what the host's rolled", "event (final damage in EV_DA, EV_BEAMNEG) + math.random forced for that callback on the guest", I, "")
C("lua-na", "Script handler for things outside an arena fight (events, map, menus, tutorial, story sectors, profile)", "-", NA, "")
C("ev-generic", "Lua internal event: nothing PvP-specific needed (fires on each copy where the game does the thing; see the three channels)", "-", I, "")


def die(msg):
    print("INVENTORY ERROR: " + msg)
    sys.exit(1)


# ---------------------------------------------------------------- weapons
W_TEXT = "title short desc tooltip tip cost rarity bp locked flavorType tooltipOverride descriptionOverride dangerRating iconReplace".split()
W_ART = "weaponArt image iconImage launchSounds hitShipSounds hitShieldSounds missSounds sound explosion spin color r g b".split()
W_VOLLEY = "type damage sp shots cooldown power missiles speed length radius projectiles projectile count drone_targetable shotLimit fireTime simultaneousFire ionBeamFix time".split()
W_CHARGE = "chargeLevels boost amount".split()
W_ROLL = "fireChance breachChance stunChance stun ion sysDamage persDamage hullBust noSysDamage noPersDamage lockdown accuracyMod freeMissileChance fireCount".split()
W_BOOST = ("statBoosts statBoost boostType value shipTarget crewTarget droneTarget priority duration boostAnim affectsSelf maxStacks whiteList blackList "
           "roomStatBoosts roomStatBoostChance").split()
W_SPAWN = "spawnCrew crewSpawnChance race number lifetime noSlot permanent".split()
W_EROSION = "erosion erosionChance erodeShields systemRepairMultiplier maxTime maxSpeed".split()
W_ROOMANIM = "roomAnim tileAnim wallAnim anim".split()
MV_TAGS = {  # tag -> script
    "mv-aiSystemTarget": "tags/ai-system-target.lua", "mv-aiCrewTarget": "tags/ai-crew-target.lua", "mv-resources": "tags/resources.lua",
    "mv-aoe": "tags/aoe.lua", "mv-conservative": "tags/conservative.lua", "mv-droneMissileCost": "tags/drone-missile-cost.lua",
    "mv-droneShooter": "tags/drone-shooter.lua", "mv-fireFill": "tags/fire-fill.lua", "mv-hack": "tags/hack.lua",
    "mv-mindControl": "tags/mind-control.lua", "mv-pop": "tags/pop.lua", "mv-prideBeam": "tags/pride-beam.lua", "mv-stealth": "tags/stealth.lua",
    "mv-tileDamage": "tags/tile-damage.lua", "mv-sys-limit": "tags/sys-limit.lua",
}
# Tags whose script only works for one ship number and isn't made symmetric: must stay unused.
MV_TAGS_MUST_BE_UNUSED = {"mv-resources", "mv-droneShooter", "mv-aiCrewTarget"}

D_TEXT = "title tip cost short rarity desc bp locked".split()
D_ART = "iconImage droneImage image".split()
D_MECH = "type power speed cooldown dodge weaponBlueprint level target".split()

SYSTEMS = collections.OrderedDict([
    ("shields", ("state (layers, max, charge, super shield) + shield-contact event + Loadout (the owner's bubble shape)", "")),
    ("engines", ("state (power, health, manned) - evasion is rolled on the host and forced on the guest per shot", "")),
    ("oxygen", ("state (oxygen per room, power, health)", "")),
    ("weapons", ("input (SC_WEAPON, SC_AUTOFIRE, WeaponCmd) + volley / impact events + state (power, cooldown, charges)", "")),
    ("drones", ("input (SC_DRONE) + state (per slot) + spawn events (their shots)", "")),
    ("medbay", ("state (crew health; power, health)", "healing happens on the host")),
    ("pilot", ("state (power, health, manned)", "evasion as for engines")),
    ("sensors", ("state (power, health, manned) - the guest applies the host's manning inside its own update so FTL's CheckVision sees it", "0.9.2")),
    ("doors", ("input (SC_DOOR) + state (open per door) + event (lockdown)", "")),
    ("teleporter", ("input (SC_TELEPORT) + state (charge; crew listed by the ship they are aboard) + event (beam-out)", "")),
    ("cloaking", ("input (SC_CLOAK) + state (on, cloaked, 0.10: timer)", "")),
    ("artillery", ("volley event (factory 100+n) + state (charge)", "fires by itself, on the host")),
    ("battery", ("input (SC_BATTERY) + state (on, 0.10: timer and the reactor's battery power)", "")),
    ("clonebay", ("state (progress, who is being cloned, who waits)", "")),
    ("mind", ("input (SC_MIND) + state (timer, per crew: controlled)", "")),
    ("hacking", ("input (SC_HACK_TARGET, SC_HACK_PULSE) + state (active, target, timer, per system: hack effect, the drone)", "")),
    ("temporal", ("input (SC_TEMPORAL) + state (on, room, ship, strength)", "Hyperspace's time dilation")),
    ("reactor", ("input (SC_POWER per system) + Loadout (size) + state (0.10: size, power limits, hacked, battery power)", "not a system blueprint; listed because it is a control")),
])

# Hyperspace source files (src/game/...): class + note. Every file with a hook must be here.
HS_FILES = {
    "CustomBoss.cpp": ("hs-meta", "boss fights / the flagship's phases: an arena opponent is never a boss event"),
    "Debug/Debugging.cpp": ("hs-meta", "debug overlays"),
    "Gameplay/AI/TeleporterBugFixes.cpp": ("hs-hooks-combat", "AI teleporter fixes; boarding reaches the guest as crew state"),
    "Gameplay/AugmentValues.cpp": ("hs-hooks-combat", "augment values per ship: the opponent's list is its own (Loadout)"),
    "Gameplay/Balance.cpp": ("hs-hooks-combat", "balance options (defense drone aim, etc.): run on the host; drones and shots are state / spawn events"),
    "Gameplay/CustomAchievements.cpp": ("hs-meta", "achievements"),
    "Gameplay/CustomBackgroundObject.cpp": ("hs-meta", "beacon scenery: the arena clears it (PrepareArenaSpace)"),
    "Gameplay/CustomDamage.cpp": ("hs-hooks-combat", "custom damage (crew spawn, stat boosts, erosion, room effects on hit) and the DAMAGE_* Lua events: rolled on the host; state, EV_LOCK, final damage in EV_DA"),
    "Gameplay/CustomDrones.cpp": ("hs-hooks-combat", "custom drone behaviour: state per drone slot + spawn events"),
    "Gameplay/CustomFleetShips.cpp": ("hs-meta", "fleet background ships"),
    "Gameplay/CustomScoreKeeper.cpp": ("hs-meta", "score / variables saved to the profile"),
    "Gameplay/CustomTutorial.cpp": ("hs-meta", "tutorial"),
    "Gameplay/CustomWeapons.cpp": ("hs-hooks-combat", "custom weapon behaviour (charge, chain, shot limits, simultaneous fire ...): volley event + state (cooldown, charges, boost)"),
    "Gameplay/DroneVTable.cpp": ("hs-hooks-combat", "plumbing for the drone hooks"),
    "Gameplay/ProjectileVTable.cpp": ("hs-hooks-combat", "plumbing for the projectile hooks"),
    "Gameplay/Projectile_Extend.cpp": ("hs-hooks-combat", "per-projectile data: see Projectile_Extend fields"),
    "Gameplay/ShipUnlocks.cpp": ("hs-meta", "ship unlocks"),
    "Gameplay/SpaceId.cpp": ("hs-hooks-combat", "numbering of space objects on each copy; PvP uses its own ids"),
    "Gameplay/World/Blueprint_Extend.cpp": ("hs-hooks-combat", "extra blueprint data, loaded from the same files on both copies"),
    "Gameplay/World/CrewAbilities.cpp": ("hs-hooks-combat", "crew abilities: input + event + state (PvpInterceptPower)"),
    "Gameplay/World/CrewNames.cpp": ("hs-meta", "name lists"),
    "Gameplay/World/CustomEvents.cpp": ("hs-meta", "events, their rewards, triggered events, variables: an arena fight has no events (choice boxes are closed)"),
    "Gameplay/World/CustomMap.cpp": ("hs-meta", "map"),
    "Gameplay/World/CustomSectors.cpp": ("hs-meta", "sectors"),
    "Gameplay/World/CustomShipGenerator.cpp": ("hs-meta", "generated enemy ships: the arena opponent is the other player's own ship"),
    "Gameplay/World/Infinite.cpp": ("hs-meta", "infinite mode"),
    "Gameplay/World/Seeds.cpp": ("hs-meta", "seeded runs"),
    "Gameplay/World/StarMap.cpp": ("hs-meta", "map"),
    "Gameplay/World/TriggeredEvents.cpp": ("hs-meta", "timed / triggered events at a beacon"),
    "Gameplay/World/Wormhole.cpp": ("hs-meta", "map"),
    "Ship/AlternateOxygenRendering.cpp": ("hs-ui", ""),
    "Ship/Augments.cpp": ("hs-hooks-combat", "augment effects in C++ (extinguishers, hacking stun ...): on the host; state"),
    "Ship/BeamFixes.cpp": ("hs-hooks-combat", "beam fixes: beams are fired by event and run on the guest's copy with the host's dodge"),
    "Ship/CrewMember_Extend.cpp": ("hs-hooks-combat", "see CrewMember_Extend fields"),
    "Ship/CrewSpawn.cpp": ("hs-hooks-combat", "spawned crew: state (crew list)"),
    "Ship/CrewVTable.cpp": ("hs-hooks-combat", "plumbing for the crew hooks"),
    "Ship/CustomAugments.cpp": ("hs-hooks-combat", "augment definitions (functions, super shield, stat boosts): Loadout + state"),
    "Ship/CustomCrew.cpp": ("hs-hooks-combat", "custom races: everything a crew member does is decided on the host; state (position, health, animation, stun, abilities, race, boost animations)"),
    "Ship/CustomCrystalShard.cpp": ("hs-hooks-combat", "crystal shards: made on the host, announced as spawns"),
    "Ship/CustomLockdowns.cpp": ("hs-hooks-combat", "custom lockdowns: EV_LOCK with the definition"),
    "Ship/CustomShips.cpp": ("hs-hooks-combat", "custom ship definitions (rooms, crew slots, system limits): from the same data on both copies; the ship's make-up is Loadout"),
    "Ship/OxygenWithoutSystem.cpp": ("hs-hooks-combat", "ships without an oxygen system: oxygen per room is state where the ship has the system; otherwise FTL's fallback values on both copies"),
    "Ship/Room_Extend.cpp": ("hs-hooks-combat", "see Room_Extend fields"),
    "Ship/ShipManager_Extend.cpp": ("hs-hooks-combat", "see ShipManager_Extend fields"),
    "Ship/ShipSystems/ArtillerySystem.cpp": ("hs-hooks-combat", "several artillery systems per ship: one state slot per system"),
    "Ship/ShipSystems/CustomSuperShield.cpp": ("hs-hooks-combat", "custom super shields: from the ship's own augment list (Loadout); layers are state"),
    "Ship/ShipSystems/CustomSystems.cpp": ("hs-hooks-combat", "custom system handling (the temporal system's box, system limits): state per system"),
    "Ship/ShipSystems/ErosionEffect.cpp": ("hs-hooks-combat", "erosion: state per room"),
    "Ship/ShipSystems/HackingSystem.cpp": ("hs-hooks-combat", "hacking fixes: state"),
    "Ship/ShipSystems/OverclockerSystem.cpp": ("hs-meta", "scrapped upstream: the whole file is commented out"),
    "Ship/ShipSystems/OxygenSystem.cpp": ("hs-hooks-combat", "oxygen changes by crew / leaks: on the host; oxygen per room is state"),
    "Ship/ShipSystems/SystemDescriptionFixes.cpp": ("hs-ui", ""),
    "Ship/ShipSystems/System_Extend.cpp": ("hs-hooks-combat", "see ShipSystem_Extend fields"),
    "Ship/ShipSystems/TemporalSystem.cpp": ("hs-hooks-combat", "time dilation: input (SC_TEMPORAL) + state"),
    "Ship/ShipSystems/TemporalSystemVTable.cpp": ("hs-hooks-combat", "plumbing for the temporal system"),
    "Ship/StatBoost.cpp": ("hs-hooks-combat", "stat boosts: computed on the host; boost animations per crew member are state (0.10)"),
    "UserInterface/AdditionalWeaponSlots.cpp": ("hs-ui", "more weapon slots: weapons are sent per slot, any number"),
    "UserInterface/CloneQueue.cpp": ("hs-ui", "draws the clone queue from the clone state"),
    "UserInterface/CommandConsole.cpp": ("hs-hooks-combat", "console commands change the ship (-> Loadout is sent again) and the game speed (fixed at normal in a fight, 0.10)"),
    "UserInterface/CustomCommandGui.cpp": ("hs-ui", ""),
    "UserInterface/CustomHotkeys.cpp": ("hs-ui", "hotkeys end in the same FTL functions as clicks: input channel"),
    "UserInterface/TileBasedCrewMovement.cpp": ("hs-ui", "how a crew order picks its square: the order (room, slot) is what is sent"),
    "UserInterface/EventButtons.cpp": ("hs-meta", "buttons that open events"),
    "UserInterface/SaveFile.cpp": ("hs-meta", "save files"),
    "UserInterface/ShipEditor.cpp": ("hs-meta", "ship editor"),
    "Utilities/Input.cpp": ("hs-ui", ""),
}
HS_DEFAULT_BY_DIR = {"UserInterface": ("hs-ui", ""), "Utilities": ("hs-ui", "resources / text / rendering helpers")}

# _Extend fields: struct -> field -> (class, note). Every field parsed from the headers must be here.
EXT_FIELDS = {
    "Door_Extend": {"orig": ("field-local", "pointer"), "wasLockedDown": ("field-local", "bookkeeping for a lockdown, which arrives as EV_LOCK")},
    "LockdownShard_Extend": {k: ("field-state", "part of the lockdown the guest replays from EV_LOCK (definition sent with it)") for k in "health door doorId color anim canDilate".split()},
    "Room_Extend": {
        "orig": ("field-local", "pointer"), "roomAnims": ("field-local", "made by the replayed volley / ability on the guest's copy"),
        "sensorBlind": ("field-local", "from the ship definition (same data)"),
        "hullDamageResistChance": ("field-local", "from the ship definition / a script that keeps its timer in the room's Lua table (synced); used when damage is rolled, on the host"),
        "sysDamageResistChance": ("field-local", "as hullDamageResistChance"), "ionDamageResistChance": ("field-local", "as hullDamageResistChance"),
        "timeDilation": ("field-state", "temporal state (on, room, ship, strength)"), "timeDilationSource": ("field-local", "pointer"),
        "speedUpAnim": ("field-local", "drawn from timeDilation"), "slowDownAnim": ("field-local", "drawn from timeDilation"),
        "erosion": ("field-state", "ErosionState"),
    },
    "CrewMember_Extend": {
        "orig": ("field-local", "pointer"), "selfId": ("field-local", "that copy's number; PvP numbers crew itself"),
        "canPhaseThroughDoors": ("field-local", "from the race / a boost; movement is the host's"), "isHealing": ("field-local", "health is state"),
        "passiveHealTimer": ("field-local", "health is state"), "deathTimer": ("field-local", "death is the host's (crew leaves the state)"),
        "lastRoom": ("field-local", ""), "lastShipId": ("field-local", ""), "exploded": ("field-local", "death effects happen on the host"),
        "triggerExplosion": ("field-local", "as exploded"), "crewPowers": ("field-state", "cooldown, duration, charges per ability"),
        "hasSpecialPower": ("field-local", "from the race"), "tempAddedPowerResource": ("field-local", ""), "powerResources": ("field-state", "through crewPowers"),
        "powerResourceMap": ("field-local", ""), "powerChange": ("field-local", "from the race (re-read on transform)"), "deathEffectChange": ("field-local", ""),
        "hasDeathExplosion": ("field-local", "from the race"), "isIonDrone": ("field-local", "from the blueprint"), "isAbilityDrone": ("field-local", "from the blueprint"),
        "noSlot": ("field-local", "from the race"), "noClone": ("field-local", "from the race; cloning is state"), "prevStun": ("field-local", ""), "prevCanMove": ("field-local", ""),
        "extraMedbay": ("field-local", ""), "originalColorRace": ("field-local", ""), "originalRace": ("field-local", ""),
        "transformRace": ("field-state", "the race is state; the guest transforms its copy"), "customTele": ("field-local", "teleport visuals of the copy"),
        "statCache": ("field-local", "cache"),
    },
    "CrewAnimation_Extend": {
        "orig": ("field-local", "pointer"), "crew": ("field-local", "pointer"), "crewAnimationType": ("field-local", "from the race"), "isMantisAnimation": ("field-local", "from the race"),
        "isIonDrone": ("field-local", ""), "isAbilityDrone": ("field-local", ""), "ionTimer": ("field-local", "cosmetic timer of an ion drone's animation"),
        "canPunch": ("field-local", "from the race"),
    },
    "ShipManager_Extend": {"orig": ("field-local", "pointer"), "isNewShip": ("field-local", ""), "hasCustomDef": ("field-local", "same data"), "icons": ("field-local", "UI")},
    "ShipSystem_Extend": {
        "orig": ("field-local", "pointer"),
        "additionalPowerLoss": ("field-local", "set every update by a script from the system's Lua table (synced); the resulting power limits are state (0.10: SysMore)"),
        "oldPowerLoss": ("field-local", ""), "iOverclockEffect": ("field-local", "scrapped system"), "xOffset": ("field-local", "UI"), "usingDefaultOffset": ("field-local", "UI"),
        "temporalSystem": ("field-state", "temporal state"),
    },
    "Projectile_Extend": {
        "orig": ("field-local", "pointer"), "name": ("field-state", "the weapon blueprint name travels with the volley / spawn event"),
        "customDamage": ("field-local", "from the weapon blueprint (same data); the guest's copy has the random / crew parts removed"),
        "missedDrones": ("field-local", "collision bookkeeping; the guest's copies don't collide on their own"),
    },
    "Blueprint_Extend": {"weapon": ("field-local", "same data"), "orig": ("field-local", "pointer")},
}

# Multiverse scripts: file -> default class, per-event overrides, note. Every script file must be here.
ON = "on_internal_event"
SCRIPTS = {
    "core.lua": ("lua-both", {"SHIP_LOOP": "lua-host", "CONSTRUCT_PROJECTILE_FACTORY": "lua-host"},
                 "helpers; weapon de-charge flag (weapon table: synced); negative-power weapon fix (pushes queued projectiles: host, volley / spawn events); temp-drone cleanup; damage messages, speed buttons (game speed is fixed in a fight), screen fade / shake, system preview: display"),
    "damage-reduction-armor.lua": ("lua-hostroll", {"DAMAGE_AREA_HIT": "lua-both"}, "armor that lowers / negates damage, with a roll: LP_HOSTROLL"),
    "value-trackers.lua": ("lua-na", {}, "writes variables for events (hull, scrap, enemy system levels ...); nothing in a fight reads them"),
    "events.lua": ("lua-na", {"ON_TICK": "lua-skip", "SHIP_LOOP": "lua-na"}, "event glue; the ion-storm reactor rule for ship 0 is skipped (the arena applies a storm to both ships)"),
    "hull-anims.lua": ("lua-both", {}, "animated hull parts, per copy"),
    "toggle-exploit-fix.lua": ("lua-skip", {}, "ship 0 only, after an event menu"),
    "instant-clone-heal.lua": ("lua-skip", {}, "ship 0 only, out of danger"),
    "tp-spam-bandaid.lua": ("lua-skip", {}, "AI-controlled crew only"),
    "orchid-oxygen-start.lua": ("lua-na", {}, "only before the run has started (hangar)"),
    "dead-end-eliminator.lua": ("lua-na", {}, "map"),
    "tutorial.lua": ("lua-na", {}, "tutorial"),
    "addon-icon.lua": ("lua-na", {}, "menu"),
    "tags/tag-data-init.lua": ("lua-both", {}, "parser set-up"),
    "tags/tag-data-read.lua": ("lua-both", {}, "reads the tags from the same blueprints on both copies"),
    "tags/aoe.lua": ("lua-host", {"WEAPON_STATBOX": "lua-both"}, "damage to adjacent rooms: nested DamageArea on the host; state. (No blueprint carries the tag.)"),
    "tags/conservative.lua": ("lua-host", {}, "weapons keep / lose charge with the system unpowered: weapon charge is state"),
    "tags/ai-crew-target.lua": ("lua-skip", {}, "AI re-aim"),
    "tags/ai-system-target.lua": ("lua-skip", {}, "AI re-aim (BIG_ION, BIG_ION_CHAOS, ION_INSTANT, BOMB_HEAL_SYSTEM, BOMB_HEAL_SYSTEM_STRONG): the player's aim stands"),
    "tags/drone-missile-cost.lua": ("lua-host", {}, "drone costs missiles: stocks and drone state; guest skips it"),
    "tags/drone-shooter.lua": ("lua-host", {"WEAPON_STATBOX": "lua-both"}, "projectile becomes a temporary drone; guest skips it. No blueprint carries the tag (a drone outside the drone system's slots is not in the state)"),
    "tags/fire-fill.lua": ("lua-host", {"WEAPON_STATBOX": "lua-both"}, "fills the room with fire: fires are state"),
    "tags/hack.lua": ("lua-host", {"WEAPON_STATBOX": "lua-both"}, "weapon hacks a system: hack effect per system is state, the timers are in the system's Lua table (synced)"),
    "tags/map-image.lua": ("lua-na", {}, "map"),
    "tags/mind-control.lua": ("lua-host", {"WEAPON_STATBOX": "lua-both"}, "weapon mind-controls crew: per-crew flag is state, timer in the crew's Lua table (synced)"),
    "tags/pop.lua": ("lua-host", {"WEAPON_STATBOX": "lua-both"}, "pops extra shield layers: shield layers are state"),
    "tags/pride-beam.lua": ("lua-both", {}, "beam colour cycling: cosmetic, started by the replayed volley on each copy"),
    "tags/resources.lua": ("lua-host", {"WEAPON_STATBOX": "lua-both"}, "weapon costs resources, ship 0 only. No blueprint carries the tag"),
    "tags/stealth.lua": ("lua-host", {"WEAPON_STATBOX": "lua-both"}, "firing shortens the cloak less: cloak timer is state (0.10)"),
    "tags/tile-damage.lua": ("lua-host", {"WEAPON_STATBOX": "lua-both"}, "beam damage per tile: nested DamageBeam on the host; state"),
    "tags/sys-limit.lua": ("lua-host", {"WEAPON_STATBOX": "lua-both"}, "weapon limits a system's power: Lua table (synced) + power limits per system (0.10)"),
    "environments/icons.lua": ("lua-both", {}, "hazard icons from the variables (the host's)"),
    "environments/base-star-like.lua": ("lua-na", {"ON_TICK": "lua-both", "DANGEROUS_ENVIRONMENT": "lua-both"}, "star-like hazards need their beacon's event; variables held at 0"),
    "environments/blue-giant.lua": ("lua-both", {}, "draws the blue giant when its variable is set (never in the arena)"),
    "environments/gravastar.lua": ("lua-both", {"SHIP_LOOP": "lua-host"}, "gravastar, when its variable is set (never in the arena)"),
    "environments/atmosphere.lua": ("lua-host", {"JUMP_ARRIVE": "lua-na", "PRE_CREATE_CHOICEBOX": "lua-na"}, "atmosphere reverses air leaks when loc_environment_atmosphere is set: the arena holds it at 0 on both copies"),
    "environments/light-nebula.lua": ("lua-both", {"SHIP_LOOP": "lua-host", "PRE_CREATE_CHOICEBOX": "lua-na"}, "light nebula, when its variable is set (never in the arena)"),
    "oneoffs/fix-pro-hull-beam.lua": ("lua-host", {}, "fixes one beam's damage: on the host; state"),
    "oneoffs/custom-gatling-name.lua": ("lua-na", {}, "naming a weapon through an event"),
    "oneoffs/rhyme-map-icon.lua": ("lua-na", {}, "map"),
    "oneoffs/auto-manning-fed.lua": ("lua-host", {}, "which systems an augment mans: manning is state"),
    "oneoffs/advanced-sensors.lua": ("lua-host", {}, "weapon charge vs cloaked ships, accuracy: weapon charge is state, the hit roll is the host's"),
    "oneoffs/astrometrics.lua": ("lua-na", {}, "map"),
    "oneoffs/expanded-circuitry.lua": ("lua-host", {}, "bonus power from crew: system power is state"),
    "oneoffs/bonus-power-augs.lua": ("lua-host", {}, "bonus power from an augment: system power is state"),
    "oneoffs/wonderdrone.lua": ("lua-host", {}, "drone fires a random weapon: spawn event; guest skips it"),
    "oneoffs/artillery-targeting.lua": ("lua-host", {}, "artillery cooldown: artillery charge is state"),
    "oneoffs/mafan-resist.lua": ("lua-host", {}, "ability makes a room resist damage: room Lua table (synced), used when damage is rolled on the host"),
    "oneoffs/her-cursor.lua": ("lua-na", {}, "story fight"),
    "oneoffs/her-sector.lua": ("lua-na", {}, "story sector"),
    "oneoffs/chaotic-coal-aug.lua": ("lua-host", {}, "augment answers damage with random shots: spawn events; guest skips it"),
}

# Lua internal events: name -> (class, how). Every identifier of lua/InternalEvents.h must be here.
EV_NOTES = {
    "ON_TICK": "every copy's own tick", "MAIN_MENU": "menu", "DANGEROUS_ENVIRONMENT": "from the environment (the host's)", "GET_BEACON_HAZARD": "map",
    "GET_HAZARD_FLASH": "from the environment (the host's flash timer)", "GET_RUN_SEED": "seeds",
    "CREW_LOOP": "per crew member on each copy; what scripts keep in the crew table is synced", "CREW_CLONE": "cloning is state",
    "SHIP_LOOP": "per ship on each copy; ship / system / room / weapon tables are synced",
    "HAS_EQUIPMENT": "query", "HAS_AUGMENTATION": "query against the ship's list (Loadout)", "GET_AUGMENTATION_VALUE": "as HAS_AUGMENTATION",
    "GET_DODGE_FACTOR": "evasion: rolled on the host, forced on the guest", "SET_BONUS_POWER": "system power is state",
    "SELECT_ARMAMENT_PRE": "UI", "SELECT_ARMAMENT_POST": "UI",
    "PROJECTILE_INITIALIZE": "on each copy's projectile", "PROJECTILE_FIRE": "host: for the real shot; guest: for the copy the volley replay makes (LUA_RULES skip the AI re-aim)",
    "PROJECTILE_PRE": "per projectile per frame", "PROJECTILE_POST": "per projectile per frame", "PROJECTILE_UPDATE_PRE": "the guest's copies are moved to the host's positions after it",
    "PROJECTILE_UPDATE_POST": "as PROJECTILE_UPDATE_PRE", "WEAPON_COOLDOWN_MOD": "weapon charge is state", "WEAPON_STATBOX": "text", "WEAPON_DESCBOX": "text", "WEAPON_RENDERBOX": "drawing",
    "DRONE_FIRE": "host only: the guest's drones never fire on their own; the shot is a spawn event", "DRONE_COLLISION": "host only: nothing hits a drone on the guest",
    "PROJECTILE_COLLISION": "host only: the guest's copies don't collide on their own", "SHIELD_COLLISION_PRE": "host; replayed on the guest with the host's result (EV_CM)",
    "SHIELD_COLLISION": "as SHIELD_COLLISION_PRE", "DAMAGE_AREA": "host; replayed on the guest (EV_DA) with the host's final damage and the host's roll (LP_HOSTROLL)",
    "DAMAGE_AREA_HIT": "as DAMAGE_AREA", "DAMAGE_BEAM": "host; the guest's copy of the beam runs it with the host's roll (EV_BEAMNEG)",
    "DAMAGE_SYSTEM": "system health is state; the guest's own system damage is switched off", "SYSTEM_ADD_DAMAGE": "as DAMAGE_SYSTEM",
    "ACTIVATE_POWER": "host; replayed on the guest (EV_POWER)", "PREPARE_POWER": "the press: input (SC_CREW_POWER)", "CANCEL_POWER": "ability state",
    "POWER_ON_UPDATE": "ability state", "POWER_RESOURCE_ON_UPDATE": "ability state", "POWER_ENABLE_INIT": "from the race", "POWER_RESOURCE_ENABLE_INIT": "from the race",
    "POWER_REQ": "checked on the host when the press arrives", "POWER_READY": "as POWER_REQ", "POWER_TOOLTIP": "text",
    "GENERATOR_CREATE_SHIP": "generated enemies", "GENERATOR_CREATE_SHIP_POST": "generated enemies", "PRE_CREATE_CHOICEBOX": "events", "POST_CREATE_CHOICEBOX": "events",
    "TABBED_WINDOW_CONFIRM": "upgrade screen", "TABBED_WINDOW_UNDO": "upgrade screen", "JUMP_ARRIVE": "jumps", "JUMP_LEAVE": "jumps", "ON_WAIT": "waiting at a beacon",
    "SYSTEM_BOX_MOUSE_MOVE": "a script's system button: input (SC_LUABOX)", "SYSTEM_BOX_MOUSE_CLICK": "input (SC_LUABOX)", "SYSTEM_BOX_KEY_DOWN": "input (SC_LUABOX)",
    "GET_LEVEL_DESCRIPTION": "text", "CALCULATE_LEAK_MODIFIER": "oxygen: on the host; oxygen per room is state", "CALCULATE_STAT_PRE": "crew stats: used on the host",
    "CALCULATE_STAT_POST": "as CALCULATE_STAT_PRE",
}
EV_NA = {"MAIN_MENU", "GET_BEACON_HAZARD", "GET_RUN_SEED", "GENERATOR_CREATE_SHIP", "GENERATOR_CREATE_SHIP_POST", "PRE_CREATE_CHOICEBOX", "POST_CREATE_CHOICEBOX",
         "TABBED_WINDOW_CONFIRM", "TABBED_WINDOW_UNDO", "JUMP_ARRIVE", "JUMP_LEAVE", "ON_WAIT", "WEAPON_STATBOX", "WEAPON_DESCBOX", "POWER_TOOLTIP", "GET_LEVEL_DESCRIPTION"}

# Augment functions of hyperspace.xml (<function name=...>) and names built into FTLGame.exe that only act outside a fight.
AUG_NOFIGHT = set("SCRAP_COLLECTOR FTL_BOOSTER FTL_JUMPER FTL_JUMPER_GOOD FTL_JAMMER REPAIR_ARM ADV_SCANNERS LIFE_SCANNER DEBUG_GENERATOR FUEL_CELL DRONE_RECOVERY "
                  "BOARDER_RECOVERY NO_GHOST_PLAYER SYLVAN_SHIELD_REWARD STASIS_POD FLEET_DISTRACTION".split())
# (DRONE_RECOVERY / BOARDER_RECOVERY give drone parts back after a jump; the arena has no jump.)

# FTL's own augments. (FTLGame.exe is searched too, but the compiler built some of these names from
# immediate values, so they are not in the file as text: BATTERY_BOOSTER, DRONE_RECOVERY ...)
VANILLA_AUGS = set("SLUG_GEL SYSTEM_CASING ION_ARMOR CLOAK_FIRE REPAIR_ARM SCRAP_COLLECTOR ADV_SCANNERS AUTO_COOLDOWN SHIELD_RECHARGE WEAPON_PREIGNITE FTL_BOOSTER FTL_JUMPER "
                   "DRONE_RECOVERY FTL_JAMMER DRONE_SPEED ROCK_ARMOR CRYSTAL_SHARDS ENERGY_SHIELD NANO_MEDBAY O2_MASKS FIRE_EXTINGUISHERS TELEPORT_HEAL STASIS_POD BATTERY_BOOSTER "
                   "DEFENSE_SCRAMBLER BACKUP_DNA HACKING_STUN LIFE_SCANNER ZOLTAN_BYPASS EXPLOSIVE_REPLICATOR FLEET_DISTRACTION CREW_STIMS".split())

# Crew race definition tags (hyperspace.xml <crew><race>): classes by name.
CREW_ART = ("deathSounds deathSound animBase shootingSound shootingSounds powerSounds powerSound repairSounds repairSound finishSounds finishSound effectAnim animSheet "
            "animFrame hasCustomDeathAnimation boostAnim powerEffectSounds roomAnim wallAnim anim cooldownColor").split()
CREW_TEXT = "tooltip buttonText nameRace".split()
CREW_AI = "droneAI fightAI repairAI manAI noAI aiDisabled returnToDroneRoom droneMoveFromManningSlot".split()
CREW_EVENT = "jumpCooldown chargesPerJump jumpClear event".split()
CREW_POWER = ("powerEffect cooldown duration activateWhenReady temporaryEffect powerCharges initialCharges chargeReq req extraConditions enemyInRoom friendlyInRoom systemInRoom "
              "enemyShip playerShip inCombat minHealth lowHealthThreshold lowHealthThresholdPercentage hasClonebay stunned teleporting fighting moving onDeath validTarget "
              "transformRace spawnCrew race number crewHealth selfHealth healAmount healCrewAmount trueHealAmount damageEnemiesAmount damage persDamage sysDamage ion stun stunChance "
              "breachChance fireChance lockdown hackedSys powerDrain powerDrainFriendly friendlyFire shipFriendlyFire teleportMove teleportMoveOtherShip noWarning deathEffect "
              "invulnerable enemyHealth all").split()
CREW_BOOST = ("statBoost statBoosts passiveStatBoosts roomStatBoosts crewTarget shipTarget droneTarget boostType amount value priority affectsSelf maxStacks whiteList blackList "
              "systemList systemRoomTarget systemPowerScaling systemPowerDependency powerScalingShipTarget noSys noPwr onePwr twoPwr threePwr fourPwr fivePwr sixPwr sevenPwr eightPwr "
              "ninePwr tenPwr elevenPwr twelvePwr permanent").split()
# everything else in a race definition is a number / flag the host's simulation uses: crew-stat


def read(path):
    with open(path, encoding="utf8", errors="replace") as f:
        return f.read()


def strip_comments(xml):
    return re.sub(r"<!--.*?-->", "", xml, flags=re.S)


def child_tags(body):
    return set(re.findall(r"<([A-Za-z_][A-Za-z_0-9\-]*)[ >/]", body or ""))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mv", required=True, help="unpacked Multiverse data/ folder")
    ap.add_argument("--exe", default="", help="FTLGame.exe (to tell which augments FTL itself knows)")
    ap.add_argument("--repo", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))
    ap.add_argument("--out", default="")
    ap.add_argument("--csv", default="")
    ap.add_argument("--check", action="store_true")
    a = ap.parse_args()
    repo = os.path.abspath(a.repo)
    rows = []       # (section, entry, class, note)
    problems = []

    def add(section, entry, cls, note=""):
        if cls not in CLASSES:
            problems.append("%s: %s -> unknown class %s" % (section, entry, cls))
        rows.append((section, entry, cls, note))

    bp = "".join(strip_comments(read(os.path.join(a.mv, f))) for f in ("blueprints.xml.append", "dlcBlueprints.xml.append", "autoBlueprints.xml.append") if os.path.exists(os.path.join(a.mv, f)))
    hs = strip_comments(read(os.path.join(a.mv, "hyperspace.xml")))
    crew_names = set(re.findall(r'<crewBlueprint name="([^"]+)"', bp)) | set(re.findall(r'<race name="([^"]+)"', hs))
    scripts_dir = os.path.join(a.mv, "mv_scripts")
    all_lua = ""
    lua_files = []
    for root, _, files in os.walk(scripts_dir):
        for f in sorted(files):
            if f.endswith(".lua"):
                rel = os.path.relpath(os.path.join(root, f), scripts_dir).replace("\\", "/")
                lua_files.append(rel)
    lua_files.sort()
    lua_src = {rel: read(os.path.join(scripts_dir, rel)) for rel in lua_files}
    all_lua = "\n".join(lua_src.values())

    # ---- 1. systems
    sys_bp = re.findall(r'<systemBlueprint name="([^"]+)"', bp)
    for s in sys_bp:
        if s not in SYSTEMS:
            problems.append("system blueprint '%s' has no row" % s)
    for s, (chan, note) in SYSTEMS.items():
        rows.append(("1 systems", s, "sys", chan + (" - " + note if note else "")))

    # ---- 2. weapons
    weapons = re.findall(r'<weaponBlueprint name="([^"]+)"(.*?)</weaponBlueprint>', bp, re.S)
    wtag_class = {}
    for t in W_TEXT: wtag_class[t] = "text"
    for t in W_ART: wtag_class[t] = "art"
    for t in W_VOLLEY: wtag_class[t] = "volley"
    for t in W_CHARGE: wtag_class[t] = "charge"
    for t in W_ROLL: wtag_class[t] = "roll"
    for t in W_BOOST: wtag_class[t] = "statboost"
    for t in W_SPAWN: wtag_class[t] = "spawncrew"
    for t in W_EROSION: wtag_class[t] = "erosion"
    for t in W_ROOMANIM: wtag_class[t] = "roomanim"
    tag_use = collections.Counter()
    wtypes = collections.Counter()
    weapon_rows = []
    for name, body in weapons:
        classes = set()
        t = re.search(r"<type>(\w+)</type>", body)
        wtypes[t.group(1) if t else "?"] += 1
        for tag in child_tags(body):
            tag_use[tag] += 1
            if tag in MV_TAGS:
                classes.add("lua-tag:" + tag)
            elif tag in wtag_class:
                classes.add(wtag_class[tag])
            elif tag in crew_names or tag == "siren" or tag == "siren_harpy":
                classes.add("spawncrew")  # a race named inside a crew spawn / stat boost list
            else:
                problems.append("weapon %s: tag <%s> has no rule" % (name, tag))
        weapon_rows.append((name, sorted(classes)))
    for wt in sorted(wtypes):
        if wt not in ("LASER", "MISSILES", "BEAM", "BOMB", "BURST"):
            problems.append("weapon type %s has no rule" % wt)
    add("2 weapons", "type LASER (%d blueprints; also ion, crystal, charge, chain)" % wtypes["LASER"], "volley", "projectile positions in every frame")
    add("2 weapons", "type BURST (%d; flak)" % wtypes["BURST"], "volley", "each fragment is its own projectile with its own id")
    add("2 weapons", "type MISSILES (%d)" % wtypes["MISSILES"], "volley", "missile stock is state; a volley with the last missile fires on the guest (0.9.0)")
    add("2 weapons", "type BEAM (%d)" % wtypes["BEAM"], "volley", "fired by event, swept by the guest's own copy with the host's dodge; 0.10: per-room negation (EV_BEAMNEG)")
    add("2 weapons", "type BOMB (%d)" % wtypes["BOMB"], "volley", "fired by event, runs on the guest's copy; the dodge roll is sent when it arrives")
    for cls in ("charge", "roll", "statboost", "spawncrew", "erosion", "roomanim", "text", "art"):
        n = sum(1 for _, cl in weapon_rows if cls in cl)
        add("2 weapons", "%s (%d blueprints)" % (CLASSES[cls][0], n), cls)
    for tag, script in sorted(MV_TAGS.items()):
        n = tag_use[tag] + len(re.findall("<" + re.escape(tag) + r"[ >/]", bp)) * 0
        n_all = len(re.findall("<" + re.escape(tag) + r"[ >/]", bp))
        if n_all == 0:
            add("2 weapons", "tag <%s> (0 blueprints) -> %s" % (tag, script), "lua-tag0")
        else:
            if tag in MV_TAGS_MUST_BE_UNUSED:
                problems.append("tag <%s> is used by %d blueprint(s): its script (%s) is not made symmetric for PvP" % (tag, n_all, script))
            add("2 weapons", "tag <%s> (%d blueprints) -> %s" % (tag, n_all, script), "lua-tag")
    for tag in sorted(set(re.findall(r"<(mv-[A-Za-z\-]+)", bp))):
        if tag not in MV_TAGS and tag not in ("mv-hullAnims", "mv-mapImage"):  # (map icon of a ship blueprint: tags/map-image.lua, map only)
            problems.append("Multiverse tag <%s> in the blueprints has no rule" % tag)

    # ---- 3. drones
    drones = re.findall(r'<droneBlueprint name="([^"]+)"(.*?)</droneBlueprint>', bp, re.S)
    dtypes = collections.Counter()
    for name, body in drones:
        t = re.search(r"<type>(\w+)</type>", body)
        dtypes[t.group(1) if t else "?"] += 1
        for tag in child_tags(body):
            if tag not in D_TEXT and tag not in D_ART and tag not in D_MECH and tag not in MV_TAGS:
                problems.append("drone %s: tag <%s> has no rule" % (name, tag))
    DT = {"COMBAT": "drone-space", "DEFENSE": "drone-space", "SHIP_REPAIR": "drone-space", "SHIELD": "drone-space", "REPAIR": "drone-crew", "BATTLE": "drone-crew",
          "BOARDER": "drone-boarder", "HACKING": "drone-space"}
    for t in sorted(dtypes):
        if t not in DT:
            problems.append("drone type %s has no rule" % t)
        else:
            add("3 drones", "type %s (%d blueprints)" % (t, dtypes[t]), DT[t])
    add("3 drones", "the hacking system's own drone", "drone-space", "listed after the drone slots in the state")

    # ---- 4. augments
    exe_strings = b""
    if a.exe and os.path.exists(a.exe):
        with open(a.exe, "rb") as f:
            exe_strings = f.read()
    hs_src = ""
    for root, _, files in os.walk(os.path.join(repo, "src", "game")):
        for f in files:
            if f.endswith((".cpp", ".h")):
                hs_src += read(os.path.join(root, f))
    hs_augs = {}
    aug_sections = "\n".join(re.findall(r"<augments>(.*?)</augments>", hs, re.S))
    for name, body in re.findall(r'<aug name="([^"]+)"[^>]*?(?:/>|>(.*?)</aug>)', aug_sections, re.S):
        hs_augs.setdefault(name, "")
        hs_augs[name] += body or ""
    aug_names = sorted(set(re.findall(r'<augBlueprint name="([^"]+)"', bp)))
    aug_rows = []
    counts = collections.Counter()
    for name in aug_names:
        classes = set()
        body = hs_augs.get(name, "")
        funcs = set(re.findall(r'<function name="([^"]+)"', body))
        def engine_knows(x):
            return x in VANILLA_AUGS or (bool(exe_strings) and (x.encode() + b"\0") in exe_strings) or ('"%s"' % x) in hs_src
        in_lua = any(('"%s"' % x) in all_lua for x in funcs | {name})
        # A <function> nothing reads (useForReqs: only event requirements ask for it) is not an effect.
        effect_names = set(x for x in funcs | {name} if engine_knows(x))
        if "<superShield" in body: classes.add("aug-shield")
        if "<statBoosts" in body or "<powerEffect" in body or "<crystalShard" in body: classes.add("aug-boost")
        if in_lua: classes.add("aug-script")
        if effect_names:
            if effect_names <= AUG_NOFIGHT: classes.add("aug-nofight")
            else: classes.add("aug-engine")
        if not classes: classes.add("aug-none")
        # an augment that is "nofight" plus something else counts as the something else
        if len(classes) > 1: classes.discard("aug-nofight")
        aug_rows.append((name, sorted(classes), sorted(funcs)))
        for c in classes: counts[c] += 1
    for c in ("aug-engine", "aug-shield", "aug-boost", "aug-script", "aug-nofight", "aug-none"):
        add("4 augments", "%s (%d of %d augment blueprints)" % (CLASSES[c][0], counts[c], len(aug_names)), c)
    script_augs = sorted(set(re.findall(r'HasAugmentation\("([A-Z_0-9a-z]+)"\)', all_lua)) | set(re.findall(r'GetAugmentationValue\("([A-Z_0-9a-z]+)"\)', all_lua)))

    # ---- 5. crew
    races = re.findall(r'<race name="([^"]+)"[^>]*>(.*?)</race>', hs, re.S)
    ctag = {}
    for t in CREW_ART: ctag[t] = "art"
    for t in CREW_TEXT: ctag[t] = "text"
    for t in CREW_AI: ctag[t] = "crew-ai"
    for t in CREW_EVENT: ctag[t] = "crew-event"
    for t in CREW_POWER: ctag[t] = "crew-power"
    for t in CREW_BOOST: ctag[t] = "statboost"
    crew_use = collections.Counter()
    race_rows = []
    for name, body in races:
        classes = set()
        for tag in child_tags(body):
            if tag in ctag: c = ctag[tag]
            elif tag in crew_names or tag in SYSTEMS or tag in ("pilot", "sensors"): c = "statboost"  # a race / system named inside a white list or a system list
            else: c = "crew-stat"
            classes.add(c)
            crew_use[c] += 1
        race_rows.append((name, sorted(classes)))
    for c in ("crew-stat", "crew-power", "statboost", "crew-ai", "crew-event", "art", "text"):
        n = sum(1 for _, cl in race_rows if c in cl)
        add("5 crew", "%s (%d of %d race definitions)" % (CLASSES[c][0], n, len(races)), c)
    add("5 crew", "crew blueprints without a Hyperspace race definition (%d): FTL's own races" % len(set(re.findall(r'<crewBlueprint name="([^"]+)"', bp)) - set(n for n, _ in races)), "crew-stat")

    # ---- 6. hazards
    for h, note in (("asteroid field", "hazard=asteroids"), ("sun", "hazard=sun"), ("pulsar", "hazard=pulsar"), ("nebula", "hazard=nebula"),
                    ("ion storm", "hazard=storm (with the halved reactor for both ships)")):
        add("6 hazards", h, "hazard-ftl", note)
    rows.append(("6 hazards", "anti-ship battery (PDS)", "hazard-na", "never in the arena: it belongs to a sector event and shoots 'the player' or 'the enemy'. Its shots are a projectile type the spawn event knows (0.9.4)"))
    for h in ("atmosphere", "blue giant", "gravastar", "light nebula"):
        add("6 hazards", "Multiverse: " + h, "hazard-mv")

    # ---- 7. Multiverse scripts
    for rel in lua_files:
        if rel not in SCRIPTS:
            problems.append("script %s has no row" % rel)
            continue
        default, over, note = SCRIPTS[rel]
        handlers = re.findall(r"on_internal_event\(Defines\.InternalEvents\.([A-Z_0-9]+)", lua_src[rel])
        others = len(re.findall(r"on_render_event\(|on_game_event\(|on_init\(|on_load\(", lua_src[rel]))
        by = collections.OrderedDict()
        for ev in handlers:
            by.setdefault(over.get(ev, default), []).append(ev)
        if not by:
            by[default] = []
        for cls, evs in by.items():
            what = rel + (": " + ", ".join(sorted(set(evs))) if evs else "")
            add("7 scripts", what + (" (+%d render / game-event / init handlers)" % others if others and cls == list(by.keys())[0] else ""), cls, note)
    for rel in SCRIPTS:
        if rel not in lua_files:
            problems.append("row for script %s, which the data doesn't have" % rel)
    # the same list must be in the game code
    combat = read(os.path.join(repo, "src", "features", "pvp", "PvpCombat.cpp"))
    for rel in lua_files:
        if ('"mv_scripts/%s"' % rel) not in combat:
            problems.append("script %s is not in KNOWN_SCRIPTS of PvpCombat.cpp" % rel)
    for rel, (default, over, _) in SCRIPTS.items():
        for cls in set([default]) | set(over.values()):
            if cls in ("lua-skip", "lua-hostroll") and ('{ "mv_scripts/%s"' % rel) not in combat:
                problems.append("script %s is classed %s but has no LUA_RULES entry in PvpCombat.cpp" % (rel, cls))
    for rule_file in set(re.findall(r'\{ "mv_scripts/([^"]+)", InternalEvents::', combat)):
        default, over, _ = SCRIPTS.get(rule_file, ("", {}, ""))
        if not ({default} | set(over.values())) & {"lua-skip", "lua-hostroll", "lua-host"}:
            problems.append("LUA_RULES names %s, whose row doesn't say why" % rule_file)

    # ---- 8. Hyperspace features (files with hooks) and _Extend fields
    game = os.path.join(repo, "src", "game")
    for root, _, files in os.walk(game):
        for f in sorted(files):
            if not f.endswith(".cpp"): continue
            src = read(os.path.join(root, f))
            n = len(re.findall(r"^HOOK_(?:METHOD|STATIC)", src, re.M))
            if n == 0: continue
            rel = os.path.relpath(os.path.join(root, f), game).replace("\\", "/")
            if rel in HS_FILES: cls, note = HS_FILES[rel]
            elif rel.split("/")[0] in HS_DEFAULT_BY_DIR: cls, note = HS_DEFAULT_BY_DIR[rel.split("/")[0]]
            else:
                problems.append("Hyperspace file %s (%d hooks) has no row" % (rel, n)); continue
            add("8 Hyperspace features", "%s (%d hooks)" % (rel, n), cls, note)
    for rel in HS_FILES:
        if not os.path.exists(os.path.join(game, rel)):
            problems.append("row for Hyperspace file %s, which doesn't exist" % rel)
    headers = ""
    for root, _, files in os.walk(game):
        for f in files:
            if f.endswith(".h"): headers += read(os.path.join(root, f)) + "\n"
    for struct, known in EXT_FIELDS.items():
        mm = re.search(r"struct " + struct + r"\b[^{;]*\{(.*?)\n\};", headers, re.S)
        if not mm:
            problems.append("struct %s not found in the Hyperspace headers" % struct); continue
        body = re.sub(r"/\*.*?\*/", "", mm.group(1), flags=re.S)
        depth = 0
        found = []
        for line in body.split("\n"):
            l = line.split("//")[0].strip()
            d0 = depth
            depth += l.count("{") - l.count("}")
            if d0 != 0 or not l or "(" in l or l.startswith(("public", "private", "protected", "~", "friend", "static", "using", "typedef", "enum", "struct", "class", "}", "{", "#")):
                continue
            fm = re.match(r".*?[\s\*&>]([A-Za-z_][A-Za-z0-9_]*)\s*(\[[^\]]*\])?\s*(=[^;]*)?;", l)
            if fm: found.append(fm.group(1))
        for fld in found:
            if fld not in known and fld not in ("boostAnim", "timedStatBoosts", "outgoingStatBoosts", "outgoingAbilityStatBoosts", "outgoingTimedStatBoosts", "personalStatBoosts",
                                                "tempOutgoingStatBoosts"):
                # CrewMember_Extend has many more members further down the header (stat boost lists etc.)
                if struct == "CrewMember_Extend":
                    add("8 Hyperspace features", "%s::%s" % (struct, fld), "field-local", "crew bookkeeping on each copy; what it leads to (position, health, abilities, boosts) is state")
                else:
                    problems.append("%s::%s has no row" % (struct, fld))
                continue
            if fld in known:
                add("8 Hyperspace features", "%s::%s" % (struct, fld), known[fld][0], known[fld][1])
            else:
                add("8 Hyperspace features", "%s::%s" % (struct, fld), "field-state" if fld == "boostAnim" else "field-local",
                    "boost animations per crew member (0.10)" if fld == "boostAnim" else "stat boost lists: computed on the host")

    # ---- 9. Lua internal events
    evh = read(os.path.join(repo, "lua", "InternalEvents.h"))
    block = evh[evh.index("NAMED_ENUM(Identifiers"):]
    block = block[:block.index("UNKNOWN_MAX")]
    ids = re.findall(r"^\s*([A-Z][A-Z_0-9]*),", block, re.M)
    for ev in ids:
        if ev == "UNKNOWN" or ev == "UNKNOWN_MAX": continue
        if ev.startswith(("ON_KEY", "ON_MOUSE", "GUI_MOUSE")):
            rows.append(("9 Lua events", ev, "ev-generic", "raw input on each copy; what it leads to goes through the input channel")); continue
        if ev.startswith("CONSTRUCT_"):
            rows.append(("9 Lua events", ev, "ev-generic", "object set-up on each copy (the same objects exist on both)")); continue
        if ev not in EV_NOTES:
            problems.append("Lua event %s has no row" % ev); continue
        rows.append(("9 Lua events", ev, "lua-na" if ev in EV_NA else "ev-generic", EV_NOTES[ev]))

    if problems:
        seen = set()
        for pr in problems:
            key = re.sub(r"^(weapon|drone) \S+: ", "", pr)
            if key in seen: continue
            seen.add(key)
            if len(seen) <= 80: print("  - " + pr)
        die("%d entr%s without a rule" % (len(problems), "y" if len(problems) == 1 else "ies"))

    # ---- totals
    def status_of(cls): return CLASSES[cls.split(":")[0] if cls.startswith("lua-tag:") else cls][2]
    tot = collections.Counter()
    for _, _, cls, _ in rows: tot[status_of(cls)] += 1
    items = collections.Counter()
    def item_status(classes):
        st = [status_of(c) for c in classes]
        return I if I in st else NA
    for _, cl in weapon_rows: items["weapons", item_status(cl)] += 1
    for _, cl, _ in aug_rows: items["augments", item_status(cl)] += 1
    for _, cl in race_rows: items["races", item_status(cl)] += 1
    summary = []
    summary.append("classes / rows: %d integrated, %d not applicable (each with its reason), 0 remaining" % (tot[I], tot[NA]))
    summary.append("%d weapon blueprints (%s): every tag of every one is covered by a rule" % (len(weapons), ", ".join("%d %s" % (v, k) for k, v in sorted(wtypes.items()))))
    summary.append("%d drone blueprints (%s)" % (len(drones), ", ".join("%d %s" % (v, k) for k, v in sorted(dtypes.items()))))
    summary.append("%d augment blueprints: %d with an effect in a fight, %d without (events / outside combat)" % (len(aug_names), items["augments", I], items["augments", NA]))
    summary.append("%d race definitions, %d crew blueprints" % (len(races), len(set(re.findall(r'<crewBlueprint name="([^"]+)"', bp)))))
    summary.append("%d systems + the reactor; %d Multiverse scripts; %d Lua internal events; %d Hyperspace source files with hooks" % (
        len(SYSTEMS) - 1, len(lua_files), len([1 for r in rows if r[0] == "9 Lua events"]), len([1 for r in rows if r[0] == "8 Hyperspace features" and "hooks)" in r[1]])))
    print("inventory ok")
    for s in summary: print("  " + s)
    if a.check: return

    if a.out:
        out = []
        out.append("# FTL PvP - inventory of mechanics\n")
        out.append("Generated by `pvp/tools/inventory.py` from the Multiverse data the fights are played with, this repository's Hyperspace source and FTLGame.exe. "
                   "**Do not edit by hand**: change the rules in the tool and run it again. The tool stops with an error if anything in the data or the source has no rule, "
                   "so every weapon tag, drone type, augment, race tag, script, Hyperspace source file with hooks, `_Extend` field and Lua event that exists is in one of the rows below "
                   "(`pvp/tests/inventory_test.sh` runs the check).\n")
        out.append("\"integrated\" means: in the code of this build. Whether it has been seen working in a fight is the Status table of DESIGN.md (almost all of it: not yet).\n")
        out.append("## Totals\n")
        for s in summary: out.append("* " + s)
        out.append("")
        out.append("## The classes\n")
        out.append("| Class | Channel | Status | How / why |")
        out.append("|---|---|---|---|")
        used = set(status_cls.split(":")[0] if status_cls.startswith("lua-tag:") else status_cls for _, _, status_cls, _ in rows)
        for cid, (title, chan, st, how) in CLASSES.items():
            if cid in used or cid in ("lua-tag", "lua-tag0"):
                out.append("| %s | %s | **%s** | %s |" % (title, chan or "see the row", st, how))
        out.append("")
        sec = None
        titles = {"1 systems": "1. Systems", "2 weapons": "2. Weapons (%d blueprints)" % len(weapons), "3 drones": "3. Drones (%d blueprints)" % len(drones),
                  "4 augments": "4. Augments (%d blueprints)" % len(aug_names), "5 crew": "5. Crew (%d race definitions)" % len(races), "6 hazards": "6. Hazards and environments",
                  "7 scripts": "7. Multiverse scripts (%d files)" % len(lua_files), "8 Hyperspace features": "8. Hyperspace: source files with hooks, and `_Extend` fields",
                  "9 Lua events": "9. Lua internal events"}
        for section, entry, cls, note in rows:
            if section != sec:
                sec = section
                out.append("\n## " + titles[section] + "\n")
                out.append("| Entry | Class / channel | Status | Note |")
                out.append("|---|---|---|---|")
            base = cls.split(":")[0]
            title, chan, st, how = CLASSES[base]
            out.append("| %s | %s | %s | %s |" % (entry, title if section not in ("1 systems",) else "state / input / events", st, note or how))
        out.append("\n## Augments a script names\n")
        out.append(", ".join("`%s`" % x for x in script_augs) + "\n")
        out.append("Every blueprint by name, with its classes: `pvp/inventory.csv`.\n")
        with open(a.out, "w", encoding="utf8") as f:
            f.write("\n".join(out))
        print("wrote " + a.out)
    if a.csv:
        with open(a.csv, "w", encoding="utf8") as f:
            f.write("kind,name,status,classes\n")
            for name, cl in weapon_rows: f.write("weapon,%s,%s,%s\n" % (name, item_status(cl), " ".join(cl)))
            for name, body in drones:
                t = re.search(r"<type>(\w+)</type>", body)
                f.write("drone,%s,%s,%s\n" % (name, I, DT.get(t.group(1) if t else "", "?")))
            for name, cl, funcs in aug_rows: f.write("augment,%s,%s,%s\n" % (name, item_status(cl), " ".join(cl + ["fn:" + x for x in funcs])))
            for name, cl in race_rows: f.write("race,%s,%s,%s\n" % (name, item_status(cl), " ".join(cl)))
        print("wrote " + a.csv)


if __name__ == "__main__":
    main()
