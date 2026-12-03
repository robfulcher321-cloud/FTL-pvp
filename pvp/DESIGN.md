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

### Messages (protocol 26; the lobby's four are under "Lobby and shop", the organiser's under "Organised games")

| Message | Direction | Content |
|---|---|---|
| `Frame` | host → guest, every host frame (max 100/s) | mode (whole / delta + checksum), then: host time, newest click applied, "have your roster" flag, the number of the Intent it was taken from (0.9.3), the newest numbered guest order done and the fight's number (0.10), the arena's environment (0.10: hazard, flash timer, the `loc_environment_*` / `loc_hazard_*` variables; protocol 22: the backdrop and planet the host picked; protocol 25: the host's `mirror_opponent`), both ships' state, projectile positions, events |
| `Intent` | guest → host, every 100 ms until the host has it | the guest's starting state: power per system, weapon power/autofire, doors, drone switches, the crew roster (race, name, looks, skills, room) |
| `WeaponCmd` | guest → host | order number (0.10), weapon N aimed at points / aim cleared |
| `CrewOrder` | guest → host | order number (0.10), crew number, ship it is aboard, room, slot |
| `SysCmd` | guest → host | order number (0.10) + sequence no. + a press: teleporter (room, send/return), mind control (room, ship), hacking target (system), hacking pulse, crew ability (crew, ability no.), time dilation (ship, room, fast/slow); since 0.9 also every click on a control: system power (+/- bars), weapon power, weapon autofire, drone, door, cloak, battery |
| `Resume` | guest → host after a reconnect (0.10) | the fight's number, the last host time it showed, how many orders it is sending again |
| `Timing` | guest → host, four times a second (0.10; it is also the guest's sign of life) | its jitter buffer and the jitter it measured, in ms; the host adds its ping to get how long its own orders are held |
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

**The level controls too (0.10):** power bars, weapon / drone switches,
autofire, doors, cloak and battery are held the same way. Each is caught at
the FTL function the click or hotkey ends in, when it is called for the
host's own ship from the input phase (`g_pvpInputPhase`: from the end of our
tick to just before FTL's next update), and performed through that function
`delay` later: `ShipSystem::IncreasePower` / `DecreasePower` (systems other
than weapons / drones), `ShipManager::PowerWeapon` / `DePowerWeapon` /
`PowerDrone` / `DePowerDrone`, `ProjectileFactory::SetAutoFire`,
`Door::Open` / `Close`, `Door::Manipulate` (a click on one door; added after the first test-MCP run), `CloakingSystem::SetTurnedOn`. Weapons' and drones' *system boxes* are held too (a click on them powers the next weapon / drone through `ShipSystem::IncreasePower` -> `ForceIncreasePower`). These are the same
functions the guest's clicks are performed with on the host. The battery's
switch is not a function of its own, so it is found the way the guest's
clicks are (on after the input phase, off before), put back as it was
(`bTurnedOn`, timer, lock, the reactor's battery power) and pressed again
after the delay. Until an order takes effect the host's screen shows the old
state: the host's click answers late by exactly the time the guest's takes
to count (the guest's own screen answers at once, but its click counts a
round trip + buffer later). Orders run in the order they were given.

A change of the host's own controls in the input phase that passed none of
those functions is logged once per kind (`host: control changed without
being held: ...`): that line means a UI path this list doesn't know.
`fair_delay=0` in `pvp_config.txt` switches the whole thing off.
**Run by the test MCP (2026-12-02, build 92e6599): `host_controls` passes with no such line** (power, weapon power, autofire, single door, all doors; the first run had `...: door` and `...: drone power`, both fixed). Cloak and battery were not on the test ship.

### When the connection drops (0.10)

A fight has a number (the host picks it; every `Frame` carries it) and both
copies tell the session about it (`pvp::Session::SetFight`).

* **Pause.** When the session is no longer READY, or nothing at all has
  arrived from the opponent for `stall_pause_ms` (1.5 s; the guest sends
  `Timing` four times a second, the host frames), both copies pause - FTL's
  own pause, which the arena otherwise blocks, held by `PvpArenaLinkPause`
  so neither player can lift it. Each copy decides this for itself from what
  it hears, so they pause within a moment of each other. The status line
  says `PAUSED - connection lost - waiting N s`. A frozen game (window being
  dragged, a hang) pauses the other side the same way.
* **Finding each other again.** The session searches as before, but with the
  parts kept: with `mode=auto` the fight's host only listens and its guest
  only calls; over a relay or Steam, where the transport decides who "hosts",
  the handshake does: `Hello` names the fight and the part each side had,
  and when they are the same fight and opposite parts, those parts stand
  (`reconnected into fight #N as GUEST (parts kept, the connection came up
  the other way round)`). The opponent's ship being announced again is not
  counted as a new arena entry.
* **Resume.** The guest throws away what belonged to the old stream (queued
  frames, the delta base, the jitter measurements, its copies of
  projectiles), sends `Resume` and then every order the host had not
  confirmed. Orders are numbered (`WeaponCmd`, `CrewOrder`, `SysCmd` carry a
  number; every `Frame` says which number the host has done), so none is
  lost and none is done twice. The host answers with a whole frame and
  announces every projectile that is still flying again (as spawns), then
  both unpause. `link: fight GOES ON (...) after N ms paused`.
* **Over.** If the connection isn't back within `reconnect_s` (60 s) the
  fight ends **without a result** on both sides (`FIGHT OVER - the connection
  did not come back ...`): from one PC nobody can tell whose line it was.
  A player who closes the game or goes back to the menu sends a goodbye
  (`Bye` / `ArenaLeave`); that is a **forfeit** at once (`VICTORY BY
  FORFEIT - the opponent left (game closed)`). A crash sends no goodbye and
  counts as a lost line.
* **Loss / UDP.** The stream stays ordered and reliable (TCP, a relay over
  TCP, Steam's reliable packets), so nothing is ever lost, only late. Late is
  handled in three steps: the jitter buffer (40-400 ms); the host not piling
  more frames onto a line that has stopped taking them (over 96 kB queued:
  frames are held back, events kept for the next one); the pause above. An
  unreliable state channel would only save the head-of-line wait of a single
  resent packet, which the buffer already covers; it is not built and not
  planned unless measurements between two PCs say otherwise.

Session part tested offline (`pvp/tests/run.sh`, test 10: line cut without a
goodbye, found again, parts kept although the host is the one that calls
this time, a different fight is not resumed, closing the game is "left").
The game part (pause, resync, forfeit line) is **untested**.

### The arena's environment (0.10)

One rule for every fight: **open space**. FTL's hazards are cleared on both
copies when the fight starts, and the game variables scripts use to tell
where the ship is (`loc_environment_*`, `loc_hazard_*`) are held at 0 on the
host and copied to the guest in every frame. That matters even without any
hazard: the hangar beacon the arena is built on counts as *atmosphere* in
Multiverse (`environments/atmosphere.lua`: `BACK_SECTOR_START`), which turns
air leaks round - open airlocks and breaches would not vent.

The host can turn one of FTL's hazards on for both ships with `hazard=` in
its `pvp_config.txt`: `asteroids`, `sun`, `pulsar`, `nebula`, `storm`. Both
copies call `WorldManager::ModifyEnvironment` (FTLGame.exe 0x5ee240), so
both draw it and FTL's own rules apply (nebula: sensors; an ion storm's
halved reactor is set for both ships with `SetSystemDividePower(17, 2)`,
which is what FTL's storm events do). What a hazard does is decided on the
host: its asteroids are announced like any projectile (the guest's generator
makes none), fires / ion / damage are state, and the guest's flash timer is
the host's. Multiverse's scripted environments (blue giant, gravastar, light
nebula) need their beacon's event and can't be chosen. **Untested.**

### Scripts written for one player (0.10)

Hyperspace asks `PvpLuaFilter` before every Lua internal-event callback (two
lines in `lua/LuaLibScript.cpp`). What a callback gets is looked up by the
script file it was defined in and the event (`LUA_RULES` in `PvpCombat.cpp`):

| Script (Multiverse 5.5.1) | Event | Host | Guest | Why |
|---|---|---|---|---|
| `tags/ai-system-target.lua`, `tags/ai-crew-target.lua` | `PROJECTILE_FIRE` | skipped | skipped | Re-aim weapons "fired from ship 1" (an AI ship in a normal game): `BIG_ION`, `BIG_ION_CHAOS`, `ION_INSTANT`, `BOMB_HEAL_SYSTEM`, `BOMB_HEAL_SYSTEM_STRONG`. In a fight ship 1 is the guest (and on the guest's screen the host), so the player's aim was overridden. |
| `tp-spam-bandaid.lua` | `CREW_LOOP` | skipped | skipped | A teleport lock for crew the AI moves; would have hit one player's crew only. |
| `instant-clone-heal.lua`, `toggle-exploit-fix.lua` | `SHIP_LOOP` | skipped | skipped | Ship 0 only, outside danger / after an event menu. |
| `events.lua` | `ON_TICK` | skipped | skipped | Ion-storm reactor rule for ship 0's reactor; the arena sets a storm for both ships. |
| `oneoffs/chaotic-coal-aug.lua`, `oneoffs/wonderdrone.lua`, `tags/drone-shooter.lua`, `tags/drone-missile-cost.lua` | their damage / fire / loop events | runs | skipped | Make projectiles or change drones with random choices; the host's result reaches the guest as spawns / state. |
| `damage-reduction-armor.lua` | `DAMAGE_AREA`, `DAMAGE_BEAM` | runs | runs with the host's roll | Rolls whether armor negates a hit and shows "negated". For that one callback the guest's `math.random` answers what the host's roll came to: `EV_DA` carries the damage as the host's scripts left it (hull damage taken to 0 = negated), `EV_BEAMNEG` names each room where a beam's was. The guest's replay of an impact is also given the host's final hull / system / ion damage in the innermost `DamageArea` hook. |

Every other callback of every script runs on both copies as before. A script
file that isn't one of the 50 this build was checked against (an addon) runs
unchanged and is named in the log once (`lua: script '...' is not one of the
scripts this build was checked against`). `pvp/INVENTORY.md`, section 7, has
one row per script and handler; `pvp/tests/lua_filter_test.sh` runs the
shipped filter against a real Lua.

**What scripts keep in their own variables** (locals, upvalues) is not
copied, and isn't meant to be: those live in the frame of the copy they run
in (tables indexed by that copy's ship numbers and object ids, display
state). The fight is the host's; the guest's scripts run on the host's state
(ship, system, room, weapon, drone and crew tables are synced, 0.9.1) and
only draw. The cases where a guest-side script would do more than draw are
the rows above.

**`Hyperspace.playerVariables` / `metaVariables`**: Hyperspace's C++ reads
them for events and the score only (`CustomEvents.cpp`,
`CustomScoreKeeper.cpp`), and an arena fight has no events. Of Multiverse's
scripts, a fight only reads the environment variables (synced, see above),
the speed-button setting (the game speed is fixed in a fight: `CFPS::OnLoop`
runs with speed level 0 whatever Hyperspace's hotkey, the console or
Multiverse's buttons set) and `prof_instant_clone_heal` (its script is
skipped). The story cursor (`her_cursor_*`) is set by its own event.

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
"Lua" below). 0.10: **per system** its power limits (`iTempPowerCap` / `Loss` / `DividePower`: events, hazards,
Multiverse's `mv-sys-limit`), ion lock timer, bonus and battery bars; **per
weapon** stored charges and boost level; **the reactor** (size, limits,
hacked, battery power); **cloak and battery timers**; **per door** health,
hacked, ioned, held open; **per crew member** the stat boost animations
drawn over it. Fires are listed by square of the ship's fire grid since 0.9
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
| Lua: scripts written for player-vs-AI, scripts that roll | filtered per script file and event; the guest rolls what the host rolled | 0.10, see "Scripts written for one player". The AI re-aim of `BIG_ION`, `BIG_ION_CHAOS`, `ION_INSTANT`, `BOMB_HEAL_SYSTEM`, `BOMB_HEAL_SYSTEM_STRONG` no longer applies to a player's weapons. Offline test of the filter passes; **not run in a fight.** |
| Lua: script-local variables, `playerVariables` / `metaVariables` | not copied (each copy's own frame of reference); the ones a fight reads are synced or fixed | 0.10: environment variables are the host's in every frame, the game speed is fixed, the one profile-dependent script is skipped. See "Scripts written for one player". |
| Stat boost animations over crew (poisoned, slowed ...) | state (per crew member: which boost definitions are drawn) | 0.10. The guest's copies of weapons carry no crew effects, so before this a boost a weapon gave had no animation on the guest. Untested. |
| Hazards / environments | state (Frame header) + spawn events + ordinary state | 0.10, see "The arena's environment". Open space by default. Untested. |
| Connection loss | pause on both sides, resume with numbered orders, forfeit on leaving | 0.10, see "When the connection drops". Session part tested offline. |
| Game speed (Hyperspace's speed hotkey / console, Multiverse's speed buttons) | fixed at normal for both in a fight | 0.10 (`CFPS::OnLoop`, innermost hook). Untested. |
| **Everything else, entry by entry** | - | **`pvp/INVENTORY.md`**: generated from the game data and the source by `pvp/tools/inventory.py`, which refuses to run through if any weapon tag, drone type, augment, race tag, script, Hyperspace source file with hooks, `_Extend` field or Lua event has no rule. Multiverse 5.5.1: 794 weapons, 176 drones, 547 augments, 282 races, 17 systems, 50 scripts, 80 Lua events, 101 Hyperspace files: every row is "integrated" or "not applicable" with its reason; none is open. |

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
   version and what is installed. Any mismatch refuses to start, with the
   reason on screen. *(Done — milestone 1.)* Since 0.10 "what is installed"
   is not the bytes of `ftl.dat` (a CRC of the whole file until 0.9.4) but
   its **contents** (`net/PvpDataHash`): `ftl.dat` is FTL's PKG archive
   (index of path / offset / size, optionally deflated entries; format
   checked against the 1.6.9 file: 3219 entries read, 189 under `data/`).
   Every file under `data/` (blueprints, events, layouts, scripts,
   `hyperspace.xml`) is hashed by path and unpacked content, independent of
   its order in the package and of how it is stored: **must be equal**.
   Everything else (images, sounds, fonts) is compared by path and size
   only; a difference is allowed and reported on both sides (`note: images /
   sounds differ ...`), because the host runs the fight and art can't change
   it. So two PCs whose mod manager wrote the same mods into byte-different
   packages can play, and a cosmetic-only addon no longer blocks a fight
   (anything that touches `data/`, as GenGibs' layout files do, still must
   match). A file that isn't a PKG archive falls back to the whole-file CRC.
   Only the few tens of MB under `data/` are read now, so the check takes a
   moment instead of seconds. Tested offline (`run.sh` test 9, incl. the real
   1.6.9 `ftl.dat`); **the modded 1 GB file has not been read by this code
   yet** (it is larger than what could be fetched from the test PC): if
   ftlman writes entries this reader doesn't expect, the log says `... is
   not read as a package (reason)` and the CRC is used as before.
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
   read-only question; 0.10: two function pointers, `pvpCallbackFilter` /
   `pvpCallbackDone`, asked before and told after each internal-event
   callback - four lines in the two dispatch loops).
   **We build on Hyperspace release tags, not upstream master** (branch `pvp`
   is based on `v1.23.2`), so the engine matches what Multiverse was made for.
   Move to a new tag deliberately when Hyperspace releases one.
8. **Two copies of FTL on one PC** must work for testing: `mode=auto`, and the
   session ticks from `CApp::GenInputEvents`, which keeps running while a
   window is unfocused.
9. **Opt-in:** no `pvp_config.txt` → PvP is off and Hyperspace/Multiverse play
   exactly as normal.

## PvP or Solo (0.12)

A copy that has a `pvp_config.txt` used to be a PvP copy on every start. Since
0.12 it asks first: a small Windows dialog, **PvP** / **Solo**, before FTL
opens its window.

* **Where.** The DLL's hook at the top of `CApp::OnInit` (`PvpHooks.cpp`,
  priority -9000 = the outermost hook, so before every other hook's part and
  before FTL's own `OnInit`, which is what creates the window:
  `CApp::SetupWindow` is called at FTLGame.exe 0x40354b). That is the game's
  main thread, outside the loader lock, and it is reached however the game
  was started: `FTLGame.exe`, Steam, GOG, `FTL PvP.bat`.
* **What.** `PvpModeDialog.cpp`: `DialogBoxIndirectParamW` with a template
  built in memory (two buttons with their own words - a MessageBox only has
  Yes / No - no resource file, no common-controls manifest needed in
  FTLGame.exe), topmost and in the foreground.
* **Solo** = the config that was read is thrown away for this run, so the
  session, the lobby and the test interface get the same empty config a copy
  without `pvp_config.txt` gets: plain Hyperspace + Multiverse. **The file is
  never written to or renamed.**
* **Closing the window** (X or Esc) quits the game (`ExitProcess`, nothing is
  loaded yet).
* **The last answer** is kept in `pvp_last_mode.txt` and is the default
  button next time (Enter takes it).
* **Not asked** when there is no `pvp_config.txt` or it says `mode=off`; with
  `ask_mode=0` (always PvP, as before); with the environment variable
  `FTL_PVP_MODE=pvp|solo` (shortcuts, scripts; the only way to choose off
  Windows, where there is no dialog); and with `test_api=1` - a test harness
  is driving the copy and nobody is there to click.
* **Test hook** (`test_api=1` only): a file `pvp_mode_test.txt` that says
  `pvp`, `solo` or `close` makes the dialog appear anyway, saves a picture of
  it (`pvp_mode_dialog_<pid>.bmp`, `PrintWindow`) and presses that button
  through the button's own click (`BM_CLICK`). Anything else in the file
  (`off`) = no dialog.

## Lobby and shop (0.11, protocol 23)

What a player does: connect; in the main menu and FTL's hangar a **PVP LOBBY**
panel shows both players (name, ship, where they are) and the starting scrap;
pick a ship in FTL's own hangar and press START; the run begins in a **shop**
(scrap set to the host's figure, FTL's store window open); buy; press
**READY**; when both are ready the fight starts as it always has. The names
are drawn over the two ships in the fight, on both screens.
`src/features/pvp/PvpLobby.cpp`.

| Step | How | FTL / Hyperspace code reused |
|---|---|---|
| Name | `name=` in `pvp_config.txt`, or click the name field in the lobby panel and type (max 16 characters). Sent in the player's record; drawn over that player's ship on both copies (green over your own on the left, red over the opponent's in the target window). | - |
| Starting scrap | The host's `scrap=` (default 150), changed with the panel's -50 / -10 / +10 / +50. Fixed once anybody is in the shop of that round. The guest's panel shows it. | `ShipManager::ModifyScrapCount` when the shop begins |
| Ship | FTL's hangar, unchanged: ship list, layouts A / B / C, Hyperspace's custom ships. **While connected, every ship and layout can be picked** whatever the player's save has unlocked (`all_ships=0` switches that off). It is a view only: the two questions the hangar asks (`ScoreKeeper::GetShipUnlocked`, `CustomShipUnlocks::GetCustomShipUnlocked`) are answered "yes" while the hangar is open in a connected session; `ScoreKeeper::unlocked`, `customUnlockedShips` and the profile file are never written, and the two places that award the "all ships" achievement ask the real state. | `ShipBuilder`, `ShipSelect`, `CustomShipSelect` |
| Shop: systems | Every system the ship has a room for and hasn't got is always on sale (first pages of the store). | Hyperspace's custom store: a `StoreDefinition` built in memory, `CustomStore::RegisterStoreDefinition` + `forceCustomStore` + `CommandGui::CreateNewStore` (FTLGame.exe 0x51fe60); FTL's `SystemStoreBox` |
| Shop: weapons, drones, augments, crew | A random assortment, picked by the host with its own seeded generator out of the blueprints FTL itself would put in a store (`rarity > 0`, commoner ones more likely): 12 weapons (two pages), 6 drones, 6 augments, 6 crew. Sent to the guest as names and prices (`ShopStock`). Each item once per player. | `WeaponStoreBox`, `DroneStoreBox`, `AugmentStoreBox`, `CrewStoreBox`; selling at half price is FTL's own SELL tab |
| Shop: missiles, drone parts | 15 of each at FTL's item price. No fuel and no repairs: an arena fight uses neither. | `ItemStoreBox` |
| Shop: system levels, reactor | FTL's upgrade screen (the SHIP button), as in a run. | `Upgrades`, `ReactorButton` (Hyperspace's per-ship reactor prices) |
| Ready | The panel's READY button (closes the store / ship screen first: FTL takes pending upgrades when the screen closes). Any change to the ship afterwards takes Ready back. | - |
| GO | The host sees both ready and both ships checked, sends `LobbyGo`; both announce their ship (`ArenaShip`) and from there it is the fight start that existed before: opponent built from the blueprint, `Loadout` rebuilds it to the real ship, crew roster in `Intent` / frames. | unchanged |

### Who decides what

Before the fight a player's ship exists only on that player's copy, so a
purchase is made there, by FTL's own store and upgrade code - which checks
scrap, slots and prerequisites the way it does in a normal run. The host does
not perform purchases; it **checks the result**. After every change a player
sends what its ship is now, next to what it was when the shop began
(`LobbyPlayer`), and the host works out from its own blueprints what the
difference must have cost (`Audit`):

* a new system must be one the ship's blueprint has a room for; its price and
  every level above the level it comes with cost what the system blueprint says;
* reactor bars cost Hyperspace's per-ship reactor prices;
* more of a weapon / drone / augment / crew race than the ship started with
  must come out of that player's stock for the round, as often as it is in it,
  at the stock's price (the drone a new drone control comes with: half its
  price, as FTL's store charges); fewer of something was sold: half its price back;
* missiles and drone parts at the stock's price, no more than the shop had;
* weapons and drones fit the blueprint's slots;
* the scrap left may not be more than `starting scrap - that sum`.

A ship that cannot be explained is **refused**, with the reason on that
player's panel, and a refused player cannot be ready, so there is no GO.
The host's own ship goes through the same check. In ordinary play `spent`
and `accounted` are equal to the scrap (the host logs both at GO).

What this is and is not: it catches a ship that differs from what the shop
allows - a bug, a desync, an edit made with the console. It is not
anti-cheat: the base ship is the one the player's own copy reports (both
copies have the same game data, hash-checked in the handshake), and a
modified game can lie about anything. Checking the reported base against the
host's own copy of the blueprint would be the next step if that ever matters.
A window of a few ms exists between the host's GO and the guest taking it, in
which a change would not be re-checked; the `Loadout` at fight start carries
the ship as it really is, so the copies still agree.

### Settings (`pvp_config.txt`)

| Key | Whose | Default | |
|---|---|---|---|
| `name=` | each player | Host / Player 2 | shown over the ship |
| `all_ships=` | each player | 1 | every ship in the hangar while connected |
| `lobby=` | host | 1 | 0 = no shop: the fight starts when both have started a run (the old flow) |
| `scrap=` | host | 150 | starting scrap for both |
| `shop_stock=` | host | `shared` | `shared`: both players get the same stock (each their own copy of it - buying does not take from the other). `per_player`: each player gets a stock of their own, from the same seed + player number |
| `shop_weapons=`, `shop_drones=`, `shop_augments=`, `shop_crew=` | host | 12, 6, 6, 6 | how many of each (three make a section, two sections a page) |
| `shop_missiles=`, `shop_drone_parts=` | host | 15, 15 | how many can be bought |
| `shop_seed=` | host | 0 | 0 = a new stock every round; another number = always that stock |

### Messages

| Message | Direction | Content |
|---|---|---|
| `LobbyPlayer` | a player -> host: its own record. Host -> everyone: every player's record with the host's verdict | player id, name, ship blueprint, stage (menu / hangar / shop / fight), ready, round, the ship when the shop began and now (scrap, reactor, missiles, drone parts, systems + levels, weapons, drones, hold, augments, crew races), verdict (none / ok / refused + reason, spent, accounted) |
| `LobbySettings` | host -> everyone | the receiver's player id, lobby on / off, round, starting scrap, stock mode, stock seed |
| `ShopStock` | host -> a player | round, the items (kind, blueprint, price), missiles / drone parts and their prices |
| `LobbyGo` | host -> everyone | round, the list of pairings (today one: player 0 against player 1) |

### Built for more players and more rounds

Robert's plan is a 4 - 8 player mode in the manner of an auto-battler: rounds
of 1v1 fights (plus fights against AI ships), a shop between rounds, interest
and streaks, the ship reset each round, consumables refilled, spectators on
the host's frame stream. What is built keeps that open, and where it does not
it is said here.

Already per player and per round:

* players are a table by **player id** (0 = the host; `MAX_PLAYERS` 8), each
  with name, ship, stage, ready, the round it belongs to, base and current ship;
* settings, stock and GO carry a **round number**; the host makes a new seed
  and stock after every GO; a `Ready` only counts for the round it was given in;
* the stock is kept **per player** on the host (that is what `per_player` uses);
* `LobbyGo` carries **pairings**, not "start";
* the audit is `Audit(player id)` against that player's base, stock and the
  round's scrap.

Does **not** fit yet, in the order it would have to be done:

1. **One connection.** `pvp::Session` is one link between two copies and
   decides who hosts by who accepted it. N players need a host with N - 1
   links (or a relay room with N members), player ids handed out by the host
   (`LobbySettings` already has the field; with two players the id is
   "host = 0, guest = 1"), and `LobbyPlayer` relayed to everyone.
2. **The fight is one pair on the host's copy.** A round of several fights at
   once needs each fight simulated somewhere: either the host runs every
   fight (FTL has one player ship and one enemy slot per process, so that is
   one headless FTL per fight) or each pair runs its own fight with one of
   the two as that fight's host, reporting the result to the lobby host. The
   second is what the present code can do; the lobby would then need
   `FightResult` messages and a per-fight host flag in the pairing.
3. **Scrap is one number for everyone.** Interest, streak bonuses and income
   per round need a per-player account on the host (`RoundSettings::scrap`
   becomes `Player::budget`, and `Audit` already takes the budget as a number).
4. **The base ship is "the blueprint as the run began".** With rounds, the
   ship of round N + 1 is the ship of round N plus the new purchases, reset to
   full hull: the base snapshot has to be the host's last accepted `now`
   (which the host has), re-applied to a fresh run of the same blueprint on
   the player's copy (weapons, drones, augments, crew, system levels: the
   calls `ApplyLoadout` makes for the opponent's copy, on the own ship).
   Not built.
5. **Consumables to a cap** (missiles, drone parts refilled each round up to
   what was bought): a `cap` per resource in the player's record; the stock
   message already carries the counts.
6. **Spectating.** A third copy that shows the host's frames is the guest's
   replay path without input; it needs the multi-link session of point 1 and
   a ship-0 / ship-1 pair that is not its own (the guest's view assumes "my
   ship is ship 1").
7. **AI fights.** The arena switches FTL's ship AI off for ship 1; an AI
   round would be an ordinary FTL fight on that player's copy with the
   result reported - cheap, but the result is then that copy's word.

### Test hooks

`state.lobby` (players with base / now and the host's verdict, settings,
stock, the store window's boxes, the name tags this copy draws, what the
profile really has unlocked next to what the hangar shows) and
`act lobby op=...` (`name`, `scrap`, `hangar`, `start`, `buy`, `upgrade`,
`reactor`, `page`, `open_shop`, `close_shop`, `ready`, `ships_view`). `buy`
presses the store box's own button (`StoreBox::MouseClick` with the mouse on
it: active and hovered -> `Activate` -> enough scrap -> `Purchase`, FTLGame.exe
0x506540 / 0x506570), `upgrade` / `reactor` the upgrade box's / reactor
button's own click, then close the screen. The panel's own buttons are
reached with raw `mouse` / `key`. The tests' `new_game` request goes
straight into the fight (no shop), so every older scenario runs as before;
`act lobby op=start` is the way through the shop. Scenario: `lobby_shop`.

## Organised games (0.14, protocol 26, organiser protocol 2)

Stages 1 - 3 of `MULTIPLAYER_PLAN.md`: a game of 2 - 8 players with a lobby,
player colours and a ship draft. The round loop (AI rounds, meta HP, the
timed shop, tournaments, spectating) is not built; what is built ends after
one PvP round and goes back to the lobby.

What a player does: **PvP** at the start; the main menu has **HOST GAME** and
**JOIN GAME** (top left). The host gets a lobby with slots; the others see the
game in a list (same network: LAN, ZeroTier, Radmin) and click it, or type the
host's address. In the lobby everybody sets a name and picks one of eight
colours (one each); the host sets players (2 - 8), rounds, starting scrap and
draft on / off, can kick, and presses **START GAME** when everybody is READY.
Then the **draft**: three ships each (picture, name, value, "you start with N
scrap"), take one. The run starts by itself with that ship, in the **shop**
that existed before, with that player's own scrap; READY; the fights start -
two at once in a game of four - with each player's name tag and crew outline in
its colour on both screens. When every fight is over the lobby shows the
results and the host opens it again.

### The pieces

| File | What |
|---|---|
| `PvpOrganiser.h/.cpp` | Pure C++ (no FTL): `pvp::Organiser` (one copy's part in a game: hosting = the organiser, or joined), the state (`OrgState`), the draft / scrap / pairing functions, `GameList` + `LanGameList`. Tested by `pvp/tests/organiser_test.cpp`: four organisers and four sessions in one process. |
| `PvpOrgGame.cpp` | The game side: the menu screens, the run started with the drafted ship, the fight link per pairing, the result report, the colours (name tag, crew outline), ship values from the blueprints, the test interface's `org` part. |
| `PvpShipValue.h` | The value formula (pure arithmetic). |
| `PvpLobby.cpp` | The shop, as before - now run over either the fight link (a direct 1v1) or the organiser link (an organised game), see "Two ways a shop is run" there. |
| `PvpSession` | The fight link: `mode=lobby` (idle until told), `StartLink` / `Park`, game and player id in the handshake. |
| `net/PvpTransport` | + `Listener` (many connections on a port), `UdpSocket`. |

### Two links

FTL runs one fight per process, so the organiser cannot run the fights.

* **Organiser link**: every player <-> the host's copy. TCP on the lobby port
  (`port + 1`, 27016; `lobby_port=`). Its own message numbers and its own
  version, `ORG_PROTOCOL_VERSION` (2), checked in `Join` together with
  everything the fight link's handshake checks (PvP version, protocol,
  Hyperspace, game data). A player with other mods is refused at the lobby
  door, with the reason.
* **Fight link**: the two players of a pairing, the 1v1 `pvp::Session` that
  was there before, unchanged in what it carries. The organiser names the
  fight's host (itself when it is one of the two, otherwise the lower id).
  That copy listens on `port` or, when that is taken (several copies on one
  PC), one of the next seven - never the lobby port - and tells the organiser
  where (`Listening`); the organiser tells the other one, which calls. The
  address the guest is given is the one the organiser sees the fight host
  at; if that is the organiser's own PC, the address the guest joined the
  game at. The handshake carries the game's number and the player's id
  (protocol 26): a link only ever joins the two players the organiser paired.

| Organiser message | Direction | Content |
|---|---|---|
| `Join` | player -> organiser | magic, organiser protocol, the fight link's `Hello` (versions, game data), name, wanted colour, game + id when coming back after a dropped line |
| `Welcome` / `Refuse` | organiser -> player | your id + the game's number / why not (full, started, other build, other mods, kicked, the host closed the game) |
| `State` | organiser -> player, whenever it changed | the whole `OrgState` as that player needs it (see below) |
| `Me` | player -> organiser | name, colour, ready |
| `Pick` | player -> organiser | draft number, which of the offered ships |
| `Listening` | fight host -> organiser | round, the port its fight link listens on |
| `Result` | fighter -> organiser | round, the winner's id |
| `Lobby` | both ways | one of the shop's four messages (`LobbyPlayer`, `LobbySettings`, `ShopStock`, `LobbyGo`), unchanged |
| `Leave`, `Ping`, `Pong` | | goodbye; sign of life (12 s of silence = gone) |

The organiser is the only writer of the state; clients send requests and show
what comes back. A player whose line drops in the lobby or the draft is out; in
a round it keeps its place (`connected = false`) and its copy calls again for
60 s (`Join` with game + id). **The host leaving ends the game for everybody**
(no host migration).

### The state (`OrgState`), with room for the later stages

Per game: id, name, phase (lobby / draft / playing / results), settings
(slots, rounds, scrap, scrap floor, draft size; carried for later: meta HP,
shop seconds, reroll cost), draft number, who has met whom.
Per player (by id, 0 = the organiser): name, colour, ready, connected; the
ships offered, the pick, the ship, its value, **its scrap account**; carried
for later: meta HP, wins / losses / win streak / loss streak (counted already),
eliminated, **its own shop seed and reroll count for the round**, and **its
loadout as the organiser last accepted it** (the shop audit's snapshot, set at
GO) - the reset between fights and "inspect another player's ship" read that.
Per round: number, kind (PvP / AI / shop / tournament), a countdown
(`msLeft`, for the timed shop phase), the pairings (a, b or nobody, the fight's
host, its address and port, done, winner).

### Finding games

`GameList` is the interface the join screen uses (`Start`, `Poll`, `Games`,
`Stop`); `LanGameList` is the one implementation. A Steam lobby list or a
list kept by a small server are two more classes; nothing else changes.

`LanGameList`: once a second a 6-byte question goes out by UDP to the lobby
port; every hosting copy answers the sender with its game (name, host's name,
players / slots, phase, PvP version, protocol, TCP port). The question is sent
from **one socket per IPv4 address of this PC** (plus one unbound), each to
255.255.255.255, to its network's x.y.z.255 and - the unbound one - to
127.0.0.1. One socket per address because a broadcast to 255.255.255.255
leaves by one network only (on Windows the one with the best metric, rarely
the ZeroTier adapter); bound to the ZeroTier address it leaves by ZeroTier.
Answers are unicast, so players need no fixed port and several can look from
one PC. A game that stops answering leaves the list after 4 s. A game of
another build is shown greyed with its version.

**Not tested: two PCs.** On one PC the question to 127.0.0.1 is what finds
the game; whether the broadcast crosses a real ZeroTier network needs a
second machine (ZeroTier carries broadcast; a network with "broadcast" off in
its settings would not). JOIN BY ADDRESS does not depend on it.

### Colours

Eight, none near the red FTL gives an AI's crew (`ORG_PALETTE`; the test
checks the distances): Blue, Green, Yellow, Orange, Purple, Cyan, Pink,
White. The organiser gives a joining player the colour it asks for if free,
otherwise the first free one; a request for a taken colour changes nothing.
They travel in `State`, so every copy has everybody's.

In a fight of an organised game (`PvpOrgShipColour`):

* **name tags** (`PvpLobby.cpp`): each in its player's colour (a direct 1v1
  keeps green / red);
* **crew outline**: FTL draws a crew member as a tinted glow strip under the
  sprite (`CrewAnimation::OnRender`, FTLGame.exe 0x46c7f0). The tint is one of
  four colours private to that function: `COLOR_RED` for somebody else's crew
  (colourblind mode: `COLOR_CB_BLUE`), `COLOR_YELLOW` for the player's own
  when not selected, `COLOR_GREEN` when selected or under the mouse. A hook
  round the function swaps red, blue and yellow for the owner's colour for the
  length of that call and puts them back. So a crew member has the same
  outline on both screens, aboard either ship; a selected one stays green
  (that says "selected"). The three addresses are read out of the function's
  own instructions (`F3 0F 10 1D <addr>` at +0x6cf78, +0x6d03d, +0x6cc06 from
  the exe's base) and checked; on another FTL build nothing is changed and the
  log says so. An AI enemy is never tinted (the hook only acts in a fight
  between two players of an organised game).

### The draft and the ship's value

At START the organiser's copy lists every ship the hangar offers in PvP
(FTL's ten x three layouts unless Hyperspace hides that page, + every custom
ship and layout: `AllShips`), works out each one's value, and deals: one
shuffled deck, three each, so nobody is offered a ship somebody else is (with
fewer ships than 3 x players: no ship twice in one offer). Every player sees
everybody's offers and picks. **The pool is every layout the hangar has: A, B
and C of every ship are separate candidates** (312 with Multiverse 5.5.1,
`state.org.draft_pool`; Hyperspace has no layouts beyond C).

On the draft screen, **pointing at a ship** shows its description (the
blueprint's text, as the hangar's ship list has it), and **INFO** opens FTL's
own hangar on that ship as a preview: the ship with its rooms and systems, its
crew, weapons, drones and augments, and the hangar's own info box for whatever
the mouse is on (a weapon's stats, a crew race's abilities, an augment's
text) - nothing of that is drawn by us. A strip at the top (between the
ship's name and the difficulty buttons, clear of the info box) has BACK and
TAKE SHIP. It is a look, not a choice: the hangar's START and Enter are not
passed on, and if the player switches ship or layout there the hangar goes
back to the ship looked at (`TickPreview`). Esc closes it. Crew names and
looks changed there are the hangar's own and carry into the run.

Value (`PvpShipValue.h`, numbers read in `ShipInput`): weapons, drones,
augments (hidden ones too) at blueprint cost; each starting system at its buy
price + the levels above the level it is sold at, at the blueprint's upgrade
costs; every reactor bar at the price the upgrade screen asks on that ship;
crew at the race's store price (the blueprint's `crewCount` crew and
Hyperspace's; a "one of this list" slot: the list's average); (hull - 30) x 3;
missiles, drone parts and fuel at the item price. A single price above 300 is
a "never sold" marker in the data and counts as 300.

`starting scrap = host's figure - (ship value - REFERENCE)`, the difference
limited to +- 3/4 of the host's figure, and not below `scrap_floor` (30).
The reference is **one number for the whole game: the median value of the
whole draft pool** (1170 with Multiverse 5.5.1), worked out by the organiser
at START from its blueprints and sent to everybody in the settings
(`draftReference`, organiser protocol 2). So a ship's scrap depends on that
ship alone: the same ship always starts with the same scrap, whatever else
was offered next to it (Robert, 2026-12-03). The limit keeps a value far out
(forty crew, a flagship) from emptying or flooding a shop: with 150 a player
starts with 37 to 263. The draft screen shows every option's scrap, the other
players' too. (History: first the average of the three offered without a
limit, then their median with the limit, builds up to df0304e.)
The pick sets the player's scrap account; the
shop then starts with it (`LobbySettings` already carried a scrap figure per
receiver) and the organiser's audit checks every player against **its own**
budget and against the ship it drafted.

`cmd ship_values` (test interface) / the MCP's `ship_values` list every ship;
the table is `pvp/ship_values.csv` (see "Status" for what it shows).

What the formula cannot see: room layout, a ship's free 0-cost augment or
built-in gimmick, the real worth of artillery, crew stats beyond the store
price. The plan's "small per-ship correction table" is not built.

### The round that exists

`playing`: the organiser pairs the players (random; pairs that have met least
first; an odd player has no opponent and just sits in its shop). Each copy
starts its run (`StepRunStart`: NEW GAME, the ship, START - with draft off the
player uses the hangar himself), each pair's fight link comes up while they
shop, the shop is the organiser's (stock, audit, GO when **every player who
has an opponent** is ready and checked). Each fighter reports the result when
a ship is destroyed or the opponent leaves (`Result`; the first report for a
fight stands, a different second one is logged). All fights done: `results`;
the host's BACK TO LOBBY starts over.

### Settings (`pvp_config.txt`)

| Key | Default | |
|---|---|---|
| `mode=lobby` | (the launcher's default from 0.14) | nothing is connected at start; HOST GAME / JOIN GAME. The two buttons are also there with the older modes until a direct link is up; using them ends that mode's search for this run of the game. |
| `lobby_port=` | `port` + 1 | the game's TCP port and the list's UDP port |
| `slots=`, `rounds=`, `scrap=`, `scrap_floor=`, `draft=` | 4, 8, 150, 30, 3 | what HOST GAME starts with; all but the floor can be changed in the lobby (`draft=0`: no draft) |
| `game_name=` | "<name>'s game" | |

### Test hooks

`state.org` / `cmd org` (role, screen, the buttons drawn with their centres,
the game list with where the question was sent, the whole game state, the
fight link, the crew tint's state and call count), `act org op=...` (host,
list, join, name, colour, ready, settings, kick, start, pick, back, leave -
each through the function its button calls), `cmd ship_values`, `info.org`.
The MCP: `launch_group`, `org`, `org_game`, `ship_values` (`pvp/mcp/README.md`).

### Status: the test PC, 2026-12-03 (builds 0872714 -> 1f407e1)

Four copies of FTL on one PC (`launch_group 4`, all four up, same build and
game data), driven by `org_game` through the buttons' own functions:

* **Lobby.** Copy a hosts; b finds "Rob's game" in its list (the question went
  out from `any`, 192.168.4.31 and 192.168.195.72 - the PC's second network -
  to 255.255.255.255, x.y.z.255 and 127.0.0.1; the answer came back with the
  host's address) and joins from the row; c and d join by address. Four
  players, four colours; asking for a taken colour changes nothing. Shots:
  `0872714_menu_host_join_buttons_copy_d_half`, `0872714_join_list_copy_d`,
  `0872714_lobby_host_4players_copy_a`, `1f407e1_lobby_client_copy_b_labels_fixed`.
* **Draft.** Twelve different ships offered, three each, with pictures
  (`0872714_draft_copy_b`); every pick gave `150 - (value - average of three)`
  with the floor, the same table on all four copies.
* **Shop.** Every copy's run started by itself with the drafted ship and its
  own scrap (30, 30, 204, 189); both fight links up, hosted by the players the
  organiser named, on ports 27015 and 27017 (27016 is the lobby's).
* **Fights.** READY on all four: two fights at once (1 v 3, 0 v 2). Name tags
  in the players' colours on both screens; crew tint "found", thousands of
  calls per copy; `0872714_fight_1v3_copy_b_...` and the zoom
  `0872714_zoom_crew_outlines_...`: Ann's crew outlined green on her own ship,
  Dee's orange on his.
* **Result.** Each fight ended by Lua on its host: both results reached the
  organiser, one win / one loss each, phase `results` on every copy.
* **Draft extras** (build df0304e, real mouse moves and clicks): the
  description under the cards while the mouse is on one
  (`daf18ae_draft_hover_description_copy_a`); INFO opens the hangar on the
  ship; a click on a weapon box and on a crew box shows FTL's info box in full
  (`df0304e_preview_weapon_info_...`, `df0304e_preview_crew_info_real_click`);
  a click on START there does nothing; TAKE SHIP takes the ship and closes
  the hangar. On daf18ae the panel covered half the info box and START
  started a run in the middle of the draft: both fixed.
* **A crash found on the way, fixed:** leaving a run while the shop's store
  window is open (Esc > hangar, or the tests' `lobby start` twice) and
  starting another killed the game within a second of the new run, every time
  (1f407e1; not known whether older builds did, the tests never took that
  path). FTL keeps the store screen "open" across runs, pointing at a store
  that is gone; calling its Close when the run is left crashed on the spot
  (9856320). Now only the two open flags are taken down
  (`PvpLobbyArenaLeft`); on df0304e the second run opens its shop.
* **1v1 regression** (`launch_pair`, the direct mode, `run_scenario all`): on
  1f407e1 17 pass, `weapon_types` failed one step (`sync:` lines pairing) and
  `lobby_shop` was blocked (the random stock's item could not be bought). On
  **df0304e: 19 pass, 0 fail, 0 blocked.**

Seen, from running four copies in one folder (not from this code as far as
seen): FTL's "unable to save progress" window on one copy (four processes
write one save folder) and FTL's crash-report question with missing texts on
the menus of copies started after the first. Our lobby screens draw over that
question and take the clicks.

Not tested: two PCs (ZeroTier list, firewalls, a fight host that is not on the
organiser's PC), a dropped organiser line in the real game (offline test
only), kick and draft-off in the real game (offline + fake-game tests only),
typing into the name / address fields by keyboard, colourblind mode.

### `pvp/ship_values.csv` (312 ships, build 1f407e1)

Mean 1247, median 1170, sd 440; 80 % of the ships lie between 993 and 1512.

* The first table showed two faults, both fixed: prices that are markers for
  "never sold" (999, 9999, 2147483647: unique crew, a cloaking level that
  cannot be bought) put five ships at 8000 - 12700 - a single price now counts
  for at most 300 (`capped_prices` in the csv: 14 ships); and the crew of
  `<crewCount>` was not counted at all.
* Vanilla A layouts, as expected at the low end and close together: Kestrel
  904 (the second lowest of all), Crystal 972, Zoltan 1003, Slug 1012, Fed
  1031, Stealth 1037, Mantis 1053, Lanius 1063, Engi 1087, Rock 1125.
  The Kestrel in parts: weapons 115 (45 + 70), systems 362, reactor 210
  (8 bars), crew 105 (3 x 35), consumables 62, hull 0.
* Outliers above mean + 2 sd, all explained by content, none corrected:
  `CREW_SHIP_WITHER` 7485 (40 crew), `PLAYER_SHIP_PLEASUREFLAG` 3327 (21 crew,
  16 reactor bars), `PLAYER_SHIP_FLAGSHIP_2` 2481, `PLAYER_SHIP_SYLVAN_3` 2325.
  Whoever is offered the first would start at the floor; such ships could be
  left out of the pool or given a table entry (not built).
* Nine ships have no crew in the blueprint (automated ships, and one
  crewser): their crew value is 0, which is right for the drones-only ones.
* Fuel is 0 in every Multiverse ship definition, so it adds nothing.
* `CREW_SHIP_WITHER` in parts: 40 crew entries in the blueprint (4815: prices
  5 to 500, one 999 capped), 16 systems (1447), weapons at level 6, 12 reactor
  bars. The numbers are the data's; whether the hangar really puts all forty
  aboard was not looked at.
* **The swing was large next to the host's 150 scrap** with the first formula
  (average, no limit): one player's three ships were worth 789, 962 and 1372,
  giving 402, 229 or 30 scrap. Now it is the pool's median (1170) with the
  +- 3/4 limit. Against the table: a quarter of the ships are worth more than
  1336 and a tenth less than 993, and with 150 scrap **more than half of all
  ships sit at one of the two limits**: 96 of the 312 at 37 (worth 113 or more
  over the median) and 76 at 263. The limit makes the scrap nearly a
  three-step scale (rich / in between / poor); a wider limit, or scrap per
  two points of value, would spread it. The exchange rate (one scrap
  per point of value) is still a balance question for play.

### Open points

* Two fighters reporting different winners (both ships destroyed in the same
  frame, a modified copy): first report stands. A fight host's word could be
  the rule instead.
* A fight that never ends (both idle) holds the round: the plan's 5-minute
  limit is stage 4.
* No host migration; no rejoin after the game was closed.
* The organiser trusts a player's `Listening` port and its own view of that
  player's address; a fight host behind another NAT than the organiser sees
  would not be reachable (same-network play is the supported case).
* A player in green has the outline FTL uses for "selected": his selected crew
  look like his unselected ones.

## Pausing

Disabled for PvP, with one exception since 0.10: both games pause while the
connection is down or silent (see "When the connection drops"). FTL also pauses on its own when menus, options or event
windows open; those must keep game time running during PvP (hook FTL's pause
checks). Milestone 3.

## Status (code as of 0.14.0, protocol 26; test PC sessions of 2026-12-02 and 2026-12-03; 0.14's results are under "Organised games")

### After the first real game (0.11.0, Robert host, a friend guest, over ZeroTier): builds 3f4202e -> 846a5a4

The lobby, the shop, READY and the fight worked and every outcome was the
same on both screens. What was wrong was on the guest's screen (and one thing
on both). Found with a new test tool, `act film`: a run of frames of both
copies, each frame with every projectile's state. Evidence per item:
`pvp-logs/fable_run9_progress.md`, pictures in `pvp-logs/shots`.

| Reported | Cause | Fix | Seen on the test PC |
|---|---|---|---|
| Beams show only briefly on the guest, without their trace (own and enemy beams) | A beam sweeps from `target1` towards `target2`; the point it has reached is `Projectile::target` / `final_end`, moved by `BeamWeapon::OnUpdate` (FTLGame.exe 0x435ec1) until it is a beam length from `target1` (0x435f33). The guest fires its copy of the weapon with the aim points as the host's weapon had them stored, and FTL's `Fire` turns a beam's two points round, so the copy was built from the far end. `target1` / `target2` were corrected when the copy was bound to the host's beam, the reached point was not: a whole beam length from `target1` in its first frame, so it was over | The sweep of a bound beam starts at the host's first point (`GuestBindVolley`) | Before (3f4202e): host `final_end` 105 -> 275 over 18 frames (1.2 s), guest one frame at 275, gone in the next. After (3d288cb): 18 frames on both, the same point in each, for the host's beam and for the guest's own; the same picture on both copies |
| Flak pieces don't show on the guest | **A flak drone's:** a drone's flak piece is a `LaserBlast` whose picture is one of the weapon's `<projectiles>` images (`CustomDrones.cpp`); the guest made its copy of a drone's shot from the weapon blueprint (`CreateLaserBlast`), which has no such picture. The guest's log says it for every shot: `projectile #25 looks like 'debris_med' on the host (frame 0), our copy was made as ''`. **A flak weapon's:** not reproduced - see below | Protocol 24: every projectile's picture travels with it (flight animation by name, the frame it stands on, the "fake piece" flag), for volleys and for projectiles announced outside a volley | The drone's pieces are drawn on the guest, same picture and place as on the host. Flak weapons (Flak I from each side, Chain Flak): all pieces (real and fake) had the same picture, frame and positions on both copies through the whole flight and are drawn on the guest - **and already had the right picture before the change** (no log line says otherwise). So "weapon flak invisible" was not seen on one PC; the pieces are small and dark grey on a dark hull |
| A flak drone's shot went through the shield | **Real, on both copies - and the arena's doing.** A shot only meets a shield when it crosses the bubble's edge from outside (`ShipManager::CollisionShield` 0x498830 tests the START point first, 0x498943, and reports nothing when it is inside). A combat drone flies between points on an ellipse 15 % outside its target's "shield shape" and fires at those points. That shape is `Ship::GetBaseEllipse` (`ShipManager::GetShieldShape` 0x724250), which for a ship that isn't ship 0 is placed for an enemy layout; the arena re-centres the opponent's bubble on its rooms, but did so in the shield system only. On the host (which runs the fight) the guest's ship is ship 1: orbit round 251,285, bubble round 251,175 (MV Kestrel, both 350 x 220), so half the orbit points lay inside the bubble | (1) In the arena a ship's shield shape is its shield system's bubble, for everything that asks (and a destination FTL picked from another ellipse is moved). (2) FTL itself fires about one shot in ten while the drone is crossing the ship, from inside (seen on ship 0, whose geometry was never touched): in a PvP fight a combat drone now holds its shot until it is outside the bubble. That is a rule of ours on top of FTL's, the same for both ships; beam drones are unchanged | 3d288cb: guest's drone at ship 0: 12 of 12 shots met the shield; host's drone at ship 1: about half did not. 8bc8f50 (fix 1): the drones' positions against the bubble have the same spread for both ships (0.03 .. 1.44 / 1.43); at ship 1 32 of 33 met the shield, at ship 0 32 of 36. Fix 2 (846a5a4): see the last run below |
| No laser when crew attack a system or a door on the guest (fine against crew) | A crew member's shots are made by `CrewAnimation::UpdateShooting` (0x47d030), aimed at `CrewAnimation::target`; FTL sets that in `SetDirection(position, goal)` (0x473c50) from `CrewMember::UpdateRepair` (sabotage) and `UpdateMovement` (a door in the way), both switched off on the guest, so the target stayed where it was and UpdateShooting found it "too far, in another room". Against crew it worked because `CheckFighting` still runs there | Protocol 24: the shooting target and `bExactShooting` travel with every crew member's animation state | Boarders at the shields system and at a level-2 door: the guest's copy has the host's target (the room's centre / the door), `anim_shots` 1, and the red shots are in the guest's frames where they are in the host's |
| The opponent's rooms show no interior art (med unit, consoles ...) | FTL loads a system room's interior picture for every ship (`ShipManager::AddSystem` 0x49d0aa -> `ShipSystem::SetFloorImage`) but draws it for ship 0 only: `ShipSystem::OnRenderFloor` (0x6156d0) tests `iShipId` at 0x615713, `CloakingSystem::OnRenderFloor` (0x609680) returns at once. So it was missing on **both** copies (each copy's ship 1 is the opponent) | The test is passed for the opponent's systems for the length of FTL's own drawing call (`PvpArena.cpp`); the stand-in console FTL draws in an enemy's system room (`Room::OnRenderSystem` 0x46a9ce) is left out where an interior picture is drawn. `ShipManager::OnRender` (0x49adcf) already skips rooms the sensors don't show | Both copies, both seeing all 21 rooms: the opponent's ship has the same interiors as the own ship |
| The guest's green destination square is on the wrong square when crew walk to another room | The wire had the room a crew member is IN and the number of the square it is going TO; the guest put that square into the room it was in. FTL draws the green square at `currentSlot.worldLocation` (`CrewMember::OnRenderPath` 0x470c70) | Protocol 24: the destination room travels too | Real clicks on the guest (select, right-click a room four rooms away): the green square is in the destination room while the crew member is still walking through the rooms between |
| The shop's panel covers FTL's info box | The panel sat right of the store window (x 928, y 96), where FTL shows the info box of the item under the mouse (from x 930, y 150 down to y 610 with a weapon's tip) and the upgrade screen's level table | The panel is in the column left of the store (8, 296, 316 x 226), under the crew list. One coordinate system: FTL draws everything, the panel included, into its 1280 x 720 frame and scales that to the window as a whole, so the layout is the same at every resolution and in full screen | Store with a system, a weapon and a crew member under the mouse, the upgrade screen, the equipment screen: info box and panel both whole. READY clicked with the mouse at its new place on both copies -> GO |
| PvP or Solo at the start | (feature) | see "PvP or Solo" | Test hook `pvp`: dialog shown before the window on both copies (picture), PvP pressed, both connect. `solo`: `PvP is off for this run`, Hyperspace + Multiverse load, no test interface although the config asks for one, no session, `pvp_netlog.txt` untouched. `close`: `quitting`, the log ends there. Last answer `solo` in `pvp_last_mode.txt`: Solo is the default button. **Not run:** `ask_mode=0`, `FTL_PVP_MODE`, a human's click (the harness never gets the dialog without the hook) |
| GOG: the installer refuses an unmodded ftl.dat | The installer knew "unmodded" only as the Steam file's hash | An ftl.dat is unmodded when it is FTL's archive and holds no file a mod install leaves (`data/hyperspace.xml`, `mod-appendix/`); its 189 `data/` files are then compared with the Steam copy's (`pvp_steam_vanilla_data.txt`, names and checksums) and the differences written to `pvp_vanilla_data_diff.txt` | **Not executed** (no PowerShell in the build environment, no GOG copy). Whether a GOG copy can play a Steam copy is **not known**: of the 189 vanilla data files Multiverse replaces 15, appends to 22 and leaves 152, so 174 of them are part of the modded game's content hash; one differing file there and the handshake says the mods differ. The installer on a GOG PC says which |

**The flak weapon in the real game** (its log is in the installer-test copy,
`pvp\install-test\test-ftl\pvp_netlog.txt`): MV Kestrel against MV Kestrel,
`SHOTGUN_1` in slot 1 aimed at room 11 (4 volleys), a `FLAK_1_AMP2` drone
(29 shots) and a `GUARDIAN_1_MISSILE` out, ping 18 ms, guest buffer 100 ms.
The guest's player saw none of the flak, gun or drone. On the test PC the
same weapon's pieces are drawn on the guest: alone, with the flak drone out
at the same time, through a relay that holds every chunk 60 ms + up to 50 ms
(new: `relay.py --delay-ms / --jitter-ms`), and on the old build a0654b0
itself with a flak drone out (screenshot: the pieces leaving the host's
weapon in the guest's target window). So what hid the GUN's pieces on the
friend's PC is **not found**; only the drone's is. What is different there
and can't be tested here: another PC, an install made by the installer. If
it happens again on 0.12: the guest's `pvp_netlog.txt` says whether its
copies were made (`shot #N never left our copy`, `impact of shot #N but we
have no copy of it`, `SYNC PROBLEMS` in its status line).

### Scale to fit (0.12, builds 264ba9e -> 850625c); the opponent upright: on hold

Robert's decision after the first game: two flagship-size ships overlap; the
opponent should be shown like a normal FTL enemy, bow up.

**What overlapped.** Not the hulls: PLAYER_SHIP_FLAGSHIP and
PLAYER_SHIP_PLEASUREFLAG are 530 and 641 px of hull art, which fit side by
side. Their shield bubbles are 682 and 805 px wide; our bubble ran under the
opponent's window and off the left edge, the opponent's was cut by its
window. The same is true of two MV Kestrels (700 + 700 px of bubble).

**The rule** (`CombatControl::AddEnemyShip` hook, PvpArena.cpp). A ship's
width is the widest of hull art, room grid and shield bubble; its height the
taller of hull art and bubble. If the two widths add up to more than 1278 px,
both ships are drawn at `1258 / sum`, rounded down to 0.01, never under 0.5
(and never more than `570 / tallest`). Both copies work it out from the same
two blueprints, so they get the same number: flagship against pleasure
flagship 0.84, MV Kestrel against MV Kestrel 0.89. **This scales nearly every
Multiverse match**, not only the flagships: counting the bubble is a choice
(it is what makes the picture look like FTL's own, where the bubble is never
cut); taking the bubble out of `extent()` gives back full-size ships with
cut bubbles.

**One place for drawing, one for the mouse.**
* Ours: FTL's `CommandGui::RenderPlayerShip` (0x51eea0) already scales about
  a centre for the jump animation; the hook hands it our scale with
  `shipPosition` as the centre. Theirs: `CombatControl::RenderTarget`
  (0x55ff00) translates to `position + targetPosition` and draws; the scale
  goes in at the first thing drawn there (`CompleteShip::OnRenderShip`) and
  FTL's own pop takes it away. So a ship point p is at `origin + scale * p`,
  and everything FTL draws inside those two calls follows: hull, rooms,
  crew, doors, the shield bubble, shots and drones in that ship's space,
  beams, damage numbers, the aiming marks. The window, its clipping and its
  texts are drawn outside and stay full size.
* The mouse: `CommandGui::MouseMove / LButtonDown / LButtonUp / RButtonDown /
  RButtonUp` (innermost hooks) hand FTL `origin + (mouse - origin) / scale`
  when the mouse is on a ship's room grid (14 px margin, for airlocks), the
  real position anywhere else. Everything FTL does with the mouse on a ship
  starts there. A drag keeps the mapping it started with; the crew
  selection box (drawn by `CrewControl::OnRender` from the two stored mouse
  positions, full size) gets the real positions for the time it is drawn.
* `IsPointInTargetBox` also accepts a mapped point that lies outside the
  window. The name tags and the test interface (`info.view_*`) use
  `PvpArenaView`.

**Seen on the test PC** (0f59f6b, both copies; `shots/0f59f6b_scaled_*`):
flagship against pleasure flagship and Kestrel against Kestrel fit with
their bubbles; with real mouse clicks at positions worked out from
`origin + scale * room`: a crew member selected and sent to a room (guest),
a beam aimed with its line drawn from the first click to the cursor (guest),
a laser aimed at room 11 and fired there twice (host), a door hovered and
opened (host), a drag selection (host: the right crew member; the box itself
was drawn in the wrong place until 850625c); a laser volley filmed on both
copies arrives at the scaled ships' rooms; compare 0 hard differences.
On 850625c: the drag selection box is drawn from the press to the cursor
(`shots/850625c_scaled_*`), and `run_scenario all` passes 19 of 19 (its
fights are MV Kestrel against MV Kestrel, drawn at 0.89).
**Not tried with real clicks:** hacking, mind control, teleporter and
temporal targeting (they take the mouse through the same `CombatControl`
functions as weapon aiming), crew sent to the opponent's ship, tooltips.
**Known leftovers:** asteroids in a hazard arena are drawn by
`CommandGui::RenderStatic` itself and are not scaled; the scaled pictures
are filtered pixel art (0.84 of a 35 px room); the two copies place our own
ship from its real bubble centre, so a few px of hull art or bubble can
still be off the left edge.

**The opponent upright: not built, on hold.** FTL does not turn enemy ships
when it draws them (`RenderTarget` has no rotation; a normal enemy faces up
because its layout and art are authored that way; `ShipGraph::
ConvertToWorldPosition` 0x45ab00 has a rotation but one caller in the whole
exe). A quarter turn of the drawing lays crew sprites, room icons, damage
numbers, bars and text on their side; each would have to be turned back and
every click given the inverse.

### The opponent faces us (0.13, protocol 25)

The play-testers' main complaint about 0.12: both ships are player ships,
drawn bow to the right, so a fight looks like a chase. Now each player sees
their own ship on the left facing right and the opponent's on the right
facing **left**. It is a mirror image left to right, not a half turn (that
would also stand the ship on its head).

**It is the scale-to-fit transform with the x scale negative.** In the
opponent's view a ship point p is drawn at

    x = origin.x + scale * (axis - p.x)      y = origin.y + scale * p.y

with `axis` = the left end + the right end of what is shown of that ship
(hull art, room grid, shield bubble, as `extent()` measures them), so the
mirrored picture fills exactly the span the unmirrored one did: the window,
its size and the layout are the same with the mirror on or off. It is put in
at the same place as the scale (`CompleteShip::OnRenderShip` inside
`CombatControl::RenderTarget`, PvpArena.cpp: translate by `scale * axis`,
scale by `(-scale, scale)`), and FTL's own pop takes it away. **Nothing of
the fight is touched**: every position FTL works with and every position on
the wire is the ship's own, as before. The two copies would stay in step even
if they drew differently.

**What follows the mirror by itself** (everything FTL draws between that
call and its pop, 0x5600d4 - 0x5603d2): hull, base and floor art, rooms,
system interiors, walls, doors, the shield bubble (its centre with it),
weapons on their mounts, fire, breaches, smoke, crew and their positions,
shots and drones in that ship's space (orbits, entry and impact points),
beams (start and sweep), the green destination squares, the beam aiming
line.

**What is drawn at its mirrored place but turned back, so it reads the right
way round** (`PvpUnflip`: a second mirror about the picture's own middle):

| What | Where it is drawn |
|---|---|
| the system icon in a room | `ShipSystem::OnRender` (0x6141d0) |
| damage numbers, MISS, RESIST (ship, shield, drones) | `DamageMessage::OnRender` (0x59cca0) |
| the aiming marks with the weapon's number | Hyperspace's `WeaponControl::RenderAimingWeapon` |
| the teleporter, hacking and mind control marks | FTL's four `CachedImage`s in `CombatControl`, by their own mirror switch for the length of `RenderTarget` |
| the temporal mark, Hyperspace's crew-teleport marks | `TemporalSystem.cpp`, `CustomCrew.cpp` |
| a crew member's health bar, stun and mind control icons | Hyperspace's `CrewMember::OnRenderHealth` |

The name tag, the window's bars, texts and system icons, tooltips and the
mouse pointer are drawn outside the view and were never mirrored.

**Crew sprites are mirrored with the ship.** They are top-down pictures with
a walking, shooting and working direction; mirrored, a crew member that
walks towards our ship is drawn walking that way, shoots at what it shoots
at and faces the console of the (mirrored) interior it mans. Turned back,
each would walk backwards and shoot away from its target.

**Shots.** A weapon's shots leave along `currentFiringAngle`, which is in the
ship's own coordinates (cfd014a: 0 = towards the bow for a mount with
`rotate="true"`, the way the weapon is drawn on it). The mirror shows that
as "to the left, out of the mirrored mount, towards our ship"; the angle
itself needed no change, and must not get one (both copies fire through the
same function, and the host's positions are the ship's own). Where a shot
enters the target's space has no side to it: `Projectile::
EnterDestinationSpace` (0x44edc0) rolls an angle all the way round
(`random32 % 360`) for every ship, so shots arrive from any direction on
either ship, as in FTL.

**The mouse** goes through the inverse in the same five `CommandGui` mouse
functions as scale to fit (`MapMouse`): FTL is handed
`origin + (axis - (mouse - origin.x) / scale)` across. For the mirrored
opponent that is done in the whole of its window - a beam's second point and
a selection box may leave the room grid - except the two strips that are
FTL's interface and get the same mouse position (`CombatControl::MouseMove`
0x567840): 80 px at the top (hull and shield bars) and 50 px at the bottom
(the system icons), unless a room is drawn there. Without the mirror it is
the room grid plus 14 px, as in 0.12. The crew selection box is drawn through
the forward transform. FTL then sees our room grid where it would be at full
size and the opponent's where it would be unmirrored; the log says once per
fight whether those two ranges are apart (`arena: mouse ranges as FTL sees
them`).

**The setting.** `mirror_opponent=1` (default) in `pvp_config.txt`; `0` is
the 0.12 picture. The **host's** value counts: it travels in every Frame
with the arena's environment (one more byte: protocol 25), the guest starts
with its own and switches when the first Frame is there. It can change in
the middle of a fight (the test interface's `act mirror` does that on the
host).

**Seen on the test PC** (build fcaa162, both copies, 2026-12-02; pictures in
`pvp-logs/shots/fcaa162_*`, details in `pvp-logs/fable_run10_progress.md`):

* MV Kestrel against MV Kestrel (drawn at 0.89), flagship against pleasure
  flagship (0.84), and the two least symmetric layouts in Multiverse
  (`PLAYER_SHIP_SSLG_3` against `PLAYER_SHIP_CRYSTALLINE`, 0.81): the
  opponent faces left on both screens, top stays top. The same matches with
  the mirror switched off in the middle of the fight (`act mirror`) are the
  0.12 picture; the guest follows the host's switch by itself.
* Readable on the mirrored ship: room icons, MISS, the hacking tooltip;
  mirrored with it: interiors, doors, crew, weapons, the hacking drone on
  the hull.
* Real mouse clicks at positions worked out from the formula above: weapon
  aim (host: the room under the cursor lights up, the aim is that room's
  centre; the same room with the mirror on and off, each at its own place),
  a beam's two points (guest; the aim line runs from the first click to the
  cursor; on the flagship too), hacking target, mind control target, a
  boarder selected on the opponent's ship and sent to another room (green
  square under the cursor), own crew sent (guest, the pilot from the bow
  room).
* Films of a laser, a beam and a flak volley from the host at the guest and
  of a beam and a flak volley the other way: the same positions in both
  copies' frame lists, and on the other player's screen the shots leave the
  mirrored weapon to the left.
* `run_scenario all` with the mirror on (the test config has no
  `mirror_opponent` line, so it is the default): 19 of 19 pass. The
  scenarios press controls through FTL's functions, not through screen
  positions; the mirrored mouse path is what the real clicks above test.
* A combat drone from each side for 96 s: at the ship that is mirrored on
  the host's screen 32 of 32 shots met the shield; the drones keep the same
  distances from the bubble on both copies and for both ships (0.06 - 1.23
  of the bubble's radius, as before the mirror).
* compare: 0 hard differences after the clicks.

**Not done:** text a script prints inside a ship's view would be mirrored
(FTL prints none there, nor does Multiverse 5.5.1: its scripts draw into
ship space in `hull-anims.lua` and `core.lua`, pictures only). Letters that
are part of a ship's hull art are mirrored with the hull. The asteroid
field's backdrop is FTL's own, outside the view.

### A drone switched off by the host stayed lit on the guest (fixed in 264ba9e)

Found by the `drones` scenario on 846a5a4 ("host switches the drone off
again: off on both copies"; the step is newer than the last build that ran
it). The guest writes the host's system bars before it switches drones;
`DroneSystem::DePowerDrone` (0x611630) first takes the drone's bars off the
drone system and returns without un-powering the drone when there are none.
The guest now un-powers the drone itself when FTL's switch gave up (the
mirror of the power-up case of 2026-12-02). Not new in 0.12: the path is
unchanged since a0654b0.

### The lobby and shop on the test PC (builds 1eeaa9c -> 40265f0)

Two copies on one PC, Multiverse 5.5.1, driven through the test interface
(`act lobby ...`, raw mouse / key for the panel's own buttons, `state.lobby`,
screenshots). Evidence per item: `pvp-logs/fable_run8_progress.md`;
screenshots in `pvp-logs/shots`.

| | Result | Evidence / what is left |
|---|---|---|
| Lobby panel: names, ship, stage live on both copies | works | guest's `state.lobby.players.0` follows the host's name, hangar ship and stage; name typed with real key presses into the clicked field |
| Starting scrap: the host's, for both | works | set with the test hook and with a real click on +50; the guest's attempt is refused; both ships enter the shop with it |
| Ship choice in FTL's hangar, Multiverse ships | works | MV Kestrel, Kestrel A / B, MV Crystal cruiser (picked with a real click in FTL's ship list) |
| Every ship in the hangar while connected | works | with the hangar shown a save with nothing unlocked (test switch): 1 ship without `all_ships`, all 30 + 312 layouts with it; the profile's real unlock data (`real_hash`) the same before, after, and after a fresh launch. Robert's own save already has every custom ship, so on it the view only adds two vanilla layouts |
| Shop opens as FTL's store with the host's stock, same on both | works | `store opened (Hyperspace custom store)`; the guest's stock list is the host's; 7 pages: systems (2), weapons (2), drones, augments, crew; missiles and drone parts |
| Buying: systems, weapons, drones, augments, crew, missiles, drone parts, system levels, reactor | works | through the store boxes' own click and the upgrade screen; bought cloaking, battery, hacking, teleporter, drone control (with its free drone), beams, crew, augments on different runs |
| Selling in the shop | **not run** | the audit has the rule (half price back); FTL's SELL tab needs a drag, which the test hooks don't do |
| The host's check | works | `spent` = `accounted` on both players in the last three rounds (129 / 137, 150 / 110, 285 / 285); 100 scrap added with Lua on the guest: refused with the sum, READY refused, no GO; taken back: ok. Found and fixed on the way: the free drone of a new drone control was charged at the stock's price when it happened to be a stock item |
| READY -> GO -> fight | works | by test hook and by real clicks on the panel's READY; one READY alone starts nothing |
| Final ships on both copies | works | `compare`: 0 hard differences after every GO; the other copy's log: systems added / upgraded, weapons rebuilt, crew roster taken; bought crew, weapons, systems seen in the other copy's state |
| Names over the ships | works | both screenshots of both copies; `state.lobby.name_tags` |
| `lobby_shop` scenario | **offline only** | passes against the fake game (74 steps); the MCP files on the test PC are the old ones, so it has not run against the game. The same steps were done by hand |
| Stock mode `per_player`, `shop_seed`, `lobby=0` | **not run** | written; `lobby=0` is the same code path as the tests' no-shop start, which every older scenario uses |
| A connection lost while in the lobby or shop | **not run** | the records are sent again on a new connection; a player whose opponent leaves the shop stays in it |

Follow-ups of the session before, on these builds:

| | Result |
|---|---|
| `link_pause_resume` 47 s | **Cause found: the test's relay, not the game.** Every failed attempt is `socket error 10061` (connection refused: nothing listening), at launch as well as after the restart, for 45 - 48 s after the relay process is started; the game is back 2.1 s after the last refusal. Why a python process needs that long on the test PC before its port is open is not established. The harness now waits for the port and times it (needs copying to the PC; not run there) |
| `guest_clicks` pairing | not reproduced in 4 more runs. `scenarios.py` now keeps the unpaired lines and both logs' tails when it happens |
| Pause flag (f599e46) | the clearing is shown acting when the flag is set from outside (`gui.bPaused = true` by Lua on the host: cleared next tick, `arena: FTL's pause flag was set ... cleared`), and a teleporter order given right after is performed. FTL setting it itself (a window losing the focus) could not be made to happen without screen control |
| Cloak and battery hold on the host | verified on a ship that bought both: battery on 67 ms after the press (`own battery on (after the delay)`), cloak 70 ms; the guest 55 - 62 ms later; no `control changed without being held` |
| Chain laser over several volleys | verified: host boost 1 -> 2 -> 3, charge time 10.8 -> 8.1 -> 5.4; the guest's copy 2 / 8.09 and 3 / 5.39 |
| Beam's room in the log | the log names the room under the beam's far end (the test interface's second point is a beam length on from the first, and FTL swaps the two): aimed 3 towards 7, both logs said room 0. The scenario now accepts any room for a beam |
| Raw `mouse` / `key` in the test interface | never clicked or pressed until now (the request's `action` is the action's own name); fixed, and FTL's own buttons need a `do=move` first |

Last full run (`run_scenario all`, 40265f0, the scenario files still the old
ones on the PC): 16 pass, 2 fail - `reaimed_weapons` (the old scenario's
setup) and `fight_start` once on the line `frame self-check ok`, which is
missing from the log of that one fight (no failure line either, the guest
read the frames, 16 of the run's 17 fights have it, alone it passes twice):
not explained.

### What the test MCP verified before (builds cdb3b4f -> f599e46, protocol 22)


Two copies on one PC, real modded `ftl.dat` (Multiverse 5.5.1), MV Kestrel
against MV Kestrel, driven through `pvp/mcp` (no screen control). "Pass" = the
scenario's checks held on the PC: both copies' states equal, the expected log
lines there, the `sync:` lines paired. Evidence per item:
`pvp-logs/fable_run7_progress.md`; screenshots in `pvp-logs/shots`. Everything
not in this table is as the older table below says.

| Checklist | Scenario | Result | What was wrong before / what is left |
|---|---|---|---|
| T0 | `handshake` | pass | package-contents hash on the real 1 GB file: same on both |
| T1 | `fight_start` | pass | |
| basic, S4 | `laser_exchange` | pass | delays 60-80 ms (buffer 45, one PC) |
| 3a, 15, T11 | `weapon_types` | pass for burst laser, missile, ion, bomb, flak (3 projectiles), charge laser from both sides; beam fires and pairs from both sides | **The first run's "pass" covered only laser / missile / ion**: the other weapons went into the cargo (slots full) and were skipped. Chain laser: one volley from each side passes (f599e46); its chain level over several volleys was not checked. The beam's two failed steps were the scenario expecting the log to name the first of the beam's two rooms. `scenarios.py` fixed (needs copying to the PC) |
| crew orders | `crew_moves` | pass | not a sync bug: the test interface's `moving` used `x_destination`, which is not a destination |
| S1 | `sensors_manned` | pass | both players see all 21 rooms; the `manning: guest's own copy ... the host's is used` line is there |
| 1a-1c, S3 | `guest_clicks` | pass, except once | in the last full run (f599e46) its `sync:` pairing step failed once; alone, right after, it passes. Not explained (possibly the same timing of the scenario's marks as in `drones`) |
| T3 | `host_controls` | pass | single door click (`Door::Manipulate`) and weapons / drones system-box clicks were not held; cloak / battery not on the test ship |
| T2 | `airlock` | pass | **airlocks were never synced** (FTL keeps them in `Ship::vOuterAirlocks`); now one door numbering, doors then airlocks |
| 1e, 17 | `drones` | every drone step passes (guest's and host's combat drone out on both copies, shots copied, no drone problems) | **the guest never took the reactor's bars-in-use from the host**: its UI offered power the host didn't have (`switched on (refused)`) and its copy of the host's drone refused to power up. One step still fails with the scenario file on the PC (the guest's own click is logged a moment before the scenario's next mark); fixed in `scenarios.py` |
| 0, 8 | `hacking` | pass | the drone's picture (place, landing point, angle, unfolded) is the same on both copies by state and on both screenshots |
| 11, 7a | `teleport_boarding` | pass alone, both directions, send and return (04c6229, b1033a5). In the full run on b1033a5 the host's half failed once; in the full run on f599e46 it passes | was "blocked" by the `moving` bug. FTL performs no teleporter order while a window is open or its pause flag is set (`CommandGui::OnLoop` 0x522571): (a) a ship screen left open by an earlier run (a fight now starts with them closed), (b) `bPaused` on the copy whose window has no focus (cleared every tick since f599e46). Whether (b) was the cause of that one failure is **not shown**: in the f599e46 session the flag was never set (no `pause flag was set` line), so the clearing code has not been seen to act |
| 9 | `mind_control` | pass | a system's lock count -1 (locked by its own cooldown) arrived as 0 |
| 10 | `clone_bay_death` | pass | **the guest's clone bay never ran**: the clone arrived as a new crew member 13 s later (no bay animation). And the opponent's ship had no blocked pod square, so clones stood on the pod |
| T9 | `reaimed_weapons` | by hand: `BIG_ION` from the host at a room without a system fired there on both copies, AI re-aim script skipped | the scenario on the PC still fails: a weapon that needs no power only charges while the weapon system has a bar (FTL's rule), and the scenario switched every other weapon off. Fixed in `scenarios.py`; the guest's side not re-run by hand |
| T10 | `reduction_armor` | pass | |
| T7 | `forfeit` | pass | |
| 0, 17 | `loadout_change` | pass | |
| T8 | `link_timeout` | pass | |
| T4, T5 | `link_pause_resume` | **fail** (twice) on the reconnect time | both pause, the parts are kept, both orders given during the pause are performed exactly once, the fight goes on and the copies are equal - but 47.3 s after the cut both times (the scenario allows 25 s). Both copies logged `nobody answered at relay` every 2.5 s for 44 s after the test restarted its relay. Whether that is the relay's restart on the PC or the game's reconnect is **not established** |
| T15 | `hazards` | sun, pulsar, nebula pass; asteroids and ion storm: every check on the game passes (both copies have the hazard, the host's asteroids are announced and copied, 181 impact lines paired, both reactors divided by 2, copies equal) | their two failed steps are the scenario expecting the words `asteroids` / `storm` where the game logs `asteroid field` / `ion storm` (fixed in `scenarios.py`). Asteroid impacts on the same squares were not compared on screen |

Seen on screen (screenshots through the test interface, both players with a
crew member at the sensors): same backdrop and planet on both copies (protocol
22); the hacking drones; the clone bay's pod left free.

Last full run (`run_scenario all`, f599e46): 15 pass, 3 fail - `drones` and
`reaimed_weapons` for the scenario reasons above (the corrected
`pvp/mcp/scenarios.py` is in the repo but not on the test PC), `guest_clicks`
as said.

Still each copy's own: a nebula's cloud positions.

### 0.10.0 as written

**0.10.0 (2026-12-02, third session, written without any access to a
running game): every mechanic of FTL / Hyperspace 1.23.2 / Multiverse 5.5.1
has a place in the sync, entry by entry in `pvp/INVENTORY.md` (221 rows
integrated, 179 not applicable with the reason, none open). None of 0.10 has
been run in a fight.** What exists for it: the Windows CI build, the
disassembly references given with each item, and the offline tests
(`pvp/tests`: session / handshake / reconnect, package hash, script filter,
Lua tables, jitter buffer, inventory check).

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
| Scripts that go by ship number / written for player-vs-AI (0.10: filter per script and event; the five re-aimed weapons) | integrated, **untested in a fight**; offline: `lua_filter_test.sh` (shipped filter against real Lua and the real script names). Log: `lua: mv_scripts/tags/ai-system-target.lua on PROJECTILE_FIRE: host skips it, guest skips it` once per rule |
| Reduction armor's roll on the guest (0.10: the host's roll, final damage in `EV_DA`, `EV_BEAMNEG`) | integrated, **untested in a fight**; the forced roll is tested offline |
| Script-local variables, `playerVariables` (0.10: not copied by design; the ones a fight reads are synced or fixed) | integrated (environment variables in the Frame header, speed fixed), **untested** |
| Connection loss: pause, reconnect with the parts kept, resume with numbered orders, forfeit (0.10) | session part **tested offline** (`run.sh` test 10); game part (pause, resync, status lines) **untested** |
| The host's level controls held like its other orders (0.10) | integrated, **untested**. Watch for `host: control changed without being held: ...` (a UI path the hooks miss) |
| Handshake by package contents (0.10) | **tested offline** incl. the real 1.6.9 `ftl.dat`; the modded file not yet read by this code |
| Arena environment: open space, optional hazard, environment variables (0.10) | integrated, **untested** |
| Game speed fixed in a fight (0.10) | integrated, **untested** |
| More state (0.10): system power limits / ion lock timer / bonus and battery bars, weapon charges and boost, reactor, cloak / battery timers, door health / hacked / ioned, stat boost animations over crew | integrated, **untested** (`frame self-check ok` in the host's log covers the layout) |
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
| Cloning | guest: `died on the host and waits for its clone bay`; both: `sync: ... clone 0 waiting = n` (crew dead and waiting for the bay; it was `clone 0 busy` until 0.10.0, a value that flipped for single frames), `aboard 0 crew = n`. Problems: `clone bay didn't bring back`, `guest added ... - the host has one` (the clone arrived as a new crew member: the guest's bay did not run) |
| Crew abilities | `crew ability (...) sent` / `guest crew #N ability K -> started` / `sync: host|guest ship S ability N power K = 1` |
| Stocks | `sync: ... stock 0 missiles / droneparts` |

## Milestones

1. **Link** - done.
2. **Arena** - done.
3. **No pause** - done.
4. **Host-authoritative fight (0.6)** - done.
5. **Frame stream: guest replays the host's fight (0.7)** - core fight done, see Status.
6. **All systems through the three channels (0.8 - 0.10)** - 0.10 closed the list (`pvp/INVENTORY.md`: nothing open in code); what is missing is testing. Before 0.10: **(0.8 - 0.9)** - weapons, artillery, drones, boarding tested 2026-12-02 (see Status); hacking, mind control, cloning, abilities, time dilation, lockdown and everything from 0.9.0 / 0.9.1 (click-only controls, last missile, crew drones, erosion, Lua tables) and everything from 0.9.2 - 0.9.4 still untested: see the checklist. <- current (it is testing that is missing, not code).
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
* `pvp/tests/run.sh` tests 9-11 (0.10) — `ftl.dat` as a package (same
  contents in another order / deflated / other spelling of the paths give
  the same hash, one changed byte under `data/` is refused, art-only
  differences pass with a note; `PVP_TEST_FTLDAT=<a real ftl.dat>` reads
  that too), a fight's connection cut and found again with the parts kept,
  the new config keys.
* `pvp/tests/lua_filter_test.sh [<Multiverse data folder>]` — the script
  filter, cut out of `PvpCombat.cpp`, in the same dispatch loop as
  `lua/LuaLibScript.cpp` against a real Lua 5.3: which callbacks run on the
  host / the guest, the guest rolling what the host rolled (50 of 50 both
  ways), `math.random` restored afterwards, an unknown script named in the
  log; with the data folder: every rule names a script that exists.
* `pvp/tests/inventory_test.sh <Multiverse data folder> [FTLGame.exe]` —
  runs `pvp/tools/inventory.py --check`: fails if anything in the data or in
  Hyperspace's source has no rule, if a script isn't in `KNOWN_SCRIPTS`, if a
  "skipped" script has no `LUA_RULES` entry, or if a blueprint starts using a
  tag whose script only works for one ship number (`mv-resources`,
  `mv-droneShooter`). **Run it after every Multiverse update.**
* `pvp/tests/lua_state_test.sh` — the Lua-table sync code, cut out of
  `PvpCombat.cpp` and run against a real Lua 5.3 (needs `liblua5.3-dev`):
  round trip through the wire form, removal of values the host doesn't have,
  functions / userdata left alone, depth and size limits, random input.
* `pvp/tests/testapi_test.sh` - the test interface and the test MCP
  (`pvp/mcp`): the shipped JSON / socket code over real TCP, the config
  switch, that nothing shipped to players turns it on, and the MCP server
  with its comparison and scenarios against two fake games (including
  scenarios that must fail when the fake games break the sync on purpose).
* In game, by program: `pvp/mcp` (see "Test interface and test MCP").
* In game, by hand: copy `pvp/pvp_config.example.txt` to `pvp_config.txt` next to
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
* **Pause blocking:** `SetPaused(true)` is ignored and `IsPaused()` reports
  false during arena runs. FTL's flag itself could still be set (seen on the
  test PC on the copy whose window had no focus: `PAUSED` banner over a
  running fight, and that copy's teleporter orders ignored); since f599e46
  the arena clears it every tick unless the connection-loss pause holds it.
* **An open window blocks teleporter orders** (ship screens, store, Esc
  menu: FTL's `menu_pause`). FTL's rule, because the game is normally paused
  then; in a fight the player just has to close the window. Fights start
  with the ship screens closed.
* **Guest input lag on crew orders and on every `SysCmd` press** (teleport,
  mind control, hacking, abilities): one round trip + 150 ms, by design.
* **Abilities run their effect on the guest too** (for the visuals). Effects
  on things that are in the state are overwritten. A crew member the guest's
  own run of an ability spawned and the host's didn't dies on the guest (with
  the death animation) a moment later.
* **A click is the net change of one input phase** (one frame): two clicks on
  the same control inside one frame arrive as one.
* **Event menus in a fight** (Multiverse's toggle / storage hotkeys, any
  event button): the arena closes every event window, so they do nothing.
  By design: an event window pauses the game it is opened in.
* **A fight that ends for the connection has no winner** unless the other
  player left on purpose (see "When the connection drops").
* **Not in Multiverse 5.5.1, so not built** (the inventory check fails the
  day a blueprint uses one): a weapon that costs scrap / fuel
  (`mv-resources`, charged to ship 0 only by its script) and a weapon whose
  projectile becomes a temporary drone (`mv-droneShooter`: a space drone
  outside the drone system's slots is not in the state).
* **Addon scripts** are not known to the filter: they run unchanged on both
  copies (named in the log). What they do to synced state still arrives; a
  script that treats ship 1 as an AI ship would do so to the guest.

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
   buffer`: see "Fair orders" (level controls included since 0.10).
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

**Since 0.10** (see "When the connection drops" and "Fair orders"): a
dropped or silent connection pauses both games and the fight resumes; the
level controls are in the fairness delay; loss stays "late, never lost" on a
reliable stream, with the host holding frames back from a stalled line.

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

1. **Is `ftlman patch` byte-for-byte repeatable?** No longer decides
   whether two players can fight: since 0.10 the game's handshake compares
   the contents of `ftl.dat` (decision 3), not its bytes. The installer
   still compares the patched file's sha256 with the manifest and says so
   if it differs; with the content hash that is a note, not a failure. What
   still needs one try: that the reader takes the package ftlman writes
   (`game data ... (N files under data/, by content)` in `pvp_netlog.txt`,
   not `... is not read as a package`).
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

## Test interface and test MCP (2026-12-02, after 0.10.0; no protocol change)

Until now a fight could only be tested by taking screenshots of the test PC's
desktop and clicking on the two windows: slow, fragile, and unavailable for
whole sessions (see Status). Since build `45746e2` a test program talks to
the game instead. **None of it has reached a running game yet**: the DLL
builds in CI, every call was checked against FTLGame.exe, the protocol, the
MCP server, the comparison and the scenarios are tested offline against fake
games (`pvp/tests/testapi_test.sh`). The first session with it tests the
test interface first.

* **In the game** (`PvpTestApi.cpp`, `net/PvpTestServer.cpp`,
  `net/PvpTestJson.h`; registered with five lines in `PvpHooks.cpp`, three
  read-only functions at the end of `PvpCombat.cpp`, two config keys). Off
  unless `pvp_config.txt` has **both** `test_api=1` and
  `test_api_port=<port>`. It listens on 127.0.0.1 only; a client must first
  show the token the copy wrote to `pvp_test_api_<port>.json` in the game
  folder; anything that is not a line of the protocol gets its sender dropped
  at that line (so a web page's request to the port does nothing); the
  status line says `TEST API ON :<port>` for as long as it is on. Two copies
  that read the same config take the port and the next one.
  No config that reaches players has the lines: the example config doesn't,
  the installer only copies the example, the stable publish script refuses
  an example that has them, and the launcher *removes* them on every launch
  except the two-copies test launch (`-TwoCopies -TestApi`, the test batch
  file, which the installer doesn't ship).
* **Protocol.** One JSON object per line over TCP. Requests are read and
  performed on the game thread in `CApp::GenInputEvents`, i.e. where the
  player's own mouse and keyboard arrive: after input, before FTL's update,
  with `g_pvpInputPhase` set. To the PvP code a request therefore *is* a
  click: the guest's control changes are found by `GuestSendClicks` and go
  out as `SysCmd`, its aim and crew orders pass the `ProjectileFactory::Fire`
  / `CrewMember::MoveToRoom` hooks, the host's are held by `HostDefer`.
* **Actions enter FTL where the click does**, one level above the functions
  PvpCombat.cpp hooks: `SystemBox::MouseClick(force)` /
  `MouseRightClick(force)` for power, `WeaponControl::SelectArmament` /
  `DeselectArmament` / `Fire` / `SetAutofiring`, `DroneControl::
  SelectArmament` / `DeselectArmament`, `Door::Manipulate`,
  `ShipManager::ManipulateAllDoors`, the system boxes' own `MouseClick` with
  the mouse on their button (cloak, battery, hacking arm / pulse, mind,
  teleporter send / return), `CombatControl::SelectTarget` with the room
  selected (teleport, mind control, hacking, time dilation),
  `ShipManager::CommandCrewMoveRoom`, `ActivatedPower::PreparePower`,
  `CommandGui::RunCommand` (console). The call sites are listed at the top
  of `PvpTestApi.cpp`. Raw `CApp::OnMouseMove` / `OnLButtonDown` / `OnKeyDown`
  are there for everything else.
* **State** is given in the host's numbering on both copies (ship 0 = the
  host's), crew with the numbers the copies use on the wire, so two states
  line up key by key.
* **Screens.** New run with a given ship: the Esc menu's hangar command
  (`MenuScreen::command = 6`, which `CApp::OnLoop` reads), `MainMenu::
  OpenShipBuilder`, `ShipBuilder::SwitchShip` (Hyperspace's custom ships are
  100 + their index), the hangar's START (`bDone`).
* **Screenshots** are read with `glReadPixels` right after the mouse cursor,
  the last thing FTL draws into its frame, so they are the game's own 1280 x
  720 picture whatever the window does.
* **On the test PC** (`pvp/mcp`, Python standard library): an MCP server for
  the Claude desktop app: `launch_pair`, `close_all`, `update_build`,
  `state`, `act`, `console`, `lua`, `screenshot`, `log`, `compare`,
  `start_fight`, `run_scenario` / `list_scenarios`.
* **Films** (0.12): `act film` writes a run of frames (every N ms, optionally
  starting at the first projectile or beam, optionally a part of the screen)
  into the folder `pvp_film`, with an index that lists, per frame, every
  projectile (type, place, picture, a beam's sweep), both ships' shields and
  the space drones. Taken on both copies at once it shows what a screenshot
  a second late can't: how a shot looks in flight on each screen.
  `act film purge=true` deletes them (a frame is 0.7 MB at half size). `pvp/mcp/README.md` has
  the setup and the list of scenarios with the checklist rows each covers
  (T0 - T5, T7 - T11, T15, S1, S3 - S5, 0, 1a - 1e, 3a, 7a, 8 - 11, 15, 17).

Found while checking the click paths against the disassembly (not fixed
here; the `host_controls` scenario will show the first):

* **(fixed, verified by `host_controls` on 92e6599) A click on a single door was not held on the host.** The click ends in
  `Door::Manipulate` (FTLGame.exe 0x4661f0, called from
  `CrewControl::RButton` 0x4f21c3 and `LButtonUp` 0x4f2434), which flips
  `bOpen` itself and never calls `Door::Open` / `Close`, the functions the
  0.10 hold hooks. Open-all / close-all go through
  `Ship::ManipulateAllDoors` and are held. So the host's single door clicks
  take effect a round trip + buffer before the guest's would, and the host
  logs `host: control changed without being held: door`. The guest's door
  clicks are not affected (they are found by comparing snapshots).
* **The battery's switch is a function**, 0x608b80, called from
  `BatteryBox::MouseClick` (0x4b220a) with `(1, 0)`; it is just not in the
  zhl definitions. `HostPressBattery` rebuilds what it does by hand. Adding
  its signature would let the host and the guest's press use FTL's own code.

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

**0.10 (nothing of it seen yet). Do T0 - T3 before anything else: they sit under every fight.**

| # | Do | Expect on screen | Expect in the log (`pvp_netlog.txt`) |
|---|---|---|---|
| T0 | Start both copies | `PvP: READY` as before, quicker than before | on both: `game data XXXXXXXXXXXXXXXX (N files under data/, by content), art and sound ...` with the **same** first number; `handshake complete`. If it says `ftl.dat is not read as a package (reason)`: note the reason (the CRC fallback then decides, as in 0.9) |
| T1 | Any fight | nothing new; status lines as before | host `host: this is fight #N`, `env: host: arena environment = none (open space)`, `frame self-check ok`; guest `guest: this is fight #N`; on both, once each, lines like `lua: mv_scripts/tp-spam-bandaid.lua on CREW_LOOP: host skips it, guest skips it`; **no** `lua: script '...' is not one of the scripts` (unless an addon is installed); no script errors in `FTL_HS.log` |
| T2 | Open an airlock on each ship | the room vents on both screens (in 0.9 the hangar's "atmosphere" kept it from venting) | `sync:` oxygen as usual |
| T3 | **Host**: add / remove power with mouse and hotkeys, power a weapon and aim it in one go, toggle autofire, launch a drone, open / close doors (single, all), cloak, battery | each answers after the `own orders +N ms` the host's status line shows (on one PC ~60 ms: barely visible), in the order clicked; weapon powered then aimed still fires | **no** `host: control changed without being held: ...` line (one = a UI path the hooks miss: note which); `host: own battery on (after the delay)` |
| T4 | **Line drop.** Easiest on one PC: `mode=relay` on both with `python pvp/relay/relay.py` running locally (`relay=127.0.0.1`, same `room`); in a fight stop the relay (Ctrl-C), wait 5 s, start it again | both windows: `PAUSED - connection lost - waiting N s`, game frozen, space bar doesn't unpause; then the fight goes on, crew / projectiles where they were | both `link: fight PAUSED - connection lost`; `reconnected into fight #N as HOST / GUEST` (maybe `parts kept, the connection came up the other way round`); guest `told the host, K order(s) ... sent again`; host `the guest is back`; both `link: fight GOES ON` |
| T5 | During that pause: guest clicks power and orders crew | nothing until the line is back, then it happens once | host `guest click:` lines after the resume, none twice |
| T6 | **Frozen game**: hold one window by its title bar for 3 s | the other window: `PAUSED - nothing heard from the opponent for 1500 ms`, then goes on | `link: fight PAUSED - nothing heard ... (the connection is still there)`, `GOES ON (the line is back)` |
| T7 | **Forfeit**: one player presses Esc > main menu (or closes the game) mid-fight | the other: `VICTORY BY FORFEIT - the opponent left (...)` | `link: fight OVER - the opponent left (...) - ours by forfeit` |
| T8 | **No reconnect**: stop the relay for longer than `reconnect_s` (set it to 15 for the test) | both: `FIGHT OVER - the connection did not come back within 15 s` | same |
| T9 | **The re-aimed weapons**: guest gets `WEAPON BIG_ION` (console), aims it at a room that is *not* a system room; then `WEAPON BOMB_HEAL_SYSTEM` aimed at its own ship; then the host does the same | the shot goes where it was aimed, on both screens | `host: ship 1 weapon N (BIG_ION) fires ... at ship 0 room R` with R = the aimed room; `lua: mv_scripts/tags/ai-system-target.lua on PROJECTILE_FIRE: host skips it, guest skips it` |
| T10 | **Reduction armor**: a ship with `PALADIN_ARMOR` (console `AUG PALADIN_ARMOR`), the other fires 1-damage lasers at it, then a beam across several rooms | the "negated" text appears for the same shots / rooms on both screens; hull the same | impacts paired; hull paired |
| T11 | **Charges**: a charge weapon (`LASER_CHARGEGUN`) and a chain weapon (`LASER_CHAINGUN`) on each side | stored charges / chain level shown the same on both weapon boxes | - |
| T12 | **Script weapons**: `SENTRY_NORMAL` (limits a system), `BEAM_HACK` (hacks a system), `LASER_PIERCE` while cloaked (stealth) | the hit system loses bars / is shown hacked on both for the same time; the cloak bar loses the same amount | system power paired; `hack` lines |
| T13 | **Stat boost animation**: `BOMB_HEAL` / a `SPORE_` weapon on a room with crew | the boost's animation over the crew members on both screens, ending together | - |
| T14 | **Doors**: boarders breaking a door; a hacked doors system | door damage / the hacked look on both | - |
| T15 | **Hazards**: host's `pvp_config.txt` `hazard=asteroids`, then `sun`, `pulsar`, `storm`, `nebula` (restart between) | both see the hazard; asteroids hit the same places; the sun / pulsar flash at the same moment; storm: both reactors halved | `env: host: arena environment = ...`, guest `env: guest: the host's arena environment = ...`; asteroids as `projectile #N appeared outside a volley: type 2`; guest `local-only shots removed` stays 0 |
| T16 | **Game speed**: press Hyperspace's speed hotkey / Multiverse's speed buttons in a fight | the fight keeps normal speed on both | - |

**Then (0.9.2 - 0.9.4, nothing of it seen yet):**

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
| 10 | **Clone bay**: let a crew member die on each side | guest `died on the host and waits for its clone bay`; `clone 0 waiting`, `aboard 0 crew` paired; no `clone bay didn't bring back`, no `guest added ... the host has one` |
| 11 | **Guest-side teleporter**: send, fight, return | guest `teleporter (...) sent`, host `guest teleporter: ... done`, `aboard 0 boarders = n` paired |
| 12 | **Crew abilities** pressed by the guest (and by the host) | `crew ability (...) sent` / `guest crew #N ability K -> started` / `ability N power K = 1` paired |
| 13 | **Time dilation** (temporal system) from each side, fast and slow | `time dilation (...) sent` / `guest time dilation: ... queued`; `temporal 0 on` paired |
| 14 | **Stun** (a stun weapon / bomb) | stunned crew stand still equally long on both (screenshots) |
| 15 | **Weapon-system missiles** (not artillery), **bombs** (0.8.5 evasion fix) | every volley and impact paired; no `reached its target before the host's result` |
| 16 | **Lockdown** (a crystal weapon / ability), 0.8.7 | `lockdown R room = 1` paired; crystals on both |
| 17 | **Second drone on the guest** (0.8.5), **Loadout changes mid-fight** (0.8.6: `WEAPON`, `AUG` in the console) | `drone 1 state` paired; `loadout: our ship changed - sent again` and the weapon usable |
| 18 | **Victory line** (0.8.7): finish a fight | winner's status line says `VICTORY` |
