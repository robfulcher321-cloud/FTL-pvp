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
     their copies cannot damage the hull and evasion is forced to the host's.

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

### Messages (protocol 11)

| Message | Direction | Content |
|---|---|---|
| `Frame` | host → guest, every host frame (max 100/s) | mode (whole / delta + checksum), then: host time, last Intent applied, both ships' state, projectile positions, events |
| `Intent` | guest → host, on change / every 100 ms | sequence no., power per system, weapon power/autofire, doors, cloak/battery press counters; the crew roster (race, name, looks, skills, room) until the host has it |
| `WeaponCmd` | guest → host | weapon N aimed at points / aim cleared |
| `CrewOrder` | guest → host | crew number, room, slot |
| `Loadout` | both, at fight start | weapons per slot, reactor, missiles |

Frames are delta-encoded since 0.7.1 (protocol 11): a frame is sent as the
byte runs that changed against the previous frame (`pvp::DeltaEncode`, the
transport is ordered and reliable), with a checksum of the result, and as a
whole frame once a second or whenever the delta wouldn't be smaller. Events
sit at the end of a frame so the state before them keeps its byte positions.
The codec is tested outside the game (20,000 random buffer pairs incl. corrupted
input, address sanitizer clean). **Its saving in a real fight has not been
measured yet**: the host's status line shows the average bytes per frame.
A whole frame is about 1 KB.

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

| Category | Channel | Wired up in 0.7.0? |
|---|---|---|
| Weapons fired from the weapon system: laser, burst, chain, charge, flak, ion, missile, crystal (anything that makes ordinary projectiles) | events (volley, shield contact, impact) + projectile positions | Yes, one generic path. Verified on screen for lasers only. Charge level is sent; chain/charge/flak/missile/ion untested. |
| Beams, bombs | volley event, then the guest's own copy runs | Fired generically; beam damage numbers aren't shown on the guest; bombs untested (see Status). |
| Lockdown, stun, crystal shards and other custom damage (`CustomDamage`) | effect arrives as state; the guest's copy has the random / crew parts stripped | Partly: hull/system/ion yes. Lockdown crystals and stun are **not** in the state yet. |
| Shields, Zoltan / super shields, custom shield types | state (layers, super shield) + shield-contact event | State yes. Custom super-shield variants (`CustomSuperShield`) not checked. |
| Artillery, PDS, drones' own weapons, asteroids | same projectile events, but the host only tracks projectiles queued by `weaponSystem` weapons | **No.** Generic fix: track every projectile entering `SpaceManager` (hook `AddProjectile`) and create the guest's copy from the blueprint (`SpaceManager::Create*` helpers exist) instead of relying on a weapon copy. |
| Space drones (combat, defense, hacking, boarding pod) | state (drone positions, like crew) + their shots as projectiles | **No.** |
| Crew: position, health, walking / repairing / fighting animation | state | Yes for crew on their own ship. |
| Boarding, teleporter, crew on the other ship, crew combat | state must list crew by the ship they are *on*, with the owner; teleport as an input | **No.** Crew that leave their ship currently drop out of the state. |
| Mind control, hacking, cloning | input (the button) + state (controlled flag, hack progress, clone progress) | **No** (cloak and battery buttons are done the same way and work). Cloned crew currently pop into the clone bay on the guest without the animation. |
| Crew abilities (MV races: active powers, transformations, summons), stat boosts | input (`ActivatePower`) + state from `CrewMember_Extend` (cooldowns, active boosts, temporary powers) | **No.** The host applies stat boosts for real (they change repair speed, health, damage there); the guest doesn't show cooldowns or boost effects yet. |
| Hyperspace custom systems (temporal, custom hacking, custom system types), system buttons | input (the system's button) + state from `ShipSystem` / `*_Extend` | **No**, except what shows up as power / health / lock, which is generic. |
| Augments | none needed where they only change the host's simulation; state where they show something | Start-of-fight augments come with the ship blueprint on both sides. Not checked beyond that. |
| Hull / room effects, erosion, room statboosts (`Room_Extend`) | state | **No.** |
| Lua-driven content (script variables, custom effects drawn by Lua) | The host's Lua runs for real. The guest's Lua also runs, on the guest's copy, so anything it *draws* from synced state is right, and anything it keeps in private variables is not synced. | **No generic answer yet.** Plan: sync Hyperspace's `playerVariables` and the per-object `_Extend` Lua tables as state. |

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
   so far: `CMakeLists.txt` (one line: link `ws2_32` on Windows).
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

## Status (code as of 0.7.1, protocol 11; everything below was tested on 0.7.0)

Tested on Robert's PC on 2026-12-02 with two copies on one machine (two
short fights: Nesasio vs Nesasio on the first 0.7.0 build, Nesasio vs Kestrel
on bf9816e; a third on bbc3bc0 was interrupted before it started, so the last
change - fires not changing on their own on the guest - has only been
compiled; logs in `pvp_netlog.txt`, analysed with `sync_report.py`). "On screen" = seen in
screenshots of both windows. "By log" = both copies logged the same value and
the report paired every change. "Untested" = code is in, nobody has seen it
work.

| Mechanic | Status |
|---|---|
| Hull, system health, system power | by log (delay 150-190 ms, nothing unmatched) |
| Laser shots: weapon fires, shot flies into the target room, explosion + damage numbers on the guest | **on screen** (guest firing at host) and by log: 44 impacts in two fights, every one replayed 170-180 ms after the host, 0 replay problems |
| Misses (evasion) shown as the host rolled them | by log (same hit/miss value on both sides) |
| Guest's crew order -> host moves the crew -> guest's crew follow | **on screen** (same room on both windows) and by log (room changes 165-177 ms apart) |
| Crew standing on the same square | by log only, for crew that didn't move much; Robert's two-crew-into-one-room case **not re-tested** |
| Guest's crew repairing on the host (bug 1) | cause found and fixed in code (crew brain was never run for the guest's ship); the log shows the brain now running for the guest's crew (`host: guest crew ... manning=1`). **An actual repair was not seen**: the test that would have shown it was interrupted |
| Host's crew repairing shown on the guest | by log (`repairing = 1` on both sides, 177 ms apart) |
| Fires: same squares burning | by log (44 changes of the fire count matched) - positions were matched by square, not looked at on screen |
| Sensors knocked out -> other ship goes dark | on screen |
| Guest's own power clicks | on screen (first 0.7.0 build ignored them; fixed and seen working) |
| End of fight: loser gets DEFEAT, the other side's enemy disappears | on screen (twice) |
| Shield hits on the guest's view (bug 2: lasers stopping at the edge) | **untested** - the unshielded case is verified; a shot at a shielded ship was not fired in any test |
| Beams | fired and resolved by log; the beam's look on the guest was not checked; beam damage numbers are not shown on the guest |
| Bombs (bug 3: bomb invisible on the guest) | **untested**, cause of the old bug unknown |
| Missiles, flak, ion, chain / charge weapons | untested |
| Doors, cloak, battery | unchanged from 0.6 (verified then); only start-of-fight values seen in 0.7 |
| Crew death shown on the guest (dies with the animation, no clone-back) | untested (one dying crew member was re-added for a moment in the first build; fixed in code, not seen again) |
| Cloning | crew cloned on the host pop in on the guest; no animation |
| Drones, hacking, mind control, teleport / boarding, crew abilities, artillery, custom systems | **not done** (see the table above). Using them in a fight will look different on the two screens |
| Delta-encoded frames (0.7.1) | codec tested outside the game; **not run in a fight yet** |
| Internet play | not done (direct TCP, needs port forwarding or a VPN) |

## Milestones

1. **Link** - done.
2. **Arena** - done.
3. **No pause** - done.
4. **Host-authoritative fight (0.6)** - done.
5. **Frame stream: guest replays the host's fight (0.7)** - core fight done, see Status. <- current
6. Everything in the "not done" rows above, each through one of the three channels.
7. Internet play (delta-encoded frames, relay or Steam networking), installer.

## Testing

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
* **The opponent's ship starts from its blueprint.** Weapons, reactor and
  missiles are exchanged at fight start (`Loadout`), crew by the roster; system
  levels, augments and drones are whatever the blueprint gives.
* **Guest input lag on crew orders**: one round trip + 150 ms, by design.
* **Bandwidth**: delta-encoded since 0.7.1; real figure not measured yet.
