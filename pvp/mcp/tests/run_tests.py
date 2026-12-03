#!/usr/bin/env python3
"""Offline tests of the FTL PvP test MCP server (no FTL needed).

  1. compare.py on structures in the game's state format: equal states, each
     kind of difference, crew lined up by owner + id, timing tolerance, the
     `sync:` line pairing.
  2. The MCP server itself: started as a process, spoken to over stdio in
     JSON-RPC exactly as the Claude desktop app does, with two fake copies of
     the game behind it (tests/fake_game.py speaks the game's protocol).
  3. Scenarios pass on a pair that is in sync, and FAIL when the fake games
     are told to break the sync in a particular way (FAKE_FAULT).

    python pvp/mcp/tests/run_tests.py
"""
import base64
import copy
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time

HERE = os.path.dirname(os.path.abspath(__file__))
MCP = os.path.dirname(HERE)
sys.path.insert(0, MCP)
sys.path.insert(0, HERE)
import compare as cmp  # noqa: E402

fails = []


def check(cond, what, detail=None):
    print(("ok   " if cond else "FAIL ") + what + ("" if cond or detail is None else "\n       " + str(detail)[:1500]))
    if not cond:
        fails.append(what)
    return cond


# ------------------------------------------------------------------ 1. compare

def test_compare():
    print("== compare / alignment")
    import fake_game as fg
    def state(role):
        ships = {"0": json.loads(json.dumps(fg.make_ship(0, "PLAYER_SHIP_HARD"), default=str)), "1": json.loads(json.dumps(fg.make_ship(1, "PLAYER_SHIP_CIRCLE"), default=str))}
        for k, s in ships.items():
            s["local_id"] = int(k) if role == "HOST" else 1 - int(k)
            s["is_mine"] = s["local_id"] == 0
            for c in s["crew"]:
                c.pop("_arrive", None)
        info = {"role": role, "build": "abc1234", "pvp_version": "0.10.0", "protocol": 20, "data_hash": "AA", "fight": 77, "problems": {"replay": 0}}
        if role == "GUEST":
            info["behind_ms"] = 61
        return {"info": info, "ships": ships, "projectiles": [], "environment": {"asteroids": False}}
    h, g = state("HOST"), state("GUEST")
    r = cmp.compare_states(h, g)
    check(r["equal"] and not r["soft"] and not r["notes"], "identical states: no differences", r)
    # the copies' own ship numbers are opposite; the keys are the host's on both
    check(h["ships"]["1"]["local_id"] == 1 and g["ships"]["1"]["local_id"] == 0 and r["equal"], "ship keys are the host's numbering on both copies (the guest's own ship is '1')")

    def diff(mut, on="g"):
        a, b = copy.deepcopy(h), copy.deepcopy(g)
        mut(b if on == "g" else a)
        return cmp.compare_states(a, b)
    def paths(r, kind="hard"):
        return [x["path"] for x in r[kind]]

    r = diff(lambda s: s["ships"]["1"].__setitem__("hull", 29))
    check(paths(r) == ["ships.1.hull"] and r["hard"][0]["host"] == 30 and r["hard"][0]["guest"] == 29, "hull one off on the guest: one hard difference with both values", r["hard"])
    def sysof(s, key, name):
        return [x for x in s["ships"][key]["systems"] if x["name"] == name][0]
    r = diff(lambda s: sysof(s, "0", "shields").__setitem__("power", 0))
    check(paths(r) == ["ships.0.system[shields].power"], "a system's power: named by system", paths(r))
    r = diff(lambda s: sysof(s, "0", "sensors").__setitem__("manned", True))
    check(paths(r) == ["ships.0.system[sensors].manned"], "sensors manned on one copy only (the 0.8.6 bug) is a hard difference", paths(r))
    r = diff(lambda s: s["ships"]["1"]["crew"][0].__setitem__("at_square", 1))
    check(len(r["hard"]) == 1 and "crew[owner 1 #1 human].at_square" in r["hard"][0]["path"], "a crew member on another square (the 2026-12-02 bug) is a hard difference", paths(r))
    r = diff(lambda s: s["ships"]["1"]["crew"][0].update(room=3, at_square=1, x=999.0))
    check(set(p.rsplit(".", 1)[1] for p in paths(r)) == {"room", "at_square"} and "x" in paths(r, "soft")[0], "... and in another room", r)
    # while the host's crew member walks, where the guest's copy is right now is timing, not a difference
    a, b = copy.deepcopy(h), copy.deepcopy(g)
    a["ships"]["1"]["crew"][0].update(moving=True, room=4, at_square=0, x=240.0)
    b["ships"]["1"]["crew"][0].update(moving=False, room=3, at_square=1, x=205.0)
    r = cmp.compare_states(a, b)
    check(r["equal"] and not r["soft"], "a crew member that is walking on the host is not compared by position", r)
    # crew are lined up by owner + id, not by their place in the list
    a, b = copy.deepcopy(h), copy.deepcopy(g)
    b["ships"]["0"]["crew"].reverse()
    check(cmp.compare_states(a, b)["equal"], "crew in another order on the guest: still lined up by owner and id")
    # a boarder: listed under the ship it is aboard, with its owner
    a, b = copy.deepcopy(h), copy.deepcopy(g)
    boarder = a["ships"]["0"]["crew"].pop(2)
    boarder.update(aboard=1, room=4)
    a["ships"]["1"]["crew"].append(boarder)
    r = cmp.compare_states(a, b)
    check(sorted(paths(r)) == ["ships.0.crew[owner 0 #3 engi]", "ships.1.crew[owner 0 #3 engi]"], "a boarder only the host has aboard: reported for both ships, by owner and id", paths(r))
    b2 = copy.deepcopy(g)
    bb = b2["ships"]["0"]["crew"].pop(2)
    bb.update(aboard=1, room=4)
    b2["ships"]["1"]["crew"].append(bb)
    check(cmp.compare_states(a, b2)["equal"], "... the same boarder on both: equal (owner 0 #3 and owner 1 #3 are different crew)")
    # crew without a number yet: by owner, race and room
    a, b = copy.deepcopy(h), copy.deepcopy(g)
    for s in (a, b):
        for c in s["ships"]["1"]["crew"]:
            c["id"] = None
    b["ships"]["1"]["crew"].reverse()
    check(cmp.compare_states(a, b)["equal"], "crew without ids are paired by owner, race and room")
    r = diff(lambda s: s["ships"]["0"]["weapons"][0].update(powered=True, charge=3.0))
    check(paths(r) == ["ships.0.weapons[0].powered"] and paths(r, "soft") == ["ships.0.weapons[0].charge"], "weapon powered on one side (hard) and its charge far off (soft)", r)
    r = diff(lambda s: s["ships"]["0"]["weapons"][0].update(charge=0.4))
    check(r["equal"] and not r["soft"], "a weapon's charge 0.4 s apart is the guest's delay, not a difference")
    r = diff(lambda s: s["ships"]["0"]["weapons"][0].update(armed=True, aimed=True, target_room=3))
    check(r["equal"] and not r["soft"], "what only one player's screen has (a weapon armed, where it is aimed) is not a difference")
    r = diff(lambda s: s["ships"]["0"].update(rooms_seen=0))
    check(r["equal"], "what each player sees of the other ship is not compared (it is each copy's own view)")
    r = diff(lambda s: s["ships"]["1"]["doors"][1].__setitem__("open", True))
    check(paths(r) == ["ships.1.doors[1].open"], "a door open on one copy", paths(r))
    r = diff(lambda s: s["ships"]["1"].__setitem__("fires", [[3, 4, 1.5]]))
    check(paths(r) == ["ships.1.fires"], "a fire on one copy only", paths(r))
    a, b = copy.deepcopy(h), copy.deepcopy(g)
    a["ships"]["1"]["fires"], b["ships"]["1"]["fires"] = [[3, 4, 1.9], [3, 5, 0.2]], [[3, 5, 0.6], [3, 4, 1.2]]
    check(cmp.compare_states(a, b)["equal"], "the same squares burning (other order, other strength): equal")
    r = diff(lambda s: s["ships"]["1"]["systems"].pop())
    check(paths(r) == ["ships.1.systems"], "a system missing on one copy (Loadout not applied)", paths(r))
    r = diff(lambda s: s["ships"]["1"].__setitem__("augments", {"PALADIN_ARMOR": 1}))
    check(paths(r) == ["ships.1.augments"], "augments differ", paths(r))
    r = diff(lambda s: s["ships"]["1"]["rooms"][2].__setitem__("o2", 40.0))
    check(r["equal"] and paths(r, "soft") == ["ships.1.room[2].o2"], "oxygen far apart is soft", r)
    r = diff(lambda s: s["info"].__setitem__("data_hash", "BB"))
    check(paths(r) == ["info.data_hash"], "different game data", paths(r))
    r = diff(lambda s: s["info"].__setitem__("problems", {"replay": 2}))
    check(r["equal"] and "replay" in r["notes"][0], "the guest's problem counters are passed on as a note", r["notes"])
    r = cmp.compare_states(g, h)
    check(any("expected HOST / GUEST" in n for n in r["notes"]), "states given the wrong way round are noticed")
    # several samples: only what differs every time is hard
    r1 = diff(lambda s: s["ships"]["1"].__setitem__("hull", 29))
    r2 = diff(lambda s: (s["ships"]["1"].__setitem__("hull", 29), s["ships"]["0"]["doors"][0].__setitem__("open", True)))
    p = cmp.persistent([r2, r1, r2])
    check([x["path"] for x in p["hard"]] == ["ships.1.hull"] and p["transient"] == ["ships.0.doors[0].open"] and not p["equal"], "persistent(): a difference in every sample is hard, one seen in passing is listed apart", p)
    check(cmp.persistent([r2, cmp.compare_states(h, g)])["equal"], "persistent(): gone in the last sample = equal")
    # sync lines
    hl = ["[1000][AAAA] sync: host ship 1 hull 0 points = 29", "[1010][AAAA] sync: host ship 0 system 7 manned = 1", "[1020][AAAA] sync: host ship 1 hull 0 points = 28",
          "[1030][AAAA] host: frame self-check ok", "[1040][AAAA] sync: host ship 1 crew 2 human room = 5"]
    gl = ["[1061][BBBB] sync: guest ship 1 hull 0 points = 29", "[1082][BBBB] sync: guest ship 1 hull 0 points = 28", "[1090][BBBB] sync: guest ship 0 door 2 open = 1",
          "[1101][BBBB] sync: guest ship 1 crew 2 human room = 5"]
    r = cmp.pair_sync(hl, gl)
    check(r["paired"] == 3 and r["host_only"] == ["ship 0 system 7 manned = 1"] and r["guest_only"] == ["ship 0 door 2 open = 1"] and r["delay_ms"] == 61, "sync lines: paired in order, the delay, and what each side has alone", r)


# ------------------------------------------------------------------ 2. the MCP server over stdio

class Mcp:
    def __init__(self, ftl_dir, env=None):
        e = dict(os.environ)
        e.update(env or {})
        launch = json.dumps([sys.executable, os.path.join(HERE, "fake_game.py")])
        self.p = subprocess.Popen([sys.executable, os.path.join(MCP, "ftl_pvp_mcp.py"), "--ftl-dir", ftl_dir, "--launch-cmd", launch],
                                  stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, env=e)
        self.id = 0

    def send(self, obj):
        self.p.stdin.write((json.dumps(obj) + "\n").encode())
        self.p.stdin.flush()

    def rpc(self, method, params=None):
        self.id += 1
        msg = {"jsonrpc": "2.0", "id": self.id, "method": method}
        if params is not None:
            msg["params"] = params
        self.send(msg)
        while True:
            line = self.p.stdout.readline()
            if not line:
                raise RuntimeError("the MCP server went away")
            ans = json.loads(line)
            if ans.get("id") == self.id:
                return ans

    def call(self, tool, **args):
        """Calls a tool; returns (decoded JSON or text, isError, raw content)."""
        ans = self.rpc("tools/call", {"name": tool, "arguments": args})
        res = ans["result"]
        txt = "".join(c["text"] for c in res["content"] if c["type"] == "text")
        try:
            val = json.loads(txt)
        except ValueError:
            val = txt
        return val, res.get("isError"), res["content"]

    def wait(self, val):
        """Follows a 'running' answer to its end."""
        while isinstance(val, dict) and val.get("running"):
            val, _, _ = self.call("run_result", run_id=val["run_id"], wait_s=30)
        return val

    def scenario(self, name, **params):
        val, _, _ = self.call("run_scenario", name=name, params=params, wait_s=30)
        return self.wait(val)

    def close(self):
        try:
            self.call("close_all")
        except Exception:  # noqa: BLE001
            pass
        self.p.stdin.close()
        try:
            self.p.wait(5)
        except subprocess.TimeoutExpired:
            self.p.kill()


def test_server():
    print("== MCP server over stdio, against two fake games")
    d = tempfile.mkdtemp(prefix="ftlpvp_")
    with open(os.path.join(d, "pvp_config.txt"), "w") as f:
        f.write("mode=steam\nsteam=SomeFriend\n")   # the player's own config
    m = Mcp(d)
    try:
        r = m.rpc("initialize", {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "test", "version": "0"}})
        check(r["result"]["protocolVersion"] == "2025-06-18" and "tools" in r["result"]["capabilities"] and r["result"]["serverInfo"]["name"] == "ftl-pvp-test", "initialize", r)
        m.send({"jsonrpc": "2.0", "method": "notifications/initialized"})
        check(m.rpc("ping")["result"] == {}, "ping")
        check(m.rpc("initialize", {"protocolVersion": "1999-01-01"})["result"]["protocolVersion"] == "2025-06-18", "an unknown protocol version is answered with one the server speaks")
        tools = {t["name"]: t for t in m.rpc("tools/list")["result"]["tools"]}
        want = ["launch_pair", "close_all", "state", "act", "console", "lua", "screenshot", "log", "compare", "run_scenario", "list_scenarios"]
        check(all(n in tools for n in want), "tools/list has every tool asked for", sorted(tools))
        check(all(t["inputSchema"]["type"] == "object" and t["description"] for t in tools.values()) and tools["act"]["inputSchema"]["required"] == ["copy", "action"], "every tool has a description and an object schema")
        check(m.rpc("nope/nothing")["error"]["code"] == -32601, "an unknown method is a JSON-RPC error")
        m.p.stdin.write(b"this is not json\n"); m.p.stdin.flush()
        check(json.loads(m.p.stdout.readline())["error"]["code"] == -32700, "a line that is not JSON is a parse error, and the server carries on")
        val, err, _ = m.call("state", copy="host")
        check(err and "launch_pair" in val, "a tool before any game runs: an error result that says what to do", val)
        val, err, _ = m.call("act", copy="host")
        check(err and "missing argument" in val, "a missing argument is an error result, not a crash", val)

        val, err, _ = m.call("launch_pair", wait_s=30)
        val = m.wait(val)
        check(not err and val.get("ready") and val["host"]["port"] != val["guest"]["port"] and {val["host"]["port"], val["guest"]["port"]} == {27100, 27101},
              "launch_pair: two copies on their own test ports, HOST and GUEST told apart", val)
        check(val.get("same_build") and val.get("same_game_data") and val["host"]["build"] == "fake0001" and val["host"]["data_hash"] == "00C0FFEE00C0FFEE", "launch_pair reports build and game-data hashes")
        cfg = open(os.path.join(d, "pvp_config.txt")).read()
        check("test_api=1" in cfg and "test_api_port=27100" in cfg and "mode=auto" in cfg, "launch_pair wrote the test config")
        check(open(os.path.join(d, "pvp_config.before_test.txt")).read().startswith("mode=steam"), "... and kept the player's own config aside")
        val2, _, _ = m.call("launch_pair", wait_s=30)
        check(m.wait(val2).get("ready") and len(discover_ports(d)) == 2, "launch_pair again: reports the running pair, starts nothing new")

        val, _, _ = m.call("status")
        check(sorted(c["role"] for c in val["copies"]) == ["GUEST", "HOST"] and all(c["screen"] == "menu" for c in val["copies"]), "status", val)
        val, err, _ = m.call("state", copy="guest", section="info")
        check(not err and val["role"] == "GUEST" and val["my_ship"] == 1 and val["screen"] == "menu", "state(guest, section=info)", val)
        val, err, _ = m.call("console", copy="host", cmd="SYS hacking")
        check(err and "not in a run" in val, "console outside a run: the game's own refusal comes back as an error result", val)
        val, err, _ = m.call("lua", copy="a", code="1+1")
        check(not err and val == [2], "lua(copy a) returns the values", val)

        val, _, _ = m.call("start_fight", wait_s=30)
        val = m.wait(val)
        check(val.get("fight") and val.get("host_ship") == "PLAYER_SHIP_HARD" and "0 hard" in val.get("compare", ""), "start_fight: both in a fight, states agree", val)
        val, err, _ = m.call("state", copy="host")
        hs = val
        check(not err and set(hs) >= {"info", "ships", "projectiles", "environment"} and set(hs["ships"]) == {"0", "1"} and hs["ships"]["0"]["is_mine"], "state(host): both ships, own ship is '0'")
        val, _, _ = m.call("state", copy="guest", section="ships.1")
        check(val["is_mine"] and val["ship"] == 1 and val["local_id"] == 0, "state(guest): its own ship is '1' (host numbering), its own number for it is 0", {k: val[k] for k in ("ship", "local_id", "is_mine")})
        val, _, _ = m.call("state", copy="guest", section="ships.0.crew.0")
        check(val["owner"] == 0 and val["id"] == 1, "state section down to one crew member", val)
        val, err, _ = m.call("state", copy="guest", section="ships.7")
        check(err and "no '7'" in val, "a section that isn't there is an error result")

        # act through the guest: the host performs it, both show it
        val, err, _ = m.call("act", copy="guest", action="power", system="engines", delta=-1)
        check(not err and val["role"] == "GUEST", "act(guest, power engines -1)", val)
        time.sleep(0.5)
        a = [x for x in m.call("state", copy="host", section="ships.1.systems")[0] if x["name"] == "engines"][0]
        b = [x for x in m.call("state", copy="guest", section="ships.1.systems")[0] if x["name"] == "engines"][0]
        check(a["power"] == 0 and b["power"] == 0, "... the bar is gone on both copies", [a["power"], b["power"]])
        val, err, _ = m.call("act", copy="guest", action="warp", x=1)
        check(err and "no action" in val, "an action the game refuses is an error result", val)
        val, err, _ = m.call("act", copy="guest", action="crew_move", crew=99, room=1)
        check(err and "crew" in val, "... as is an order for a crew member that doesn't exist", val)
        val, _, _ = m.call("console", copy="guest", cmd="AUG PALADIN_ARMOR")
        time.sleep(0.4)
        a, _, _ = m.call("state", copy="host", section="ships.1.augments")
        check(a == {"PALADIN_ARMOR": 1}, "console(guest, AUG ...): the host's copy of the guest's ship has it", a)

        val, err, content = m.call("screenshot", copy="host")
        img = [c for c in content if c["type"] == "image"]
        png = base64.b64decode(img[0]["data"]) if img else b""
        ok = bool(img) and img[0]["mimeType"] == "image/png" and png[:8] == b"\x89PNG\r\n\x1a\n"
        if ok:
            import struct, zlib
            w, h = struct.unpack(">II", png[16:24])
            idat = png[png.index(b"IDAT") + 4:png.index(b"IEND") - 8]
            raw = zlib.decompress(idat)
            ok = (w, h) == (64, 36) and len(raw) == (w * 3 + 1) * h and raw[1:4] == bytes([0, 0, 90]) and len(png) < (w * 3 + 1) * h
        check(ok, "screenshot: the game's stored PNG comes back as image content, valid and compressed (%d bytes)" % len(png))

        val, _, _ = m.call("log", copy="host", n=400)
        tags = {l.split("][")[1].split("]")[0] for l in val["lines"]}
        check(len(tags) == 1 and tags == {val["tag"]} and any("this is fight #" in l for l in val["lines"]), "log(host): only the host's own lines of the shared file", tags)
        g, _, _ = m.call("log", copy="guest", n=400, contains="click:")
        check(g["tag"] != val["tag"] and len(g["lines"]) == 1 and "guest: click: system power (6, 1, -1) sent" in g["lines"][0], "log(guest, contains): the guest's click line", g["lines"])
        end = g["end"]
        m.call("act", copy="guest", action="power", system="engines", delta=1)
        time.sleep(0.3)
        g2, _, _ = m.call("log", copy="guest", **{"from": end})
        check(g2["lines"] and all("power = 1" in l or "(6, 1, 1)" in l for l in g2["lines"]), "log(from=end of the last call): only what was written since", g2["lines"])

        val, _, _ = m.call("compare", samples=2, interval_ms=100)
        check(val["equal"] and val["samples"] == 2, "compare: the two fake copies agree", val)

        val, _, _ = m.call("list_scenarios")
        names = [s["name"] for s in val]
        need = ["laser_exchange", "weapon_types", "crew_moves", "sensors_manned", "drones", "hacking", "teleport_boarding", "mind_control", "clone_bay_death", "reaimed_weapons",
                "reduction_armor", "hazards", "link_pause_resume"]
        check(all(n in names for n in need) and all(s["checks"] for s in val), "list_scenarios has every scenario asked for (%d in all)" % len(names), names)

        print("== scenarios on a pair that is in sync")
        for name in ("handshake", "fight_start", "laser_exchange", "crew_moves", "sensors_manned", "guest_clicks", "airlock", "forfeit"):
            r = m.scenario(name)
            check(r.get("status") == "pass", "scenario %s passes (%s steps, %s s)" % (name, len(r.get("steps", [])), r.get("seconds")), {"error": r.get("error"), "failed": [s for s in r.get("steps", []) if s.get("ok") is False]})
        r = m.scenario("reduction_armor", volleys=1)
        check(r.get("status") == "pass", "scenario reduction_armor (console AUG + fire) passes", {"error": r.get("error"), "failed": [s for s in r.get("steps", []) if s.get("ok") is False]})
        r = m.scenario("loadout_change")
        check(r.get("status") == "pass", "scenario loadout_change passes", {"error": r.get("error"), "failed": [s for s in r.get("steps", []) if s.get("ok") is False]})
        r = m.scenario("lobby_shop")
        check(r.get("status") == "pass", "scenario lobby_shop passes (lobby -> names -> scrap -> ships -> shop -> a refused ship -> READY -> fight -> final ships -> name tags; %s steps)" % len(r.get("steps", [])),
              {"error": r.get("error"), "failed": [s for s in r.get("steps", []) if s.get("ok") is False]})
        r = m.scenario("mind_control")
        check(r.get("status") == "blocked" and "mind" in r.get("error", ""), "a scenario whose setup the game refuses is 'blocked', with the reason (here: the fake game has no mind control)", r.get("error"))
        r = m.scenario("fight_start", ship="NO_SUCH_SHIP")
        check(r.get("status") == "blocked" and "NO_SUCH_SHIP" in r.get("error", ""), "an unknown ship blueprint: blocked, and it says which ship the hangar has", r.get("error"))
        r = m.scenario("no_such_scenario")
        check(r.get("status") == "blocked", "an unknown scenario name")
        val, _, _ = m.call("run_scenario", name="crew_moves", wait_s=0.2)
        check(val.get("running") and val.get("run_id"), "a scenario that takes longer than wait_s answers 'running' with a run_id", val)
        r = m.wait(val)
        check(r.get("status") == "pass", "... and run_result returns its result")

        val, _, _ = m.call("close_all")
        time.sleep(0.5)
        check(open(os.path.join(d, "pvp_config.txt")).read().startswith("mode=steam") and not os.path.exists(os.path.join(d, "pvp_config.before_test.txt")),
              "close_all: the player's own pvp_config.txt is back (no test_api line left)", val)
        check(discover_ports(d) == [], "close_all: both copies are gone")
    finally:
        m.close()
        shutil.rmtree(d, ignore_errors=True)


def test_group():
    print("== launch_group / org / org_game / ship_values: four fake copies in an organised game")
    d = tempfile.mkdtemp(prefix="ftlpvp_")
    with open(os.path.join(d, "pvp_config.txt"), "w") as f:
        f.write("mode=auto\nip=10.0.0.9\n")
    m = Mcp(d)
    try:
        m.rpc("initialize", {"protocolVersion": "2025-06-18"})
        tools = {t["name"] for t in m.rpc("tools/list")["result"]["tools"]}
        check({"launch_group", "org", "org_game", "ship_values"} <= tools, "tools/list has launch_group, org, org_game, ship_values", sorted(tools))
        val, err, _ = m.call("launch_group", count=4, settings={"scrap": 200}, wait_s=30)
        val = m.wait(val)
        ports = [c["port"] for c in val.get("copies", [])]
        check(not err and val.get("ready") and val.get("count") == 4 and ports == [27100, 27101, 27102, 27103] and [c["copy"] for c in val["copies"]] == ["a", "b", "c", "d"],
              "launch_group: four copies, test ports 27100 - 27103, named a - d in launch order", val)
        cfg = open(os.path.join(d, "pvp_config.txt")).read()
        check("mode=lobby" in cfg and "lobby_port=27016" in cfg and "test_api=1" in cfg and "scrap=200" in cfg and "port=27015" in cfg, "launch_group wrote one lobby-mode test config for all copies (with the extra settings)", cfg)
        check(all(c["role"] == "NONE" and not c["connected"] for c in val["copies"]), "in lobby mode nothing is connected after the start")
        val2, _, _ = m.call("launch_group", count=4, settings={"scrap": 200}, wait_s=30)
        check(m.wait(val2).get("count") == 4 and len(discover_ports(d)) == 4, "launch_group again: reports the running four, starts nothing new")
        val, err, _ = m.call("state", copy="d", section="info")
        check(not err and val["port"] == 27103, "copy d is the fourth copy", val)
        val, err, _ = m.call("state", copy="e", section="info")
        check(err and "only 4 copies" in val, "copy e: an error that says how many run", val)
        val, err, _ = m.call("org", copy="a", op="host")
        check(not err and val["org"]["role"] == "host" and val["org"]["game"]["phase"] == "lobby" and val["org"]["game"]["settings"]["scrap"] == 200, "org(a, host): a hosts, its view comes back", val)
        val, err, _ = m.call("org", copy="b", op="join", address="127.0.0.1")
        check(not err and val["org"]["my_id"] == 1 and len(val["org"]["game"]["players"]) == 2, "org(b, join, address): b is player 1", val)
        val, err, _ = m.call("org", copy="c", op="start")
        check(err and "not in a game" in val, "an op the game refuses comes back as an error result", val)
        val, err, _ = m.call("org", copy="b", op="leave")
        val, _, _ = m.call("org", copy="a", op="leave")
        check(not val["org"]["in_game"], "leave: back out of the game")
        val, err, _ = m.call("org_game", until="lobby", wait_s=30)
        val = m.wait(val)
        check(not err and val.get("all_ok") and val["stage_reached"] == "lobby" and len(val["players"]) == 4 and len({p["colour_name"] for p in val["players"].values()}) == 4,
              "org_game(until lobby): a hosts, b joins from the list, c and d by address; four players, four colours", val)
        check(any(s.get("found") for s in val["steps"]), "... the step that found the game in the list says what it found", val["steps"])
        val, err, _ = m.call("org_game", until="picked", wait_s=30)
        val = m.wait(val)
        check(not err and val.get("all_ok") and val["stage_reached"] == "picked" and val["game"]["phase"] == "playing" and all(p["pick"] >= 0 for p in val["players"].values()),
              "org_game(until picked): carries on from the lobby - ready, start, the draft, every pick; the scrap formula is checked", val)
        check(len({p["scrap"] for p in val["players"].values()}) > 1 and len(val["round"]["pairings"]) == 2, "... different ships give different starting scrap; two pairings for round 1", val["players"])
        val, err, _ = m.call("org_game", until="nonsense")
        check("until must be" in str(val.get("error")), "org_game with an unknown stage says which stages there are", val)
        val, err, _ = m.call("ship_values", copy="a")
        check(not err and val["count"] == 3 and val["csv"].startswith("ship,class,name,value") and val["highest"][-1] == [2400, "FAKE_SHIP_BIG"] and os.path.exists(os.path.join(d, "pvp_ship_values.csv")),
              "ship_values: the table as csv, saved in the FTL folder, with the extremes", val)
        val, err, _ = m.call("ship_values", copy="a", ship="PLAYER_SHIP_HARD")
        check(not err and val["ships"][0]["value"] == 812, "ship_values(ship): one ship", val)
        # launch_pair after a group: the four are closed, two start in the old direct mode
        val, err, _ = m.call("launch_pair", wait_s=30)
        val = m.wait(val)
        check(not err and val.get("ready") and len(discover_ports(d)) == 2 and "mode=auto" in open(os.path.join(d, "pvp_config.txt")).read(), "launch_pair after a group: the four are closed, two copies in the direct 1v1 mode", val)
        val, _, _ = m.call("close_all")
        time.sleep(0.5)
        check(open(os.path.join(d, "pvp_config.txt")).read().startswith("mode=auto\nip=10.0.0.9") and discover_ports(d) == [], "close_all: every copy gone, the player's own config back", val)
    finally:
        m.close()
        shutil.rmtree(d, ignore_errors=True)


def discover_ports(d):
    return sorted(f for f in os.listdir(d) if f.startswith("pvp_test_api_"))


def test_faults():
    print("== scenarios must FAIL when the sync is broken on purpose")
    cases = [("square", "crew_moves", "same squares"), ("hull", "laser_exchange", "show the same"), ("nofirelog", "laser_exchange", "guest fires its copy"),
             ("dropclick", "guest_clicks", "host's copy follows")]
    for fault, name, expect in cases:
        d = tempfile.mkdtemp(prefix="ftlpvp_")
        m = Mcp(d, {"FAKE_FAULT": fault})
        try:
            m.rpc("initialize", {"protocolVersion": "2025-06-18"})
            val, _, _ = m.call("launch_pair", wait_s=30)
            m.wait(val)
            r = m.scenario(name)
            failed = [s["step"] for s in r.get("steps", []) if s.get("ok") is False]
            check(r.get("status") == "fail" and any(expect in f for f in failed), "fault '%s': scenario %s fails at a step about '%s'" % (fault, name, expect), {"status": r.get("status"), "failed": failed, "error": r.get("error")})
            if fault == "hull":
                val, _, _ = m.call("compare", samples=2, interval_ms=100)
                check(not val["equal"] and [x["path"] for x in val["hard"]] == ["ships.1.hull"], "... and compare names the value: ships.1.hull, host vs guest", val["hard"])
            if fault == "square":
                val, _, _ = m.call("compare", samples=2, interval_ms=100)
                check(not val["equal"] and all("at_square" in x["path"] for x in val["hard"]), "... and compare names the crew member's square", val["hard"])
        finally:
            m.close()
            shutil.rmtree(d, ignore_errors=True)


if __name__ == "__main__":
    test_compare()
    test_server()
    test_group()
    test_faults()
    print("\n%d check(s) failed%s" % (len(fails), ": " + "; ".join(fails) if fails else ""))
    sys.exit(1 if fails else 0)
