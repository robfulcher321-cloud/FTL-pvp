# FTL PvP — design

Real-time 1v1 FTL battles between two players, built as a feature inside a fork
of [FTL: Hyperspace](https://github.com/FTL-Hyperspace/FTL-Hyperspace)
(GPL-3.0, so this fork is GPL-3.0 too and its source stays public).

## Core idea

Each player runs their own copy of FTL and keeps the normal view: their ship on
the left, the opponent on the right. In each game the enemy ship is a **puppet**
of the opponent's real ship instead of being driven by the AI.

## The ownership rule

> Every object has exactly one owner game: the game whose ship it is on.
> The owner simulates it. The other game only displays a copy.
> Commands go **to** the owner; results come **back** from the owner.

Nothing is ever rolled or simulated twice, so the two games cannot disagree.

| Thing | Owner | Notes |
|---|---|---|
| My ship: hull, systems, power, shields, fires, breaches | me | opponent sees a puppet |
| A shot I fire at them | them | I send "fired weapon W at room R"; **their** game rolls hit/miss and applies damage |
| Their defense drone shooting my missile | them | the defender decides interceptions |
| My attack drone | me (position, firing) | its shots are resolved by the target, like any weapon |
| My crew boarding their ship | them (simulation) | I still control them: my clicks are sent as commands to their game |
| Hacking drone on their ship | them | my "pulse" button is a command |
| Mind-controlled crew | owner of the ship they stand on | only the command source changes |
| Cloak, self-buffs | me | puppet shows the effect |

## Generic sync, not per-ability code

1. **Ability use = a command:** "crew C used ability A", sent to the owner. Both
   players run identical mod files, so the owner already knows what A does.
2. **Results = state:** health, stats, status effects, positions, system power,
   sent generically. Any ability's effects show up without new code.

Known gap: Lua-scripted abilities (common in Multiverse) can keep hidden
variables outside normal game state. Plan: sync those Lua tables too; expect a
short list of abilities needing individual attention.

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

## Milestones

1. **Link** — two FTL instances find each other, verify versions and mods,
   show `PvP: READY vs <ip> (ping)` on screen, log all messages. ✅ tested
   in game 2026-12-01.
2. **Arena** — starting a new run while connected announces your ship; a
   hostile copy of the opponent's ship spawns at your beacon; the jump map is
   locked. ✅ tested in game 2026-12-01 (spawn waited for unpause - fixed).
   Follow-up build: boss-style wide view, enemy AI off, spawn while paused,
   pausing blocked (milestone 3 folded in). ← current
3. **No pause** — game time keeps running through menus and pause.
4. **Live combat, first slice** — your shots at the opponent's copy are
   shown with zero damage locally and sent as `Fire` (weapon + target room +
   offset); the opponent's game spawns the same weapon from your copy at the
   same room of their real ship and resolves it. ✅ tested 2026-12-01: lasers,
   beams and bombs crossed over; hull mirrored; layout fits.
   Each game sends its real ship state every 150 ms (`ShipState`): hull, every
   system's power/level/damage/ion, shields, oxygen per room, crew (race,
   room, slot, health). The puppet copies it; its crew are rebuilt to the
   real roster and walk to wherever the real crew are. ← current
5. **Puppet enemy + shared IDs** — disable enemy AI; mirror opponent's ship
   state (hull, systems, power, shields, weapons) onto it; assign shared IDs.
6. **More state** — shields, power, system damage, weapon charge mirrored.
7. **Crew** — crew state, then boarding (teleporter) via commands.
8. **Drones, hacking, mind control, cloaking.**
9. **Multiverse** — test with Multiverse content; handle Lua-scripted abilities.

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
* **Arena enemy is generated, not copied.** It uses FTL's enemy generator on
  the opponent's ship blueprint, so its weapons/systems/power can differ from
  what the opponent actually has (and are scaled for sector 1). Milestone 4
  replaces it with an exact mirror of the opponent's real ship.
* **Shot timing:** the attacker measures each weapon's flight time on its own
  screen and sends it with every Fire. The defender spawns the real shot far
  out, measures its speed once it moves, then places it to land on time
  (first attempt placed it by a speed read at creation, which is 0 then -
  shots landed after ~50 ms instead of ~975 ms).
* **Not mirrored yet:** the opponent's weapon and drone loadout/charge,
  boarders (crew on the other ship), hacking, mind control. Incoming shots
  leave from the centre of the opponent's copy, not its real weapon mounts.
  Systems the generated copy doesn't have can't be shown.
