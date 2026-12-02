# FTL PvP: 4-player mode (built to scale to 8)

Robert's design, 2026-12-03. Builds on the 1v1 sync, lobby and shop that work
today (PvP 0.13.0, protocol 25). Nothing here is built yet.

## The player's view

1. Main menu: **PvP / Solo** (exists). After PvP: **Host game** / **Join game**.
2. **Host game**: a lobby with player slots (4 now, up to 8 later), like AoE2 /
   WC3. The host sets **number of rounds** and **starting scrap**.
3. **Join game**: a list of open games; click one to join.
4. **Lobby**: each player sets a name and picks a **colour** (unique per
   lobby). The colour is used for their name tag and the outline ("aura")
   around their crew, on everyone's screen. AI opponents keep FTL's usual red.
   Ready up; the host starts when everyone is ready.
5. **Ship draft**: each player is offered **3 random ships** and picks one.
6. **Balanced start**: each player's starting scrap is adjusted by the
   strength of the ship they picked. A stronger ship gets less scrap (see
   "Ship value").
7. **Rounds** (the host's count): fight a **weak AI**, then **shop**, then
   fight a **player**, then **shop**, and so on. The AI fights get harder as
   the game goes on.
8. **Spectate**: anyone not fighting can watch any fight in progress.

## Architecture (the one big decision)

FTL runs **one fight per game process**. So the lobby host cannot run two
fights at once. With 4 players there are 2 fights per PvP round; with 8 there
are 4.

- **The lobby host is the organiser.** It owns the lobby, the settings, the
  round schedule, pairings, scrap, results and the shop stock. It is a role
  inside one player's game, not a separate server.
- **Each PvP fight is hosted by one of its two players**, using exactly the
  1v1 sync that is tested today. The organiser tells each pair who hosts.
- **AI fights run locally** on each player's own game: nothing to sync, just
  report the result to the organiser.
- **Spectating** = receiving a fight's frame stream, as the guest already does,
  read-only. The fight's host sends its frames to spectators as well as to
  its opponent.
- **Every player keeps a connection to the organiser** for lobby and round
  messages, plus one per-fight connection while fighting or spectating.

This reuses everything built so far, and 8 players is just more pairs.

## Finding games ("Join game" list)

- **First version: the local network list.** Games announce themselves on
  the LAN / virtual LAN (ZeroTier, Radmin) and appear in the list
  automatically. There is also a "join by address" box. It is free and works
  for Steam and GOG alike, but everyone must be on the same ZeroTier/Radmin
  network.
- Built behind one "game list" interface so we can add later, without
  touching the lobby:
  - Steam lobby list: no VPN, Steam only;
  - a small lobby server: no VPN, needs a cheap hosted server.

## Ship value (balanced starting scrap)

A formula over the ship's starting loadout, using the game's own store prices
from the blueprints. It works for all ~340 vanilla + Multiverse layouts
without hand-tuning:

- weapons, drones and augments at their blueprint cost;
- each system level above zero at its upgrade cost (systems the ship has at
  their buy price + upgrades);
- reactor bars at their cost;
- crew at their store cost per race;
- hull above a baseline;
- the drone parts, missiles and fuel the ship starts with.

`starting scrap = host's setting - (ship value - average value of the three
offered ships)`, with a floor so no one starts at 0. Optionally, calibrate a
few known outliers (very strong or very weak ships) against community tier
lists, as a small per-ship correction table. The formula stays the default.

## Round structure (first version)

- Round 1: everyone vs a weak AI (local).
- Shop.
- Round 2: PvP pairings (random, avoiding repeat pairings where possible).
- Shop.
- Continue alternating AI and PvP for the host's number of rounds; AI
  difficulty rises each AI round.
- **Odd players / byes**: if a player has no opponent in a PvP round (e.g.
  someone left), they fight an AI.
- Between fights each player's ship is **reset to its last shop loadout**:
  full hull, systems repaired, crew alive, consumables refilled to their cap.
  This is the "ship state reset each round" from the earlier design.

### Open rules (Robert to decide; there are defaults so building isn't blocked)

- **Winning**:
  - default: points (PvP win 3, AI win 1, most points after the last round
    wins);
  - alternative: the meta-HP pool (lose a fight → lose HP; at 0 you're out;
    last ones standing play a final).
- **Scrap per round**:
  - default: a fixed amount per round, plus a bonus for winning;
  - the interest and win/loss streak ideas come later.
- **What a PvP loss costs**: default nothing beyond points (ships reset).
- **Fight time limit**: default 5 minutes; then the side with more hull
  percentage wins.

## Build stages (each one tested before the next)

1. **Organiser + lobby for N players**:
   - host / join over the network list;
   - slots, colours, ready, host settings (rounds, scrap);
   - the 1v1 game keeps working as "2-player game".
2. **Player colours in fights**: name tag and crew outline in the owner's
   colour on every screen; AI stays red.
3. **Ship draft + ship value**: 3 random ships each, balanced starting scrap.
   Includes a test listing the value of every ship.
4. **Round loop**: AI fight → shop → PvP → shop; pairings run in parallel
   (each pair hosted by one of its players); results reported; ship reset
   between fights.
5. **Spectating**: watch any running fight (read-only frame stream), switch
   between fights.
6. **End of game**: scoreboard, winner, back to the lobby for a rematch.
7. **Later**:
   - Steam / server game list;
   - interest, streaks, meta HP;
   - consumable caps;
   - betting on fights;
   - 8 players.

## What carries over unchanged

- The 1v1 sync (frame stream, orders, fair delay, reconnect).
- The shop and the host audit (each player's purchases checked by the
  organiser).
- All ships unlocked in PvP.
- Scale to fit and the mirrored opponent.
- The test interface / MCP (extended to start 4 copies on one PC).
