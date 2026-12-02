"""Scenarios: scripted PvP sync tests that drive both copies through the test interface.

Each scenario returns {"name", "status": "pass" | "fail" | "blocked", "steps": [...], ...}:
  pass     every check held
  fail     a check on the sync did not hold (the evidence is in the step)
  blocked  the scenario could not set up what it tests (a console command did
           nothing, the ship has no such system ...): says nothing about the sync

A check is one of three things, and most scenarios use all three:
  * the two copies' states agree (compare.py),
  * the log lines DESIGN.md names for the mechanic are there, on the right copy,
  * each `sync:` line the host logged has its twin in the guest's log.

Ship numbers are the host's everywhere: 0 = the host's ship, 1 = the guest's.
Python standard library only.
"""
import re
import threading
import time

import compare as cmp
from gameclient import GameError


class Blocked(Exception):
    """The scenario can't set up what it wants to test."""


class Ctx:
    def __init__(self, env, params=None, progress=None):
        self.env = env                  # the MCP server's Session: .host(), .guest(), relaunch(), relay control
        self.p = params or {}
        self.steps = []
        self.failed = False
        self.blocked = None
        self.marks = {}
        self.progress = progress or (lambda text: None)
        self.h = env.host()
        self.g = env.guest()
        self.t0 = time.time()

    # ---- bookkeeping
    def step(self, what, ok, detail=None):
        entry = {"step": what, "ok": bool(ok)}
        if detail not in (None, "", [], {}):
            entry["detail"] = detail
        self.steps.append(entry)
        if not ok:
            self.failed = True
        self.progress(("ok: " if ok else "FAILED: ") + what)
        return bool(ok)

    def note(self, what, detail=None):
        entry = {"note": what}
        if detail not in (None, "", [], {}):
            entry["detail"] = detail
        self.steps.append(entry)

    def name(self, c):
        return "host" if c is self.h else "guest"

    def own(self, c):
        """The ship (host numbering) that belongs to this copy's player."""
        return "0" if c is self.h else "1"

    def other(self, c):
        return "1" if c is self.h else "0"

    def peer(self, c):
        return self.g if c is self.h else self.h

    # ---- waiting
    def wait(self, pred, timeout=5.0, every=0.1):
        end = time.time() + timeout
        last = None
        while True:
            try:
                last = pred()
            except (GameError, KeyError, IndexError, TypeError) as e:
                last = None
                err = e
            if last:
                return last
            if time.time() >= end:
                return last
            time.sleep(every)

    def sleep(self, s):
        time.sleep(s)

    # ---- state
    def ship(self, c, key):
        return c.state()["ships"][str(key)]

    def system(self, ship, name_or_type):
        for s in ship.get("systems", []):
            if s.get("name") == name_or_type or s.get("type") == name_or_type:
                return s
        return None

    def crew_of(self, ship, owner):
        return [m for m in ship.get("crew", []) if m.get("owner") == int(owner) and not m.get("dead") and not m.get("drone")]

    def empty_room(self, ship, avoid=()):
        for r in ship.get("rooms", []):
            if r.get("system") == -1 and r.get("room") not in avoid:
                return r["room"]
        return None

    # ---- log
    def mark(self):
        for c in (self.h, self.g):
            self.marks[id(c)] = c.log(n=1).get("end", 0)

    def lines(self, c, contains=None):
        return c.log(**{"from": self.marks.get(id(c), 0), "n": 5000, "contains": contains}).get("lines", [])

    def find_log(self, c, pattern, timeout=4.0):
        rx = re.compile(pattern)
        def look():
            for line in self.lines(c):
                if rx.search(line):
                    return line
            return None
        return self.wait(look, timeout, 0.2)

    def expect_log(self, c, pattern, what=None, timeout=4.0):
        line = self.find_log(c, pattern, timeout)
        self.step("%s log: %s" % (self.name(c), what or pattern), line is not None, line or "no line matching /%s/ in %s's log since the scenario's mark" % (pattern, self.name(c)))
        return line

    def forbid_log(self, c, pattern, what=None):
        rx = re.compile(pattern)
        hits = [l for l in self.lines(c) if rx.search(l)]
        self.step("%s log has no %s" % (self.name(c), what or pattern), not hits, hits[:5])
        return not hits

    def check_sync_lines(self, kinds=None, settle=1.0):
        """Every `sync:` line of the host has its twin on the guest (and the other way round)."""
        self.sleep(settle)
        res = cmp.pair_sync(self.lines(self.h, "sync:"), self.lines(self.g, "sync:"))
        def wanted(text):
            return not kinds or any(" %s " % k in " " + text for k in kinds)
        ho = [t for t in res["host_only"] if wanted(t)]
        go = [t for t in res["guest_only"] if wanted(t)]
        detail = {"paired": res["paired"], "median_delay_ms": res["delay_ms"], "host_only": ho[:8], "guest_only": go[:8]}
        if ho or go:
            # What is needed to tell a real ordering problem from a line cut in two by the scenario's mark:
            # the unpaired lines as written (with their times) and both logs' `sync:` lines of these kinds around them.
            def raw(c, only):
                keep = [l for l in self.lines(c, "sync:") if any(t in l for t in only)]
                return keep[:12]
            detail["host_only_lines"] = raw(self.h, ho)
            detail["guest_only_lines"] = raw(self.g, go)
            detail["host_tail"] = [l for l in self.lines(self.h, "sync:") if wanted(l)][-25:]
            detail["guest_tail"] = [l for l in self.lines(self.g, "sync:") if wanted(l)][-25:]
            detail["marks"] = {"host": self.marks.get(id(self.h)), "guest": self.marks.get(id(self.g))}
        self.step("`sync:` lines pair up between the two logs%s" % (" (%s)" % ", ".join(kinds) if kinds else ""), not ho and not go, detail)
        return res

    # ---- compare
    def check_same(self, what="both copies show the same", samples=4, gap=0.35, timeout=6.0):
        end = time.time() + timeout
        while True:
            results = []
            for i in range(samples):
                results.append(cmp.compare_states(self.h.state(), self.g.state()))
                if i + 1 < samples:
                    time.sleep(gap)
            res = cmp.persistent(results)
            if res["equal"] or time.time() >= end:
                break
        self.step(what, res["equal"], {"summary": res["summary"], "hard": res["hard"][:12], "soft": res["soft"][:6], "notes": res.get("notes")})
        return res

    def check_no_problems(self):
        probs = self.g.info().get("problems", {})
        hprobs = self.h.info().get("problems", {})
        bad = {k: v for k, v in probs.items() if v}
        if hprobs.get("frame_self_check"):
            bad["host_frame_self_check"] = hprobs["frame_self_check"]
        self.step("no replay / lost-shot / crew / drone problems counted", not bad, bad)

    # ---- doing things
    def act(self, c, action, **args):
        try:
            return c.act(action, **args)
        except GameError as e:
            raise Blocked("%s: %s %s refused: %s" % (self.name(c), action, args, e))

    def try_act(self, c, action, **args):
        try:
            return c.act(action, **args)
        except GameError as e:
            return {"ok": False, "error": str(e)}

    def console(self, c, command):
        try:
            return c.console(command)
        except GameError as e:
            raise Blocked("%s console '%s': %s" % (self.name(c), command, e))

    def lua(self, c, code):
        try:
            return c.lua(code).get("results")
        except GameError as e:
            self.note("%s Lua failed: %s" % (self.name(c), e), code)
            return None

    def both(self, fn):
        """Run fn(copy) for both copies at the same time; returns [host result, guest result] (exceptions re-raised)."""
        out, errs = [None, None], [None, None]
        def run(i, c):
            try:
                out[i] = fn(c)
            except Exception as e:  # noqa: BLE001 - re-raised below
                errs[i] = e
        ts = [threading.Thread(target=run, args=(i, c)) for i, c in enumerate((self.h, self.g))]
        for t in ts:
            t.start()
        for t in ts:
            t.join()
        for e in errs:
            if e:
                raise e
        return out

    def start_fight(self, ship_host=None, ship_guest=None):
        """Both copies start a new run; waits until the fight is on and the guest shows the host's frames."""
        sh = ship_host if ship_host is not None else self.p.get("ship_host", self.p.get("ship", ""))
        sg = ship_guest if ship_guest is not None else self.p.get("ship_guest", self.p.get("ship", ""))
        self.progress("starting a fight (%s vs %s)" % (sh or "the hangar's ship", sg or "the hangar's ship"))
        for c in (self.h, self.g):
            if not c.info().get("connected"):
                raise Blocked("%s is not connected to its opponent (%s)" % (self.name(c), c.info().get("status")))
        self.mark()
        try:
            # Both leave whatever they are in first, so neither meets the other's old ship.
            self.both(lambda c: c.request("hangar", timeout=40.0))
            self.both(lambda c: c.request("new_game", timeout=40.0, ship=(sh if c is self.h else sg) or None))
        except GameError as e:
            raise Blocked("could not start a new run: %s" % e)
        def on():
            hi, gi = self.h.info(), self.g.info()
            return hi.get("fighting") and gi.get("fighting") and hi.get("roster_done") and gi.get("roster_done") and gi.get("behind_ms", -1) >= 0 and hi.get("fight") and hi.get("fight") == gi.get("fight")
        if not self.wait(on, 25.0, 0.25):
            hi, gi = self.h.info(), self.g.info()
            raise Blocked("the fight did not start: host %s / %s, guest %s / %s" % (hi.get("arena"), hi.get("combat"), gi.get("arena"), gi.get("combat")))
        # The host must still be the host (roles are pinned for the fight).
        self.h, self.g = self.env.host(), self.env.guest()
        self.sleep(0.5)
        for c in (self.h, self.g):
            if c.info().get("window_open"):
                self.note("%s: a window is open in the game (FTL ignores teleporter orders meanwhile)" % self.name(c), c.info().get("ship_screen_open"))
        return self.h.state(), self.g.state()

    def need_system(self, c, name, console_name=None):
        """The copy's own ship gets a system through Hyperspace's console if it hasn't one; the opponent's copy must follow (Loadout)."""
        key = self.own(c)
        if self.system(self.ship(c, key), name):
            return
        self.console(c, "SYS " + (console_name or name))
        if not self.wait(lambda: self.system(self.ship(c, key), name), 3.0):
            raise Blocked("%s: console 'SYS %s' did not add the system" % (self.name(c), console_name or name))
        ok = self.wait(lambda: self.system(self.ship(self.peer(c), key), name), 6.0)
        self.step("the %s's new %s system appears on the %s's copy of that ship (Loadout)" % (self.name(c), name, self.name(self.peer(c))), ok)
        if not ok:
            raise Blocked("the opponent's copy never got the system")

    def free_power(self, c, need):
        """Make `need` reactor bars free on the copy's own ship by taking power from systems a short test can do without."""
        key = self.own(c)
        for victim in ("engines", "medbay", "clonebay", "oxygen", "sensors", "doors"):
            ship = self.ship(c, key)
            r = ship.get("reactor", {})
            if r.get("max", 0) - r.get("used", 0) >= need:
                return True
            s = self.system(ship, victim)
            if s and s.get("power", 0) > 0:
                self.try_act(c, "power", system=victim, set=0)
                self.wait(lambda: self.system(self.ship(c, key), victim).get("power") == 0, 2.0)
        r = self.ship(c, key).get("reactor", {})
        return r.get("max", 0) - r.get("used", 0) >= need

    def power_system(self, c, name, bars=1):
        key = self.own(c)
        s = self.system(self.ship(c, key), name)
        if not s:
            raise Blocked("%s has no %s" % (self.name(c), name))
        if s.get("power", 0) >= bars:
            return
        self.free_power(c, bars - s.get("power", 0))
        self.act(c, "power", system=name, set=bars)
        if not self.wait(lambda: self.system(self.ship(c, key), name).get("power", 0) >= bars, 3.0):
            raise Blocked("%s could not power its %s to %d" % (self.name(c), name, bars))

    def check_no_crew_on_machine_squares(self, what="no crew member stands on a medbay / clone bay machine square"):
        """FTL never gives the square of a medbay's or clone bay's machine to crew (it fills that slot for crew and for
        intruders when the system is built). On either copy, nobody may be standing on it."""
        bad = []
        for cl in (self.h, self.g):
            st = cl.state()
            for key in ("0", "1"):
                ship = st["ships"].get(key) or {}
                for s in ship.get("systems", []):
                    sq = s.get("blocked_square")
                    if sq is None:
                        continue
                    for m in ship.get("crew", []):
                        if not m.get("dead") and m.get("room") == s.get("room") and not m.get("moving") and m.get("at_square") == sq:
                            bad.append("%s's copy: ship %s %s #%s (owner %s) on room %s square %s, the %s's machine square" %
                                       (self.name(cl), key, m.get("race"), m.get("id"), m.get("owner"), s.get("room"), sq, s.get("name")))
        self.step(what, not bad, bad)
        return not bad

    def see_inside(self):
        """Both players get to see inside the other ship the way a player would: a crew member at the sensors
        (manned sensors count one level higher; level 2 shows the other ship's rooms). Needed before anything
        on the opponent's ship is judged on screen. Returns True when both see every room of the other ship."""
        for cl in (self.h, self.g):
            me = self.own(cl)
            ship = self.ship(cl, me)
            sens = self.system(ship, "sensors")
            if not sens:
                raise Blocked("%s's ship has no sensors" % self.name(cl))
            if sens.get("manned"):
                continue
            crew = self.crew_of(ship, me)
            pilot_room = (self.system(ship, "pilot") or {}).get("room")
            pick = ([m for m in crew if m["room"] != pilot_room] or crew)[0]
            self.act(cl, "crew_move", crew=pick["id"], room=sens["room"])
        ok = True
        for cl in (self.h, self.g):
            me, them = self.own(cl), self.other(cl)
            def sees():
                t = self.ship(cl, them)
                return t.get("rooms_seen") == len(t.get("rooms", [])) and t.get("rooms_seen")
            got = self.wait(sees, 30.0, 0.4)
            t = self.ship(cl, them)
            ok = self.step("the %s's player sees inside the other ship (%s of %s rooms; own sensors effective power %s)" %
                           (self.name(cl), t.get("rooms_seen"), len(t.get("rooms", [])), (self.system(self.ship(cl, me), "sensors") or {}).get("effective_power")), bool(got)) and ok
        return ok

    def shot(self, cl, label):
        """A screenshot of one copy (the game's own 1280 x 720 frame); noted with its path on the test PC."""
        try:
            ans = cl.request("capture", timeout=8.0, scale=1)
            self.note("screenshot %s (%s)" % (label, self.name(cl)), ans.get("path"))
            return ans.get("path")
        except GameError as e:
            self.note("no screenshot %s (%s): %s" % (label, self.name(cl), e))
            return None

    def fast_charge(self, owner_key, slot):
        """Setup only: the HOST's copy of a weapon is charged up (the host runs the fight), so a test needn't wait 10-20 s."""
        code = ("local s = Hyperspace.Global.GetInstance():GetShipManager(%d) "
                "local w = s.weaponSystem.weapons[%d] "
                "if w.cooldown.second > 1.2 and w.cooldown.first < w.cooldown.second - 1.2 then w.cooldown.first = w.cooldown.second - 1.0 end "
                "return w.cooldown.first" % (int(owner_key), int(slot)))
        return self.lua(self.h, code)

    def weapon_slot(self, ship, name=None):
        for w in ship.get("weapons", []):
            if not w.get("empty") and (name is None or w.get("name") == name):
                return w["slot"]
        return None

    def give_weapon(self, c, blueprint):
        """Console WEAPON <blueprint> on a copy; returns the slot it landed in (both copies must show it)."""
        key = self.own(c)
        slot = self.weapon_slot(self.ship(c, key), blueprint)
        if slot is None:
            # Make room: the console puts a weapon in the cargo when the slots are full.
            self.console(c, "WEAPON " + blueprint)
            slot = self.wait(lambda: self.weapon_slot(self.ship(c, key), blueprint), 3.0)
        if slot is None:
            raise Blocked("%s: console 'WEAPON %s' did not put the weapon in a slot (unknown blueprint, or the slots are full)" % (self.name(c), blueprint))
        ok = self.wait(lambda: self.weapon_slot(self.ship(self.peer(c), key), blueprint) == slot, 6.0)
        self.step("%s's %s (slot %d) is on the %s's copy too (Loadout)" % (self.name(c), blueprint, slot, self.name(self.peer(c))), ok)
        if not ok:
            raise Blocked("the opponent's copy never got the weapon")
        return slot

    def fire_and_watch(self, c, slot, room, room2=None, timeout=30.0, want_impact=True):
        """The copy aims weapon `slot` at a room of the other ship; waits for the volley on both copies."""
        me, them = self.own(c), self.other(c)
        ship = self.ship(c, me)
        # One weapon at a time, so the weapon system has the power for it.
        w = [x for x in ship["weapons"] if x["slot"] == slot][0]
        others = [x for x in ship.get("weapons", []) if not x.get("empty") and x["slot"] != slot]
        # A weapon that needs no power (BIG_ION ...) only charges while the weapon
        # system has at least one bar (FTL's rule; seen 2026-12-02: charge stayed
        # 0 of 1 for 30 s with the system at 0, and ran once another weapon was
        # on). So one other weapon, the cheapest, stays / goes on for it.
        keep = None
        if w.get("power_needed", 1) == 0 and others:
            keep = min(others, key=lambda x: x.get("power_needed", 9))["slot"]
        for x in others:
            if x.get("powered") and x["slot"] != keep:
                self.try_act(c, "weapon", slot=x["slot"], on=False)
        if keep is not None and not [x for x in others if x["slot"] == keep][0].get("powered"):
            self.try_act(c, "weapon", slot=keep, on=True)
            self.wait(lambda: (self.system(self.ship(self.h, me), "weapons") or {}).get("power", 0) >= 1, 4.0)
        if not w.get("powered"):
            self.act(c, "weapon", slot=slot, on=True)
            if not self.wait(lambda: [x for x in self.ship(self.h, me)["weapons"] if x["slot"] == slot][0].get("powered"), 4.0):
                raise Blocked("%s's weapon %d (%s) did not power up on the host (not enough weapon power or missiles?)" % (self.name(c), slot, w.get("name")))
        self.act(c, "fire", slot=slot, ship=int(them), room=room, room2=room2)
        name = re.escape(w.get("name") or "")
        # A beam is aimed with two points, and FTL turns their order round when it takes the aim
        # (ProjectileFactory::Fire, FTLGame.exe 0x40cbf0) ...
        # ... and the second point is not room2 but a beam's length further on from the first (the test
        # interface makes it so, as a drag would): the room the log names is the one under that far end,
        # which can be any room or none (seen on the test PC: aimed 3 -> 7, both logs said room 0).
        rooms = "%d" % room if room2 is None else r"-?\d+"
        if c is self.g:
            self.expect_log(self.h, r"host: guest weapon %d \(%s\) aimed at ship %s room %s\b" % (slot, name, them, rooms), "the host took the guest's aim (weapon %d at room %d)" % (slot, room))
        self.fast_charge(me, slot)
        fired = self.expect_log(self.h, r"host: ship %s weapon %d \(%s\) fires \d+ projectile\(s\) #\d+\.\. at ship %s room %s\b" % (me, slot, name, them, rooms),
                                "%s's %s fires at ship %s room %d" % (self.name(c), w.get("name"), them, room), timeout)
        if not fired:
            return None
        n = int(re.search(r"fires (\d+) projectile", fired).group(1))
        vol = re.search(r"#(\d+)\.\.", fired).group(1)
        self.expect_log(self.g, r"guest: firing our ship \d+ weapon %d \(%s\) for host volley #\d+ \(%d projectile" % (slot, name, n), "the guest fires its copy of that weapon for the host's volley (%d projectile(s))" % n, 4.0)
        self.forbid_log(self.g, r"volley #\d+: host made \d+ projectile\(s\), our copy made", "volley with a different number of projectiles")
        if want_impact:
            self.wait(lambda: not [p for p in self.h.state().get("projectiles", []) if not p.get("dying")], 12.0, 0.3)
        return {"projectiles": n, "first_id": int(vol)}


SCENARIOS = {}


def scenario(name, summary, checklist=""):
    def wrap(fn):
        SCENARIOS[name] = {"fn": fn, "summary": summary, "checklist": checklist}
        return fn
    return wrap


def run(env, name, params=None, progress=None):
    if name not in SCENARIOS:
        return {"name": name, "status": "blocked", "error": "no such scenario (see list_scenarios)"}
    started = time.time()
    c = None
    try:
        c = Ctx(env, params, progress)
        SCENARIOS[name]["fn"](c)
        status = "fail" if c.failed else "pass"
        err = None
    except Blocked as e:
        status, err = "blocked", str(e)
    except GameError as e:
        status, err = "blocked", "a copy of the game did not answer or refused: %s" % e
    except Exception as e:  # noqa: BLE001 - a scenario bug must come back as a result, not kill the server
        import traceback
        status, err = "blocked", "scenario error: %s\n%s" % (e, traceback.format_exc(limit=4))
    out = {"name": name, "status": status, "seconds": round(time.time() - started, 1), "steps": c.steps if c else []}
    if err:
        out["error"] = err
    if c and c.failed and status == "blocked":
        out["status"] = "fail"  # something on the sync already failed before the setup problem
    out["failed_steps"] = [s["step"] for s in out["steps"] if s.get("ok") is False]
    return out


# ------------------------------------------------------------------ scenarios

@scenario("handshake", "Both copies connected: same build, same game data, READY.", "T0")
def s_handshake(c):
    hi, gi = c.h.info(), c.g.info()
    c.step("both copies are connected (READY)", hi.get("connected") and gi.get("connected"), {"host": hi.get("status"), "guest": gi.get("status")})
    c.step("one is HOST, the other GUEST", hi.get("role") == "HOST" and gi.get("role") == "GUEST", [hi.get("role"), gi.get("role")])
    c.step("same build", hi.get("build") == gi.get("build") and hi.get("build"), [hi.get("build"), gi.get("build")])
    c.step("same game data hash, read as package contents", hi.get("data_hash") == gi.get("data_hash") and hi.get("data_kind") == "package contents",
           {"host": [hi.get("data_hash"), hi.get("data_kind")], "guest": [gi.get("data_hash"), gi.get("data_kind")]})
    for cl in (c.h, c.g):
        got = cl.log(n=5000, contains="game data ")["lines"] or cl.log(n=5000, contains="not read as a package")["lines"]
        c.step("%s log: game data line" % c.name(cl), bool(got), got[-1:] )
        c.step("%s log: handshake complete" % c.name(cl), bool(cl.log(n=5000, contains="handshake complete - ready")["lines"]))


@scenario("fight_start", "A fight starts from two new runs; the start-up lines of 0.10 are there.", "T1")
def s_fight_start(c):
    hs, gs = c.start_fight()
    c.expect_log(c.h, r"host: this is fight #\d+")
    c.expect_log(c.g, r"guest: this is fight #\d+")
    c.expect_log(c.h, r"env: host: arena environment = none", "arena environment = none (open space)")
    c.expect_log(c.h, r"host: took the guest's starting controls", "the host took the guest's starting controls", 6.0)
    c.expect_log(c.h, r"host: frame self-check ok", "frame self-check ok", 6.0)
    c.expect_log(c.h, r"crew: host took the guest's roster", "the host took the guest's roster")
    for cl in (c.h, c.g):
        c.forbid_log(cl, r"lua: script '.*' is not one of the scripts", "scripts this build was not checked against (expected only with an addon)")
        c.forbid_log(cl, r"FRAME SELF-CHECK FAILED|malformed Frame|can't decode a Frame delta", "frame errors")
    c.step("each copy fights the other's ship", hs["ships"]["0"]["blueprint"] == gs["ships"]["0"]["blueprint"] and hs["ships"]["1"]["blueprint"] == gs["ships"]["1"]["blueprint"],
           {"host sees": [hs["ships"]["0"]["blueprint"], hs["ships"]["1"]["blueprint"]], "guest sees": [gs["ships"]["0"]["blueprint"], gs["ships"]["1"]["blueprint"]]})
    gi = c.g.info()
    c.step("the guest shows the host's fight (buffer %s ms, jitter %s ms, %s ms behind)" % (gi.get("buffer_ms"), gi.get("jitter_ms"), gi.get("behind_ms")), 0 <= gi.get("behind_ms", -1) < 600)
    c.check_same()
    c.check_no_problems()


@scenario("laser_exchange", "Each player fires its first weapon at the other's shields room: volleys, shield hits and impacts on both screens.", "basic fight, S4")
def s_laser_exchange(c):
    hs, gs = c.start_fight()
    c.mark()
    for cl in (c.g, c.h):
        me, them = c.own(cl), c.other(cl)
        ship = c.ship(cl, me)
        slot = c.weapon_slot(ship)
        if slot is None:
            raise Blocked("%s's ship has no weapon" % c.name(cl))
        target = c.ship(cl, them)
        sh = c.system(target, "shields")
        room = sh["room"] if sh else 0
        c.fire_and_watch(cl, slot, room)
    c.sleep(1.0)
    c.check_sync_lines(["shot", "hull", "shield"])
    for cl in (c.g,):
        c.forbid_log(cl, r"REPLAY MISMATCH|never left our copy|never fired the previous volley|reached its target before the host's result", "shot playback problems")
    c.check_no_problems()
    c.check_same()


WEAPON_SETS = {
    # vanilla blueprint names (Multiverse keeps most; pass `weapons` to use others)
    "default": ["LASER_BURST_2", "MISSILES_1", "ION_1", "BEAM_1", "BOMB_1", "SHOTGUN_1", "LASER_CHARGEGUN", "LASER_CHAINGUN"],
}


@scenario("weapon_types", "Every weapon type from each side (console WEAPON <blueprint>): laser, missile, ion, beam, bomb, flak, charge, chain. Params: weapons=[...], sides=[host, guest].", "3a, 15, T11")
def s_weapon_types(c):
    weapons = c.p.get("weapons") or WEAPON_SETS["default"]
    sides = c.p.get("sides") or ["guest", "host"]
    c.start_fight()
    results = {}
    # A ship has only so many weapon slots (the console puts a weapon into the cargo when they are
    # full, where it can't be fired): a fresh fight for every `per_fight` weapons, so each gets a slot.
    free = min(len([w for w in c.ship(cl, c.own(cl)).get("weapons", []) if w.get("empty")]) for cl in (c.h, c.g))
    per_fight = max(1, int(c.p.get("per_fight", free or 2)))
    todo = [(side, bp) for side in sides for bp in weapons]
    given = {"guest": 0, "host": 0}
    for side, bp in todo:
        cl = c.g if side == "guest" else c.h
        me, them = c.own(cl), c.other(cl)
        if True:
            if given[side] >= per_fight:
                c.note("new fight: the weapon slots are full")
                c.check_no_problems()
                c.start_fight()
                given = {"guest": 0, "host": 0}
                cl = c.g if side == "guest" else c.h
            given[side] += 1
            c.mark()
            try:
                # A full weapon bar: take the previous test weapon away first.
                slot = c.give_weapon(cl, bp)
                target = c.ship(cl, them)
                room = (c.system(target, "shields") or {"room": 0})["room"]
                room2 = (c.system(target, "weapons") or {"room": 1})["room"]
                r = c.fire_and_watch(cl, slot, room, room2)
                c.sleep(1.5)
                c.check_sync_lines(["shot", "hull", "shield", "stock"], settle=0.5)
                c.forbid_log(c.g, r"REPLAY MISMATCH|never left our copy|can't make a copy|removed a projectile only our copy made", "playback problems (%s from the %s)" % (bp, side))
                results["%s %s" % (side, bp)] = "fired %s projectile(s)" % r["projectiles"] if r else "did not fire"
                c.try_act(cl, "weapon", slot=slot, on=False)
            except Blocked as e:
                results["%s %s" % (side, bp)] = "blocked: %s" % e
                c.note("blocked for %s from the %s" % (bp, side), str(e))
    c.note("per weapon", results)
    c.check_no_problems()
    c.check_same()
    not_tested = sorted(k for k, v in results.items() if v.startswith("blocked"))
    if not_tested:
        # (the first full run called this scenario a pass with 5 of 8 weapon types never fired)
        raise Blocked("not tested, the weapon could not be set up: %s" % ", ".join(not_tested))


@scenario("crew_moves", "Crew orders from both sides, including two crew into one room: same rooms and same squares on both screens.", "crew orders (0.8.2), 1")
def s_crew_moves(c):
    c.start_fight()
    for cl in (c.g, c.h):
        me = c.own(cl)
        c.mark()
        ship = c.ship(cl, me)
        crew = c.crew_of(ship, me)
        if len(crew) < 2:
            raise Blocked("%s has fewer than two crew" % c.name(cl))
        # a room with at least two squares that nobody stands in
        taken = {m["room"] for m in ship["crew"]}
        rooms = [r for r in ship["rooms"] if r.get("squares", 0) >= 2 and r["room"] not in taken] or [r for r in ship["rooms"] if r.get("squares", 0) >= 2]
        if not rooms:
            raise Blocked("no room with two squares")
        room = rooms[0]["room"]
        a, b = crew[0], crew[1]
        c.act(cl, "crew_move", crew=a["id"], room=room)
        c.act(cl, "crew_move", crew=b["id"], room=room)
        if cl is c.g:
            c.expect_log(c.g, r"guest: ordered crew #%d \(.*\) to room %d" % (a["id"], room), "the guest's order went out")
            c.expect_log(c.h, r"host: guest crew #%d \(.*\) ordered to ship 1 room %d slot -?\d+ -> ok" % (a["id"], room), "the host performed the first order")
            c.expect_log(c.h, r"host: guest crew #%d \(.*\) ordered to ship 1 room %d slot -?\d+ -> ok" % (b["id"], room), "the host performed the second order")
        def arrived():
            now = c.crew_of(c.ship(c.h, me), me)
            there = [m for m in now if m["id"] in (a["id"], b["id"]) and m["room"] == room and not m["moving"]]
            return len(there) == 2 and there
        there = c.wait(arrived, 25.0, 0.3)
        c.step("%s's two crew stand in room %d on the host" % (c.name(cl), room), bool(there))
        if there:
            c.step("... on two different squares", there[0]["at_square"] != there[1]["at_square"], [there[0]["at_square"], there[1]["at_square"]])
        res = c.check_same("both copies show %s's crew in the same room on the same squares" % c.name(cl))
        c.check_sync_lines(["crew"], settle=0.5)
    # Into the medbay / clone bay room, as many crew as it has free squares and one more: nobody may end on the machine's square.
    for cl in (c.g, c.h):
        me = c.own(cl)
        ship = c.ship(cl, me)
        bay = c.system(ship, "medbay") or c.system(ship, "clonebay")
        if not bay or bay.get("blocked_square") is None:
            c.note("%s: no medbay / clone bay with a machine square" % c.name(cl))
            continue
        crew = c.crew_of(ship, me)
        pilot_room = (c.system(ship, "pilot") or {}).get("room")
        movers = [m for m in crew if m["room"] != pilot_room] or crew
        for m in movers:
            c.act(cl, "crew_move", crew=m["id"], room=bay["room"])
        c.wait(lambda: all(not x["moving"] for x in c.crew_of(c.ship(c.h, me), me)), 25.0, 0.3)
        there = [x for x in c.crew_of(c.ship(c.h, me), me) if x["room"] == bay["room"]]
        c.note("%s: %d crew sent to the %s (room %d, machine on square %d): standing on squares %s" %
               (c.name(cl), len(movers), bay["name"], bay["room"], bay["blocked_square"], sorted(x["at_square"] for x in there)))
        c.check_same("both copies show %s's crew in the %s on the same squares" % (c.name(cl), bay["name"]))
    c.check_no_crew_on_machine_squares()
    c.check_no_problems()


@scenario("sensors_manned", "Each player mans its sensors: manned on both copies, and each player then sees the other ship's rooms (the 0.9.2 sensors bug).", "S1")
def s_sensors(c):
    c.start_fight()
    c.mark()
    before = {}
    for cl in (c.h, c.g):
        me, them = c.own(cl), c.other(cl)
        ship = c.ship(cl, me)
        sens = c.system(ship, "sensors")
        if not sens:
            raise Blocked("%s's ship has no sensors" % c.name(cl))
        before[me] = c.ship(cl, them).get("rooms_seen")
        crew = c.crew_of(ship, me)
        # someone who isn't flying the ship
        pilot_room = (c.system(ship, "pilot") or {}).get("room")
        pick = ([m for m in crew if m["room"] != pilot_room] or crew)[0]
        c.act(cl, "crew_move", crew=pick["id"], room=sens["room"])
    for cl in (c.h, c.g):
        me, them = c.own(cl), c.other(cl)
        for viewer in (c.h, c.g):
            ok = c.wait(lambda: c.system(c.ship(viewer, me), "sensors").get("manned"), 25.0, 0.3)
            c.step("ship %s's sensors show as manned on the %s's copy" % (me, c.name(viewer)), ok)
    c.sleep(0.6)
    for cl in (c.h, c.g):
        me, them = c.own(cl), c.other(cl)
        ship, target = c.ship(cl, me), c.ship(cl, them)
        sens = c.system(ship, "sensors")
        total = len(target.get("rooms", []))
        c.note("%s: own sensors effective power %s (manned level %s); sees %s of %s rooms of the other ship (before: %s)" %
               (c.name(cl), sens.get("effective_power"), sens.get("manned_level"), target.get("rooms_seen"), total, before[me]))
        if sens.get("effective_power", 0) >= 2:
            c.step("the %s's player sees the inside of the other ship (all %d rooms)" % (c.name(cl), total), target.get("rooms_seen") == total, target.get("rooms_seen"))
        else:
            c.note("the %s's sensors are below level 2 even when manned: no view of the other ship expected" % c.name(cl))
    c.expect_log(c.h, r"view: host sees \d+ of \d+ rooms", "what the host's player sees was logged")
    c.expect_log(c.g, r"view: guest sees \d+ of \d+ rooms", "what the guest's player sees was logged")
    cause = c.find_log(c.g, r"manning: guest's own copy of ship \d+ had system 7 manned at", 0.5)
    c.note("the line that names the cause of the 0.8.6 bug (the guest's own manning differed from the host's): %s" % ("present: " + cause if cause else "not logged (the guest's own manning agreed this time)"))
    c.check_sync_lines(["system"], settle=0.5)
    c.check_same()


@scenario("guest_clicks", "The guest's clicks on things that have a level: system power up and down, weapon power, autofire, a door, all doors.", "1a-1c, S3")
def s_guest_clicks(c):
    c.start_fight()
    c.mark()
    g = c.g
    ship = c.ship(g, "1")
    for name in ("engines", "oxygen", "medbay"):
        s = c.system(ship, name)
        if not s or s.get("power", 0) < 1:
            continue
        was = s["power"]
        c.act(g, "power", system=name, delta=-1)
        ok = c.wait(lambda: c.system(c.ship(c.h, "1"), name).get("power") == was - 1, 3.0)
        c.step("guest takes a bar from %s: the host's copy follows (%d -> %d)" % (name, was, was - 1), ok)
        c.expect_log(c.g, r"guest: click: system power \(\d+, %d, -1\) sent" % s["type"], "click sent (%s -1)" % name)
        c.expect_log(c.h, r"host: guest click: system %d power -1 -> %d to %d" % (s["type"], was, was - 1), "click performed on the host (%s -1)" % name)
        c.act(g, "power", system=name, delta=1)
        ok = c.wait(lambda: c.system(c.ship(c.h, "1"), name).get("power") == was, 3.0)
        c.step("guest puts it back: the host's copy follows", ok)
        c.sleep(0.4)
        c.step("... and the guest's own bar did not flicker back", c.system(c.ship(g, "1"), name).get("power") == was, c.system(c.ship(g, "1"), name).get("power"))
    slot = c.weapon_slot(ship)
    if slot is not None:
        c.act(g, "weapon", slot=slot, on=True)
        ok = c.wait(lambda: c.ship(c.h, "1")["weapons"][slot].get("powered"), 3.0)
        c.step("guest powers weapon %d: powered on the host" % slot, ok)
        c.expect_log(c.h, r"host: guest click: weapon %d power on -> powered=1" % slot, "weapon click performed on the host")
        c.act(g, "autofire", on=True)
        c.expect_log(c.h, r"host: guest click: weapon \d+ autofire on -> powered=\d autofire=1", "autofire click performed on the host")
        c.act(g, "autofire", on=False)
        c.act(g, "weapon", slot=slot, on=False)
        ok = c.wait(lambda: not c.ship(c.h, "1")["weapons"][slot].get("powered"), 3.0)
        c.step("guest switches it off again: off on the host", ok)
    doors = ship.get("doors", [])
    inner = [d for d in doors if d.get("room1", -1) >= 0 and d.get("room2", -1) >= 0]
    if inner:
        d = inner[0]["door"]
        c.act(g, "door", door=d, open=True)
        ok = c.wait(lambda: c.ship(c.h, "1")["doors"][d].get("open"), 3.0)
        c.step("guest opens door %d: open on the host" % d, ok)
        c.expect_log(c.h, r"host: guest door %d opened" % d, "door click performed on the host")
        c.act(g, "door", door=d, open=False)
        c.wait(lambda: not c.ship(c.h, "1")["doors"][d].get("open"), 3.0)
    c.check_sync_lines(["system", "door"], settle=0.6)
    c.check_same()
    c.forbid_log(c.h, r"host: guest click: .*\((refused|no such)", "refused guest clicks")


@scenario("host_controls", "The host's own level controls go through the fair delay: power, weapon power, autofire, single door, all doors, cloak, battery. Expect NO 'control changed without being held' line.", "T3")
def s_host_controls(c):
    c.start_fight()
    c.mark()
    h = c.h
    delay = c.wait(lambda: h.info().get("fair_delay_ms", 0) >= 10 and h.info().get("fair_delay_ms"), 6.0)
    c.step("the host holds its own orders (fair delay %s ms)" % delay, bool(delay), h.info().get("combat"))
    ship = c.ship(h, "0")
    done = []
    for name in ("engines", "oxygen"):
        s = c.system(ship, name)
        if s and s.get("power", 0) >= 1:
            was = s["power"]
            c.act(h, "power", system=name, delta=-1)
            ok = c.wait(lambda: c.system(c.ship(c.g, "0"), name).get("power") == was - 1, 3.0)
            c.step("host takes a bar from %s: the guest's copy follows" % name, ok)
            c.act(h, "power", system=name, delta=1)
            c.wait(lambda: c.system(c.ship(c.g, "0"), name).get("power") == was, 3.0)
            done.append(name)
    slot = c.weapon_slot(ship)
    if slot is not None:
        c.act(h, "weapon", slot=slot, on=True)
        ok = c.wait(lambda: c.ship(c.g, "0")["weapons"][slot].get("powered"), 3.0)
        c.step("host powers weapon %d: powered on the guest's copy" % slot, ok)
        c.act(h, "autofire", on=True)
        c.sleep(0.5)
        c.act(h, "autofire", on=False)
        c.act(h, "weapon", slot=slot, on=False)
        c.wait(lambda: not c.ship(c.g, "0")["weapons"][slot].get("powered"), 3.0)
        done.append("weapon, autofire")
    inner = [d for d in ship.get("doors", []) if d.get("room1", -1) >= 0 and d.get("room2", -1) >= 0]
    if inner:
        d = inner[0]["door"]
        c.act(h, "door", door=d, open=True)
        ok = c.wait(lambda: c.ship(c.g, "0")["doors"][d].get("open"), 3.0)
        c.step("host opens door %d: open on the guest's copy" % d, ok)
        c.act(h, "door", door=d, open=False)
        c.sleep(0.5)
        c.act(h, "door", all=True)
        c.sleep(0.6)
        c.act(h, "door", all=False)
        done.append("door, all doors")
    for name in ("cloak", "battery"):
        if ship.get(name):
            r = c.try_act(h, name)
            if r.get("ok"):
                done.append(name)
                if name == "battery":
                    c.expect_log(h, r"host: own battery on \(after the delay\)", "the battery press was held and performed")
    c.sleep(1.0)
    c.note("controls pressed", done)
    c.forbid_log(h, r"host: control changed without being held", "'control changed without being held' (a UI path the fair delay doesn't catch)")
    c.check_same()


@scenario("airlock", "Open an airlock on each ship: the room vents on both copies (in 0.9 the hangar's 'atmosphere' kept it from venting).", "T2")
def s_airlock(c):
    c.start_fight()
    c.mark()
    for cl in (c.h, c.g):
        me = c.own(cl)
        ship = c.ship(cl, me)
        outer = [d for d in ship.get("doors", []) if (d.get("room1", -1) < 0) != (d.get("room2", -1) < 0)]
        if not outer:
            raise Blocked("%s's ship has no airlock" % c.name(cl))
        d = outer[0]
        room = d["room1"] if d["room1"] >= 0 else d["room2"]
        o2 = ship["rooms"][room].get("o2", 100)
        c.act(cl, "door", door=d["door"], open=True)
        for viewer in (c.h, c.g):
            ok = c.wait(lambda: c.ship(viewer, me)["rooms"][room].get("o2", 100) < o2 - 15, 20.0, 0.4)
            c.step("ship %s room %d loses air on the %s's copy (was %.0f)" % (me, room, c.name(viewer), o2), ok, c.ship(viewer, me)["rooms"][room].get("o2"))
        c.act(cl, "door", door=d["door"], open=False)
    c.check_sync_lines(["door"], settle=0.6)
    c.check_same()


@scenario("drones", "A drone from each side (console SYS drones / DRONE <blueprint>): switched on, flying and firing on both copies. Params: drone=COMBAT_1.", "1e, 17, drones")
def s_drones(c):
    bp = c.p.get("drone", "COMBAT_1")
    c.start_fight()
    for cl in (c.g, c.h):
        me = c.own(cl)
        c.mark()
        c.need_system(cl, "drones")
        def slot_of(viewer):
            for d in c.ship(viewer, me).get("drones", []):
                if d.get("name") == bp:
                    return d["slot"]
            return None
        if slot_of(cl) is None:
            c.console(cl, "DRONE " + bp)
        slot = c.wait(lambda: slot_of(cl), 3.0)
        if slot is None:
            raise Blocked("%s: console 'DRONE %s' gave no drone in a slot" % (c.name(cl), bp))
        c.step("%s's %s is on the other copy too (Loadout)" % (c.name(cl), bp), c.wait(lambda: slot_of(c.peer(cl)) == slot, 6.0) is not False and slot_of(c.peer(cl)) == slot)
        c.power_system(cl, "drones", 2)
        c.act(cl, "drone", slot=slot, on=True)
        if cl is c.g:
            c.expect_log(c.h, r"host: guest drone %d \(%s\) switched on" % (slot, re.escape(bp)), "the host switched the guest's drone on")
        for viewer in (c.h, c.g):
            ok = c.wait(lambda: c.ship(viewer, me)["drones"][slot].get("deployed"), 8.0, 0.3)
            c.step("%s's drone %d is out on the %s's copy" % (c.name(cl), slot, c.name(viewer)), ok, c.ship(viewer, me)["drones"][slot])
        shot = c.find_log(c.h, r"host: projectile #\d+ appeared outside a volley", 15.0)
        if shot:
            c.expect_log(c.g, r"guest: made a copy of host projectile #\d+", "the guest copies the drone's shot")
        else:
            c.note("no drone shot within 15 s (a drone that doesn't shoot, or nothing to shoot at)")
        c.sleep(1.0)
        c.forbid_log(c.g, r"drone: guest ship|ours refuses to power up|can't make a copy", "drone problems")
        c.check_sync_lines(["drone"], settle=0.5)
        c.act(cl, "drone", slot=slot, on=False)
        # (the guest's own click shows on its copy at once and on the host a moment later: both before the next mark)
        ok = c.wait(lambda: not c.ship(c.h, me)["drones"][slot].get("powered") and not c.ship(c.g, me)["drones"][slot].get("powered"), 5.0, 0.2)
        c.step("%s switches the drone off again: off on both copies" % c.name(cl), ok)
        c.sleep(0.4)
    c.check_no_problems()
    c.check_same()


@scenario("hacking", "Hacking from each side (console SYS hacking): drone launched at the other's shields, the hack runs, pulse.", "0, 8")
def s_hacking(c):
    c.start_fight()
    for cl in (c.g, c.h):
        me, them = c.own(cl), c.other(cl)
        c.mark()
        c.need_system(cl, "hacking")
        c.power_system(cl, "hacking", 1)
        target = c.ship(cl, them)
        tsys = c.system(target, "shields") or target["systems"][0]
        if c.ship(cl, me).get("drone_parts", 0) < 1:
            raise Blocked("%s has no drone part for the hacking drone" % c.name(cl))
        c.act(cl, "hack", room=tsys["room"])
        if cl is c.g:
            c.expect_log(c.g, r"guest: hacking target \(%d, " % tsys["type"], "hacking target sent")
            c.expect_log(c.h, r"host: guest hacking: target system %d -> queued" % tsys["type"], "the host queued the guest's hack")
        for viewer in (c.h, c.g):
            ok = c.wait(lambda: (c.ship(viewer, me).get("hacking") or {}).get("drone", {}).get("deployed"), 10.0, 0.3)
            c.step("%s's hacking drone is out on the %s's copy" % (c.name(cl), c.name(viewer)), ok)
        arrived = c.wait(lambda: (c.ship(c.h, me).get("hacking") or {}).get("can_pulse"), 20.0, 0.4)
        if arrived:
            # The drone's picture: landed on both copies at the same place, holding on to the same point, turned the same way.
            c.sleep(1.2)
            hd, gd = [(c.ship(v, me).get("hacking") or {}).get("drone", {}) for v in (c.h, c.g)]
            if "arrived" in hd:
                c.step("%s's hacking drone has landed on both copies" % c.name(cl), hd.get("arrived") and gd.get("arrived"), [hd.get("arrived"), gd.get("arrived")])
                near = lambda k, tol: abs((hd.get(k) or 0) - (gd.get(k) or 0)) <= tol
                c.step("... at the same place, holding on to the same point, turned the same way", near("x", 1.5) and near("y", 1.5) and near("final_x", 1.5) and near("final_y", 1.5) and near("last_aim", 1.5),
                       {"host": {k: hd.get(k) for k in ("x", "y", "final_x", "final_y", "last_aim", "unfolded")}, "guest": {k: gd.get(k) for k in ("x", "y", "final_x", "final_y", "last_aim", "unfolded")}})
                c.step("... with its arm unfolded on both", hd.get("unfolded") == gd.get("unfolded"), [hd.get("unfolded"), gd.get("unfolded")])
            else:
                c.note("this build's state has no hacking drone picture values (arrived / final / last_aim)")
            c.act(cl, "hack", pulse=True)
            if cl is c.g:
                c.expect_log(c.h, r"host: guest hacking pulse -> started", "the host started the guest's pulse")
            for viewer in (c.h, c.g):
                ok = c.wait(lambda: (c.ship(viewer, me).get("hacking") or {}).get("active") and c.system(c.ship(viewer, them), tsys["type"]).get("hack", 0) > 0, 6.0, 0.3)
                c.step("the hack runs on the %s's copy (system %s shows hacked)" % (c.name(viewer), tsys["name"]), ok)
        else:
            c.step("the hacking drone attached within 20 s", False)
        c.check_sync_lines(["hack", "drone"], settle=0.8)
        c.check_same()


@scenario("teleport_boarding", "Boarding from each side (console SYS teleporter): send crew over, both copies list them aboard the other ship, bring them back.", "11, 7a")
def s_teleport(c):
    c.start_fight()
    for cl in (c.g, c.h):
        me, them = c.own(cl), c.other(cl)
        c.mark()
        c.need_system(cl, "teleporter")
        c.power_system(cl, "teleporter", 1)
        ship = c.ship(cl, me)
        tp = c.system(ship, "teleporter")
        crew = c.crew_of(ship, me)
        pilot_room = (c.system(ship, "pilot") or {}).get("room")
        pick = ([m for m in crew if m["room"] != pilot_room] or crew)[0]
        c.act(cl, "crew_move", crew=pick["id"], room=tp["room"])
        if not c.wait(lambda: [m for m in c.crew_of(c.ship(c.h, me), me) if m["id"] == pick["id"] and m["room"] == tp["room"] and not m["moving"]], 25.0, 0.3):
            raise Blocked("%s's crew member did not reach the teleporter room" % c.name(cl))
        if not c.wait(lambda: (c.ship(c.h, me).get("teleporter") or {}).get("charged"), 25.0, 0.4):
            raise Blocked("%s's teleporter did not charge" % c.name(cl))
        target = c.ship(cl, them)
        room = c.empty_room(target) if c.empty_room(target) is not None else 0
        c.act(cl, "teleport", mode="send", room=room)
        if cl is c.g:
            c.expect_log(c.g, r"guest: teleporter \(%d, 1, " % room, "teleporter press sent")
            c.expect_log(c.h, r"host: guest teleporter: room %d command 1 -> done" % room, "the host teleported the guest's crew")
        for viewer in (c.h, c.g):
            ok = c.wait(lambda: [m for m in c.ship(viewer, them)["crew"] if m["owner"] == int(me) and m["id"] == pick["id"]], 8.0, 0.3)
            c.step("%s's crew member #%d is aboard ship %s on the %s's copy" % (c.name(cl), pick["id"], them, c.name(viewer)), ok)
        c.check_same("both copies agree on who is aboard which ship")
        # and back (the teleporter has to recharge)
        if c.wait(lambda: (c.ship(c.h, me).get("teleporter") or {}).get("charged"), 30.0, 0.5):
            where = [m for m in c.ship(c.h, them)["crew"] if m["owner"] == int(me) and m["id"] == pick["id"]]
            if where:
                c.act(cl, "teleport", mode="return", room=where[0]["room"])
                for viewer in (c.h, c.g):
                    ok = c.wait(lambda: [m for m in c.ship(viewer, me)["crew"] if m["owner"] == int(me) and m["id"] == pick["id"]], 8.0, 0.3)
                    c.step("... and back aboard its own ship on the %s's copy" % c.name(viewer), ok)
            else:
                c.note("the boarder did not survive long enough to be brought back")
        c.check_sync_lines(["aboard", "crewfx"], settle=0.8)
    c.check_no_problems()
    c.check_same()


@scenario("mind_control", "Mind control from each side (console SYS mind) on a crew member of the other ship: controlled on both copies, released on both.", "9")
def s_mind(c):
    c.start_fight()
    for cl in (c.g, c.h):
        me, them = c.own(cl), c.other(cl)
        c.mark()
        c.need_system(cl, "mind")
        c.power_system(cl, "mind", 1)
        victims = c.crew_of(c.ship(cl, them), them)
        if not victims:
            raise Blocked("nobody to control")
        v = victims[-1]
        c.act(cl, "mind", ship=int(them), room=v["room"])
        if cl is c.g:
            c.expect_log(c.g, r"guest: mind control \(%d, " % v["room"], "mind control press sent")
            c.expect_log(c.h, r"host: guest mind control: ship 0 room %d -> queued" % v["room"], "the host queued the guest's mind control")
        for viewer in (c.h, c.g):
            ok = c.wait(lambda: [m for m in c.ship(viewer, them)["crew"] if m.get("mind_controlled")], 8.0, 0.3)
            c.step("a crew member of ship %s is mind controlled on the %s's copy" % (them, c.name(viewer)), ok)
        c.check_same("both copies agree on who is mind controlled")
        c.check_sync_lines(["aboard"], settle=0.5)
    c.check_no_problems()


@scenario("clone_bay_death", "A crew member dies on a ship with a clone bay (console SYS clonebay; the death is set up with Lua on the host): gone on both, cloned back on both.", "10")
def s_clone(c):
    c.start_fight()
    for cl in (c.g, c.h):
        me = c.own(cl)
        c.mark()
        c.need_system(cl, "clonebay")
        c.power_system(cl, "clonebay", 1)
        crew = c.crew_of(c.ship(c.h, me), me)
        if len(crew) < 2:
            raise Blocked("not enough crew")
        v = crew[-1]
        n = len(crew)
        # Setup: the host runs the fight, so the death is made there.
        got = c.lua(c.h, "local s = Hyperspace.Global.GetInstance():GetShipManager(%d) for i = 0, s.vCrewList:size() - 1 do local m = s.vCrewList[i] "
                         "if m.iShipId == %d and m.iRoomId == %d and not m.bDead then m:DirectModifyHealth(-9999) return m:GetName() end end return false" % (int(me), int(me), v["room"]))
        if not got or got[0] is False:
            raise Blocked("could not kill a crew member through Lua (%s)" % got)
        for viewer in (c.h, c.g):
            ok = c.wait(lambda: len(c.crew_of(c.ship(viewer, me), me)) == n - 1, 8.0, 0.3)
            c.step("ship %s is one crew member short on the %s's copy" % (me, c.name(viewer)), ok)
        if cl is c.g:
            c.find_log(c.g, r"died on the host and waits for its clone bay", 3.0) or c.note("no 'waits for its clone bay' line on the guest")
        for viewer in (c.h, c.g):
            ok = c.wait(lambda: len(c.crew_of(c.ship(viewer, me), me)) == n, 40.0, 0.5)
            c.step("... and has it back from the clone bay on the %s's copy" % c.name(viewer), ok)
        c.forbid_log(c.g, r"clone bay didn't bring back", "'clone bay didn't bring back'")
        added = [l for l in c.lines(c.g) if re.search(r"crew: guest added .* - the host has one", l)]
        c.step("the guest's own clone bay brought it back (not added as a new crew member)", not added, added[:3])
        c.check_sync_lines(["clone", "aboard"], settle=0.8)
        c.check_same()
        c.check_no_crew_on_machine_squares()
    c.check_no_problems()


@scenario("reaimed_weapons", "T9: a weapon Multiverse's scripts re-aim for AI ships (BIG_ION ...) fired by a player at a room that is not a system room goes where it was aimed. Params: weapon=BIG_ION.", "T9")
def s_reaimed(c):
    bp = c.p.get("weapon", "BIG_ION")
    c.start_fight()
    for cl in (c.g, c.h):
        me, them = c.own(cl), c.other(cl)
        c.mark()
        slot = c.give_weapon(cl, bp)
        room = c.empty_room(c.ship(cl, them))
        if room is None:
            raise Blocked("the other ship has no room without a system")
        r = c.fire_and_watch(cl, slot, room)
        c.step("%s's %s fired at room %d, the room it was aimed at (not re-aimed by the AI script)" % (c.name(cl), bp, room), bool(r))
        other_room = c.find_log(c.h, r"host: ship %s weapon %d \(%s\) fires .* at ship %s room (?!%d\b)\d+" % (me, slot, re.escape(bp), them, room), 0.3)
        c.step("no volley of it went to another room", not other_room, other_room)
        for x in c.ship(cl, me).get("weapons", []):
            if not x.get("empty") and x.get("powered"):
                c.try_act(cl, "weapon", slot=x["slot"], on=False)
    for cl in (c.h, c.g):
        got = cl.log(n=5000, contains="ai-system-target.lua on PROJECTILE_FIRE")["lines"]
        c.step("%s log: the AI re-aim script is skipped for this fight" % c.name(cl), any("host skips it, guest skips it" in l for l in got), got[-1:])
    c.check_no_problems()
    c.check_same()


@scenario("reduction_armor", "T10: a ship with reduction armor (console AUG PALADIN_ARMOR) under fire: the same hits are negated on both copies (hull and impacts pair up). Params: augment=PALADIN_ARMOR, volleys=3.", "T10")
def s_armor(c):
    aug = c.p.get("augment", "PALADIN_ARMOR")
    volleys = int(c.p.get("volleys", 3))
    c.start_fight()
    c.mark()
    victim, shooter = c.g, c.h
    key = c.own(victim)
    c.console(victim, "AUG " + aug)
    ok = c.wait(lambda: aug in (c.ship(shooter, key).get("augments") or {}) and aug in (c.ship(victim, key).get("augments") or {}), 6.0)
    if not ok:
        raise Blocked("console 'AUG %s' did not give the augment on both copies (%s)" % (aug, c.ship(victim, key).get("augments")))
    slot = c.weapon_slot(c.ship(shooter, c.own(shooter)))
    target = c.ship(shooter, key)
    room = c.empty_room(target) if c.empty_room(target) is not None else 0
    fired = 0
    for i in range(volleys):
        if c.fire_and_watch(shooter, slot, room):
            fired += 1
        c.sleep(1.2)
    c.step("%d volley(s) fired at the armored ship" % fired, fired > 0)
    c.check_sync_lines(["shot", "hull", "system"], settle=1.0)
    c.forbid_log(c.g, r"REPLAY MISMATCH", "replay mismatches (a hit negated on one copy only)")
    hh, gh = c.ship(c.h, key)["hull"], c.ship(c.g, key)["hull"]
    c.step("the armored ship's hull is the same on both copies", hh == gh, [hh, gh])
    c.check_no_problems()
    c.check_same()


@scenario("forfeit", "One player goes back to the main menu in the middle of a fight: the other gets 'victory by forfeit'. Params: leaver=guest.", "T7")
def s_forfeit(c):
    c.start_fight()
    c.mark()
    leaver = c.h if c.p.get("leaver") == "host" else c.g
    stayer = c.peer(leaver)
    leaver.request("main_menu", timeout=30.0)
    ok = c.wait(lambda: "VICTORY BY FORFEIT" in (stayer.info().get("combat") or ""), 8.0, 0.3)
    c.step("the %s's status line says VICTORY BY FORFEIT" % c.name(stayer), ok, stayer.info().get("combat"))
    c.expect_log(stayer, r"link: fight OVER - the opponent left", "fight over, ours by forfeit")


@scenario("link_pause_resume", "T4 / T5: the connection (a local relay) is cut for a few seconds mid-fight: both pause, orders given meanwhile arrive once, the fight goes on. "
          "Relaunches both copies in relay mode. Params: down_s=5.", "T4, T5")
def s_link(c):
    down = float(c.p.get("down_s", 5))
    c.progress("relaunching both copies through a local relay")
    c.env.relaunch(relay=True)
    c.h, c.g = c.env.host(), c.env.guest()
    c.start_fight()
    c.mark()
    fight = c.h.info().get("fight")
    ship = c.ship(c.g, "1")
    eng = c.system(ship, "engines")
    c.env.relay_stop()
    paused = c.wait(lambda: c.h.info().get("link") == "paused" and c.g.info().get("link") == "paused", 6.0, 0.2)
    c.step("both copies pause when the relay goes away", paused, {"host": c.h.info().get("combat"), "guest": c.g.info().get("combat")})
    c.step("... with FTL's own pause held", c.h.info().get("paused") and c.g.info().get("paused"))
    for cl in (c.h, c.g):
        c.expect_log(cl, r"link: fight PAUSED - connection lost", "fight PAUSED - connection lost")
    # T5: orders given while the line is down
    if eng and eng.get("power", 0) >= 1:
        c.try_act(c.g, "power", system="engines", delta=-1)
    crew = c.crew_of(ship, "1")
    dest = c.empty_room(ship)
    if crew and dest is not None:
        c.try_act(c.g, "crew_move", crew=crew[0]["id"], room=dest)
    hull_before = c.ship(c.h, "0")["hull"]
    c.sleep(max(0.5, down - 2))
    # The relay is "back" when its port takes connections, not when its process was started: on the test PC
    # a new python process needed ~45 s to get that far (2026-12-02: both copies logged `nobody answered at
    # relay` for 44-46 s after every relay start, at launch as well as here). The 25 s are the GAME's time
    # to find the opponent again once there is a relay to find it through.
    t0 = time.time()
    up = c.env.relay_start()
    took = time.time() - t0
    c.note("the relay's port took connections %.1f s after its process was started" % took, up)
    if up is False:
        raise Blocked("the local relay did not open its port within 90 s (see pvp_relay_test.log in the FTL folder)")
    back = c.wait(lambda: c.h.info().get("link") == "ok" and c.g.info().get("link") == "ok", 25.0, 0.3)
    c.step("the fight goes on within 25 s of the relay being back", back, {"host": c.h.info().get("combat"), "guest": c.g.info().get("combat"), "relay_start_s": round(took, 1)})
    c.step("it is still the same fight", c.h.info().get("fight") == fight and c.g.info().get("fight") == fight, [fight, c.h.info().get("fight"), c.g.info().get("fight")])
    for cl in (c.h, c.g):
        c.expect_log(cl, r"reconnected into fight #%s as (HOST|GUEST)" % fight, "reconnected into the fight with its part kept")
        c.expect_log(cl, r"link: fight GOES ON", "fight GOES ON")
    c.expect_log(c.g, r"order\(s\).* sent again|sent again", "the guest sent its unconfirmed orders again", 3.0)
    c.expect_log(c.h, r"link: the guest is back", "the host heard the guest's Resume")
    if eng and eng.get("power", 0) >= 1:
        hits = [l for l in c.lines(c.h) if re.search(r"host: guest click: system 1 power -1", l)]
        c.step("the power click made during the pause was performed on the host exactly once", len(hits) == 1, hits)
    if crew and dest is not None:
        hits = [l for l in c.lines(c.h) if re.search(r"host: guest crew #%d \(.*\) ordered to ship 1 room %d " % (crew[0]["id"], dest), l)]
        c.step("the crew order made during the pause was performed on the host exactly once", len(hits) == 1, hits)
    c.step("nothing happened to the host's hull while paused", c.ship(c.h, "0")["hull"] == hull_before)
    c.sleep(1.0)
    c.check_no_problems()
    c.check_same()


@scenario("link_timeout", "T8: the connection stays down longer than reconnect_s: both copies end the fight without a result. Relaunches in relay mode with reconnect_s=12.", "T8")
def s_link_timeout(c):
    c.env.relaunch(relay=True, extra={"reconnect_s": "12"})
    c.h, c.g = c.env.host(), c.env.guest()
    c.start_fight()
    c.mark()
    c.env.relay_stop()
    for cl in (c.h, c.g):
        ok = c.wait(lambda: "FIGHT OVER - the connection did not come back within 12 s" in (cl.info().get("combat") or ""), 22.0, 0.5)
        c.step("%s: FIGHT OVER - the connection did not come back within 12 s" % c.name(cl), ok, cl.info().get("combat"))
    c.env.relay_start()


@scenario("hazards", "T15: the arena with one of FTL's hazards (the host's pvp_config.txt hazard=): both copies have it, asteroids are the host's. Relaunches both copies. Params: hazard=asteroids|sun|pulsar|nebula|storm.", "T15")
def s_hazards(c):
    hz = c.p.get("hazard", "asteroids")
    c.env.relaunch(extra={"hazard": hz})
    c.h, c.g = c.env.host(), c.env.guest()
    hs, gs = c.start_fight()
    said = {"asteroids": "asteroid field", "storm": "ion storm"}.get(hz, hz)  # the game's own words for them
    c.expect_log(c.h, r"env: host: arena environment = %s" % said, "the host's arena environment is " + hz)
    c.expect_log(c.g, r"env: guest: the host's arena environment = %s" % said, "the guest took the host's environment", 6.0)
    flag = {"asteroids": "asteroids", "sun": "sun", "pulsar": "pulsar", "nebula": "nebula", "storm": "storm"}[hz]
    for cl in (c.h, c.g):
        ok = c.wait(lambda: cl.state().get("environment", {}).get(flag), 5.0, 0.3)
        c.step("the %s's game has the hazard (%s)" % (c.name(cl), flag), ok, cl.state().get("environment"))
    if hz == "asteroids":
        c.expect_log(c.h, r"host: projectile #\d+ appeared outside a volley: type 2", "the host announces its asteroids", 25.0)
        c.expect_log(c.g, r"guest: made a copy of host projectile #\d+: type 2", "the guest copies them", 6.0)
        c.sleep(6.0)
        c.check_sync_lines(["shot", "hull", "shield"], settle=1.0)
    if hz == "storm":
        r0, r1 = c.ship(c.h, "0")["reactor"], c.ship(c.h, "1")["reactor"]
        c.step("both reactors are halved (divide 2)", r0.get("divide") == 2 and r1.get("divide") == 2, [r0, r1])
    gi = c.g.info()
    c.step("the guest removed no local-only shots", gi.get("problems", {}).get("local_only_shots", 0) == 0, gi.get("problems"))
    c.check_no_problems()
    c.check_same()


@scenario("loadout_change", "0 / 17: a weapon and an augment added in the middle of a fight (console) appear on the other copy; the console route itself. Params: weapon=ION_1.", "0, 17")
def s_loadout(c):
    c.start_fight()
    for cl in (c.h, c.g):
        c.mark()
        key = c.own(cl)
        # a weapon the ship doesn't have yet
        want = [c.p["weapon"]] if c.p.get("weapon") else ["ION_1", "LASER_BURST_3", "MISSILES_1", "LASER_BURST_2"]
        have = {w.get("name") for w in c.ship(cl, key).get("weapons", [])}
        bp = next((w for w in want if w not in have), want[0])
        c.give_weapon(cl, bp)
        c.expect_log(cl, r"loadout: our ship changed - sent again", "the changed ship was announced again")
        c.console(cl, "AUG " + c.p.get("augment", "SCRAP_COLLECTOR"))
        aug = c.p.get("augment", "SCRAP_COLLECTOR")
        ok = c.wait(lambda: aug in (c.ship(c.peer(cl), key).get("augments") or {}), 6.0)
        c.step("%s's new augment %s is on the %s's copy of that ship" % (c.name(cl), aug, c.name(c.peer(cl))), ok, c.ship(c.peer(cl), key).get("augments"))
    for cl in (c.h, c.g):
        c.forbid_log(cl, r"loadout: malformed|drone: .* the host has \d+ drone", "loadout failures")
    c.check_same()


# ------------------------------------------------------------------ the lobby before a fight (0.11)

def _lobby(c, cl):
    return cl.state().get("lobby") or {}


def _lobby_act(c, cl, op, timeout=10.0, **args):
    try:
        return cl.request("act", timeout=timeout, action="lobby", op=op, **args)
    except GameError as e:
        raise Blocked("%s: lobby %s %s refused: %s" % (c.name(cl), op, args, e))


def _bag(names):
    out = {}
    for n in names:
        if n:
            out[n] = out.get(n, 0) + 1
    return out


@scenario("lobby_shop", "The lobby before a fight: names, the host's starting scrap, ship choice, the shop (same stock for both, purchases through the store's and the upgrade screen's own clicks, "
          "the host's check of each ship, a ship that was not paid for is refused), READY, then the fight with both final ships on both copies and the names over them. "
          "Params: scrap=260, name_host, name_guest, ship_host, ship_guest.", "L1-L8")
def s_lobby_shop(c):
    h, g = c.h, c.g
    scrap = int(c.p.get("scrap", 260))
    names = {id(h): c.p.get("name_host", "Robert"), id(g): c.p.get("name_guest", "Friend")}
    ships = {id(h): c.p.get("ship_host", c.p.get("ship", "")), id(g): c.p.get("ship_guest", c.p.get("ship", ""))}
    for cl in (h, g):
        if not cl.info().get("connected"):
            raise Blocked("%s is not connected to its opponent" % c.name(cl))
        if not _lobby(c, cl).get("on"):
            raise Blocked("%s: the lobby is off (lobby=0 in pvp_config.txt, or a build before 0.11)" % c.name(cl))
    c.mark()

    # L1 lobby: both in the hangar, names, the host's scrap
    c.progress("lobby: hangar, names, scrap")
    c.both(lambda cl: _lobby_act(c, cl, "hangar", timeout=40.0, ship=ships[id(cl)] or None))
    for cl in (h, g):
        _lobby_act(c, cl, "name", name=names[id(cl)])
    for cl in (h, g):
        me, other = c.own(cl), c.other(cl)
        ok = c.wait(lambda: (_lobby(c, cl).get("players", {}).get(other) or {}).get("name") == names[id(c.peer(cl))], 4.0)
        c.step("%s sees the opponent's name '%s' in the lobby" % (c.name(cl), names[id(c.peer(cl))]), ok, _lobby(c, cl).get("players"))
        mine = (_lobby(c, c.peer(cl)).get("players", {}).get(me) or {})
        c.step("... and the opponent sees %s's ship choice and that it is in the hangar" % c.name(cl),
               mine.get("stage") == "hangar" and mine.get("ship") == (_lobby(c, cl).get("players", {}).get(me) or {}).get("ship") and bool(mine.get("ship")), mine)
    refused = c.try_act(g, "lobby", op="scrap", value=scrap + 77)
    c.step("the guest cannot set the starting scrap", refused.get("ok") is False, refused)
    _lobby_act(c, h, "scrap", value=scrap)
    ok = c.wait(lambda: _lobby(c, g).get("scrap") == scrap and _lobby(c, h).get("scrap") == scrap, 4.0)
    c.step("the host's starting scrap (%d) is the guest's too" % scrap, ok, [_lobby(c, h).get("scrap"), _lobby(c, g).get("scrap")])
    for cl in (h, g):
        u = _lobby(c, cl).get("unlocks") or {}
        if u:
            c.step("%s: the hangar offers every ship in a session (all_ships)" % c.name(cl), (not u.get("all_ships_setting")) or u.get("view_all"), u)
    unlocks_before = {id(cl): (_lobby(c, cl).get("unlocks") or {}).get("real_hash") for cl in (h, g)}

    # L2 ship choice + L3 the shop opens
    c.progress("START on both: the shop")
    c.both(lambda cl: _lobby_act(c, cl, "start", timeout=45.0, ship=ships[id(cl)] or None))
    ok = c.wait(lambda: all(_lobby(c, cl).get("shop_open") and (_lobby(c, cl).get("store") or {}).get("custom") for cl in (h, g)), 15.0, 0.3)
    c.step("the shop is open on both copies (Hyperspace's store with the host's stock)", ok, {c.name(cl): [_lobby(c, cl).get("status"), _lobby(c, cl).get("store", {}).get("custom")] for cl in (h, g)})
    if not ok:
        raise Blocked("the shop did not open")
    for cl in (h, g):
        c.expect_log(cl, r"lobby: shop: store opened \(Hyperspace custom store\)", "store opened")
        c.step("%s is NOT in a fight yet (nobody is put up before GO)" % c.name(cl), not cl.info().get("fighting"), cl.info().get("arena"))
    lh, lg = _lobby(c, h), _lobby(c, g)
    c.step("both copies have the same stock for the round", lh.get("stock", {}).get("items") == lg.get("stock", {}).get("items") and len(lh.get("stock", {}).get("items") or []) > 0,
           {"host": len(lh.get("stock", {}).get("items") or []), "guest": len(lg.get("stock", {}).get("items") or []), "round": [lh.get("stock", {}).get("round"), lg.get("stock", {}).get("round")]})
    for cl, lob in ((h, lh), (g, lg)):
        boxes = lob.get("store", {}).get("boxes") or []
        sold = sorted((b["kind"], b["name"], b["price"]) for b in boxes if b["kind"] not in ("system", "resource"))
        stock = sorted((i["kind"], i["name"], i["price"]) for i in lob.get("stock", {}).get("items") or [])
        c.step("%s: the store's boxes are the stock, at the stock's prices" % c.name(cl), sold == stock, {"boxes": len(sold), "stock": len(stock), "only_in_boxes": [x for x in sold if x not in stock][:5], "only_in_stock": [x for x in stock if x not in sold][:5]})
        mine = c.own(cl)
        have = set((lob.get("players", {}).get(mine, {}).get("base") or {}).get("systems", {}))
        offered = [b["name"] for b in boxes if b["kind"] == "system"]
        c.step("%s: every system on offer is one the ship has not got (%d on offer)" % (c.name(cl), len(offered)), bool(offered) and not (set(offered) & have), offered)
        c.step("%s: the ship has the host's starting scrap" % c.name(cl), (lob.get("players", {}).get(mine, {}).get("now") or {}).get("scrap") == scrap, (lob.get("players", {}).get(mine, {}).get("now") or {}).get("scrap"))

    # L4 purchases, through the store boxes' own click and the upgrade screen
    def scrap_of(cl):
        return (_lobby(c, cl).get("players", {}).get(c.own(cl), {}).get("now") or {}).get("scrap")

    def buy(cl, kind, pick=None):
        boxes = [b for b in (_lobby(c, cl).get("store") or {}).get("boxes", []) if b["kind"] == kind and b.get("count", 1) > 0 and b["name"]]
        if pick:
            boxes = [b for b in boxes if b["name"] == pick]
        left = scrap_of(cl) or 0
        boxes = [b for b in boxes if b["price"] <= left - 30]  # keep something for the next purchase
        if not boxes:
            c.note("%s: nothing of kind %s affordable with %s scrap" % (c.name(cl), kind, left))
            return None
        b = min(boxes, key=lambda x: x["price"])
        r = _lobby_act(c, cl, "buy", name=b["name"], kind=kind)
        c.step("%s buys the %s %s: the scrap goes down by the price" % (c.name(cl), kind, b["name"]), r.get("scrap_before", 0) - r.get("scrap_after", 0) >= b["price"] > 0, r)
        return b["name"]

    c.progress("purchases")
    bought = {id(h): {}, id(g): {}}
    bought[id(h)]["system"] = buy(h, "system")
    bought[id(h)]["crew"] = buy(h, "crew")
    bought[id(h)]["resource"] = buy(h, "resource", "missiles")
    bought[id(g)]["augment"] = buy(g, "augment")
    bought[id(g)]["crew"] = buy(g, "crew")
    r = c.try_act(g, "lobby", op="reactor", count=1)
    if r.get("ok") is not False:
        c.step("guest buys a reactor bar: the scrap goes down", r.get("scrap_after", 0) < r.get("scrap_before", 0), r)
    r = c.try_act(h, "lobby", op="upgrade", system="engines", count=1)
    if r.get("ok") is not False:
        c.step("host upgrades its engines in FTL's upgrade screen: one level up, scrap down", r.get("level_after") == r.get("level_before", 0) + 1 and r.get("scrap_after", 0) < r.get("scrap_before", 0), r)

    # L5 the host's check
    def verdict(cl, want):
        me = c.own(cl)
        return c.wait(lambda: all((_lobby(c, x).get("players", {}).get(me) or {}).get("audit") == want for x in (h, g)), 5.0)
    for cl in (h, g):
        me = c.own(cl)
        ok = verdict(cl, "ok")
        ph, pg = _lobby(c, h).get("players", {}).get(me) or {}, _lobby(c, g).get("players", {}).get(me) or {}
        c.step("the host checked %s's ship: ok, and both copies show that verdict" % c.name(cl), ok, {"host": [ph.get("audit"), ph.get("audit_why")], "guest": [pg.get("audit"), pg.get("audit_why")]})
        c.step("... what was spent is what the host accounts for (%s of %d)" % (ph.get("spent"), scrap), ph.get("spent") == ph.get("accounted") and ph.get("spent") == scrap - (ph.get("now") or {}).get("scrap", -1),
               {"spent": ph.get("spent"), "accounted": ph.get("accounted"), "scrap_left": (ph.get("now") or {}).get("scrap")})
    # a ship that was not paid for: scrap out of nowhere on the guest (Lua, not a purchase)
    c.lua(g, "Hyperspace.ships.player:ModifyScrapCount(40, false)")
    ok = verdict(g, "refused")
    c.step("scrap the guest did not have is refused by the host", ok, (_lobby(c, h).get("players", {}).get("1") or {}).get("audit_why"))
    c.try_act(g, "lobby", op="ready", on=True)
    c.sleep(0.8)
    c.step("... READY does not hold on a refused ship, and no fight starts", not _lobby(c, g).get("ready") and not h.info().get("fighting") and not g.info().get("fighting"), [_lobby(c, g).get("ready"), _lobby(c, g).get("note")])
    c.lua(g, "Hyperspace.ships.player:ModifyScrapCount(-40, false)")
    c.step("with the scrap taken back the ship is ok again", verdict(g, "ok"), (_lobby(c, h).get("players", {}).get("1") or {}).get("audit_why"))
    # screenshots of the shop, for a look
    for cl in (h, g):
        try:
            shot = cl.request("capture", timeout=8.0, scale=1)
            c.note("%s: shop screenshot" % c.name(cl), shot.get("path"))
        except GameError as e:
            c.note("%s: no screenshot (%s)" % (c.name(cl), e))

    # L6 READY -> GO -> the fight
    final = {}
    for cl in (h, g):
        final[c.own(cl)] = (_lobby(c, cl).get("players", {}).get(c.own(cl)) or {}).get("now") or {}
    c.progress("READY on both")
    _lobby_act(c, g, "ready", on=True)
    c.sleep(0.5)
    c.step("one READY is not enough: no fight yet", not h.info().get("fighting") and not g.info().get("fighting"), [h.info().get("arena"), g.info().get("arena")])
    _lobby_act(c, h, "ready", on=True)

    def on():
        hi, gi = h.info(), g.info()
        return hi.get("fighting") and gi.get("fighting") and hi.get("roster_done") and gi.get("roster_done") and gi.get("behind_ms", -1) >= 0 and hi.get("fight") and hi.get("fight") == gi.get("fight")
    started = c.wait(on, 25.0, 0.25)
    c.step("both READY: the fight starts on both copies", started, {"host": [h.info().get("arena"), h.info().get("combat")], "guest": [g.info().get("arena"), g.info().get("combat")]})
    if not started:
        raise Blocked("the fight did not start after READY")
    c.expect_log(h, r"lobby: host: both ready and checked - GO for round \d+", "GO")
    c.expect_log(g, r"lobby: guest: GO for round \d+", "GO taken")
    c.sleep(1.0)

    # L7 the final ships, on both copies
    for key in ("0", "1"):
        want = final[key]
        for cl in (h, g):
            ship = c.ship(cl, key)
            who = "%s's copy of ship %s" % (c.name(cl), key)
            c.step("%s has the weapons that were bought / kept (%s)" % (who, ", ".join(w for w in want.get("weapons", []) if w)), [w.get("name") for w in ship.get("weapons", [])] == [w for w in want.get("weapons", []) if w],
                   [w.get("name") for w in ship.get("weapons", [])])
            levels = {str(s.get("type")): s.get("health_max") for s in ship.get("systems", [])}
            c.step("%s has the systems and levels of the shop" % who, levels == want.get("system_levels"), {"fight": levels, "shop": want.get("system_levels")})
            c.step("%s has the reactor of the shop (%s)" % (who, want.get("reactor")), ship.get("reactor", {}).get("max") == want.get("reactor"), ship.get("reactor"))
            c.step("%s has the augments of the shop" % who, (ship.get("augments") or {}) == (want.get("augments") or {}), {"fight": ship.get("augments"), "shop": want.get("augments")})
            crew = _bag(m.get("race") for m in ship.get("crew", []) if m.get("owner") == int(key) and not m.get("drone") and not m.get("dead"))
            c.step("%s has the crew of the shop" % who, crew == _bag(want.get("crew", [])), {"fight": crew, "shop": _bag(want.get("crew", []))})
            c.step("%s has the missiles and drone parts of the shop" % who, ship.get("missiles") == want.get("missiles") and ship.get("drone_parts") == want.get("drone_parts"),
                   {"fight": [ship.get("missiles"), ship.get("drone_parts")], "shop": [want.get("missiles"), want.get("drone_parts")]})
    # L8 the names over the ships
    for cl in (h, g):
        tags = {str(t.get("ship")): t for t in _lobby(c, cl).get("name_tags") or []}
        ok = tags.get("0", {}).get("name") == names[id(h)] and tags.get("1", {}).get("name") == names[id(g)]
        c.step("%s draws '%s' over the host's ship and '%s' over the guest's" % (c.name(cl), names[id(h)], names[id(g)]), ok, tags)
        if ok:
            onscreen = all(0 <= t.get("x", -1) <= 1280 and 0 <= t.get("y", -1) <= 720 for t in tags.values())
            c.step("... both inside the screen, own ship on the left, the opponent's on the right", onscreen and tags[c.own(cl)]["x"] < tags[c.other(cl)]["x"], tags)
        try:
            shot = cl.request("capture", timeout=8.0, scale=1)
            c.note("%s: fight screenshot (name tags)" % c.name(cl), shot.get("path"))
        except GameError as e:
            c.note("%s: no screenshot (%s)" % (c.name(cl), e))
    for cl in (h, g):
        now = (_lobby(c, cl).get("unlocks") or {}).get("real_hash")
        if unlocks_before[id(cl)]:
            c.step("%s: the profile's real unlocks are what they were before the hangar" % c.name(cl), now == unlocks_before[id(cl)], [unlocks_before[id(cl)], now])
    c.check_no_problems()
    c.check_same()

