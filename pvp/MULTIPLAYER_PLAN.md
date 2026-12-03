# FTL PvP: 4-player mode (built to scale to 8)

Robert's design, 2026-12-03. Builds on the 1v1 sync, lobby and shop (PvP
0.13.0, protocol 25).

**Status (PvP 0.14.0, protocol 26, organiser protocol 2):** stages 1 - 3 are
built - see "Build stages" below for what each has and has not, and
`DESIGN.md` "Organised games" for how. Stages 4+ are not started; the
organiser's state already carries what they need (per player: scrap account,
meta HP, win / loss streaks, eliminated, shop seed, reroll count, last
accepted loadout; per round: kind, countdown, pairings with results).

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

- **First version (decided): the local network list.** Games announce themselves on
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

`starting scrap = host's setting - (ship value - REFERENCE) / 2`, where REFERENCE
is one fixed number for the whole game: the median value of the entire draft
pool (all selectable layouts), computed once from the blueprints and the same
on every copy. A ship's scrap depends only on that ship. The difference is
limited to +- 3/4 of the host's setting, with a floor so no one starts at 0.
(Decided 2026-12-03 after the first table; 1 scrap per 2 points of value, not
1 per point, decided the same day: at 1 per point 172 of the 312 ships sat at
a limit, at 1 per 2 about 70.)

Two adjustments on top of the store prices (2026-12-03):

- augments that do nothing in a single fight (scrap, fuel, jumps, beacons, the
  map, trade goods, crates that only open in the storage) count 0;
- a short hand-made table (`ShipValueCorrection` in `PvpShipValue.h`) takes
  100-150 value points (50-75 scrap) off ships that price high but start
  weak by their own description or loadout (Tenere Lineam, Menagerie
  Menace, the four Limit ships, Cash Crop, Tesla, Big Chonker, Crapbucket,
  P.O.S., Dolly-96, The Albatross, Loan Shark).

**Every ship stays in the draft**, flagships and the 40-crew Crewser
included: this is a casual mode and Robert accepts it won't be fully fair.

## Round structure (decided 2026-12-03)

- **Rounds alternate**: AI fight → shop → PvP fight → shop → AI fight → ...
- **No shop before the first fight** (the first AI fight): only FTL's upgrade
  screen (system levels, reactor). From then on a random shop comes after
  **every** fight, AI or PvP (Robert, 2026-12-03). BUILT: round 1 of an
  organised game opens the upgrade screen instead of the store, with an empty
  stock, and the organiser refuses a new system bought then.
  for the host's number of rounds. PvP pairings are random, avoiding repeat
  pairings where possible. A player without an opponent (odd count, someone
  left or eliminated) fights an AI.
- **AI fights** are ordinary Multiverse enemies (pirates, rebels, and the
  other factions you meet in a normal run), drawn the **normal FTL way**
  (enemy upright in the enemy window, no arena mirror or sideways view). Each
  player fights their own AI locally. Difficulty rises **slowly**: for the
  first several AI rounds they are clearly weaker than a player's ship (sector
  1-2 strength), then ramp towards sector 5-8 strength by the late game.
- **Ship reset**: between fights each ship is reset to its last shop
  loadout: full hull, systems repaired, crew alive. **Missiles and drone
  parts are NOT refilled** (Robert, 2026-12-03): what a fight uses is gone,
  and more are bought in the shop as in a normal run.
- **Meta HP and elimination**: every player starts with meta HP. **Every
  fight you lose** (AI or PvP) costs meta HP. At 0 you are eliminated and
  become a spectator. The last player standing wins. Damage can scale with
  the round and with how decisively you lost (host settings, defaults in
  code).
- **Scrap per round**: a base amount every round, **plus a win bonus**, plus a
  **win-streak bonus** and a **loss-streak bonus** (comeback help, TFT-style).
  Interest on saved scrap is a later option.
- **Mini tournament every 4th round**:
  - Instead of the normal round, everyone still alive is paired and the fights
    are played **one after another**, so **everyone watches every fight**
    (4 players: 2 fights, 6: 3, 8: 4).
  - Before each fight, every player not in it **bets scrap** on who wins.
    Winning bets are paid out of the pool (pari-mutuel); an even payout if
    nobody bet on the winner.
  - **Tournament fights do NOT cost meta HP.** Winners get a scrap prize.
- **Shop phase between rounds** (replaces the one-off start shop after the
  first round):
  - starts once **every** fight of the round has ended and lasts **50 seconds**
    (a countdown everyone sees); then the next round begins;
  - each player gets their **own random shop of about 3 pages**, a mixed
    assortment across weapons, drones, augments, crew, systems and
    consumables;
  - **reroll**: costs 20 scrap; the price **doubles** with each reroll in the
    same shop phase (20, 40, 80, ...) and is back to 20 next round;
  - FTL's upgrade screen (system levels, reactor) is always available in the
    shop phase;
  - players can **inspect other players' ships** (loadout, systems, crew)
    during the shop phase;
  - Open: are systems always guaranteed in stock (like today's start shop),
    or only when the random roll offers them? Default: one guaranteed system
    slot per page plus the random rest.
- **No fight time limit: sudden death** (decided 2026-12-03, see 4c).

## Build stages (each one tested before the next)

1. **Organiser + lobby for N players** - BUILT (0.14):
   - HOST GAME / JOIN GAME in the main menu; the list of games on the local
     network (UDP question / answer, sent on every network of the PC) behind
     a `GameList` interface, + join by address;
   - slots (default 4, the host sets 2 - 8), names, a unique colour each out
     of eight, ready, host settings (players, rounds, starting scrap, draft
     on / off), kick, start when everybody is ready;
   - the organiser has its own link and protocol version; a fight is still
     run by its two players over the 1v1 link, the organiser names its host;
   - a game of two plays as before (lobby -> draft -> shop -> fight). The
     older direct modes (`mode=auto / host / join / relay / steam`) are
     untouched.
   - Not built: host migration; a Steam / server list; the game going on
     after one round (stage 4).
   - Tested on one PC with four copies (build 1f407e1): list, join, lobby,
     two fights at once, results. Not tested: two PCs / ZeroTier.
2. **Player colours in fights** - BUILT (0.14): name tag and crew outline in
   the owner's colour on both screens; a selected crew member keeps FTL's
   green; AI keeps FTL's red (only fights between two players are tinted).
3. **Ship draft + ship value** - BUILT (0.14): 3 random ships each out of every
   hangar layout (A, B and C of every ship are separate candidates: 312; no
   ship offered to two players); pointing at one shows its description, INFO
   opens FTL's own hangar on it as a preview (rooms, systems, crew, weapons,
   drones, augments with the hangar's info boxes). The value formula from the
   game's blueprints; a single price above 300 (the data's "never sold"
   markers) counts as 300. `starting scrap = host's figure - (value - the
   median of the whole pool)`, the difference limited to +- 3/4 of the host's
   figure, floor 30: the same ship always gets the same scrap (first built
   against the three ships offered; changed after the table showed outliers
   such as a 40-crew ship worth 7485, and on Robert's word that only the
   chosen ship may count). Each player's
   shop starts with its own scrap and the organiser checks each against its
   own budget. The table: `pvp/ship_values.csv`.
   Since 2026-12-03: 1 scrap per 2 points of value, run-only augments count 0,
   and a small correction table for ships that start weak (see "Ship value").
4. **Round loop** - BUILT (0.15, organiser protocol 3):
   - rounds alternate: AI (1, 3, 5 ...), players (2, 6 ...), the tournament every
     4th (4, 8 ...: until stage 6 its fights run like a player round, at the same
     time, without meta-HP damage);
   - each round: every player's run starts with its drafted ship, the ship it
     ended the last shop with is put back on it (systems and levels, reactor,
     weapons, drones, hold, augments, crew) with the missiles and drone parts
     its last fight left; the shop's countdown (50 s, the organiser's clock);
     GO when everybody is READY and checked or the time is up;
   - AI fights: an ordinary Multiverse enemy (pirate, rebel, auto, mantis, slug,
     zoltan, lanius, engi, rock, crystal; elite lists from level 5) made by
     FTL's own generator at the round's sector level, 0 - 7 over the game
     (`OrgAiLevel`: 0, 1, 4, 7 for four AI rounds), drawn and flown the normal
     way; won by destroying it or its crew;
   - no time limit: sudden death (4c);
   - after every fight: scrap 40, +20 a win, +10 / +20 / +30 for a streak of
     2 / 3 / 4+ (win or loss streak); a loss costs meta HP (AI: 8 + 2 x round,
     players: 15 + 3 x round, the tournament: 0; a loss to the AI - an AI
     round or a ghost - can't deal the final blow: it leaves at least 1, only
     a real player eliminates: Robert, 2026-12-03); at 0 a player is out and
     watches; the game ends when one player is left or the rounds are played:
     the winner and everybody's place on every copy, BACK TO LOBBY for a rematch;
   - a strip at the top of the screen in a fight (round, clock, fights done),
     the round table in the menu (meta HP, W / L, scrap, how each fight stands);
   - test interface: `org_loop` plays a whole game with every running copy.
   - the shop (Robert, 2026-12-03): 12 items in a different mix every time -
     at least 2 weapons, 1 drone, 1 augment, 1 crew; the rest a weapon 40 %,
     each other kind 20 % (on average ~5 weapons, 2 - 3 of each other kind;
     sometimes 3 crew and 2 weapons); kinds share pages (about three); every
     system the ship has room for; REROLL: a new stock for 20 scrap, 40, 80
     ... within the shop, back to 20 next round (everything offered this
     round stays buyable as far as the host's check goes; fees count as
     spent); OTHER SHIPS: any other player's ship as the organiser accepted it
     at its last GO (systems, reactor, weapons, drones, augments, crew);
   - the lobby's host settings: players, rounds, scrap, draft, meta HP, shop
     time, sudden death.
4c. **How a fight is won, and how much a loss costs** - BUILT (0.15):
   - a fight is lost when FTL's own run would be over on the loser's copy: the
     ship destroyed, or the whole crew dead with nobody left to clone (FTL's
     game over: a clone bay off for 3 s loses its clones, Backup DNA keeps
     them) - so crew-kill and boarding builds win as in the real game;
   - the meta HP a loss costs scales with how one-sided it was (like TFT,
     where the winner's units left add damage): x (0.6 + 0.8 x the winner's
     condition), 0.6x a narrow loss, 1.4x a stomp. Condition, 0 - 100 %: hull
     35 %, crew alive 20 %, crew health 20 % (dead = 0), systems' health 15 %,
     free of fires and breaches 10 %. The winner's LOWEST condition during the
     fight counts, not its condition at the end: stalling to repair, heal or
     clone before finishing a beaten opponent gains nothing; crew waiting in a
     clone bay count as alive at 0 health (only a clone the bay loses is a
     crew death);
   - NO TIME LIMIT: SUDDEN DEATH (Robert, 2026-12-03). A minute before,
     "SUDDEN DEATH IN 1:00"; after 5 min of fight time (fightSeconds) FTL's
     anti-ship battery (PDS_SHOT, from the planet, through shields) fires at
     BOTH ships, one shot each every 8 s, twice as often every minute (4, 2, 1
     s ...) until a ship is down. Its damage counts in the stomp. Both ships
     down together: both lose (like TFT). In a player fight the fight's host
     fires; AI fights count fight time only (a pause stops it). The organiser
     settles a fight nobody reports 10 min into sudden death;
   - AI fights draw from every hostile ship list of a Multiverse run (39
     lists: factions, pirates, slavers, ghosts, hackers, knights ...; from
     level 5 half are elite lists, at 7 elite and super-elite); an AI crew is
     only beaten once none are left in its clone bay either.
4b. **Ghosts** - BUILT (0.15, organiser protocol 4), like TFT / Battlegrounds:
   only when the number of players still in is odd, the one left over fights
   a GHOST - a copy of another player's ship as the organiser last accepted
   it (systems, reactor, weapons, drones, augments, crew), flown by FTL's AI:
   the player eliminated last, or (nobody out yet) a random player still in.
   Its loss doesn't touch that player; the left-over player's loss costs meta
   HP as a player loss. In the tournament the left-over player fights a ghost
   too (bets on it as on any fight). A player whose line is down at GO has
   its ghost fight FOR it (its opponent's copy flies it; the result is that
   player's). Shown as the player's name with "GHOST - eliminated" (or "a copy
   of their ship" / "fighting for them") under it. The AI flies worse than a
   person: accepted.
5. **Spectating** - BUILT (0.15): a player whose fight is over (WATCH A FIGHT
   on the strip at the top, or WATCH on the round table) and an eliminated one
   (by itself) watches any fight that is on, AI fights included: a live
   picture of one fighter's screen, 640 x 360 at six a second (RGB565, the
   difference to the last picture, zlib; a whole one every two seconds),
   through the organiser to whoever watches; PREV / NEXT / STOP WATCHING (Esc,
   the arrow keys). Only a watched player's copy sends pictures. Needs FTL
   1.6.9's graphics layer (frame read-back, texture from pixels: found by
   their bytes). Not built: watching a player's own view of both sides at once.
6. **Mini tournament** - BUILT (0.15): every 4th round, after its shop. The
   players still in are paired (an odd one out sits it out); the fights are
   played one after another; before each, everybody not in it has 20 s to bet
   scrap on one of the two (BET ON / TAKE BET BACK, amounts -10 / +10 / +50 /
   ALL IN; everybody sees the bets); the pool goes to those who backed the
   winner, by their stakes; if nobody did, or nobody won, every bet comes back.
   Everybody not fighting watches the fight by itself. No meta HP is lost; a
   win pays the win bonus twice.
7. **End of game** - BUILT with stage 4: last player standing (or the most
   meta HP after the last round) wins, places, back to the lobby for a rematch.
8. **Later**:
   - Steam / server game list;
   - interest on saved scrap;
   - 8 players.

## What carries over unchanged

- The 1v1 sync (frame stream, orders, fair delay, reconnect).
- The shop and the host audit (each player's purchases checked by the
  organiser).
- All ships unlocked in PvP.
- Scale to fit and the mirrored opponent.
- The test interface / MCP (extended to start 4 copies on one PC).
