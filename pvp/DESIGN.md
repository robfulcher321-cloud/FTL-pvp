# FTL PvP — design

Real-time 1v1 FTL battles between two players, built as a feature inside a fork
of [FTL: Hyperspace](https://github.com/FTL-Hyperspace/FTL-Hyperspace)
(GPL-3.0, so this fork is GPL-3.0 too and its source stays public).

## Core idea (0.7: host-authoritative frame stream)

Each player runs their own copy of FTL and keeps the normal view: their ship on
the left, the opponent on the right. But only **one** copy runs the fight.

> The **host** (the copy that accepted the connection) simulates everything for
> both ships. The **guest** decides nothing: it sends its player's inputs and
> plays the host's fight back a little late (a jitter buffer: 40-400 ms,
> measured; it was a fixed 150 ms until 0.9.2).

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

Host frames are stamped with host time. Since 0.9.3 the guest runs a
**jitter buffer** (`GuestSeeHostTime` / `GuestShowTime`): for every frame it
notes `arrival - host time` (clock difference + that frame's trip), keeps the
last 8 s of those, and shows the host moment `now - lag` where
`lag = smallest + (98th percentile - smallest) + 22 ms`, the buffer part
clamped to 40-400 ms. The smallest is taken over the window, not for ever, so
a route that got slower or clocks drifting apart are followed. `lag` moves
towards its target gently (the fight plays at most 5 % fast or 50 % slow
meanwhile). The status line shows `N ms behind (buffer B, jitter J)`. Once a
second the guest tells the host its buffer (`Timing`).

Until 0.9.2: the smallest difference ever seen + a fixed 150 ms; measured on
one PC then, every audited change appeared on the guest 150-180 ms after the
host logged it. **The jitter buffer has not been run in a fight yet.** In
simulation (`pvp/tests/jitter_test.sh`, the shipped code against modelled
lines) it settles at 40 ms on one PC, 51 ms on a 30 +- 8 ms line, 261 ms on
an 80 +- 60 ms line with a 300 ms stall every 5 s (2.7 % of ticks then have
nothing new to show), and comes back down within 15 s of a route getting
100 ms slower.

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

  `Intent` only carries the guest's *starting* state (roster, power as
  the ship left the hangar, weapon power, doors, drones) and is sent until
  the host's frames say it has it. 0.9.3: the host says *which* Intent it
  took (its number, in every frame's header); the guest keeps a snapshot of
  its controls per Intent and, the moment it hears (on arrival of the frame,
  not when it is shown), sends everything that changed since that snapshot as
  clicks (`guest: the host took our starting controls from Intent #N; K
  click(s) made since then sent now`). Before that a click made in the ~0.3 s
  in between was dropped. Untested.

  Two clicks on the same control inside one frame arrive as their net
  change. That is exact for everything that has a level (two bars of power
  arrive as +2; on then off is nothing, as on the host); the one visible
  difference would be a weapon switched off and on again within one frame
  (16 ms), which loses its charge for a local player and not for the guest.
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

### Messages (protocol 19)

| Message | Direction | Content |
|---|---|---|
| `Frame` | host → guest, every host frame (max 100/s) | mode (whole / delta + checksum), then: host time, newest click applied, "have your roster" flag, the number of the Intent it was taken from (0.9.3), both ships' state, projectile positions, events |
| `Intent` | guest → host, every 100 ms until the host has it | the guest's starting state: power per system, weapon power/autofire, doors, drone switches, the crew roster (race, name, looks, skills, room) |
| `WeaponCmd` | guest → host | weapon N aimed at points / aim cleared |
| `CrewOrder` | guest → host | crew number, ship it is aboard, room, slot |
| `SysCmd` | guest → host | sequence no. + a press: teleporter (room, send/return), mind control (room, ship), hacking target (system), hacking pulse, crew ability (crew, ability no.), time dilation (ship, room, fast/slow); since 0.9 also every click on a control: system power (+/- bars), weapon power, weapon autofire, drone, door, cloak, battery |
| `Timing` | guest → host, once a second (0.9.3) | its jitter buffer and the jitter it measured, in ms; the host adds its ping to get how long its own orders are held |
| `Loadout` | both, at fight start and again whenever the sender's ship changes | reactor, missiles, weapons per slot, drone parts, drones per slot, own shield bubble (centre, radii), augments, systems with levels. Stocks (missiles, drone parts) are only taken from the first one of a fight |

Every `SysCmd` is caught at the FTL function the player's click ends in
(`CompleteShip::InitiateTeleport`, `MindSystem::QueueMindControl`,
`HackingSystem::StartHacking` / `InitiatePulse`, `ActivatedPower::PreparePower`,
the temporal system's queue), is *not* performed on the guest, and is performed
on the host by calling the same function on its copy of the guest's ship. The
result comes back as state. New buttons should be added the same way: one more
`SC_*` number, no new message. `SC_LUABOX` (0.9.3) is a script's system
button: see the Lua rows of the coverage table.

### Fair orders: the host waits as long as the guest (0.9.3)

The guest sees the fight one trip + its buffer late and its orders take
another trip to arrive, so reacting to the same moment its order lands
`round trip + buffer` after the host player's would. The host therefore holds
its *own* player's orders for exactly that long (`HostDefer` /
`HostRunDeferred`; the delay is the host's ping + the buffer from the guest's
`Timing`, shown in the host's status line as `own orders +N ms` and logged
once). They are caught at the same FTL functions as the guest's and performed
later through the same functions: weapon aim and un-aim
(`ProjectileFactory::Fire` / `ClearAiming` when called from input, i.e. from
`CombatControl::SelectTarget` / `WeaponControl::SelectArmament`, not from
FTL's update), crew orders (`CrewMember::MoveToRoom`), teleporter, mind
control, hacking target / pulse, crew abilities, time dilation.

**Not delayed:** the level controls (power bars, weapon / drone switches,
doors, cloak, battery). The guest also sees those answer at once on its own
screen, but they take effect one trip earlier for the host. Delaying them
needs the host's UI to show a wished-for state that differs from the real
one (what the guest does), which isn't built.
`fair_delay=0` in `pvp_config.txt` switches the whole thing off.
**Untested in a fight.**

### Manned stations on the guest (0.9.2: the sensors bug)

Found by Robert on 0.8.6: same ship on both sides, a crew member put in the
sensors room revealed the opponent's interior on one copy and not the other.

FTL works manning out again in every update: `ShipManager::UpdateCrewmembers`
(FTLGame.exe 0x49ee10) clears `bManned` / `iActiveManned` of every system and
lets each crew member claim the station it stands on
(`CrewMember::SetCurrentSystem`, 0x46e210), and later in the same update
`ShipManager::CheckVision` (0x491620) asks the viewer's sensors for
`GetEffectivePower` (0x615390: power + bonus + battery + 1 when manned and
undamaged) to decide whether the other ship's rooms are blacked out. The
guest wrote the host's manning over its systems *after* the update (for
drawing), so it was gone again before FTL next looked; and its own crew often
can't claim a station (`SetCurrentSystem` refuses a crew member with a repair
target, or one that is fighting or "busy", none of which the guest's copy
maintains, since its crew brain / walking / repairing are switched off). So
level-1 sensors manned to level 2 stayed level 1 for `CheckVision` on the
guest. On the host everything is FTL's own, for both ships (the log of
Robert's fight shows the guest's crew member `manning=1 (system 7)` on the
host). That it was the guest's copy that stayed dark follows from the code;
the log of that fight (0.8.6) has no line that says which window it was.

Fix: on the guest, a hook after `UpdateCrewmembers` writes the host's manning
(from the frame on screen) into both ships' systems, so everything FTL does
with manning later in that update gets the host's value
(`GuestApplyManning`). It logs `manning: guest's own copy of ship S had
system T manned at a, the host says b` whenever its own result differed
(that line is the proof of the cause), `sync: ... system T manned = n` on
both sides, and `view: host|guest sees N of M rooms of the other ship (own
sensors: effective power P, manned L)` whenever what a player sees of the
opponent changes.

The other manned bonuses (piloting / engines evasion, weapons charge,
shields recharge, doors) only ever matter on the host, where FTL computes
them itself for both ships; on the guest they were at most cosmetic (the
manned console graphic is drawn after the frame is written). Other values
FTL derives locally each update from synced state (battery bonus power,
`bBoostable` of piloting, rooms occupied / friendly) are computed from the
host's state of the frame before. **Not verified on screen** (no screen
access in this work session).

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
| Other Hyperspace custom systems / system buttons | input (`SysCmd`) + state from `ShipSystem` / `*_Extend` | Hyperspace 1.23.2 has one custom system in C++, the temporal system (done). Any other custom system button is **Lua**: a script listening to `SYSTEM_BOX_MOUSE_CLICK` / `SYSTEM_BOX_KEY_DOWN` (`lua/InternalEvents.cpp`), which gets the *player's UI box*. 0.9.3: forwarded as `SC_LUABOX` (which system, click / key, shift, mouse position on the box) whenever a script listens to that event at all; the host keeps a hidden `SystemBox` per system of the guest's ship (built through FTL's constructor, so scripts get `CONSTRUCT_SYSTEM_BOX`) and runs the scripts' mouse-move and click / key handlers on it, with `Hyperspace.ships.player` meaning the guest's ship meanwhile. FTL's own click is not run there (power travels as `SC_POWER`). **Multiverse 5.5.1 has no such handler** (checked in its `data/mv_scripts`: one cosmetic `SYSTEM_BOX_MOUSE_MOVE`), so this only matters for addons and can't be tested with base Multiverse. Power / health / lock / hack effect of such systems are generic state and do sync. |
| Augments, system levels, systems / weapons / drones added after the blueprint | `Loadout`, sent again whenever the sender's ship changes (0.8.6); the receiver rebuilds its copy (`AddSystem`, `UpgradeSystem`, weapons, drones, augment list) | Written, untested: arena fights start from the blueprint, so nothing differs yet. |
| Erosion (`Room_Extend::erosion`) | state per room | Yes (0.9.1): timer, speed, repair multiplier, breach progress; the guest's copies of weapons never start one (their custom damage is stripped), so the host's state is the only source. The look (0.9.4): the host works out which weapon's erosion effect the running animation belongs to (`ErosionLook`: the effect doesn't remember, so the animation's layer and image strips are compared with what each weapon definition would build) and names that weapon blueprint; the guest builds its animation from the same definition. In Multiverse 5.5.1 the default effect has **no** animation and five weapons bring the same one, so before this the guest showed none. Untested. |
| Other room effects (`Room_Extend`: sensor blind, damage resist chances, room stat boosts, room animations) | - | Not synced as such. They come from the ship's blueprint, augments and crew (all the same on both copies), so they should agree, and they only matter on the host. Not checked. |
| Lua: what scripts keep per object | state (0.9.1) | Hyperspace gives scripts one table per game object (`obj.table`, in Lua's registry under the object's address; `userdata_table(obj, "mods.x")` is a table inside it). The host sends the plain values (boolean, integer, float, string, tables of those up to 3 deep, 400 values per ship) of the tables of each ship, system, room, weapon, space drone and crew member aboard; the guest writes them into the same objects' tables and removes plain values the host doesn't have. Functions, userdata and deeper tables stay local. Tested outside the game against Lua 5.3 (`pvp/tests/lua_state_test.sh`). **Not run in a fight.** |
| Lua: everything else | - | **Not synced, and can't be generically**: script-local variables and upvalues (unreachable), and `Hyperspace.playerVariables` / `metaVariables` (one set per game, describing *that copy's player*; copying the host's over the guest's would overwrite the guest's own run). The host's scripts run for real, so whatever they do to synced state (hull, systems, crew, projectiles via the spawn event) reaches the guest. What remains is scripts that tell "the player" from "the enemy" by ship number: on the host the guest's ship is ship 1. `Hyperspace.ships.player` / `.enemy` are turned round while a guest's script button runs (0.9.3), but explicit numbers (`iShipId == 0`, `ships(0)`) can't be from outside. In Multiverse 5.5.1 (`data/mv_scripts`, read 2026-12-02) that touches: `tags/ai-system-target.lua` and `tags/ai-crew-target.lua` (weapons tagged `mv-aiSystemTarget` / `mv-aiCrewTarget`: `BIG_ION`, `BIG_ION_CHAOS`, `ION_INSTANT`, `BOMB_HEAL_SYSTEM`, `BOMB_HEAL_SYSTEM_STRONG` are **re-aimed by the script when fired from ship 1**, so the guest's aim with those five is overridden on the host); `tags/resources.lua` (resource costs of tagged weapons are only charged to ship 0; no weapon in 5.5.1 carries the tag); `instant-clone-heal.lua`, `toggle-exploit-fix.lua`, `tp-spam-bandaid.lua` (player-only conveniences / fixes that the guest's ship doesn't get on the host). A fix for the five weapons would be to undo a script's re-aim for a human's weapon after `PROJECTILE_FIRE`; not done. |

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
   so far: `CMakeLists.txt` (one line: link `ws2_32` on Windows),
   `src/game/Gameplay/World/CrewAbilities.cpp` (one include and one line at
   the top of `ActivatedPower::PreparePower`, calling `PvpInterceptPower`) and
   `lua/LuaLibScript.h/.cpp` (0.9.3: `has_internal_event_callbacks`, a
   read-only question).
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

## Status (code as of 0.9.4, protocol 19)

**Nothing added since 0.8.5 has been run in a fight by this project's tests**:
not 0.9.0 / 0.9.1 (no screen access in that work session) and not 0.9.2 -
0.9.4 (2026-12-02, second session: screen control of the test PC refused
every attempt for over an hour with "windows hidden earlier are still being
restored"; files on the PC could still be read, which is how Robert's own
0.8.6 log and the Multiverse scripts were looked at). What exists for all of
it: it compiles in the Windows CI build, the disassembly references given
with each item, and the offline tests. Everything else in the table below is
as it stood after the 0.8.5 tests. One fight on 0.8.6 was played by Robert
himself (two Kestrels, 71 s; `pvp-logs/robert_086.txt`): hull, systems,
shields, crew orders and repairs paired as before, and it is where the
sensors bug was seen.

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
| Sensors / manned stations on the guest (0.9.2) | **untested**. Cause from the disassembly (see "Manned stations on the guest"); the log lines `manning: guest's own copy ... had system 7 manned at 0, the host says 1` and `view: guest sees N of M rooms` will confirm or refute it in the first fight |
| No click lost at the start of a fight (0.9.3) | **untested** |
| Jitter buffer, `Timing`, the host's own orders held (0.9.3) | **untested in a fight**. Watch the guest's status line (`buffer`, `jitter`) and the host's (`own orders +N ms`); every "by log" delay in this table was measured with the fixed 150 ms and will be smaller |
| Connection through a relay server (0.9.3) | **tested offline** (`pvp/tests/run.sh`, tests 7-8: two sessions through `pvp/relay/relay.py` on one machine reach READY, the first in the room hosts, a 200 kB message arrives whole, leaving is noticed). Not tried between two PCs |
| Connection through Steam (0.9.3) | **untested and can't be tested on one PC** (it needs two Steam accounts). Written against the flat API the installed `steam_api.dll` exports (checked: `SteamAPI_ISteamNetworking_SendP2PPacket` etc. are there; interface names `SteamUser020` / `SteamNetworking005` match that SDK generation) |
| A script's system button pressed by the guest (0.9.3) | **untested**; nothing in Multiverse 5.5.1 uses one |
| Erosion animation of the weapon that caused it (0.9.4), PDS shots (0.9.4) | **untested** |
| Script-local Lua variables; `playerVariables`; scripts that go by ship number | **not done / can't be generic** (see coverage table, which lists the Multiverse scripts concerned) |
| Release tooling (signed stable channel, installer) | written, **never run** (no PowerShell in the build environment; see "Releases for friends") |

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
* **PDS shots** (`PDSFire`): their own collision function is guarded on the
  guest since 0.9.4 like every other projectile's (it only runs while the
  host's impact is replayed). Untested; nothing in Multiverse 5.5.1's scripts
  makes one outside the PDS sector hazard, which the arena doesn't have.
* **Defence drones**: their shots are announced like any drone shot; what
  they shoot down disappears on the guest when the host's frames stop
  listing it (no impact event for projectile-on-projectile hits). Untested.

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
6. **All systems through the three channels (0.8 - 0.9)** - weapons, artillery, drones, boarding tested 2026-12-02 (see Status); hacking, mind control, cloning, abilities, time dilation, lockdown and everything from 0.9.0 / 0.9.1 (click-only controls, last missile, crew drones, erosion, Lua tables) and everything from 0.9.2 - 0.9.4 still untested: see the checklist. <- current (it is testing that is missing, not code).
7. Internet play and release tooling - written in 0.9.3 / 0.9.4 (see "Internet play" and "Releases for friends"), untested between two PCs.

## Testing

What to test next, how to set each thing up and what the log should show:
"Checklist for the next on-screen session" below.

On one PC: each fight between starting ships is over in 1-3 minutes (the
flagship's artillery kills an Engi in about 60 s), so switch artillery /
autofire off first when testing something slow.

* `pvp/tests/run.sh` — runs two sessions against each other over localhost
  without the game: handshake, mod mismatch, version mismatch, late host,
  disconnect, config parsing.
* `pvp/tests/jitter_test.sh` — the guest's jitter buffer, cut out of
  `PvpCombat.cpp` and run against simulated lines (one PC, a good line, a bad
  one with stalls, a route that gets slower, drifting clocks): the buffer it
  settles at and how often there would be nothing new to show.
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

## Internet play (0.9.3)

**Bandwidth, measured from the 2026-12-02 logs** (`host: N frames sent, B
bytes per frame`, s3 / s5 / s6 / s7, 80-221 s each): the host sends 59.7-59.8
frames a second of 40-52 bytes on average (peak average 63), a whole frame
(635-970 bytes) once a second included: **2.3-3.3 kB/s of payload host →
guest**, roughly 5-6 kB/s with TCP/IP headers, under 50 kbit/s. Guest → host
is 14 bytes per click and 5 bytes of `Timing` a second. Bandwidth is not a
constraint. The Lua tables (0.9.1) add to the frame only where scripts keep
values; not measured with Multiverse scripts running.

**What is built** (all of it untested between two PCs):

1. *Jitter buffer* instead of a fixed 150 ms: see "Timeline".
2. *Fairness*: the host's own orders are held for `ping + the guest's
   buffer`: see "Fair orders". Level controls are not held.
3. *Reaching each other without port forwarding*, three ways
   (`pvp_config.example.txt` explains each):
   * **Steam** (`mode=steam`, `steam=<the other player's Steam friend name or
     17-digit ID>`): Steam's own peer-to-peer networking (`ISteamNetworking`
     reliable packets on a channel of our own), reached through the flat
     functions of the `steam_api.dll` FTL already loads (`GetProcAddress`,
     nothing linked). FTL runs under its own Steam app, so this needs no
     server and no account beyond Steam; Steam punches through routers or
     relays by itself. Both players do the same; the lower Steam ID hosts.
     Each side keeps knocking twice a second until it hears the other (which
     is also what accepts the session). Your own ID and name are logged as
     `steam: you are ...`. One packet = one frame (Steam delivers reliable
     packets whole and in order, up to 1 MB).
   * **Relay** (`mode=relay`, `relay=<server>[:port]`, `room=<name>`): both
     copies connect out to `pvp/relay/relay.py` (Python 3.8+, no packages;
     pairs the two connections that name the same room and copies bytes; the
     first in the room hosts). Needs somebody to run it on a machine with a
     public address.
   * **A virtual LAN** (Tailscale, ZeroTier, Radmin VPN) with the existing
     `host` / `join` modes. No code; untested.
4. The handshake, the frame stream and every message are the same over all
   of them (`net/PvpTransport` is the only file that knows; decision 5).

**Not built:**

* *Loss*: everything is still one ordered, reliable stream (TCP, or Steam's
  reliable packets). A lost packet stalls what is behind it until it is
  resent; the jitter buffer then grows (its 98th percentile ignores a single
  hiccup, repeated ones raise it). If that shows up as freezes: state over an
  unreliable channel, each frame a delta against the last frame the guest
  *acknowledged* (the codec already takes any base), events and commands
  staying reliable.
* *Reconnect*: the guest can resync from any whole frame (one a second), but
  the session doesn't survive a dropped connection.
* *The level controls in the fairness delay* (see "Fair orders").

## Releases for friends (written 2026-12-02, never run)

Three pieces, all PowerShell 5.1 (what Windows ships), in `pvp/release`,
`pvp/installer` and `pvp/launcher`. **None of them has been executed**: the
build environment has no PowerShell. They were checked by reading only, so
expect to fix small things on the first run.

* **Signed stable channel.** `pvp-latest` (every push, unsigned) stays the
  test channel. Players follow a second release, `pvp-stable`, that holds
  `manifest.json` (the sha256 of every file of a correct install:
  `Hyperspace.dll`, the 1.6.9 `FTLGame.exe`, `xinput1_4.dll`, `ftl.dat`,
  `ftl.dat.vanilla`, each mod zip in patch order, plus a serial number that
  only goes up), `manifest.sig` (RSA-3072 / SHA-256 signature of the
  manifest's exact bytes) and the `Hyperspace.dll` it names. The private key
  exists only on the publisher's PC (`Documents\FTL-PvP-signing`, encrypted
  for that Windows account with DPAPI). The public key sits in
  `pvp/release/pvp_common.ps1`, which the launcher and installer carry. They
  install nothing a correctly signed manifest doesn't name and refuse a
  manifest older than the one they have. Somebody who takes over the GitHub
  account can therefore break updates but can't put code on players' PCs.
  * `1 - Make signing key (once).bat` (`pvp_keygen.ps1`): makes the key
    pair, writes the public key into `pvp_common.ps1` (commit and push that).
    `-ExportBackup` / `-ImportBackup <file>` move the key to another PC.
  * `2 - Sign and publish stable release.bat` (`pvp_publish_stable.ps1`):
    takes the build and game files **installed on the publisher's PC** (so
    what is published is what was played), writes and signs the manifest,
    packs `FTL-PvP-Installer.zip`, and replaces the `pvp-stable` release
    through the GitHub CLI (`gh`). The first run writes `pvp_mods.txt` in the
    FTL folder (the mod zips in patch order, each with an optional direct
    download link) and stops so it can be checked. `-DryRun` uploads nothing.
* **Installer for players** (`Install FTL PvP.bat` + `pvp_install.ps1`, in
  the zip): finds FTL through Steam's registry / library list, checks the
  signed manifest, then brings the folder to exactly its files, skipping each
  step whose result is already right: the 1.6.9 downgrade with the official
  patches (`FTL-Hyperspace/FTL-Version-Rollback`, each tried with its
  `bpsapply.exe` until one gives the manifest's hash), the Hyperspace loader
  from the official Hyperspace release, the mod zips (downloaded from the
  link in the manifest if there is one, else the player is asked to fetch the
  file from its official page; either way only a file with the manifest's
  hash is used), `ftl.dat` patched from the unmodded game with `ftlman patch`
  (the mod manager the official Multiverse installer uses; fetched from its
  GitHub release if missing), the PvP `Hyperspace.dll`, launcher, config and
  a desktop shortcut.
* **Launcher** (`pvp_launcher.ps1`): `-Channel stable|latest`, else
  `pvp_channel.txt`, else stable when a key is built in. The two-copies test
  batch file always uses `latest`.

Open points, in the order they will bite:

1. **Is `ftlman patch` byte-for-byte repeatable?** The installer compares
   the patched `ftl.dat` with the manifest and says so if it differs; the
   game's handshake (CRC of `ftl.dat`) is what finally decides. If two PCs
   patching the same zips get different files, the handshake has to compare
   something else (a hash of the unpacked contents). Needs one try on a
   second PC.
2. **Download links for Multiverse.** Its first forum post gives Mega links
   and a "GitHub Mirror" under `github.com/FTL-Multiverse-Team/...` whose
   full address couldn't be read from the build environment. Put the direct
   links into `pvp_mods.txt`; without them the installer asks the player to
   download the two zips by hand (and checks them).
3. `ftlman`'s command line was read from the strings in `ftlman.exe`
   (`patch`, `--data-dir`), not run.
4. **GenGibs** ("Generated Gibs", an official Multiverse addon, v1.4.2 on the
   Multiverse forums at the time of writing): to make it part of a stable
   release, put its zip in `mods\`, add it to `pvp_mods.txt` after the two
   Multiverse files, patch (ftlman) and publish; everyone on that release
   then has it, and the handshake refuses a player who hasn't. "Optional per
   player" isn't possible while the handshake compares the whole `ftl.dat`:
   it would need the cosmetic addon left out of the comparison.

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

**First of all (0.9.2 - 0.9.4, nothing of it seen yet):**

| # | Do | Expect on screen | Expect in the log |
|---|---|---|---|
| S1 | Two Kestrels (sensors level 1). Each player sends a crew member to the sensors room | **both** windows show the other ship's interior once the crew member stands at the console, and lose it when it leaves | `sync: ... system 7 manned = 1` paired for both ships; `view: host sees 17 of 17 rooms`, `view: guest sees 17 of 17 rooms`; on the guest `manning: guest's own copy of ship 1 had system 7 manned at 0, the host says 1` (the cause; if that line never appears the guest's own manning was right and the cause is elsewhere) |
| S2 | Same with piloting, engines, weapons, shields, doors manned / unmanned | manned console graphic the same on both | `system N manned` paired |
| S3 | Guest: click power / a door in the first second of the fight | the click stays | `guest: the host took our starting controls from Intent #N; K click(s) made since then sent now` |
| S4 | Any fight | guest's status line: `buffer` about 40-60, `jitter` under 35 on one PC; nothing jerky; host's: `own orders +N ms` | host `own orders are held N ms`; all `sync:` delays about buffer + 20 ms instead of 150-180 |
| S5 | Host: aim a weapon, order crew, teleport, hack | each happens N ms after the click (aim marker appears late by that much) | - |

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
