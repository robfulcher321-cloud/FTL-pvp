# FTL PvP — design

Real-time 1v1 FTL battles between two players, built as a feature inside a fork
of [FTL: Hyperspace](https://github.com/FTL-Hyperspace/FTL-Hyperspace)
(GPL-3.0, so this fork is GPL-3.0 too and its source stays public).

## Core idea (0.7: host-authoritative frame stream)

Each player runs their own copy of FTL and keeps the normal view: their ship on
the left, the opponent on the right. But only **one** copy runs the fight.

> The **host** (the copy that accepted the connection) simulates everything for
> both ships. The **guest** decides nothing: it sends its player's inputs and
> plays the host's fight back, a fixed 150 ms late.

Nothing is ever rolled or simulated twice, so the two screens cannot disagree
about an outcome. What remains is making the guest *show* the same thing, and
that is done one way for everything:

| | How the guest gets it |
|---|---|
| **State** (anything that has a value: hull, systems, power, shields, oxygen, fires per square, breaches, doors, cloak, weapon charge, every crew member's position / health / what its animation is doing, every projectile's position) | In every host frame. The guest writes the newest due frame over its own game after FTL's update and before drawing, every frame. Positions are interpolated to the exact display time. |
| **Events** (one-off visuals: a weapon fires a volley, a shot hits a shield, a shot hits or misses its room) | Listed in the host frame they happened in. The guest replays each through FTL's own code at the same moment of the timeline, with the host's outcome forced. |
| **Inputs** (the guest player's clicks) | Sent to the host, which performs them on its copy of the guest's ship exactly as FTL would for a local player. The result comes back as state. |

### Why not the 0.6 design

0.6 was "the guest runs its own simulation of both ships and is corrected every
50 ms". Every mechanic the guest's simulation ran on its own (crew tasks and
walking, repairs, projectile flight, shield hits, fires) could differ for a
moment or for good, and each needed its own patch: re-timing shots by speed,
pairing crew by destination square, pushing repair bars. The bugs Robert found
on 2026-12-02 (crew on different squares, repair bars filling and resetting,
lasers stopping at the shield edge on one screen only) were all this.

Two alternatives were considered and rejected:

* **Lockstep** (both copies simulate from identical inputs): FTL uses its
  random generator and frame time freely, also for visuals; the two copies
  would drift apart within seconds, with no way to notice.
* **Guest draws from data only, no FTL simulation at all**: would mean
  re-implementing FTL's rendering of crew, weapons, projectiles and effects.

So the guest keeps FTL's simulation running, but only as an **animation
engine**:

1. *Everything that could change the fight locally is switched off* (hooks in
   `PvpCombat.cpp`, all `IsGuestFight()`): the crew brain (`CrewAI::OnLoop`),
   crew walking (`CrewMember::UpdateMovement`), crew repairing
   (`CrewMember::UpdateRepair`), crew health changes
   (`DirectModifyHealth` / `ModifyHealth`), system repair / damage over time
   (`ShipSystem::PartialRepair` / `PartialDamage`), fires dying and spreading
   (`Fire::UpdateDeathTimer` / `UpdateStartTimer`), weapons firing on their own
   (`ProjectileFactory::FireNextShot`), and projectile copies colliding with
   anything on their own (`Projectile::CollisionCheck`).
2. *State is written over the game every frame*, after `CApp::OnLoop` and
   before rendering (`PvpCombatTick` → `GuestShowFrame`). Whatever FTL's update
   changed in between is never drawn.
3. *Events are replayed through FTL's own code*, so the visuals are FTL's own:
   * **Volley**: the host notices a weapon queueing projectiles
     (`ProjectileFactory::Update`) and sends the weapon, its aim points and,
     per projectile, an id, its exact target and entry angle. The guest fires
     its copy of that weapon; when FTL queues the same projectiles there, they
     are bound to the host's ids and given the host's targets. The weapon's
     fire animation and sound are FTL's.
   * **Flight**: every host frame lists each live projectile's space, position
     and heading. The guest's copy is moved there (interpolated). FTL enters
     the target's space at a random angle (`Projectile::EnterDestinationSpace`
     picks 0-359 degrees around a fixed circle, the same for both ships), so
     following the host's ship-local positions is also the natural picture on
     the guest's screen.
   * **Impact**: on the host, `ShipManager::CollisionMoving` (shield contact)
     and `ShipManager::DamageArea` (the shot reached its aim point: hit or
     dodged) produce events. The guest puts the copy where the host's was,
     forces the shield state / the evasion roll to the host's, and calls the
     copy's own collision code once. FTL then draws the shield flash, the
     explosion, the damage numbers or the miss, exactly as on the host. The
     copy carries only the non-random part of its damage; the hull is guarded
     during the call and the host frame's state is written right after.
   * Beams and bombs are fired the same way but then run on the guest's own
     copy (a beam's sweep and a bomb's fuse are deterministic once started);
     evasion is forced to the host's. Since 0.8 they keep their damage, so FTL
     shows the damage numbers; what they change is overwritten by the host's
     state before the frame is drawn, and the guest's hull can't reach zero
     unless the host's has (`ShipManager::OnLoop` hook).
   * **Any other projectile** (0.8): after every host update, each projectile
     in `SpaceManager::projectiles` that no volley announced (a drone's shot, a
     projectile made by Lua or by `SpaceManager::Create*`, an asteroid, a
     fragment) is announced as a *spawn*: FTL type, weapon blueprint, owner,
     spaces, position, target, heading. The guest makes the same projectile
     with the matching `SpaceManager::Create*` helper and from then on it is a
     copy like any other. In the other direction, the guest removes every
     projectile its own simulation made that isn't a copy of a host one, and
     its drones never fire on their own (`SpaceDrone::GetNextProjectile`).
     Artillery goes through the volley path (factory number 100 + n), so its
     firing animation plays.
   * **Crew ability** (0.8): Hyperspace's `ActivatedPower::PreparePower` calls
     `PvpInterceptPower` (the one line added to Hyperspace's own code). The
     host records "crew N started ability K"; the guest starts the same
     ability on its copy, so Hyperspace plays its animation and sound.

### Timeline

Host frames are stamped with host time. The guest keeps the smallest
`local - host` clock difference it has seen and shows the frame for
`now - offset - 150 ms`. Measured on one PC: every audited change appears on
the guest 150-180 ms after the host logged it (the delay plus one frame).

### The guest's own controls

* **Power, weapon power/autofire, drones, doors, cloak, battery** (0.9:
  *clicks*, not levels): applied locally at once (so the UI responds) and sent
  to the host as one `SysCmd` per click, each with a sequence number. The
  host's version of these controls is only taken once the host has
  acknowledged the newest number, so a click never flickers back.

  What counts as a click is decided without knowing which FTL function the UI
  went through: FTL handles input before its update (`CApp::OnExecute`:
  `input_update`, `GenInputEvents`, then `OnLoop`, then `OnRender`,
  FTLGame.exe 0x40421e-0x4044e3; `CommandGui::LButtonDown` / `KeyDown` are
  only reached from `CApp::OnLButtonDown` / `OnKeyDown`). The guest takes a
  snapshot of its own ship's controls as the last thing in its tick and
  compares just before FTL's next update (`GuestSendClicks`). Whatever
  differs is the player's doing (mouse, hotkey, any UI path) and nothing the
  guest's own simulation or the host's state changed can be mistaken for it.
  The host performs each click the way the UI would, from the level its real
  copy has at that moment (`SC_POWER` = `ShipSystem::IncreasePower(1, true)` /
  `DecreasePower(true)`, the calls `SystemBox::MouseClick` / `MouseRightClick`
  make; `SC_WEAPON` = `ShipManager::PowerWeapon` / `DePowerWeapon`;
  `SC_DRONE` = `PowerDrone` / `DePowerDrone`; `SC_DOOR`, `SC_AUTOFIRE`,
  `SC_CLOAK`, `SC_BATTERY`).

  `Intent` now only carries the guest's *starting* state (roster, power as
  the ship left the hangar, weapon power, doors, drones) and is sent until
  the host's frames say it has it. A click made in the fraction of a second
  between the host taking it and the guest hearing so is dropped (the host's
  state then shows).
* **Weapon aiming**: `WeaponCmd` to the host; the guest's copy only fires when
  the host's did.
* **Crew orders**: `CrewOrder` to the host (caught at `CrewMember::MoveToRoom`
  when it's called from player input, i.e. outside FTL's game update). The
  host calls the same `MoveToRoom`, so FTL picks the square exactly as it
  would for a local player; the guest's crew then follow the host's. Cost: the
  guest's crew start moving one round trip + 150 ms after the click.

### The guest's crew on the host

FTL treats crew whose ship isn't ship 0 as AI crew: `CrewAI` hands them tasks
and walks them around (`AttemptToAssign`, `UpdateCrewMember` test
`iShipId == 0`). And FTL runs a ship's crew brain from `ShipAI::OnLoop`, which
the arena blocks for the opponent's ship; until 0.7 that silently switched the
brain off, which is why the guest's crew never repaired. Now the host calls the
crew brain itself and, for the guest's crew, replaces the AI branch with what
FTL runs for a player's crew: repair what's in your room
(`CrewAI::SelectRepair`), never walk unasked. AI task assignment and AI door
venting are blocked for that ship.

### Messages (protocol 17)

| Message | Direction | Content |
|---|---|---|
| `Frame` | host → guest, every host frame (max 100/s) | mode (whole / delta + checksum), then: host time, newest click applied, "have your roster" flag, both ships' state, projectile positions, events |
| `Intent` | guest → host, every 100 ms until the host has it | the guest's starting state: power per system, weapon power/autofire, doors, drone switches, the crew roster (race, name, looks, skills, room) |
| `WeaponCmd` | guest → host | weapon N aimed at points / aim cleared |
| `CrewOrder` | guest → host | crew number, ship it is aboard, room, slot |
| `SysCmd` | guest → host | sequence no. + a press: teleporter (room, send/return), mind control (room, ship), hacking target (system), hacking pulse, crew ability (crew, ability no.), time dilation (ship, room, fast/slow); since 0.9 also every click on a control: system power (+/- bars), weapon power, weapon autofire, drone, door, cloak, battery |
| `Loadout` | both, at fight start and again whenever the sender's ship changes | reactor, missiles, weapons per slot, drone parts, drones per slot, own shield bubble (centre, radii), augments, systems with levels. Stocks (missiles, drone parts) are only taken from the first one of a fight |

Every `SysCmd` is caught at the FTL function the player's click ends in
(`CompleteShip::InitiateTeleport`, `MindSystem::QueueMindControl`,
`HackingSystem::StartHacking` / `InitiatePulse`, `ActivatedPower::PreparePower`,
the temporal system's queue), is *not* performed on the guest, and is performed
on the host by calling the same function on its copy of the guest's ship. The
result comes back as state. New buttons should be added the same way: one more
`SC_*` number, no new message.

Ship state per frame (0.8 additions in *italics*): hull; per system power,
health, lock, repair/damage progress, manned, *hack effect*; shields; oxygen;
**everyone aboard** with *owner* (so boarders are listed by the ship they stand
on), position, health, looks, animation, *mind-controlled flag, stun, ability
cooldowns / durations / charges*; cloak, battery; doors; fires; breaches;
weapon charge; *artillery charge; missiles and drone parts; every drone slot
(powered / out / destroyed, hack level, and for space drones: space, position,
aim, cooldown) plus the hacking drone; hacking (active, target, timer); mind
control timer; teleporter charge; clone bay (progress, who is being cloned, who
waits); time dilation (on, room, ship)*. 0.9.1: **erosion per room** (timer,
speed, repair multiplier, breach progress) and **the scripts' Lua tables** (see
"Lua" below). Fires are listed by square of the ship's fire grid since 0.9
(before: by pixel position, which didn't find a square that had never burnt
on the guest's copy, and the fire was lit on another square of that room).

Frames are delta-encoded since 0.7.1: a frame is sent as the
byte runs that changed against the previous frame (`pvp::DeltaEncode`, the
transport is ordered and reliable), with a checksum of the result, and as a
whole frame once a second or whenever the delta wouldn't be smaller. Events
sit at the end of a frame so the state before them keeps its byte positions.
The codec is tested outside the game (20,000 random buffer pairs incl. corrupted
input, address sanitizer clean). **Its saving in a real fight has not been
measured yet**: the host's status line shows the average bytes per frame and
the host logs it every 1200 frames. Once a second the host reads its own whole
frame back the way the guest will and logs `frame self-check ok` once, or
`FRAME SELF-CHECK FAILED` (also in its status line).

### Finding problems

Both copies log every change of a watched value as
`sync: host|guest ship N <what> ... = value` (host numbering on both sides):
crew room / square / repairing, system power and health, shields, hull, doors,
cloak, battery, fires, and every shot impact. `pvp/tools/sync_report.py
pvp_netlog.txt` pairs them up, reports the delay per kind and anything one
side showed and the other never did, and lists replay problems the guest
logged. The guest's status line also shows how far behind it is and counts
replay problems (`SYNC PROBLEMS: ...`), so a screenshot shows them.

## Full Multiverse compatibility: how each category maps onto this

The end goal is that every Hyperspace / Multiverse mechanic works and looks the
same on both screens. The design has exactly three channels, and new content
should only ever need one of them extended, never a special case of its own:

1. **State capture** (host → guest, every frame): add the fields to
   `WriteShipState` / `ReadShipState` / `ApplyShipState`.
2. **Event replay** (host → guest): add an event kind, captured in a hook on
   the FTL function that does the thing, replayed by calling the same function.
3. **Input forwarding** (guest → host): catch the player's action at the FTL
   function the UI calls, send it, perform the same call on the host.

Because the host runs the complete, unmodified Hyperspace + Multiverse
simulation (including Lua), every mechanic already *works* on the host and its
effect on anything in the state (hull, systems, crew health, fires...) already
reaches the guest. What each category still needs is listed here.

| Category | Channel | Wired up? (0.8.2 code; nothing in this column added in 0.8 has been run in a fight) |
|---|---|---|
| Weapons fired from the weapon system: laser, burst, chain, charge, flak, ion, missile, crystal | events (volley, shield contact, impact) + projectile positions | Yes, one generic path. Verified on screen for lasers only (0.7.0). |
| Beams, bombs | volley event, then the guest's own copy runs | Yes. Damage numbers now shown (copies keep their damage). Untested. |
| Artillery | volley event (factory 100+n) + charge in state | Yes (0.8). Untested. |
| Drones' own shots, Lua-made projectiles, asteroids, PDS, anything else that flies | spawn event (`EV_SPAWN`) + positions + the same impact events | Yes (0.8), one path for all. Untested. Drone shots have no firing sound on the guest. |
| Space drones (combat, defense, ship repair, shield, boarding pod, hacking drone) | input (`SysCmd` drone click) + state per drone slot | Yes (0.8). The guest powers its copy through FTL's own switch and then writes position / aim every frame. On the guest nothing can hit a drone (0.9: `SpaceDrone` / `BoarderPodDrone` / `HackingDrone::CollisionMoving` answer "no collision"), it is destroyed when the host's is. Combat drones on screen; the rest untested. |
| Crew drones (repair, battle, the boarder a pod delivers) | crew state, numbered by drone slot (0x7000 + slot) | Yes (0.8). The guest's own copy of the drone normally puts its crew drone aboard (FTL's deployment, the pod landing). 0.9: if it hasn't 0.5 s after the host lists it, the guest puts it aboard itself (`GuestBoardDroneCrew`: `SetCurrentShip` + `AddCrewMember`, marks the pod as landed). Untested. |
| Crew: position, health, walking / repairing / fighting animation | state | Yes (0.7.0, verified for crew on their own ship). |
| Boarding, teleporter, crew on the other ship, crew combat | input (`SysCmd` teleport) + state lists crew by the ship they are aboard, with owner; the guest moves its copy across (`SetCurrentShip` + `AddCrewMember`, as FTL does on arrival) | Yes (0.8), host boarding guest seen on screen. Beam-out animation since 0.9.1 (event `EV_CREWFX` from `CrewMember::StartTeleport`, which only animates: FTLGame.exe 0x472d40), untested. |
| Mind control | input (`SysCmd`) + crew flag + timer | Yes (0.8). Untested. |
| Hacking | input (`SysCmd` target / pulse) + hacking state + per-system hack effect + the drone | Yes (0.8). Untested. |
| Cloning | state (clone progress, who is being cloned, who waits); the guest's own clone bay does the animation and the revival | Yes (0.8). Untested. |
| Crew abilities (MV races) | input (`SysCmd`) + event (ability started) + state (cooldown, duration, charges, **race**) | Yes (0.8). The guest runs the ability's effect on its own copy for the visuals; anything it changes that is in the state is overwritten. Crew an ability **spawns** arrive as state (a crew number the guest doesn't know: it claims an unclaimed local crew member of that owner and race, else adds one). A **transformed** crew member (0.9.1) is transformed on the guest through Hyperspace's own `CrewMember_Extend::TransformRace` when the host's race differs. Untested. |
| Time dilation (Hyperspace temporal system) | input (`SysCmd`) + state | Yes (0.8). Untested. |
| Stun | crew state (`fStunTime`) | Yes (0.8). Untested. |
| Lockdown crystals, crystal shards and other custom damage (`CustomDamage`) | effect arrives as state; lockdowns as an event (`EV_LOCK`, 0.8.7); the guest's copy has the random / crew parts stripped | Hull/system/ion/stun yes. Lockdown: written, untested. |
| Shields, Zoltan / super shields, custom shield types | state (layers, super shield) + shield-contact event; the bubble's shape comes from its owner (`Loadout`) | State yes, bubble yes (0.8.5, by log). A shot dodged at the bubble (Hyperspace rolls evasion there) is replayed as a miss since 0.8.4, untested. Custom super shields (`CustomSuperShield.cpp`): their strength, colour and texture are worked out from the ship's augment list (`CustomAugmentManager::GetSuperShieldValue(shipId)`), and the opponent's augment list is the opponent's own since 0.8.5 (`Loadout`), so by reading they follow; the layer count is state. Not seen in a fight. |
| Other Hyperspace custom systems / system buttons | input (`SysCmd`) + state from `ShipSystem` / `*_Extend` | Hyperspace 1.23.2 has one custom system in C++, the temporal system (done). Every other custom system button in Multiverse is **Lua**: a script listening to `SYSTEM_BOX_MOUSE_CLICK` / `SYSTEM_BOX_KEY_DOWN` (`lua/InternalEvents.cpp`), which gets the *player's UI box* and then does what it likes. **Not forwarded**: the host has no UI box for the guest's ship and the scripts are written for "the player" (see Lua row). Power / health / lock / hack effect of such systems are generic state and do sync. |
| Augments, system levels, systems / weapons / drones added after the blueprint | `Loadout`, sent again whenever the sender's ship changes (0.8.6); the receiver rebuilds its copy (`AddSystem`, `UpgradeSystem`, weapons, drones, augment list) | Written, untested: arena fights start from the blueprint, so nothing differs yet. |
| Erosion (`Room_Extend::erosion`) | state per room | Yes (0.9.1): timer, speed, repair multiplier, breach progress; the guest's copies of weapons never start one (their custom damage is stripped), so the host's state is the only source. The look is the *default* erosion animation: a weapon with its own erosion animation shows the default one on the guest (the running effect doesn't remember which definition started it). Untested. |
| Other room effects (`Room_Extend`: sensor blind, damage resist chances, room stat boosts, room animations) | - | Not synced as such. They come from the ship's blueprint, augments and crew (all the same on both copies), so they should agree, and they only matter on the host. Not checked. |
| Lua: what scripts keep per object | state (0.9.1) | Hyperspace gives scripts one table per game object (`obj.table`, in Lua's registry under the object's address; `userdata_table(obj, "mods.x")` is a table inside it). The host sends the plain values (boolean, integer, float, string, tables of those up to 3 deep, 400 values per ship) of the tables of each ship, system, room, weapon, space drone and crew member aboard; the guest writes them into the same objects' tables and removes plain values the host doesn't have. Functions, userdata and deeper tables stay local. Tested outside the game against Lua 5.3 (`pvp/tests/lua_state_test.sh`). **Not run in a fight.** |
| Lua: everything else | - | **Not synced, and can't be generically**: script-local variables and upvalues (unreachable), and `Hyperspace.playerVariables` / `metaVariables` (one set per game, describing *that copy's player*; copying the host's over the guest's would overwrite the guest's own run). The host's scripts run for real, so whatever they do to synced state (hull, systems, crew, projectiles via the spawn event) reaches the guest. Two limits remain: (1) scripts that say `Hyperspace.ships.player` treat the host's ship as the player and the guest's ship as "the enemy", so a script-driven mechanic of the guest's ship may behave like its enemy-AI version; (2) a Lua button pressed by the guest runs on the guest's copy only. Plan for (2): forward the press and replay it on the host through a hidden `SystemBox` bound to the guest's system, which works only for scripts that act on `box.pSystem`'s ship. |

What is deliberately generic already: one event path for every ordinary
projectile regardless of weapon blueprint; state is written by struct field, not
per mechanic; the guest-side "switch off local changes" hooks sit at the lowest
FTL functions (health, repair, movement, collision), so custom content that
goes through them is covered without knowing about it.

## Decisions locked in from day one

1. **Shared IDs** for every crew member, drone and projectile, the same in both
   games. (Milestone 4: IDs only mean something once the enemy is a puppet of
   the opponent's real ship.)
2. **Ownership rule + generic state sync** (above).
3. **Handshake** compares PvP protocol version, PvP mod version, Hyperspace
   version and a CRC32 of `ftl.dat` (all installed mod content). Any mismatch
   refuses to start, with the reason on screen. *(Done — milestone 1.)*
4. **Two message kinds:** commands (must arrive, in order) and state (only the
   newest copy matters). Tagged per message type in `PvpProtocol.h`. Both use
   TCP for now; a UDP transport for state can be added later without changing
   game code. *(Done — milestone 1.)*
5. **Networking separate from game code:** `net/PvpTransport` knows nothing
   about FTL; `PvpSession` knows nothing about FTL; only `PvpHooks.cpp` touches
   the game. Moving from LAN to internet only changes the transport.
   *(Done — milestone 1.)*
6. **Every message logged** to `pvp_netlog.txt` with a timestamp, for finding
   where games drift apart. *(Done — milestone 1.)*
7. **Our code stays in our own folders** (`src/features/pvp/`, `pvp/`) so
   pulling upstream Hyperspace updates stays painless. Upstream files touched
   so far: `CMakeLists.txt` (one line: link `ws2_32` on Windows) and
   `src/game/Gameplay/World/CrewAbilities.cpp` (one include and one line at
   the top of `ActivatedPower::PreparePower`, calling `PvpInterceptPower`).
   **We build on Hyperspace release tags, not upstream master** (branch `pvp`
   is based on `v1.23.2`), so the engine matches what Multiverse was made for.
   Move to a new tag deliberately when Hyperspace releases one.
8. **Two copies of FTL on one PC** must work for testing: `mode=auto`, and the
   session ticks from `CApp::GenInputEvents`, which keeps running while a
   window is unfocused.
9. **Opt-in:** no `pvp_config.txt` → PvP is off and Hyperspace/Multiverse play
   exactly as normal.

## Pausing

Disabled for PvP. FTL also pauses on its own when menus, options or event
windows open; those must keep game time running during PvP (hook FTL's pause
checks). Milestone 3.

## Status (code as of 0.9.1, protocol 17)

**Nothing added in 0.9.0 / 0.9.1 has been run in a fight** (no screen access in
that work session). What exists for it: it compiles in the Windows CI build,
the disassembly references given with each item, and the offline tests.
Everything else in the table below is as it stood after the 0.8.5 tests.

Last in-game tests: 2026-12-02, builds 0.8.2 - 0.8.5, two copies on one PC,
seven fights driven on screen (Kestrel v Kestrel; flagship v Engi both ways
round; Engi v stealth cruiser; flagship v Kestrel; Federation v Engi). Logs:
`pvp-logs/s1..s7`. "On screen" = seen in screenshots of both windows. "By log"
= both copies logged the same value and `sync_report.py` paired every change
(~150-180 ms apart). "Untested" = code is in, nobody has seen it work.

| Mechanic | Status |
|---|---|
| Hull, system health, system power | by log, every fight (delay 150-190 ms, nothing unmatched after the start-up lines) |
| Delta-encoded frames (0.7.1) | **by log**: 41-48 bytes per frame against 680-920 for a whole frame (about 3 kB/s at 60 frames/s); `frame self-check ok` in every fight; one `can't decode a Frame delta` in the broken rematch of s2, none since |
| Laser shots, burst lasers | **on screen** and by log on 0.8.2: 44 impacts, 0 replay problems |
| Misses (evasion) | by log |
| Shield hits on the guest's view | by log, 0.8.5: each player's own bubble is sent in `Loadout` and used for the opponent's copy (before that the two copies' bubbles were 20-93 px apart and 9 of ~20 shield contacts didn't draw on the guest; 0 since) |
| Crew orders (guest -> host -> guest), two crew into one room | **on screen** and by log, 0.8.2 |
| Guest's crew repairing on the host | by log, 0.8.2 (shields 0 -> 1 three times while under fire) |
| Fires | by log (same number of burning squares at every step, s6) |
| Artillery (flagship: laser, missile, beam, phase; Federation: laser) | by log, both as host and as guest: every volley fired on the guest, every impact paired. Needed 0.8.4 (one state slot per system instead of per system type) |
| Bombs | by log on 0.8.4: fired and hit on both; the guest asked for the evasion result before the host had sent it (3 of 3). 0.8.5 sends the roll when the bomb arrives; **that fix is not re-tested** |
| Drones: host's combat drones, their shots | **on screen** (two drones circling) and by log: 31 + 12 drone shots announced and copied, impacts paired |
| Drones: guest launching one | by log, 0.8.5 (`guest drone 0 switched on`, state 3 on both, its 12 shots copied) |
| Drones: second drone on the guest's copy | failed on 0.8.4 (`ours refuses to power up`), fixed in 0.8.5, **not re-tested** |
| Teleporter / boarding, host boards guest | **on screen** (boarders in the guest's weapons room on both windows) and by log, 0.8.4: `boarders = 2` paired, the crew member they killed gone on both |
| Teleporter from the guest's side (`SysCmd`) | **untested** (0.8.3 stopped it being sent every frame) |
| Mind control | **untested** (one attempt: the target died first) |
| Crew abilities | one automatic ability seen by log (`ability 3 power 0` paired); a guest's button press untested |
| Missiles, flak, ion, chain / charge weapons from the weapon system | ion ("Energy") by log; missiles only as artillery; flak, chain, charge untested |
| Beams | artillery beam fired on both (by log); look not checked on screen |
| Doors, cloak, battery | unchanged from 0.6 (verified then) |
| Crew death shown on the guest | by log (crew count paired), s1 and s6 |
| Rematch without restarting the game | **on screen**, 0.8.4 (was broken: the second fight spawned the old ship; fixed in 0.8.3) |
| Opponent's systems / levels / augments / weapons / drones changing mid-fight | implemented 0.8.6 (`Loadout` re-sent on change), **untested** |
| Cloning, hacking, time dilation, stun, asteroids / Lua projectiles | implemented 0.8, **untested** (no ship with them was picked yet) |
| Lockdown crystals | implemented 0.8.7 as an event (`EV_LOCK`: the host announces each `Ship::LockdownRoom` with Hyperspace's lockdown definition, the guest replays it and blocks its own), **untested**. A door crystal broken early by crew on the host stays up on the guest until its timer ends |
| Click-only controls (0.9.0): power, weapon power / autofire, drones, doors, cloak, battery as `SysCmd` clicks | **untested**. By reading + disassembly (input runs before `CApp::OnLoop`; the UI's calls). Watch for: `guest: click: ... sent` / `host: guest click: ...` pairs, `host: took the guest's starting controls` once |
| Last missile (0.9.0) | **untested**. Cause confirmed in the disassembly: `WeaponSystem::OnLoop` copies the ship's missile count into the weapon's `iAmmo` (0x611256) just before `ProjectileFactory::Update`, which takes its no-ammunition branch when `blueprint->missiles > iAmmo` (0x40cd15), as does `FireNextShot` (0x40c157); the guest's count is already the host's from after the shot. Fix: a weapon armed for a host volley gets `iAmmo` raised for that update |
| Local copies decide nothing (0.9.0): projectiles that aren't copies never collide and are removed before drawing; drones and projectiles can't be hit on the guest | **untested** |
| Fires on the same squares (0.9.0, by grid square) | **untested**; the old by-position match is known to have failed for the first fire of each fight (`fire square not found by position`, s1-s7) |
| Crew drones / boarding pods (0.8 + the 0.9.0 fallback) | **untested** |
| Erosion, crew transformation, beam-out, drone shot sounds (0.9.1) | **untested** |
| Scripts' Lua tables as state (0.9.1) | offline test passes (round trip, removal, depth and size limits, 20,000 random inputs, sanitizers clean); **not run in a fight** |
| Custom super shields | by reading only (see coverage table) |
| Lua buttons of custom systems pressed by the guest; script-local Lua variables; `playerVariables` | **not done** (see coverage table) |
| Internet play | not done (direct TCP, needs port forwarding or a VPN) |

Known oddities seen in these tests (not fixed):

* A weapon depowered in the middle of its volley: the guest logs
  `shot #N never left our copy of the weapon` for the shots the host also
  dropped, and counts them as sync problems (s6).
* (fixed in 0.9.0, untested) `fire square x,y not found by position` once per
  fight on the guest: fires are matched by grid square now.
* The winner gets no "victory" window from FTL. Since 0.8.7 the status line
  says `Arena: VICTORY - opponent destroyed` (untested); the host keeps
  sending frames until someone leaves.
* **Resources the guest's copy needs for FTL's own animation calls.** The
  guest starts things through FTL's own functions (power a drone, launch the
  hacking drone, fire a weapon), and those check bars / drone parts / missiles
  that already hold the host's values from *after* the host did it. Fixed for
  drones (0.8.5), the hacking drone (0.8.7, untested) and missile weapons
  (0.9.0, untested; see Status).
* **A volley where the guest's copy of the weapon makes a different number of
  projectiles than the host's** (`volley #N: host made a, our copy made b`):
  extra ones are never drawn (removed as local-only), missing ones have no
  copy and their impacts are logged as lost. Not seen in s1-s7. A proper
  answer would create the missing copies from the host's projectile list.
* **PDS shots** (`PDSFire`) have their own collision function, which the
  replay doesn't go through; untested and probably wrong on the guest.

### What the log shows for each 0.8 mechanic

Both copies log `sync: host|guest ship N <kind> ...` lines that
`sync_report.py` pairs; a mechanic works when its lines pair up with ~150 ms
delay and none are left over.

| Mechanic | Lines to look for |
|---|---|
| Frame layout | host: `frame self-check ok`; guest: no `malformed Frame` / `can't decode a Frame delta` |
| Projectiles outside a volley | host: `projectile #N appeared outside a volley`; guest: `made a copy of host projectile #N`; then the usual `shot N shield / hit` pairs. Problems: `can't make a copy`, `removed a projectile only our copy made` (expected for the guest's own drones' shots if any slip through; not expected otherwise) |
| Drones | host: `guest drone N (...) switched on`; both: `sync: ... drone N state = v` (1 powered, 2 out, 4 destroyed; slot 90 = hacking drone). Problems: `drone: guest ship ...` |
| Boarding | guest: `teleporter (...) sent`; host: `guest teleporter: ... done`; guest: `crew: guest moves ...`; both: `sync: ... aboard 0 boarders = n` |
| Mind control | `mind control (...) sent` / `guest mind control: ... queued` / `sync: ... aboard 0 mindcontrolled = n` |
| Hacking | `hacking target (...) sent` / `guest hacking: target system N -> queued` / `sync: ... hack 0 active = 1`, `hack 0 hackedsystems`, `drone 90 state` |
| Cloning | guest: `died on the host and waits for its clone bay`; both: `sync: ... clone 0 busy`, `aboard 0 crew = n`. Problem: `clone bay didn't bring back` |
| Crew abilities | `crew ability (...) sent` / `guest crew #N ability K -> started` / `sync: host|guest ship S ability N power K = 1` |
| Stocks | `sync: ... stock 0 missiles / droneparts` |

## Milestones

1. **Link** - done.
2. **Arena** - done.
3. **No pause** - done.
4. **Host-authoritative fight (0.6)** - done.
5. **Frame stream: guest replays the host's fight (0.7)** - core fight done, see Status.
6. **All systems through the three channels (0.8 - 0.9)** - weapons, artillery, drones, boarding tested 2026-12-02 (see Status); hacking, mind control, cloning, abilities, time dilation, lockdown and everything from 0.9.0 / 0.9.1 (click-only controls, last missile, crew drones, erosion, Lua tables) still untested: see the checklist. <- current.
7. Internet play (see "Internet play: measurements and plan"), installer.

## Testing

What to test next, how to set each thing up and what the log should show:
"Checklist for the next on-screen session" above.

On one PC: each fight between starting ships is over in 1-3 minutes (the
flagship's artillery kills an Engi in about 60 s), so switch artillery /
autofire off first when testing something slow.

* `pvp/tests/run.sh` — runs two sessions against each other over localhost
  without the game: handshake, mod mismatch, version mismatch, late host,
  disconnect, config parsing.
* `pvp/tests/lua_state_test.sh` — the Lua-table sync code, cut out of
  `PvpCombat.cpp` and run against a real Lua 5.3 (needs `liblua5.3-dev`):
  round trip through the wire form, removal of values the host doesn't have,
  functions / userdata left alone, depth and size limits, random input.
* In game: copy `pvp/pvp_config.example.txt` to `pvp_config.txt` next to
  `FTLGame.exe`, start FTL twice (run `FTLGame.exe` directly for the second
  copy), and watch the top-right corner.

## Known issues

* **Two copies on one PC share save files.** Both write the same profile and
  continue save. Fine for arena tests (arena runs aren't meant to be
  continued), but don't use *Continue* in either copy while testing. Proper fix
  later: give the second copy its own save folder in PvP test mode.
* **Hyperspace crash popup on the second copy** ("Could not find:
  confirm_report_crash"). Hyperspace's crash detector sees the first copy's
  "running" flag and assumes a crash; the text is missing from the installed
  game data. Harmless: click the right-hand button (Skip).
* **Pause blocking is partial by design of FTL's code:** `SetPaused(true)` is
  ignored and `IsPaused()` reports false during arena runs. If some FTL path
  sets the pause flag directly, the "PAUSED" banner may show while the game
  keeps running.
* **Guest input lag on crew orders and on every `SysCmd` press** (teleport,
  mind control, hacking, abilities): one round trip + 150 ms, by design.
* **Abilities run their effect on the guest too** (for the visuals). Effects
  on things that are in the state are overwritten. A crew member the guest's
  own run of an ability spawned and the host's didn't dies on the guest (with
  the death animation) a moment later.
* **A click is the net change of one input phase** (one frame): two clicks on
  the same control inside one frame arrive as one.

## Internet play: measurements and plan

**Bandwidth, measured from the 2026-12-02 logs** (`host: N frames sent, B
bytes per frame`, s3 / s5 / s6 / s7, 80-221 s each): the host sends 59.7-59.8
frames a second of 40-52 bytes on average (peak average 63), a whole frame
(635-970 bytes) once a second included: **2.3-3.3 kB/s of payload host →
guest**. With TCP/IP headers (about 40 bytes x 60 packets) that is roughly
5-6 kB/s, under 50 kbit/s. Guest → host was one ~60-byte `Intent` every
100 ms (0.6 kB/s); since 0.9 it is 14 bytes per click and nothing in
between. Bandwidth is not a constraint. The Lua tables (0.9.1) add to the
frame only where scripts keep values, and only their changes after the first
frame; a script that changes a number every frame costs about 10 bytes a
frame per number. Not measured with Multiverse scripts running.

**Latency, as the code stands.** The guest shows the host's fight
`GUEST_DELAY_MS` (150) behind the host clock as estimated from the smallest
`local - host` difference seen, so in real time it is one trip + 150 ms
behind. A guest click reaches the host one trip later. So: controls the guest
applies locally (power, weapons, doors, drones) answer at once and are
confirmed a round trip + 150 ms later; crew orders, the teleporter and other
presses *show* a round trip + 150 ms after the click. On one PC that is
~170 ms; at an 80 ms round trip it would be ~230 ms. The host has no delay at
all, which is the fairness problem.

**Plan (not built):**

1. *Works today, untested:* a virtual LAN (Tailscale, ZeroTier, Radmin VPN)
   gives both players an address the existing direct TCP connection can use.
   This needs no code and is the first thing to try with a friend.
2. *Jitter buffer instead of a fixed 150 ms:* measure the spread of frame
   arrival times and set the delay to cover it (about 50 ms on a good line,
   more on a bad one), re-estimating the clock offset over a sliding window
   (the all-time minimum never recovers if the route gets slower). Show the
   round trip and the chosen delay in the status line (`Ping` / `Pong` exist).
3. *Fairness:* delay the host's own inputs by the same one trip + buffer the
   guest lives with (hold `CommandGui` input for that long before FTL sees
   it), so both players wait equally for a crew order.
4. *Loss:* frames are deltas on one ordered TCP stream (`TCP_NODELAY` is on),
   so a lost packet stalls everything behind it until it is resent. If that
   shows up as freezes: state over UDP, each frame a delta against the last
   frame the guest *acknowledged* (the codec already takes any base), with
   events and commands staying reliable. `net/PvpTransport` is the only file
   that changes, as decision 4 below intended.
5. *Reaching each other without port forwarding:* a small relay both copies
   connect out to (simplest, costs a server), or UDP hole punching with a
   rendezvous server. Steam's networking needs the game's own Steam app
   identity, which a mod doesn't have.
6. *Reconnect:* the guest can already resync from any whole frame (one a
   second); what is missing is the session surviving a dropped connection.

## Checklist for the next on-screen session

Two copies on one PC, both logs kept. After each fight run
`python pvp/tools/sync_report.py pvp_netlog.txt`: every `sync:` kind should
pair up at ~150-180 ms with nothing left over after the start-up lines, and
"shot playback problems" should be 0. The guest's status line shows
`SYNC PROBLEMS` / `crew/drone problems` / `local-only shots removed` live.

Setting up: Hyperspace's console (`\\` in a fight) gives a ship what a test
needs without hunting for the right cruiser: `SYS hacking`, `SYS clonebay`,
`SYS mind`, `SYS teleporter`, `SYS drones`, `WEAPON <blueprint>`,
`DRONE <blueprint>`, `AUG <name>`, `CREW <race>`. The opponent's copy follows
through `Loadout` (0.8.6: `loadout: our ship changed - sent again` /
`opponent has system N ... added`). Those are FTL's own console commands (the words are in FTLGame.exe; system
names are FTL's: `hacking`, `clonebay`, `mind`, `teleporter`, `drones`,
`cloaking`, `battery`); Hyperspace adds `SYS ALL`, `DAMAGESYS <system>`,
`REMOVESYS <system>`, `KILL`, `SPEED <n>` and `LUA <code>`
(`CommandConsole.cpp`). Blueprint names below are vanilla ones; Multiverse
renames some. **That route is itself untested, so it is step 0.** If it
fails, pick ships whose hangar page lists the system. Switch autofire and
artillery off while testing slow things; a fight between starting ships
lasts 1-3 minutes.

**0. Console route.** On two Kestrels: `SYS hacking` on the host's, then on
the guest's. Expect the two loadout lines, the system on both screens, and
no `FAILED` / `drone: ... the host has N drone(s)` lines.

**1. This run's changes first (they sit under everything else).**

| # | Do | Expect on screen | Expect in the log |
|---|---|---|---|
| 1a | Guest: add and remove power on shields, engines, oxygen, medbay with the mouse, then with the hotkeys | bars move at once and stay; the host's window shows the same within ~0.2 s | guest `click: system power (i, type, +-n) sent`, host `guest click: system T power +n -> a to b`; once at the start `host: took the guest's starting controls` |
| 1b | Guest: power a weapon on / off, toggle autofire (button and Ctrl-click aim), power a weapon and aim it in one go | weapon charges on both; autofire weapon keeps firing | `click: weapon power` / `click: weapon autofire` before the `WeaponCmd`; host `guest click: weapon N ...` |
| 1c | Guest: open / close single doors, "open all", "close all"; cloak and battery by button **and by hotkey** | same doors on both screens | `click: door`, `host: guest door N opened`; `click: cloak` / `host: guest cloak on` |
| 1d | Host ions or damages a guest system the guest has powered; hack the guest's shields | guest's bars drop and come back as on the host, no bar "fights back" | no `click:` lines without a player click (that was the leak this replaces) |
| 1e | Guest launches and recalls a drone, then a second one | as 0.8.5 | `click: drone`, `host: guest drone N (...) switched on` |
| 2 | **Last missile**: `WEAPON MISSILES_1` (or a missile ship), bring the host's missiles to 1 (fire until one is left), fire it; repeat with the guest firing its last | the missile launches and flies on both screens | `stock 0 missiles = 0` paired; guest `firing our ship ... for host volley`; **no** `never fired the previous volley` / `never left our copy` |
| 3a | **Flak** (`WEAPON SHOTGUN_1`), **burst**, a **charge** weapon at 1, 2 and full charges, a **chain** weapon over several volleys, an **ion** weapon | same number of projectiles, same spread, same impacts; nothing drawn twice | `fires N projectile(s)` on the host = guest's count; no `host made a, our copy made b`; `local-only shots removed` stays 0 |
| 3b | **Beam** across a room with a drone flying in front of the ship; a **defense drone** shooting a missile down | the drone only dies if it dies on the host; the missile disappears when the defense drone's shot reaches it | `drone N state` paired; no `ours is destroyed, the host's isn't` |
| 3c | Start a fire with a fire weapon in a room that hasn't burnt yet | **the same squares** burn on both screens (compare screenshots square by square) | `fire 0 squares` paired; no `no such square` |
| 4a | **Crew drones**: `DRONE REPAIR` / `DRONE BATTLE` (anti-personnel) on each side | the drone walks, repairs / fights at the same place on both | `aboard 0 crewdrones = n` paired; if `put crew drone ... aboard` appears, the fallback was needed (note it) |
| 4b | **Boarding pod**: `DRONE BOARDER` from each side | pod flies, lands, breach, boarder fights on both | `drone N state`, `crewdrones` on the *target* ship paired |
| 5a | **Erosion**: a Multiverse weapon with an erosion effect | the room's erosion animation on both, systems in it repair slower on both | `room 0 eroding = n` paired; `room: guest ship N room R erodes on the host` |
| 5b | **Transform / spawn ability**: a Multiverse race whose ability transforms it or summons crew | same race / same extra crew on both | `crew: guest's #N X is a Y on the host - transformed here`; no `COULDN'T TRANSFORM`; `aboard 0 crew = n` paired |
| 5c | A ship with a **custom super shield** augment | same colour and strength on both | `shield` lines paired; look by screenshot |
| 6 | **Lua**: any Multiverse fight | no script errors in `FTL_HS.log` on the guest | host `sends script state for N object(s)`, guest `takes the host's script state`; host status line: note B/frame (was 40-52 without) |
| 7a | **Beam-out**: teleport crew across from each side | crew fade out, then beam in on the other ship, on both screens | `crewfx N beamout = 1` paired |
| 7b | **Drone shot sound** on the guest when a combat drone fires | audible | - |

**2. The list untested since 0.8.**

| # | Do | Expect in the log |
|---|---|---|
| 8 | **Hacking**, both directions: launch at shields, pulse, let it end; kill the hacking drone with a defense drone | guest `hacking target (...) sent`, host `guest hacking: target system N -> queued`; `hack 0 active`, `hack 0 hackedsystems`, `drone 90 state` paired |
| 9 | **Mind control**, both directions, on crew that survive | `mind control (...) sent` / `guest mind control: ... queued`; `aboard 0 mindcontrolled = n` paired; the controlled crew fights on both screens |
| 10 | **Clone bay**: let a crew member die on each side | guest `died on the host and waits for its clone bay`; `clone 0 busy`, `aboard 0 crew` paired; no `clone bay didn't bring back` |
| 11 | **Guest-side teleporter**: send, fight, return | guest `teleporter (...) sent`, host `guest teleporter: ... done`, `aboard 0 boarders = n` paired |
| 12 | **Crew abilities** pressed by the guest (and by the host) | `crew ability (...) sent` / `guest crew #N ability K -> started` / `ability N power K = 1` paired |
| 13 | **Time dilation** (temporal system) from each side, fast and slow | `time dilation (...) sent` / `guest time dilation: ... queued`; `temporal 0 on` paired |
| 14 | **Stun** (a stun weapon / bomb) | stunned crew stand still equally long on both (screenshots) |
| 15 | **Weapon-system missiles** (not artillery), **bombs** (0.8.5 evasion fix) | every volley and impact paired; no `reached its target before the host's result` |
| 16 | **Lockdown** (a crystal weapon / ability), 0.8.7 | `lockdown R room = 1` paired; crystals on both |
| 17 | **Second drone on the guest** (0.8.5), **Loadout changes mid-fight** (0.8.6: `WEAPON`, `AUG` in the console) | `drone 1 state` paired; `loadout: our ship changed - sent again` and the weapon usable |
| 18 | **Victory line** (0.8.7): finish a fight | winner's status line says `VICTORY` |
