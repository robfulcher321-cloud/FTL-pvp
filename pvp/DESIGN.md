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

* **Power, weapon power/autofire, doors, cloak, battery**: applied locally at
  once (so the UI responds), sent in `Intent` with a sequence number; the
  host's version of them is only taken once the host has acknowledged that
  number, so a click never flickers back.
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

### Messages (protocol 15)

| Message | Direction | Content |
|---|---|---|
| `Frame` | host → guest, every host frame (max 100/s) | mode (whole / delta + checksum), then: host time, last Intent applied, both ships' state, projectile positions, events |
| `Intent` | guest → host, on change / every 100 ms | sequence no., power per system, weapon power/autofire, doors, cloak/battery press counters, drone switches; the crew roster (race, name, looks, skills, room) until the host has it |
| `WeaponCmd` | guest → host | weapon N aimed at points / aim cleared |
| `CrewOrder` | guest → host | crew number, ship it is aboard, room, slot |
| `SysCmd` | guest → host | a press: teleporter (room, send/return), mind control (room, ship), hacking target (system), hacking pulse, crew ability (crew, ability no.), time dilation (ship, room, fast/slow) |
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
waits); time dilation (on, room, ship)*.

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
| Space drones (combat, defense, ship repair, shield, boarding pod, hacking drone) | input (drone switches in `Intent`, edge-triggered on the host) + state per drone slot | Yes (0.8). The guest powers its copy through FTL's own switch and then writes position / aim every frame. Untested. |
| Crew drones (repair, battle, the boarder a pod delivers) | crew state, numbered by drone slot (0x7000 + slot) | Yes (0.8), provided the guest's own copy of the drone makes its crew drone. Untested. |
| Crew: position, health, walking / repairing / fighting animation | state | Yes (0.7.0, verified for crew on their own ship). |
| Boarding, teleporter, crew on the other ship, crew combat | input (`SysCmd` teleport) + state lists crew by the ship they are aboard, with owner; the guest moves its copy across (`SetCurrentShip` + `AddCrewMember`, as FTL does on arrival) | Yes (0.8). No beam-out animation on the guest (beam-in only). Untested. |
| Mind control | input (`SysCmd`) + crew flag + timer | Yes (0.8). Untested. |
| Hacking | input (`SysCmd` target / pulse) + hacking state + per-system hack effect + the drone | Yes (0.8). Untested. |
| Cloning | state (clone progress, who is being cloned, who waits); the guest's own clone bay does the animation and the revival | Yes (0.8). Untested. |
| Crew abilities (MV races) | input (`SysCmd`) + event (ability started) + state (cooldown, duration, charges) | Yes (0.8). The guest runs the ability's effect on its own copy for the visuals; anything it changes that is in the state is overwritten, anything that is not (see Lua row) is not. Untested. |
| Time dilation (Hyperspace temporal system) | input (`SysCmd`) + state | Yes (0.8). Untested. |
| Stun | crew state (`fStunTime`) | Yes (0.8). Untested. |
| Lockdown crystals, crystal shards and other custom damage (`CustomDamage`) | effect arrives as state; lockdowns as an event (`EV_LOCK`, 0.8.7); the guest's copy has the random / crew parts stripped | Hull/system/ion/stun yes. Lockdown: written, untested. |
| Shields, Zoltan / super shields, custom shield types | state (layers, super shield) + shield-contact event; the bubble's shape comes from its owner (`Loadout`) | State yes, bubble yes (0.8.5, by log). A shot dodged at the bubble (Hyperspace rolls evasion there) is replayed as a miss since 0.8.4, untested. Custom super-shield variants (`CustomSuperShield`) not checked. |
| Other Hyperspace custom systems / system buttons | input (`SysCmd`) + state from `ShipSystem` / `*_Extend` | **No**, except what shows up as power / health / lock / hack effect, which is generic. Each needs one `SC_*` number at the function its button calls. |
| Augments, system levels, systems / weapons / drones added after the blueprint | `Loadout`, sent again whenever the sender's ship changes (0.8.6); the receiver rebuilds its copy (`AddSystem`, `UpgradeSystem`, weapons, drones, augment list) | Written, untested: arena fights start from the blueprint, so nothing differs yet. |
| Hull / room effects, erosion, room statboosts (`Room_Extend`) | state | **No.** |
| Lua-driven content (script variables, custom effects drawn by Lua) | The host's Lua runs for real. The guest's Lua also runs, on the guest's copy, so anything it *draws* from synced state is right, and anything it keeps in private variables is not synced. Projectiles made by Lua are covered (spawn event). | **No generic answer yet for variables.** Plan: sync Hyperspace's `playerVariables` and the per-object `_Extend` Lua tables as state. |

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

## Status (code as of 0.8.7, protocol 15)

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
| Room effects / erosion, Lua variables, other custom system buttons, custom super-shield variants | **not done** |
| Internet play | not done (direct TCP, needs port forwarding or a VPN) |

Known oddities seen in these tests (not fixed):

* A weapon depowered in the middle of its volley: the guest logs
  `shot #N never left our copy of the weapon` for the shots the host also
  dropped, and counts them as sync problems (s6).
* `fire square x,y not found by position` once per fight on the guest: the
  first fire is matched by room instead of by square.
* The winner gets no "victory" window from FTL. Since 0.8.7 the status line
  says `Arena: VICTORY - opponent destroyed` (untested); the host keeps
  sending frames until someone leaves.
* **Resources the guest's copy needs for FTL's own animation calls.** The
  guest starts things through FTL's own functions (power a drone, launch the
  hacking drone, fire a weapon), and those check bars / drone parts / missiles
  that already hold the host's values from *after* the host did it. Fixed for
  drones (0.8.5) and the hacking drone (0.8.7, untested). **Not checked for a
  missile weapon firing the host's last missile.**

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
6. **All systems through the three channels (0.8)** - weapons, artillery, drones, boarding tested 2026-12-02 (see Status); hacking, mind control, cloning, abilities, time dilation, lockdown still untested. <- current.
7. Internet play (delta-encoded frames, relay or Steam networking), installer.

## Testing

Hyperspace's console (`\\` in a fight; Multiverse has it on) can give a ship
what the test needs: `SYS hacking`, `WEAPON <blueprint>`, `DRONE <blueprint>`,
`AUG <name>`, `CREW <race>`. Since 0.8.6 the opponent's copy follows
(`loadout: our ship changed - sent again` / `opponent has system N ... added`).
This route is **untested**.

On one PC: each fight between starting ships is over in 1-3 minutes (the
flagship's artillery kills an Engi in about 60 s), so switch artillery /
autofire off first when testing something slow.

* `pvp/tests/run.sh` — runs two sessions against each other over localhost
  without the game: handshake, mod mismatch, version mismatch, late host,
  disconnect, config parsing.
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
* **`Intent` is level-based for power and weapons**: the guest sends what its
  own copy shows, so a change its own simulation made (not the player) can be
  sent as a wish. The host has the same cause and reaches the same state, and
  drones and doors are edge-triggered for this reason, but the proper form is
  "send the player's clicks only". Worth doing before internet play, where the
  guest is further behind.
* **Abilities run their effect on the guest too** (for the visuals). Effects
  on things that are in the state are overwritten; an ability that spawns
  crew, transforms a crew member or sets Lua variables may look different on
  the guest until those are synced as state.
* **Bandwidth**: delta-encoded since 0.7.1; real figure not measured yet.
