# Play-test notes

## 2026-12-03 evening: Robert (host) v Hazard (guest), old direct 1v1 mode, build b824b19

Both copies were still on `mode=auto` / a direct IP, so this was the 1v1 link, not the
organised game. Ping ~34 ms, no replay mismatches, frames ~45 B.

### Bugs to fix (after the session - nothing changed while playing)

1. **Guest can't use crew active abilities** (Hazard: Suicide, Countdown, Zoltan Devotee
   teleport; Robert's Engi ability on the host worked). Host log: 22x
   `host: guest crew #N ability 0 -> refused (not ready)`, none `started`.
   Likely cause: on the host the guest's crew have `GetPowerOwner() == 1`, so
   `ActivatedPower::PowerReady()` checks `def->enemyReq` (the AI's requirements) instead of
   `playerReq` (CrewAbilities.cpp:332).
   Fix idea: in PvP, the guest's own crew (iShipId 1 / owner of the guest) count as the
   player's for requirements on the host.

2. **The host's AI fires the guest's abilities by itself.** Devotees teleported between rooms
   on their own (`sync: host ship 1 crewfx N beamout`) while Hazard's presses were refused.
   Hyperspace auto-activates enemy powers (CrewAbilities.cpp ~783: activateWhenReady /
   the vanilla "fighting crew" condition with GetPowerOwner() == 1; CrewVTable.cpp
   `_HS_ActivatePower`; StatBoost.cpp:2245 activateReadyEnemies).
   Fix idea: in a PvP fight, never auto-activate the guest's crew powers on the host - only
   the guest's own presses (SC_CREW_POWER) start them.

3. **Phantom duplicate crew on the guest's screen.** Hazard's crew list showed
   Anurak, Xemu, Maxim, **Maxim**; the host's real fight only ever had 4 -> 3 crew (Devorak
   died ~352386330). Appeared while spam-clicking the Devotee teleport (also when targeting
   Robert's ship - none of those orders ever reached the host). A teleport target marker
   stayed stuck in a room on the guest's ship. Doesn't affect the result (host is
   authoritative) but the guest can click a crew member that doesn't exist.
   Probably tied to 1 + 2 (teleports the guest didn't order arriving mid-click); check how
   the guest applies a host `crewfx beamout` / room change for a crew member whose own
   teleport power the guest has just prepared locally, and that the guest's roster
   reconciliation removes crew the host doesn't have.
   Also check: can a Devotee teleport target the ENEMY ship in normal Multiverse? (crew data)

### Other observations
- Old 1v1 mode has no sudden death: a stalemate (hull unchanged ~6 min) can last forever.
- Hazard's install has different art/sound files (hash 33D18C6D vs 5084178D); game data same.
- Friends' `pvp_config.txt` from the old installer keeps `mode=auto` (the launcher never
  touches it) - consider migrating `auto` -> `lobby` or telling players.

## 2026-12-04 00:05: Hazard hosts the organised game, Robert joins (found in the list over ZeroTier)

4. **Spurious "host REFUSED our ship" right after GO** (guest, round 1). After GO the host's
   settings arrive with `starting scrap 136` (the scrap LEFT), and the guest re-checks its
   accepted ship against that: "started the shop with 246 scrap, the host's figure is 136".
   The GO had already gone through with "checked ok (spent 110)", so probably only a wrong
   message on screen/in the log - check it doesn't count against the player next round.

5. **Round-1 upgrades lost: paid 110 scrap, got nothing** (guest Robert, upgrades-only round).
   Guest log: the scrap went 246 -> 136 while the upgrade window was open, but the systems
   only changed (reactor 7 -> 9, shields 2 -> 4) at 353777018, when the window was closed by
   READY; GO came 68 ms later at 353777086. The host accepted the snapshot it had checked
   just before (scrap 136, OLD systems), stored that as the loadout, and round 2's restore put
   back reactor 7 / shields 2. The scrap left (136) was used, so the 110 is gone.
   Then the host checked the late record against the post-GO figure -> the spurious REFUSED (4).
   Fix: READY must first apply/close the upgrade window and send the final record; the host
   must only accept READY for the record that came with it (or wait for the record after READY
   before GO); the upgrade window's pending cost should not count as spent until applied.

6. **Duplicate crew mechanism caught (bug 3)**: guest Robert teleported unique_queen #1 (Spider
   ship) to Hazard's ship. Guest log at 354142055: "crew: guest added unique_queen #1 (owner
   ship 0) aboard ship 1 - the host has one" - instead of "moves" (as the spider teleport just
   before, 354092525). PvpCombat.cpp ~1990-2035: when the guest can't match its own copy of an
   id mid-teleport (not live / zombie / claimed), it AddCrewMemberFromString()s a new one and
   rebinds the id; the original finishes beaming locally and stays as an id-less extra.
   Fix: before adding, look for the guest's own crew of that id/race that is in transit
   (teleporting / in the other ship's list / not yet in vCrewList) and move it instead; and
   remove any local crew of the opponent's or ours that has no host id after a short grace.
   Same likely for Hazard's Devotee teleport duplicate (Maxim x2).

7. **Guest crew orders send a second "any square" order** after the chosen square (pairs
   `room 8 slot 1` / `room 8 slot -1` in the guest log), which overrides the square. Fix: don't
   send (or host: ignore) the slot -1 follow-up for the same crew + room right after a slot order.
8. **Guest can't control own crew on the enemy ship** - likely the duplicate (6): the visible
   one has no id, so MoveToRoom finds no id and sends nothing. Re-test after 6.
9. **Fight end cuts straight to the hangar/shop**: no explosion, no VICTORY / DEFEAT. Log round 3:
   "enemy ship is destroyed - reporting..." at 354592262, "arena: left (main menu)" 64 ms later.
   Same in PvP. Also a crew-kill win vs AI showed no VICTORY while waiting for the other fight.
   Fix idea: hold the arena ~4-5 s with the explosion + VICTORY / DEFEAT banner (and "waiting
   for N more fights"), then leave.
10. **AI enemies jump away** (FTL escape). Disable escape for AI arena ships. And nobody can
   jump ever - hide/lock the JUMP button in the shop/start beacon too.
11. **Spectating resolution poor** (640x360 RGB565). Options to discuss: 960x540 or 1280x720,
   fewer pictures per second, 24-bit colour.
12. **Pause works in AI fights** (design question asked: (a) no pause, (b) pause but the
   sudden-death clock runs, (c) as is).
13. **Weapons start the fight already charged** (seen on the host; guest unknown - Robert's
   were unpowered). Weapons charge in the shop/hangar and keep it. Fix: every weapon (and
   drones/other charge-ups) at 0 when the fight starts, on both copies.
14. **Enemy crew health bars only show once hurt** (about half health). Wanted: always shown.
15. **Meta HP always on screen** (wanted): an obvious bar of our meta HP at the bottom, in the
   space below the weapon slots; the opponent's meta HP top right. In fights AND between
   rounds (shop).
16. **Crew get a new random look each round** (Hazard: a crew member who died came back next
   round as the same race with a different skin). Keep each crew member's look (and name)
   the same all game - store it in the loadout.
- Mind control as guest: you can't order a mind-controlled enemy - that is FTL's normal
  behaviour (it fights for you on its own). Not a bug.
17. **Guest's boarders get teleported home on their own when low health** (Robert's spiders).
   Guest log 355473059: queen + weaver re-added aboard their own ship by the host - no
   teleporter press from the guest. Almost certainly the host's ENEMY AI (to the host, the
   guest's ship is the enemy): FTL's AI recalls hurt boarders. Same family as 2 - the host's AI
   must never drive the guest's ship (teleporter, crew powers, anything).
   Also: every teleport makes the guest ADD its crew again ("guest added X #n ... the host has
   one") - 10+ times this game - the duplicate source (6).
18. **Sudden death: equal and at the same time.** Now ship 1's shots come half an interval after
   ship 0's (TickSuddenDeath: next[1] = every/2) and fly from the planet (different distances
   = different flight times), at a random room each. Wanted: both ships hit at the same moment
   with the same shot.
19. **Healing look on crew who aren't healing** (both host and guest), not in the medbay.
   Investigate: health bar animation from sync smoothing, the re-added duplicates, or an MV
   passive. Ask for a screenshot/clip next time.
20. **AI ships too strong / ramp too fast.** This game (8 rounds): AI round 1 sector 0 (Rock
   Fighter), round 3 sector 1, round 5 sector 4, round 7 sector 7 = Rebel Dropship ELITE
   (21 hull). OrgAiLevel stretches 0-7 over the game; players have had only 3-4 shops.
   Options put to Robert: (a) cap at 4, no elites; (b) +1 per AI round; (c) scale to what the
   players spent; (d) = b + cap 4 + a hull/weapon check against the average player (recommended).
21. **Battery (sudden death) shots: replay mismatch on the guest** - 39x "REPLAY MISMATCH shot #n
   hit: host 1, our copy: dying=0 missed=0 hitTarget=0", all PDS_SHOT. Host is right (hull
   synced); the guest's copy of the shot never "hits", so no impact effect at the right time.
- Spurious REFUSED (4) seen again after GO in round 6 ("host's figure is 1").
- Robert lost round 5 to the AI (sector 4 Dynasty Fighter, AI condition 99%).

## Robert's decisions (2026-12-04 00:49)
- AI difficulty: no elites; half a sector per AI round (2 AI rounds per sector), capped at 4.
  No other calculation.
- No pause in AI fights (as in player fights).
- End of fight: hold ~4-5 s with the explosion + VICTORY / DEFEAT banner, then leave.
- Battery: both ships hit at the same moment; WHERE on each ship stays normal random.
- Spectating must look like playing the game (full quality), just showing another player.
- Meta HP: NOT the bottom / top-right bars. Instead one stack of every player in the lobby,
  name above a meta HP bar, somewhere that covers nothing (side of the screen, as in auto
  chess games); you highlighted in your colour, your current opponent in red; AI has no
  meta HP. Shown in fights, shops and while spectating.
- Buttons we made: hover highlight + press animation.
- REROLL inside the actual store window, not in the separate panel.
- Spectating, proper version (approved direction): the spectator's game draws the watched
  fight itself from the live fight data, looking exactly like playing it - hovering gives the
  same tooltips/descriptions - but nothing can be controlled.
- Start spectating by clicking a player's bar in the meta HP stack (replaces WATCH buttons).
22. **Spectating glitch: own UI shows through** - Hazard (host or guest, check both) could see
   his OWN weapons in the weapon slots while spectating. The current picture overlay leaves
   the spectator's own HUD partly visible / interactive. The proper version must hide or
   replace the spectator's own HUD entirely.
- Robert (00:54): spectating was ALWAYS meant to be the redraw, never a picture stream
  ("not like a Discord stream"). Model: everyone's fights exist side by side like an RTS map
  (Warcraft 3 / auto chess custom maps) - spectating moves your view to another fight and back.
  The screenshot stream (PvpSpectate.cpp pictures) is to be replaced, not improved.
- Fight start: 3-2-1 countdown on screen while both ships are shown; time paused during it (Robert 00:58).
- Shop between rounds: 2 min default, timer at the top, everybody READY skips it (Robert 01:06).

## Status after batch 1 (0.15.1, build b6a2db0, tested with 2 and 4 copies on Robert's PC, 2026-12-04)
Fixed and seen working in a test: 1, 2 (guest abilities start; none fired by the host on its own), 3/6/8 (a guest
teleport no longer duplicates crew - "was still beaming ... put aboard"; no extra crew in the factory), 7 (one click =
one square order), 4 (no false REFUSED after GO), 5 (an upgrade then READY at once: the level is in the next
round), 9 (VICTORY / DEFEAT + 4.5 s hold, also the last fight of a round), 10 (AI escape/surrender off), 12 (no pause
in AI fights), 13 (weapons start empty; 3-2-1 with time stopped), 15 (meta HP stack), 16 (names and looks kept),
18 (battery hits both ships within ~20 ms), 20 (AI levels 0,0,1,1,2,2,3,3, no elites), REROLL in the store window,
button hover/press, shop 2 min with the timer at the top.
New, fixed: a guest's own FTL "game over" lost it a fight (now judged by the fight's host); a crash drawing the hangar
after a fight (HasEquipment 'slug' on freed crew).
Still open: 11 spectating redraw (big); 14 enemy crew health bars (done, not yet looked at in a screenshot); 19 healing
look (no cause yet); 21 battery shots don't show their impact on the guest (hull right); 17 the "mode=auto" config.

## Queued by Robert (2026-12-04 02:17-02:24) - to do when he goes to bed (he wants Fable to do the UI work)
- Spectating: only once your own fight is decided (won / lost), when eliminated, or in the tournament when it isn't
  your turn; switch by clicking a player's bar in the health-bar stack. Drop the "META HP" title - just names + bars.
- Spectating redraw (the watched fight drawn by FTL from the host's live data; replaces the picture stream).
- Battery shots: show the impact on the guest (replayed PDS hit: copy not at its target - snap it there and hit).
- In-game updater instead of the launcher script: start FTL normally -> "PvP or Solo?" -> PvP checks GitHub for a
  newer signed build -> "Update available, download?" -> download, check the signature, rename the running DLL
  aside, put the new one in place, restart FTL by itself. The first-time installer stays for fresh PCs.
- UI redesign so everything looks like it belongs in FTL (Fable, overnight):
  * PvP main menu redrawn as FTL's own menu with only what PvP needs: HOST GAME, JOIN GAME, OPTIONS, QUIT
    (no New Game / Continue / Tutorial etc., no little HOST/JOIN box in the corner).
  * In the game: no JUMP button; the shop panel, the round strip / timers, the 3-2-1 countdown, VICTORY / DEFEAT,
    the health-bar stack, betting, game over, OTHER SHIPS - all restyled to fit FTL's UI (not "console boxes").
- Still undecided: treat old configs' mode=auto as mode=lobby (asked 02:17).

## Overnight progress (2026-12-04, from 06:27)
- Spectating rules - DONE, tested (build 1889219, 2 copies): during a round neither player can watch while their own
  fight is on (watchable = []); as soon as copy a's AI fight was won, a could watch b (watchable = [1]); in the
  player fight both had []. The bar stack has no title now (screenshot: just the names and bars).
- Battery impact on the guest - DONE, tested: cause found in FTLGame.exe (PDSFire::CollisionCheck 0x44f6a0 checks its
  OWN passedTarget, targetId and the space; it never sets startedDeath, which is what our check looked for). The
  guest's copy is now put in that state before the replayed hit. Sudden death after 15 s: 5 battery shots on the
  guest, all "impact shown", 0 REPLAY MISMATCH; the guest's hull took the damage with breaches drawn.
- In-game updater - DONE (PvpUpdater.cpp), partly tested: on Robert's PC, through its test hook, it fetched the
  pvp-stable release, the signature checked OK, it found the running DLL differs, downloaded the 21.6 MB DLL and
  the SHA-256 matched the signed manifest. NOT yet tested: the real install (moving the running DLL aside, putting
  the new one in place) and FTL restarting itself - that needs a normal (non-test) start with an older build.
  Skipped when: Solo, test copies, pvp_channel.txt = latest, FTL_PVP_NO_UPDATE set. Note: on Robert's own PC (test
  builds) it will offer the stable build every PvP start - say No, or put "latest" in pvp_channel.txt.
- UI redesign - Fable is working on it on a separate branch (pvp-ui); not merged or tested yet.

### Spectating redraw - plan (not started; needs Robert's OK on two points)
What exists to build on: a fight's guest already redraws the host's fight natively from the host's frames (60 a
second, a whole frame every second, so someone can join mid-fight; projectiles, impacts, crew, systems, drones all
replayed through FTL's own code). A spectator would be a third, read-only guest of that fight:
1. Transport: while anybody watches a fight, its host also sends its frames to the organiser, which passes them on
   to the watchers (the picture stream's path, in place of the pictures). ~20-40 KB/s per watcher.
2. Spectator: its link is switched to a "spectate feed" (frames come from the organiser, nothing is ever sent back,
   every control blocked; hover tooltips still work because it is FTL drawing real ships).
3. The ships: FTL can only show its own two ships (left = the player's, right = the enemy). So while watching,
   the spectator's left ship is rebuilt as the watched player's ship (its accepted loadout from the organiser) and
   the right one as the opponent's; when watching stops or the round ends, the player's own ship is rebuilt from
   ITS accepted loadout (the same thing the next shop does anyway).
Points for Robert: (a) while you watch, your own ship is off the screen (it's put back when you stop / the shop
opens) - OK? (b) a watched fight is shown from the watched player's side (their ship on the left) - OK, or always
the fight's host on the left?
Size: large (the combat code assumes one link and one opponent; the player-ship rebuild between blueprints is new).
Expect several build/test rounds with 4 copies. Until it works, the picture stream stays as the fallback.

### UI redesign - merged and looked at (build 64692b9, 2 copies)
Fable's branch pvp-ui is merged into pvp. Seen on screen: main menu (HOST GAME / JOIN GAME / OPTIONS / QUIT,
hover works, OPTIONS opens and closes), lobby, draft, shop panel, store with REROLL, round strip, health-bar stack,
3-2-1 "GET READY" window, VICTORY window, no JUMP button. Fixed after the first look: HOST / JOIN lettering was
bigger and whiter than Multiverse's own entries (now 28 px, its blue glow, same right edge); lobby title line ran
through the title; SUDDEN DEATH value overlapped its buttons; the shop panel's "checked by the host" line ran into
the next one; OPEN SHOP fell back to the small font.
Still to look at / decide: the WATCH A FIGHT bar (spectating) is not restyled (it goes with the redraw); hover on
our menu entries is FTL's yellow, Multiverse's own are orange; the 3-2-1 window covers the right edge of your own
ship for those 3 s; AI ships still show FTL's "ENEMY FTL CHARGING" label (they can't jump - escape is off); the
HANGAR menu entry (direct 1v1 / no-draft rounds) has not been seen running.

### Spectating redraw - built (4c6a04e), NOT yet tested (Robert, 13:41: "yes swapped", "same sides")
Watched player's ship on the left (as they see it), your own ship swapped out while you watch. The spectator plays
the fight's host's messages as a third, read-only guest (PvpSpectate.cpp has the whole design). Not watchable:
AI and ghost fights (they have no host messages to play back). Stopping mid-round: the round screen in the menu;
your ship is back with the next shop. Build is green; the PC was offline, so it has not been run yet. Test plan:
4 copies, two player fights, end one, its two watch the other (both sides: the host's and the guest's); switch
with the bars and < >; check hover works and clicks / keys / right clicks do nothing; the watched fight ends ->
next / stop; round end -> own ship back in the shop; an eliminated player watching.

- AI and ghost fights watchable too (ea806dd, Robert 14:28 "go for it"): while one is watched, the fighter's copy
  records and sends it as a player fight's host does (recording only), plus the AI ship's blueprint + loadout every
  2 s. Not tested yet. Test: 2 copies in an AI round; win one, watch the other.

### Spectating - tested 2026-12-04 evening (builds 8bed9a1 -> 507173f, 2 and 4 copies)
- Player fights, both sides: the spectator watching the fight's guest showed exactly the guest's screen, the one
  watching its host exactly the host's (ships, crew, rooms, backdrop, enemy window); 0 replay / crew / drone
  problems; ~60-75 ms behind the fight. Fixed on the way: the opponent's ship got FTL's small enemy box (spawned
  before the arena was on).
- AI fights: the watched copy records and sends only while watched (sending stops when the watcher switches
  away); the spectator's screen matched the fighter's (same AI ship, hull, crew, fires) except the backdrop.
  Fixed on the way: the AI ship came out in the arena's narrow window.
- Switching by clicking another bar, Esc (to the round screen), WATCH from the round screen, and the round
  ending while watching (own ship back in the next shop) all worked; space / clicks / right clicks did nothing
  (0 orders, 0 clicks sent).
- BUG found and fixed: a new round that began while this copy still showed another player's won AI fight had
  that taken as our own win of the new round's fight. Re-tested: no false result.
- Not tested yet: an eliminated player watching; HANGAR from the round screen mid-round (after Esc) - what it
  does then is older behaviour, worth a look.

## 2026-12-05 - sudden death: every battery shot lands (df48b8a, built, NOT yet installed or tested)
- Seen in Robert's 2-copy watch: 39 shots at each ship, 10 hit the host's, 4 the guest's.
- Cause (Lua trace on the test copies): shots placed 700 px back towards the planet could start past the
  window edge (~800 px) and FTL deleted them in their first frame. Not evasion (PDSFire::CollisionCheck
  calls DamageArea with forceHit). Every shot that started inside landed.
- Fix: both shots of a volley start the same distance back (the shorter of the two that stays inside a
  700 px edge); a shot that is gone before it landed does its damage directly at its point.
- To do when Robert is done play-testing: update_build (latest), 2 copies, short sudden death
  (act org settings fight_seconds=20), check the "landed a / b" note every 50 shots: equal counts.

## 2026-12-06 00:18-01:14 - play session with friends (build be882a6, stable), notes only
Robert joined a friend's game (host on 192.168.195.108, the ZeroTier network) and played all 8 rounds to
"game over" (AI, PvP, AI, tournament, AI, PvP, AI, PvP). Nothing was changed during the session.

### Robert's reports - fixes
1. Tooltips overlap: text over the SELL button; the top draft card in the hangar sometimes covers the ship.
2. Upgrades screen: tooltips sometimes don't show for systems.
3. Medic heals only itself, not allies (00:36, round 2 PvP; Robert was the fight's guest). The log shows
   Robert mind-controlling the opponent's human_medic in round 8 - check both (own medic as guest; a
   mind-controlled medic).
4. Cloak looked damaged on the guest's screen but the opponent still cloaked (round 4 tournament). Log on
   Robert's copy: every "cloak on" came after "system 10 health = 1" (e.g. health 1 at 16855104, cloak on at
   16855424) - so the host's state was consistent; suspect what the guest DRAWS (partial-repair bar / damage
   icon / ion?) rather than the rule. Needs a look at the guest's system box.
5. Flak stuck - aimed, not firing (round 8 PvP vs Chucky, Robert guest, SHOTGUN_CHARGE). Log: last volley
   18179048, then ~10 WeaponCmd sends 18179129-18179800 with no volley back from the host until the fight
   ended (18185886). Charge weapon + guest orders - check the host's side of those commands.

### Robert's ideas - design (discuss before building)
6. Crew that survive keep their skills into later rounds; clone bay skill loss as normal; crew positions
   carry over between rounds.
7. Maybe ships start with less hull.
8. Shops are identical for every player (one stock seed for all) - should be random per player.

### Found in the log
9. "arena: opponent ship was not hostile - set hostile" 449 times this session (first at 16398618) -
   something keeps turning the opponent non-hostile; the arena corrects it every frame. Find the source
   (mind control? an MV event/script?).
10. Round 7: Robert pressed WATCH on Chucky v AI ~9 s after his own win; 1 s later "stopped watching ...
    (the round's fights are over); 0 messages played". Likely Chucky's fight ended at that moment - check the
    timing and that the spectate run was torn down cleanly (it did go back to the next shop).
11. The host's ship check lags a purchase ("spent 90, accounted 70" then ok a moment later) - harmless, but
    the log reads like a mismatch.
12. Worked in real play: the battery fix (volleys landed in pairs, impacts shown on both ships together);
    a friend spectated Robert's AI fight; updater on launch ("signature OK ... the same DLL"); a whole
    8-round game over the internet (ZeroTier) to "game over".

## 2026-12-06 - fixes for the session's list (ff9b49a, tested on 2-3 copies, NOT published)
- 1/2 tooltips: draft INFO panel moved to the hangar's Ship Victories box (screenshot: ship's top rooms clear);
  draft list lines cut with "..."; round strip and players' stack hidden while the store / ship screens are open
  (screenshots: BUY/SELL tabs and page arrows clear; system description box clear with 3 players).
- 3 medic: not a bug. HEAL (button, 30 s) +50 to allies in the room on host's and guest's medic (Lua check:
  46 -> 96, 40 -> 90). MV's medic passive heal is self-only.
- 4 cloak: not a bug found. Guest copies host cloak health/power/lock every frame; session log: every cloak-on
  came 0.3-0.5 s after a repair. Test: damage -> red on the guest, repair -> green.
- 5 flak: not reproduced (aim / clear / re-aim on a guest SHOTGUN_CHARGE fires every time). Guest now logs each
  aim/clear with weapon + charge, and once when an aimed, ready weapon gets no shot from the host for 4 s.
- 8 shops: organised game always per player (test: pair 0 v 2 had different stocks).
- 9 hostile spam: skip a destroyed opponent (test: opponent destroyed, 0 lines).
- 11 purchase-check line reworded.
- Seen while testing (old behaviour, not changed): with an odd player count the bye player fights a ghost, so the
  round starts on the timer unless that player presses READY too.

## 2026-12-06 - hull in player fights (2e614a2, tested on 2 copies, NOT published)
- Robert: start at 50%, +5% every round you fight a player. Host settings PVP HULL (10-100, default 50) and
  HULL PER ROUND (0-50, default 5) in the lobby; org protocol 5.
- Test: round 1 AI - full hull (no note); round 2 PvP - "hull 50% (ship 0 15 of 30, ship 1 15 of 30)" on the
  host, guest shows 15/15 for both, HULL 15 on screen; round 3 AI - 100%; round 4 tournament - 55%.
- Crew skills carrying over between rounds: Robert, 03:16 - "leave skills for now". Not built.

## 2026-12-06 03:08 - Robert: "can we add auto fire, I seemed to not be able to do it" (build 2e614a2, 2 copies)
- AUTOFIRE button (mouse) on the guest: host log "guest click: weapon 0/1 autofire on -> autofire=1"; with a
  weapon aimed, the host fired it again every 11.7 s (3 volleys seen). Host's own button: on. Pressed during the
  3-2-1: on, on both copies. V key on the guest toggles it (off again).
- Without an aim, a charged weapon with autofire on does not fire - FTL's own rule (autofire repeats the
  player's target; it doesn't pick one). Each round starts a new run, so autofire starts off every round.
- Asked Robert: keep autofire on from round to round? and/or fire at a random room when nothing is aimed?

## NEXT (Robert, 2026-12-06 03:35: "make sure it's saved, we'll do it tomorrow")
- Publish to stable: the code of 2e614a2 (no source change since; installed on Robert's PC), run
  "2 - Sign and publish stable release.bat" on his PC, then check the release's signature and DLL in the cloud.
- Org protocol 5: everyone on the new version (the updater offers it at launch).
- Open: autofire - stay on between rounds (A) and/or fire at a random room with nothing aimed (B)?

## 2026-12-06 18:12 - Robert: UI readability (notes, nothing built; to agree before building)
- Wants: less redundant FTL UI, more explanation of the mode, FTL style kept.
- Fuel: keep as a resource for ships that use it, hide when it doesn't apply (idea: hide when 0).
- Music button (top, MV jukebox event STORAGE_CHECK_JUKEBOX) and the toggle button by O2 (MV event
  COMBAT_CHECK_TOGGLE: drone attack/defence, Nano/Solid modes) - both did nothing when clicked. Both open FTL event
  windows; check live whether the arena blocks them / they need something to toggle. Toggle matters for play.
- Income: hover the scrap counter -> FTL-style tooltip: base, win, loss, win-streak bonus, loss-streak bonus,
  interest on current scrap (interest doesn't exist yet - needs numbers). Every gain pops under the scrap counter
  as green "+N for <reason>" lines, one per reason, stacked.
- Today's income (code): base 40 every round, +20 for a win, streak bonus +10/+20/+30 for 2/3/4+ wins or losses in a
  row, +20 more for a tournament win, bets. The shop panel shows only the total ("+60 scrap last round").

## 2026-12-06 evening - UI batch built (a82d8d5), NOT tested in the game yet (PC off)
- Agreed with Robert 18:20: income box on scrap hover + "+N reason" lines; player hover card (ship picture,
  loadout, record, streak); UP NEXT + round boxes in the shop strip; ? page; sudden death rate. Toggle (MV
  COMBAT_CHECK_TOGGLE): should work between rounds (shop), not in fights - like the real game. Check live.
- Interest: +1 per 10 kept at GO, max +10 (org protocol 6). Organiser unit tests pass (pvp/tests/run.sh).
- Result-screen breakdown: folded into the "+N reason" lines (incl. "-N meta HP (round lost)") shown when the
  next shop opens - the round's figures only exist once every fight of the round is over.
- Not done, need the game on screen: hide pause/speed buttons in player fights and the enemy FTL bar (find what
  draws them), the toggle / jukebox buttons. Fuel: FTL draws fuel/missiles/drones as one piece (Hyperspace
  HullNumbers.cpp); hiding fuel alone leaves a hole - left as is unless Robert wants it redrawn.
- Test plan: 3 copies to round 2+: hover scrap (box), pops after round 1, hover names (card), strip UP NEXT +
  round boxes, ? in shop and lobby (opens, click/Esc closes), sudden death text after fight_seconds.

## 2026-12-06 22:00-23:30 - UI batch finished and tested (41b5afe, 3 copies)
- MV's toggle menu and jukebox open between rounds (shop), closed in a fight (log: "only between rounds"). The storage
  menu stays closed: a stored item would be outside what the host checks and be lost.
- Host check: a toggle swap is not a purchase. Tested: toggle a drone bought LAST round (COMBAT_1_LASER -> BEAM: ok,
  0 spent) and one bought THIS shop (BATTLETOG_DEFEND -> BOARDER: ok, 50 accounted; before the fix it was refused).
  Toggle pairs: 110 from MV 5.5.1 events_special_storage.xml (100 drone, 8 weapon, 2 augment).
- MV's speed buttons not drawn in PvP runs; "ENEMY FTL CHARGING" warning stopped in arena fights.
- Income popups at x=150 (right of the toggle button, left of the store); scrap tooltip below FTL's own; strip
  "UP NEXT: TOURNAMENT, hull 55%" fits.
- Seen, not changed: the 3-player bye shows "UP NEXT: the ghost of X" on the strip but "Next: a fight against an AI
  ship" in the shop panel, and the round waits for the shop timer (bye player never READY). The toggle menu also has
  MV's "instant clone/heal out of combat" and "speed UI" options - harmless in the shop.
- Open for Robert: tie-break for simultaneous kills (both lose, seen round 2 of the 181ab13 test); autofire A/B.

## 2026-12-06 22:40-23:50 - enemy window measured for every fight (1fd5185, 3 copies, NOT published)
- Robert's screenshot (181ab13 test): a ghost's ship stuck out of FTL's fixed enemy window. AI and ghost fights
  never used the measured window (only player fights did); nobody had checked them.
- Now every arena fight (player, AI, ghost, watched) measures the window to the ship: hull art, room grid and
  shield bubble, horizontally AND vertically (vertically only the hull art was fitted before), at least FTL's
  boss-box width (a small AI ship's class text went off-screen), both ships scaled so they fit side by side.
- Each fight logs "arena: fit ok/NO ... sticks out by N px"; the test state has window_fit_ship / _over_px.
- pvp/tests/window_sweep.py: every Multiverse 5.5.1 ship (491 in the AI lists, 313 player ships) and every pair
  (251,652) laid out as the game does: none sticks out, no overlap between the ships, smallest scale 0.66
  (Dynasty v Dynasty). Its numbers match the game's own log for the ships seen in fights (Bishop 682, Orchid
  crewser 787 wide, ...). Our ship may still go up to 80 px off the left edge (engines first) - as designed.
- Tested in game: MU_FED_DESTROYER (tallest AI ship), MU_PIRATE_ENGINEER_CARRYSHIP (widest), MU_REBEL_FIGHTER,
  MU_GHOST_MANTIS_FIGHTER (small), ghosts of ROCKMAN_3 and CREW_SHIP_SLOT2_2: all "fit ok", screenshots looked.
- AI ships (enemy art, standing up) are not mirrored; player / ghost ships are, as before.
- ENEMY FTL CHARGING: stopping its tracker did not work (seen on screen); now not drawn (hooked at drawing): gone.
- Ghost tag moved to the top of the window as a one-line name tag; the AI fight's status line below the window.
- Seen, not changed: the bye player (3 players) gets a WIN and VICTORY for the round, then fights the ghost
  anyway and can lose that fight (DEFEAT screen behind the VICTORY banner); and the round waits for the shop timer.

## 2026-12-06 23:15 - AI DIFFICULTY host setting (8300a3a, 3 copies, NOT published)
- Robert: easy 111 222 333, medium 11 22 33, hard 12345 (sectors of the AI rounds' ships).
- Easy 1 1 1 2 2 2 3 3 3 4, medium = the rule until now (1 1 2 2 3 3 4), both stop at sector 4 (the 2026-12-04
  cap); hard 1 2 3 4 5 ... up to sector 8. With 8 rounds (4 AI rounds): easy 1 1 1 2, medium 1 1 2 2, hard 1 2 3 4.
- Lobby row AI DIFFICULTY (- / +), default MEDIUM; UP NEXT says "an AI ship (sector N)"; help page says the sequence.
  The draft note moved to the left column (it ran into START GAME).
- Tested: HARD chosen with the lobby button reached the guests; round 1 sector level 0, round 3 sector level 1
  (medium would still be 0). Org protocol 7: everybody must update together.
- 2026-12-07 00:04 PUBLISHED as stable 8300a3a (serial 489004; signature and DLL sha checked in the cloud).
  First run of the script labelled it "41b5afe": the script names the build from pvp_build.txt, which my hand
  install (GitHub rate limit on Robert's PC) had not updated. Fixed the file, published again. The DLL was right
  both times (the launcher compares the DLL's sha, not the name).

## 2026-12-15 23:20-23:40 - 3-copy check before Robert's 3-player game; PUBLISHED ad4f0d1
- On 8300a3a: lobby, draft, AI rounds, watching an AI fight (and switching fights), PvP round with a ghost,
  the tournament's first fight watched live - all fine.
- BUG (tournament): the player who watched the fights before its own sat on the main menu afterwards; its run
  was not started again, HANGAR showed another ship (refused by the host), and the round's GO had been given
  while it watched, so its fight never began. Fix: after watching, if our fight is still to come, the run is
  started again with the drafted ship and goes straight to the fight (PvpLobbyGoOnceShopOpens).
- Tested on ad4f0d1 (tournament_every 2): Cy watched Rob v Ann, run back ~1 s later, host check ok, straight
  into its fight with the GHOST of Ann, which Rob watched. Published as stable ad4f0d1, signature checked.
- Seen, not changed: watching a ghost fight, the ghost can face the other way than on the fighter's screen.
  "Could not find: confirm_report_crash / _create / _skip" text on one copy's menu and hangar (MV crash-report
  prompt strings) - look into.

## 2026-12-16 - Robert's 3-player game (Hazard, Oliblish) list; batch 8b09bcb..7079b67, 3 copies, NOT published
Robert's list and what was done:
- Hull bar covered when spectating: the watch bar moved to the top strip (x 380, replaces the round strip).
- Power and crew stations reset each round: remembered at GO, put back after the restore ("setup put back").
- Watching a PvP fight shows one side: SWAP SIDE button on the watch bar (tested: "WATCHING Ann v Cy" -> "Cy v Ann").
- DEFEAT / meta damage while winning; VICTORY v the ghost: a stale result of the last fight was reported for the
  next one (8 ms after). Results now per fight (FightKey + the arena's fight number).
- Tournament: round robin, everybody v everybody, one at a time, others watch and bet; no ghosts; no meta damage;
  income per fight. Every 5th round (host setting). Rounds setting has "UNTIL 1 LEFT" (default).
- Betting on yourself: blocked (host and UI); the ghost case is gone with the ghosts.
- Bets vanished (log of the game): only TAKE BET BACK removes one silently - now logged. Tested with clicks: Ann bet
  20 on Cy, "betting closed (Ann 20 on Cy)", Cy won, paid.
- Hacking: TWO causes found and fixed. (1) The arena makes its opponent with CreateShip and hacking comes from the
  shop, so Hyperspace never put the hacking drone into space: it launched and sat still. (2) The loadout set drone
  parts only on ships with a drone system: a ship with hacking and no drones fought with 0 parts on the host's copy.
Found while testing, fixed:
- Tournament hang: a player's next fight right after its last one - its new run said "in the arena" over the old
  link, and the new link never heard it: both sides waited for ever. The old link is now parked when the new run
  starts. Tested: Cy fought fights 1 and 2 back to back, Rob fought, watched, fought.
- Random starting crew (11 ships: Brood, Militia, Prototype ...): new random crew every run were kept on top of the
  accepted crew; the Brood came back with 12 of 10 and FTL's "over capacity - dismiss" screen opened mid-fight.
  Restore and the opponent's copy now keep exactly the accepted crew. Tested: Brood v Militia, both copies equal.
- "UNTIL 1 LEFT" ran under the - / + buttons; the bet line ran into the -10 button.
- Missiles / drone parts left after a fight were recorded only for the player whose report closed the fight; the
  other kept an older round's, losing what it bought in this round's shop (Ann's 4 parts -> 0; PvP rounds too).
  The report now carries both fighters' leftovers (both ships' stock is synced).
Open, for Robert:
- A fight that never starts (a link that never comes up) is never settled: sudden death only works in a running
  fight, so the game waits for ever. Needs a rule (e.g. no result, nobody loses, after N s) - design question.
- For 5+ players: tournament "waves" (fights in parallel) - later.
