# FTL PvP test MCP

Lets Claude test the PvP sync by talking to the two copies of the game
directly: it starts them, reads their state, presses their controls through
the same code a click goes through, compares the two screens and runs
scripted tests. No screenshots of the desktop, no clicking on windows.

Two parts:

* **In the game** (`src/features/pvp/PvpTestApi.cpp`, part of `Hyperspace.dll`
  in the `pvp-latest` builds since 2026-12-02): a test interface that is **off** unless
  `pvp_config.txt` has both `test_api=1` and `test_api_port=<port>`. It
  listens on `127.0.0.1` only and shows `TEST API ON :<port>` on screen while
  it is on.
* **On the test PC** (this folder): an MCP server for the Claude desktop app.
  Python 3.8+, standard library only, nothing to `pip install`.

## Setting it up (once)

1. **Python.** `python --version` in a command prompt must print 3.8 or
   newer. If it doesn't: `winget install Python.Python.3.12`, then open a new
   command prompt.
2. **These files.** A copy of this repository's `pvp` branch on the PC
   (`git clone -b pvp https://github.com/robfulcher321-cloud/FTL-pvp`, or
   `git pull` in the copy you have, or GitHub's *Code > Download ZIP* on the
   `pvp` branch). The server needs the `pvp/mcp` folder and, for the
   connection-loss tests, `pvp/relay/relay.py` next to it as in the repo.
3. **Tell the Claude desktop app.** Settings > Developer > Edit Config opens
   `%APPDATA%\Claude\claude_desktop_config.json`. Add the `ftl-pvp-test`
   entry inside `"mcpServers"`, next to the `godot-mcp-pro` and `blender`
   entries that are already there (a comma between entries), with your two
   paths (`\\` for every `\`):

   ```json
   {
     "mcpServers": {
       "ftl-pvp-test": {
         "command": "python",
         "args": [
           "C:\\Users\\YOU\\FTL-pvp\\pvp\\mcp\\ftl_pvp_mcp.py",
           "--ftl-dir",
           "C:\\Program Files (x86)\\Steam\\steamapps\\common\\FTL Faster Than Light"
         ]
       }
     }
   }
   ```

   `--ftl-dir` is the folder `FTLGame.exe` is in. Quit the Claude desktop app
   completely (tray icon > Quit) and start it again; `ftl-pvp-test` then shows
   up under its tools.
4. **The build.** The game needs the newest `pvp-latest` build. Either run
   **FTL PvP.bat** once and close the game (the launcher updates
   `Hyperspace.dll`), or let Claude call the `update_build` tool, which does
   the launcher's update step.

That is all. **The test config is written for you:** `launch_pair` keeps your
own `pvp_config.txt` as `pvp_config.before_test.txt`, writes a two-copies
test config with

```
test_api=1
test_api_port=27100
```

and `close_all` puts your own file back. (The first copy takes port 27100,
the second finds it taken and uses 27101.)

To start the two copies by hand with the test interface on instead: copy
`pvp/launcher/*` into the FTL folder again (the files changed) and run
**FTL PvP - test 2 copies.bat**: it adds those two lines for that launch.
**FTL PvP.bat**, the normal launch, removes them again. Typing the two lines
into `pvp_config.txt` yourself works too. `launch_pair` then finds the two
running copies and uses them.

Steam must be running, as for any second copy. The "report a crash?" popup
Hyperspace shows on the second copy's main menu does not get in the way: the
tools don't go through the menu's mouse.

## Tools

| Tool | What it does |
|---|---|
| `launch_pair` | Starts two copies (`FTLGame.exe` twice, in the FTL folder) with distinct test ports, waits until both answer and are connected to each other, reports HOST / GUEST, build and game-data hashes. Options: `restart`, `relay` (through a local `relay.py`), `hazard`, `via_steam`, `ftl_dir` (another FTL folder from now on, e.g. a test install made by the player installer). |
| `launch_group` | (0.14) Starts N copies (default 4, up to 8) for an **organised game**: one test `pvp_config.txt` with `mode=lobby`, so nothing is connected until a copy hosts and the others join. Copies take the test ports 27100, 27101, ... and are named `a`, `b`, `c`, ... in launch order (every tool's `copy` takes those letters or a port). Options: `count`, `restart`, `settings` (extra config lines, e.g. `{"scrap": 200}`). Running lobby-mode copies are kept and more are added up to `count`. |
| `org` | One step of an organised game on one copy, through the function its menu button calls (`op`: host, list, list_close, join (`game` n or `address`), name, colour, ready, settings (slots / rounds / scrap / draft), kick, start, pick, info (`index`: the hangar preview of a draft ship) / info_back, back, leave, state), then that copy's view: role, screen, players with colours / offers / scrap, round and pairings, the game list, the fight link, the crew tint. |
| `org_game` | The whole flow with every running copy, stage by stage with checks; `until` = `lobby` (a hosts, b joins from the game list, the rest by address; unique colours) / `draft` (ready, start) / `picked` (every pick; the scrap formula checked for every player; the same table on every copy) / `shop` (each run started with the drafted ship and its own scrap; every fight link up on its own port) / `fight` (READY, the fights on; name tags; crew outline colours) / `result` (each fight ended by Lua on its host; the organiser has the results). Call it again with a later stage to carry on - screenshots in between. |
| `ship_values` | The draft's ship values from one copy: every ship the hangar offers, with the parts of the sum, as csv (saved as `pvp_ship_values.csv` in the FTL folder), mean / sd / lowest / highest / outliers; `ship` = one blueprint in detail. |
| `close_all` | Closes both copies and the relay, restores `pvp_config.txt`. |
| `update_build` | Installs the newest `pvp-latest` build (sha256 checked), like the launcher. |
| `status` | The running copies: port, part, screen, build, status lines. |
| `state(copy[, section])` | Everything one copy knows, see "State". `section` narrows it: `info`, `ships.0.crew`, `ships.1.weapons` ... |
| `act(copy, action, ...)` | Presses a control of that copy's own ship. See "Actions". |
| `console(copy, cmd)` | A Hyperspace console command: `SYS hacking`, `WEAPON BIG_ION`, `DRONE COMBAT_1`, `AUG PALADIN_ARMOR`, `CREW human` ... |
| `lua(copy, code)` | Runs Lua in that copy and returns the values. The host runs the real fight: change the fight there. |
| `screenshot(copy[, scale, flip])` | The game's own frame as an image (works behind other windows). `flip` if it comes out upside down. |
| `log(copy[, n, contains, from])` | That copy's lines of `pvp_netlog.txt` (the two copies share the file; lines are told apart by the copy's tag). |
| `compare` | Both states, lined up, and what differs. See "Compare". |
| `start_fight([ship_host, ship_guest])` | Both start a new run, which starts a fight. |
| `list_scenarios`, `run_scenario(name[, params])` | The scripted tests below. `run_scenario("all")` runs every one that needs no relaunch. |
| `run_result(run_id)` | A long tool answers `running` after about 40 s (the desktop app gives a tool call limited time); this fetches the result. |

`copy` is `host` or `guest` (the part in the fight, once the two are
connected), or `a` / `b` (launch order), or a test port.

**Ship numbers are the host's everywhere**, as in the log's `sync:` lines:
`0` = the host's ship, `1` = the guest's. On the guest that is the other way
round from FTL's own numbering; `state` gives `local_id` too.

### State

`info`: where the ships are drawn (`view_own_x/y`, `view_opp_x/y`, `view_scale`: a ship point p is at
origin + scale * p; with `view_opp_mirror` the opponent's is at `view_opp_x + view_scale * (view_opp_axis - p.x)`
across; `mirror_opponent` = the setting in force), role, build, PvP version, protocol, game-data hash, fight number,
link (`ok` / `paused` / `over`), screen (`menu` / `hangar` / `game`), the
three status lines, and per part: guest `buffer_ms`, `jitter_ms`,
`behind_ms`, orders sent / unconfirmed; host `fair_delay_ms`, frames and
bytes per frame, own orders held; `problems` (the guest's replay / lost shot
/ crew / drone counters, the host's frame self-check).

`ships["0"]`, `ships["1"]`: hull, shields, reactor, `systems` (type, name,
room, power, health, manned, hack, ion, bonus / battery bars, limits), `rooms`
(system, squares, oxygen, `seen` = whether this copy's player sees it),
`crew` (id, owner, aboard, race, room, `square` it is going to, `at_square`
it stands on, hp, task, mind control, stun, abilities), `weapons` (name,
power, autofire, charge, stored charges, aim), `artillery`, `drones`,
`doors`, `fires` (grid squares), `breaches`, `cloak`, `battery`, `hacking`,
`mind`, `teleporter`, `clone`, `temporal`, `augments`. `projectiles` (with
the number both copies know them by), `environment`.

Crew ids are the numbers the two copies use for each other's crew on the
wire, so `(owner, id)` names the same crew member on both.

### Actions

Each one enters FTL at the function the mouse click or hotkey itself calls
(the list with the call sites in FTLGame.exe is at the top of
`PvpTestApi.cpp`), on the game thread at the point of the frame where real
input arrives. So the guest's go to the host as `WeaponCmd` / `CrewOrder` /
`SysCmd`, and the host's are held for the fair delay, exactly like clicks.

`power` (system, delta or set), `weapon` (slot, on), `fire` (slot, ship,
room[, room2 for a beam][, autofire_toggle]), `aim_clear`, `autofire`,
`drone` (slot, on), `door` (door[, open] or all), `cloak`, `battery`,
`crew_move` (crew, room[, square]), `hack` (room or system, or pulse),
`mind` (ship, room), `teleport` (mode send / return, room), `temporal`
(ship, room, speed), `ability` (crew, index), `luabox` (system, x, y[, key]),
`lobby` (see "The lobby" below), `film` (see "Films" below), `mirror` (on: the host's `mirror_opponent`,
switched in the middle of a fight; the guest follows with the next frame), and raw `mouse` (x, y in the game's 1280 x 720;
`do` = `click` (default) / `down` / `up` / `move`) / `key` (`do` = `press` /
`down` / `up`) for anything else. FTL's own buttons light up from the mouse
position of the frame before, so for them: `mouse do=move`, then `mouse`.
(Until 2026-12-02 these two never clicked or pressed: the request's `action`
field is the action's own name, and the game read the kind of click from it.)

### Films

`act(copy, "film", name=..., frames=12, every_ms=100, scale=2, wait="projectile" | "beam" | "none",
wait_ms=15000 [, crop_x, crop_y, crop_w, crop_h])` answers at once and then writes, while the game
runs, `pvp_film\film_<port>_<name>_<nn>.png` (the game's own frame, or the cropped part of it) and
`pvp_film\film_<port>_<name>.json`: per frame the time, every projectile (`state`'s fields: type,
space, position, the flight animation and its frame, `fake`, and for a beam its two points, the point
its sweep has reached, `lifespan`, whether its weapon is powered), both ships' hull, shield layers
and bubble, and the space drones with their place. With `wait` the first frame is the first one that
has a projectile (a beam) in space, so: start the film on both copies, then fire. `stop=true` ends a
film early; `purge=true` deletes every film and the PvP / Solo test pictures (`all=true`: the
screenshots too). The files are in the FTL folder: read them with the desktop's file tools.

`state` also has, since 0.12: per projectile the picture and beam details above; per room `interior`
/ `interior_loaded` (the system's interior picture); per crew member `highlight_room` /
`highlight_square` (where FTL draws its green destination square) and `anim_target_x/y`,
`anim_shots` (what its animation shoots at, and the shots in the air); `shields.bubble_*`.

**PvP or Solo.** `launch_pair` never meets the dialog (the test config has `test_api=1`). To see it:
put a file `pvp_mode_test.txt` with the word `pvp`, `solo` or `close` into the FTL folder before
`launch_pair`. Each copy then shows the dialog, saves `pvp_mode_dialog_<pid>.bmp` and presses that
button; `FTL_HS.log` has the `PvP mode:` lines. With `solo` / `close` the copies never open their
test ports (that is the test passing: `launch_pair` gives up after 150 s; `close_all` ends a Solo
copy). Write `off` into the file afterwards.

### The lobby

`state(copy, "lobby")`: `scrap`, `round`, `shop_open`, `ready`, `players`
(by player id: name, ship, stage, ready, `base` / `now` snapshots of the ship
in the shop, and the host's verdict `audit` / `audit_why` / `spent` /
`accounted`), `stock` (the round's items with prices), `store` (the boxes of
FTL's store window on this copy: kind, name, page, price, count), `name_tags`
(what this copy draws over the ships in a fight, and where), `unlocks` (what
the profile really has unlocked - `real_hash` - next to what the hangar shows).

`act(copy, "lobby", op=...)`:

| op | |
|---|---|
| `name` (name) | this player's name |
| `scrap` (value) | the starting scrap; the host only |
| `hangar` [ship] / `start` [ship] / `main_menu` | to FTL's hangar; hangar -> ship -> START **with the shop** (what a player gets); to the menu |
| `buy` (name [, kind] [, count]) | the store box's own click: a system (`cloaking`), a stock item by blueprint name, `missiles` / `drones` |
| `upgrade` (system [, count]), `reactor` ([count]) | FTL's upgrade screen: the box's / reactor button's own click, then the screen is closed |
| `page` (page), `open_shop`, `close_shop` | the store window |
| `ready` (on) | the READY button's function |
| `ships_view` (all, fresh) | the `all_ships` setting for this copy until it closes; `fresh=true` shows the hangar a save with nothing unlocked (a view: the profile is not touched) |

`start_fight` and every older scenario use the `new_game` request, which
goes straight into the fight without a shop.

An action answers with what it did on that copy at once. On the host the
effect comes after the fair delay; on the guest's screen at once and on the
host a round trip later: read `state` again (or use `compare`).

### Compare

Takes both states several times a moment apart and reports:

* **hard**: differs in every sample and must not (hull, power, health,
  manned, crew room / square / who is aboard / dead / mind controlled, weapon
  power, drones, doors, fires, breaches, augments ...), with the host's and
  the guest's value;
* **soft**: values that move with time (charge, timers, hp, oxygen) further
  apart than the guest's delay explains;
* **transient**: differed in some samples only (the guest is `behind_ms` late);
* not compared: what belongs to one player's screen (armed weapon, aim,
  which rooms the sensors show).

A crew member that is walking on the host is not compared by position.

## Scenarios

Each starts a fresh fight, sets up what it needs, acts through the real click
paths and checks three things: the two states agree (`compare`), the log
lines DESIGN.md names for the mechanic are there on the right copy, and each
`sync:` line of the host has its twin in the guest's log. Result: **pass**,
**fail** (with the step and the evidence) or **blocked** (the setup could not
be made, e.g. the console did not add the system: says nothing about the sync).

| Scenario | Checks | DESIGN.md checklist |
|---|---|---|
| `handshake` | both READY, same build, same game data, read as package contents | T0 |
| `fight_start` | the fight starts; fight number, open space, frame self-check, roster, no unknown scripts | T1 |
| `laser_exchange` | each fires its first weapon at the other's shields: volley, shield hits, impacts | basic fight, S4 |
| `weapon_types` | laser, missile, ion, beam, bomb, flak, charge, chain from each side (`weapons=[...]`) | 3a, 15, T11 |
| `crew_moves` | orders from both sides, two crew into one room, same squares | crew, S5 |
| `sensors_manned` | sensors manned on both copies, each player sees the other ship | S1 |
| `guest_clicks` | the guest's power / weapon / autofire / door clicks | 1a - 1c |
| `host_controls` | the host's level controls go through the fair delay, no "changed without being held" | T3 |
| `airlock` | an open airlock vents on both | T2 |
| `drones` | a drone from each side (`drone=COMBAT_1`) | 1e, 17 |
| `hacking` | hack the other's shields, pulse | 0, 8 |
| `teleport_boarding` | send crew over and back | 11, 7a |
| `mind_control` | control a crew member of the other ship | 9 |
| `clone_bay_death` | a death and the clone bay bringing it back | 10 |
| `reaimed_weapons` | `BIG_ION` at a room without a system goes where it was aimed | T9 |
| `reduction_armor` | `PALADIN_ARMOR` under fire: hull and impacts pair up | T10 |
| `loadout_change` | a weapon and an augment added mid-fight reach the other copy | 0, 17 |
| `forfeit` | one leaves to the main menu: victory by forfeit for the other | T7 |
| `lobby_shop` | names, the host's scrap, ship choice, the shop (same stock, purchases, the host's check, a ship that was not paid for is refused), READY, the fight with both final ships on both copies, the names over the ships | L1 - L8 |
| `link_pause_resume` | the relay is cut for a few seconds: pause, orders kept, the fight goes on (relaunches) | T4, T5 |
| `link_timeout` | the relay stays down longer than `reconnect_s`: over without a result (relaunches) | T8 |
| `hazards` | `hazard=asteroids` / sun / pulsar / nebula / storm (relaunches) | T15 |

Every scenario takes `ship`, `ship_host`, `ship_guest` (blueprint names such
as `PLAYER_SHIP_HARD`, `_2` / `_3` for layouts B / C); without them the ship
the hangar shows is used.

**Not automated:** T6 (a window held by its title bar), T12 - T14 (script
weapons, stat boost animations, door damage: `console` + `fire` +
`screenshot` by hand), T16 (game speed), and everything that is about how it
*looks* (use `screenshot` on both copies).

Setup shortcuts the scenarios take, so that a test lasts seconds: a weapon
that has been aimed is charged up to its last second with Lua **on the
host** (`fast_charge`), and the clone bay test kills a crew member with Lua
on the host. The actions under test are never shortcuts.

## Tests (no FTL needed)

`pvp/tests/testapi_test.sh` (Linux / WSL) runs:

1. the game's JSON and socket code (the shipped files) over real TCP: token,
   an HTTP request dropped at its first line, split and joined packets, a
   3 MB answer, a second copy taking the next port, loopback only;
2. the config switch: off without both lines;
3. nothing that ships to players (example config, installer, release
   scripts, the normal launch) turns it on;
4. `pvp/mcp/tests/run_tests.py`: `compare` on structures in the state
   format; the MCP server spoken to over stdio in JSON-RPC, with two fake
   games (`tests/fake_game.py`, the same protocol, a host and a guest 60 ms
   behind); ten scenarios passing on a pair in sync, and failing at the
   right step when the fake games break the sync on purpose (a crew member
   on the wrong square, the hull one off, a volley the guest never fires, a
   click the host drops).

`python pvp\mcp\tests\run_tests.py` alone also runs on Windows.

**What that does not prove:** that the calls inside the game do what the
disassembly says they do. The DLL builds in CI and the calls were checked
against FTLGame.exe 1.6.9, but no request has reached a running game yet.
The first session is itself the test of the test interface.

## If something does not work

* `launch_pair`: "the first copy did not open its test port": start
  `FTLGame.exe` by hand. No `TEST API ON` in the top right corner = the build
  is too old to have the test interface (run `update_build`), or `pvp_config.txt` in that
  folder lacks the two lines. `FTL_HS.log` has a `PvP TEST INTERFACE` line
  either way.
* Both copies answer but are "not connected": their `status` lines say why
  (the same text as on screen).
* A tool says a request was refused: the text after it is the game's own
  reason (`not in a run`, `the button is not active`, `no such room` ...).
* Leftover `pvp_test_api_*.json` files in the FTL folder belong to copies
  that were killed; they are ignored and `close_all` removes them.
