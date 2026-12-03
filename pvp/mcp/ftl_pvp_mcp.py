#!/usr/bin/env python3
"""FTL PvP test MCP server.

Runs on the test PC (the one with FTL), started by the Claude desktop app as a
local MCP server (stdio). It starts two copies of FTL with the PvP test
interface on, talks to both directly (pvp/mcp/gameclient.py ->
src/features/pvp/PvpTestApi.cpp) and gives Claude tools to read their state,
press their controls, compare the two screens and run scripted sync tests.

Python 3.8+, standard library only. The MCP stdio protocol (JSON-RPC 2.0, one
message per line) is implemented here; no `mcp` package is needed.

    python ftl_pvp_mcp.py --ftl-dir "C:\\...\\FTL Faster Than Light"

See README.md next to this file.
"""
import argparse
import base64
import hashlib
import json
import os
import socket
import struct
import subprocess
import sys
import threading
import time
import urllib.request
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)

import compare as cmp  # noqa: E402
import scenarios  # noqa: E402
from gameclient import GameClient, GameError, connect_all, discover  # noqa: E402

SERVER_NAME, SERVER_VERSION = "ftl-pvp-test", "1.1.0"
PROTOCOLS = ("2025-06-18", "2025-03-26", "2024-11-05")
TEST_PORT = 27100          # the first copy's test port; the second takes the next
PVP_PORT = 27015
RELAY_PORT = 27016
LOBBY_PORT = 27016         # launch_group: where the first copy hosts an organised game (TCP) and answers the game list (UDP)
MAX_COPIES = 8
LETTERS = "abcdefgh"
START_WAIT_S = 150.0       # a copy opens its test port once FTL has loaded its data (Multiverse: the better part of a minute on a slow disk)
STEAM_APP = "212680"
REPO = "robfulcher321-cloud/FTL-pvp"   # where CI publishes the rolling pvp-latest build (the launcher follows the same)
DEFAULT_DIRS = [
    r"C:\Program Files (x86)\Steam\steamapps\common\FTL Faster Than Light",
    r"C:\Program Files\Steam\steamapps\common\FTL Faster Than Light",
    r"D:\SteamLibrary\steamapps\common\FTL Faster Than Light",
    r"E:\SteamLibrary\steamapps\common\FTL Faster Than Light",
]


def log(*a):
    print("[ftl-pvp-mcp]", *a, file=sys.stderr, flush=True)


class ToolError(Exception):
    pass


# ---------------------------------------------------------------- PNG

def recompress_png(data):
    """The game writes its screenshots uncompressed (no zlib in that code path); pack them before they travel.
    Returns (png bytes, width, height). Anything that isn't the game's simple PNG is passed through."""
    try:
        if data[:8] != b"\x89PNG\r\n\x1a\n":
            return data, 0, 0
        at, idat, ihdr = 8, b"", None
        while at + 8 <= len(data):
            n, kind = struct.unpack(">I4s", data[at:at + 8])
            body = data[at + 8:at + 8 + n]
            if kind == b"IHDR":
                ihdr = body
            elif kind == b"IDAT":
                idat += body
            at += 12 + n
        w, h = struct.unpack(">II", ihdr[:8])
        raw = zlib.decompress(idat)
        def chunk(kind, body):
            return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body) & 0xffffffff)
        return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", ihdr) + chunk(b"IDAT", zlib.compress(raw, 6)) + chunk(b"IEND", b""), w, h
    except Exception as e:  # noqa: BLE001
        log("png recompress failed:", e)
        return data, 0, 0


# ---------------------------------------------------------------- the two copies

class Session:
    def __init__(self, ftl_dir, launch_cmd=None, relay_cmd=None):
        self.ftl_dir = ftl_dir
        self.launch_cmd = launch_cmd          # tests: the command that starts one (fake) copy
        self.relay_cmd = relay_cmd
        self.clients = []
        self.procs = []
        self.relay = None
        self.lock = threading.RLock()
        self.config_backup_made = False
        self.last_launch = {"relay": False, "extra": {}, "lobby": False}

    # ---- config
    def config_path(self):
        return os.path.join(self.ftl_dir, "pvp_config.txt")

    def write_test_config(self, relay=False, extra=None, lobby=False):
        """The test config for two copies on this PC. The player's own pvp_config.txt is kept as
        pvp_config.before_test.txt and put back by close_all."""
        path = self.config_path()
        backup = os.path.join(self.ftl_dir, "pvp_config.before_test.txt")
        if os.path.exists(path) and not os.path.exists(backup):
            with open(path, "rb") as f:
                old = f.read()
            if b"written by the FTL PvP test MCP" not in old:
                with open(backup, "wb") as f:
                    f.write(old)
        lines = ["# written by the FTL PvP test MCP (pvp/mcp) - your own file is pvp_config.before_test.txt; close_all puts it back",
                 "mode=lobby" if lobby else ("mode=relay" if relay else "mode=auto"), "ip=127.0.0.1", "port=%d" % PVP_PORT]
        if lobby:
            # One file for every copy: the copy that hosts a fight takes the first free port from `port` up (never the lobby port).
            lines += ["lobby_port=%d" % LOBBY_PORT]
        if relay:
            lines += ["relay=127.0.0.1:%d" % RELAY_PORT, "room=pvp-test"]
        settings = {"fair_delay": "1", "reconnect_s": "60", "stall_pause_ms": "1500", "hazard": "none", "log_file": "pvp_netlog.txt", "log_pings": "0"}
        settings.update({k: str(v) for k, v in (extra or {}).items()})
        lines += ["%s=%s" % kv for kv in settings.items()]
        lines += ["# the test interface: this PC only, both lines needed", "test_api=1", "test_api_port=%d" % TEST_PORT]
        with open(path, "w", newline="\r\n") as f:
            f.write("\n".join(lines) + "\n")
        self.last_launch = {"relay": relay, "extra": dict(extra or {}), "lobby": lobby}
        return path

    def restore_config(self):
        path = self.config_path()
        backup = os.path.join(self.ftl_dir, "pvp_config.before_test.txt")
        try:
            if os.path.exists(backup):
                os.replace(backup, path)
                return "your own pvp_config.txt is back"
            if os.path.exists(path):
                with open(path, "rb") as f:
                    mine = b"written by the FTL PvP test MCP" in f.read()
                if mine:
                    # There was none before: leave a plain same-PC config without the test lines.
                    with open(path, "w", newline="\r\n") as f:
                        f.write("mode=auto\nip=127.0.0.1\nport=%d\n" % PVP_PORT)
                    return "pvp_config.txt reset to a plain same-PC config (test_api lines removed)"
        except OSError as e:
            return "could not restore pvp_config.txt: %s" % e
        return "pvp_config.txt left as it is"

    # ---- processes
    def relay_start(self, wait_s=90.0):
        """Starts the local relay and waits until its port takes connections. Returns the seconds that took
        (None if it was running already, False if the port never opened). The relay's own output goes to
        pvp_relay_test.log in the FTL folder."""
        if self.relay and self.relay.poll() is None:
            return None
        cmd = self.relay_cmd or [sys.executable, "-u", os.path.join(HERE, "..", "relay", "relay.py"), "--port", str(RELAY_PORT), "--bind", "127.0.0.1"]
        try:
            out = open(os.path.join(self.ftl_dir, "pvp_relay_test.log"), "ab")
            out.write(("\n%s starting %s\n" % (time.strftime("%Y-%m-%d %H:%M:%S"), " ".join(cmd))).encode())
            out.flush()
        except OSError:
            out = subprocess.DEVNULL
        started = time.time()
        self.relay = subprocess.Popen(cmd, stdout=out, stderr=subprocess.STDOUT)
        if self.relay_cmd:
            time.sleep(0.4)
            return round(time.time() - started, 2)
        while time.time() - started < wait_s:
            if self.relay.poll() is not None:
                log("the relay process ended with code %s (see pvp_relay_test.log)" % self.relay.returncode)
                return False
            try:
                socket.create_connection(("127.0.0.1", RELAY_PORT), timeout=1.0).close()
                took = round(time.time() - started, 2)
                log("relay listening after %.2f s" % took)
                return took
            except OSError:
                time.sleep(0.25)
        return False

    def relay_stop(self):
        if self.relay and self.relay.poll() is None:
            self.relay.kill()
            try:
                self.relay.wait(3)
            except subprocess.TimeoutExpired:
                pass
        self.relay = None

    def start_copy(self, via_steam=False):
        if self.launch_cmd:
            p = subprocess.Popen(self.launch_cmd, cwd=self.ftl_dir, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        elif via_steam:
            os.startfile("steam://rungameid/" + STEAM_APP)  # noqa: S606 - Windows only, by request
            return None
        else:
            exe = os.path.join(self.ftl_dir, os.environ.get("FTL_PVP_EXE", "FTLGame.exe"))
            if not os.path.exists(exe):
                raise ToolError("no %s - is --ftl-dir (or FTL_PVP_DIR) the folder FTLGame.exe is in?" % exe)
            p = subprocess.Popen([exe], cwd=self.ftl_dir)
        self.procs.append(p)
        return p

    def refresh(self):
        """Drop copies that are gone, pick up copies that have appeared."""
        with self.lock:
            alive = []
            for c in self.clients:
                try:
                    c.request("info", timeout=2.0)
                    alive.append(c)
                except GameError:
                    c.close()
            ports = {c.port for c in alive}
            for path, info in discover(self.ftl_dir):
                if int(info["port"]) in ports:
                    continue
                c = GameClient(info["port"], info["token"], info.get("pid"), info.get("tag", ""))
                try:
                    c.connect(2.0)
                    alive.append(c)
                except (OSError, GameError, ValueError):
                    c.close()
            alive.sort(key=lambda c: c.port)
            self.clients = alive
            return alive

    def copy(self, which):
        """A copy by its part in the fight ("host", "guest"), by launch order ("a" - "h", 1 - 8) or by test port."""
        clients = self.clients if len(self.clients) >= 2 else self.refresh()
        if not clients:
            raise ToolError("no copy of FTL with the test interface is running (use launch_pair)")
        w = str(which).strip().lower()
        if w in ("host", "guest"):
            for c in clients:
                try:
                    if c.info().get("role") == w.upper():
                        return c
                except GameError:
                    continue
            roles = []
            for c in clients:
                try:
                    roles.append("%d: %s (%s)" % (c.port, c.info().get("role"), c.info().get("status")))
                except GameError as e:
                    roles.append("%d: %s" % (c.port, e))
            raise ToolError("no copy is the %s right now - %s. Before the two copies have connected, name them a / b." % (w.upper(), "; ".join(roles)))
        w = {"first": "a", "second": "b"}.get(w, w)
        idx = LETTERS.find(w) if len(w) == 1 and w in LETTERS else (int(w) - 1 if w.isdigit() and 1 <= int(w) <= MAX_COPIES else -1)
        if idx >= 0:
            if idx >= len(clients):
                raise ToolError("only %d cop%s running (%s)" % (len(clients), "y is" if len(clients) == 1 else "ies are", ", ".join("%s = port %d" % (LETTERS[i], c.port) for i, c in enumerate(clients))))
            return clients[idx]
        for c in clients:
            if str(c.port) == w:
                return c
        raise ToolError("copy must be host, guest, a letter a - %s (launch order) or a test port (running: %s)" % (LETTERS[max(0, len(clients) - 1)], ", ".join(str(c.port) for c in clients)))

    def host(self):
        return self._role("HOST")

    def guest(self):
        return self._role("GUEST")

    def _role(self, role):
        try:
            return self.copy(role)
        except ToolError as e:
            raise GameError(str(e))

    def describe(self):
        out = []
        for i, c in enumerate(self.refresh()):
            try:
                inf = c.info()
                out.append({"copy": LETTERS[i] if i < MAX_COPIES else str(i), "port": c.port, "org": inf.get("org"), "pid": inf.get("pid"), "role": inf.get("role"), "connected": inf.get("connected"),
                            "screen": inf.get("screen"), "build": inf.get("build"), "pvp_version": inf.get("pvp_version"), "data_hash": inf.get("data_hash"),
                            "tag": inf.get("tag"), "status": inf.get("status"), "arena": inf.get("arena"), "combat": inf.get("combat")})
            except GameError as e:
                out.append({"port": c.port, "error": str(e)})
        return out

    def launch_pair(self, restart=False, relay=False, extra=None, via_steam=False, wait_s=45.0, progress=None):
        progress = progress or (lambda t: None)
        with self.lock:
            running = self.refresh()
            wanted = {"relay": bool(relay), "extra": {k: str(v) for k, v in (extra or {}).items()}}
            if len(running) == 2 and not restart and not self.last_launch.get("lobby") and wanted == {"relay": self.last_launch["relay"], "extra": {k: str(v) for k, v in self.last_launch["extra"].items()}}:
                pass
            else:
                if running or self.procs:
                    progress("closing the running copies")
                    self.close_all(restore=False)
                cfg = self.write_test_config(relay, extra)
                progress("wrote %s" % cfg)
                if relay:
                    self.relay_start()
                progress("starting the first copy")
                self.start_copy(via_steam)
                # The first must be listening on its test port (and hosting) before the second starts.
                end = time.time() + wait_s
                while time.time() < end and len(self.refresh()) < 1:
                    time.sleep(0.5)
                if len(self.clients) < 1:
                    raise ToolError("the first copy did not open its test port within %d s. Is this build's Hyperspace.dll in the FTL folder (the launcher updates it), "
                                    "and does FTL start when you run it by hand? Look at FTL_HS.log and pvp_netlog.txt in %s." % (wait_s, self.ftl_dir))
                progress("first copy answers on port %d; starting the second" % self.clients[0].port)
                self.start_copy(False)
                while time.time() < end and len(self.refresh()) < 2:
                    time.sleep(0.5)
                if len(self.clients) < 2:
                    raise ToolError("the second copy did not open its test port within %d s (the first is on %d)" % (wait_s, self.clients[0].port))
            # connected?
            end = time.time() + wait_s
            ready = False
            while time.time() < end:
                try:
                    infos = [c.info() for c in self.clients]
                    if all(i.get("connected") for i in infos) and {i.get("role") for i in infos} == {"HOST", "GUEST"}:
                        ready = True
                        break
                    if any(i.get("phase") == "rejected" for i in infos):
                        break
                except GameError:
                    pass
                time.sleep(0.5)
            d = self.describe()
            out = {"ready": ready, "copies": d, "config": self.config_path()}
            if ready:
                h = [x for x in d if x.get("role") == "HOST"][0]
                g = [x for x in d if x.get("role") == "GUEST"][0]
                out["host"] = {"port": h["port"], "build": h["build"], "data_hash": h["data_hash"]}
                out["guest"] = {"port": g["port"], "build": g["build"], "data_hash": g["data_hash"]}
                out["same_build"] = h["build"] == g["build"]
                out["same_game_data"] = h["data_hash"] == g["data_hash"]
            else:
                out["note"] = "both copies answer but they are not connected to each other yet - see each copy's status; call launch_pair again to keep waiting"
            return out

    def launch_group(self, count=4, restart=False, extra=None, wait_s=START_WAIT_S, progress=None):
        """N copies on this PC for an organised game (mode=lobby: nothing is connected until one hosts and the others join).
        One pvp_config.txt for all: each copy takes the next free test port, and the next free game port when it hosts a fight."""
        progress = progress or (lambda t: None)
        count = max(1, min(MAX_COPIES, int(count)))
        with self.lock:
            running = self.refresh()
            wanted = {k: str(v) for k, v in (extra or {}).items()}
            same = self.last_launch.get("lobby") and wanted == {k: str(v) for k, v in self.last_launch["extra"].items()}
            if restart or (running and (not same or len(running) > count)) or (self.procs and not running):
                progress("closing the running copies")
                self.close_all(restore=False)
                running = []
            if not running:
                progress("wrote %s" % self.write_test_config(False, extra, lobby=True))
            end = time.time() + wait_s
            while len(self.clients) < count:
                n = len(self.clients)
                progress("starting copy %s" % LETTERS[n])
                self.start_copy(False)
                # One at a time: a copy takes the first free test port, and two starting together would race for it.
                while time.time() < end and len(self.refresh()) <= n:
                    time.sleep(0.5)
                if len(self.clients) <= n:
                    raise ToolError("copy %s did not open its test port within %d s (%d running). Is this build's Hyperspace.dll in the FTL folder, and does FTL start by hand? "
                                    "Look at FTL_HS.log and pvp_netlog.txt in %s." % (LETTERS[n], wait_s, n, self.ftl_dir))
                progress("copy %s answers on port %d" % (LETTERS[n], self.clients[-1].port))
            d = self.describe()
            builds = {x.get("build") for x in d}
            hashes = {x.get("data_hash") for x in d}
            # (each copy reads the game data when it starts; hosting / joining waits for that)
            hashed = self.wait_for(lambda: all(c.info().get("data_hash") for c in self.clients), max(5.0, end - time.time()))
            return {"ready": len(d) == count and hashed, "count": len(d), "copies": self.describe(), "config": self.config_path(), "same_build": len(builds) == 1,
                    "same_game_data": len({x.get("data_hash") for x in self.describe()}) == 1 if hashed else len(hashes) == 1,
                    "note": "nothing is connected yet: org(copy a, op host), then org(copy b.., op join) - or org_game for the whole flow"}

    @staticmethod
    def wait_for(cond, seconds, every=0.3):
        end = time.time() + seconds
        while True:
            try:
                if cond():
                    return True
            except GameError:
                pass
            if time.time() >= end:
                return False
            time.sleep(every)

    def org(self, c):
        return c.request("org", timeout=5.0).get("org") or {}

    def org_game(self, until="fight", progress=None, scrap=None, slots=None, draft=True):
        """An organised game with every running copy, driven through the buttons' own functions: lobby -> draft -> picked -> shop -> fight -> result.
        Each stage is only done if the game is not past it, so the tool can be called stage by stage (screenshots in between)."""
        progress = progress or (lambda t: None)
        stages = ["lobby", "draft", "picked", "shop", "fight", "result"]
        if until not in stages:
            raise ToolError("until must be one of %s" % ", ".join(stages))
        cs = list(self.refresh())
        if len(cs) < 2:
            raise ToolError("an organised game needs at least two copies (launch_group)")
        steps, names = [], ["Rob", "Ann", "Cy", "Dee", "Eve", "Finn", "Gus", "Hal"]
        def step(what, ok, detail=None):
            steps.append({"step": what, "ok": bool(ok), **({"detail": detail} if detail is not None and not ok else {})})
            progress(("ok   " if ok else "FAIL ") + what)
            return ok
        def out(stage):
            orgs = [self.org(c) for c in cs]
            game = (orgs[0].get("game") or {})
            brief = {"stage_reached": stage, "all_ok": all(x["ok"] for x in steps), "steps": steps, "game": {k: game.get(k) for k in ("name", "phase", "settings")},
                     "players": {pid: {k: p.get(k) for k in ("name", "colour_name", "ready", "ship", "ship_value", "scrap", "pick", "offers", "wins", "losses")} for pid, p in (game.get("players") or {}).items()},
                     "round": game.get("round"),
                     "copies": [{"copy": LETTERS[i], "port": c.port, "screen": c.info().get("screen"), "org_screen": o.get("screen"), "my_id": o.get("my_id"), "role": o.get("role"), "problem": o.get("problem"),
                                 "fight_link": o.get("fight_link"), "crew_tint": o.get("crew_tint")} for i, (c, o) in enumerate(zip(cs, orgs))]}
            return brief
        host, others = cs[0], cs[1:]
        phase = lambda: (self.org(host).get("game") or {}).get("phase")

        # ---- lobby: a hosts; the others join (the first from the game list, the rest by address); names, colours, ready
        if not self.org(host).get("in_game"):
            host.act("org", op="name", name=names[0])
            host.act("org", op="host")
            step("copy a hosts a game", self.wait_for(lambda: self.org(host).get("role") == "host", 5.0), self.org(host).get("problem"))
            settings = {k: v for k, v in (("scrap", scrap), ("slots", slots if slots else max(2, len(cs))), ("draft", 3 if draft else 0)) if v is not None}
            host.act("org", op="settings", **settings)
        for i, c in enumerate(others, 1):
            if self.org(c).get("in_game"):
                continue
            c.act("org", op="name", name=names[i])
            if i == 1:
                c.act("org", op="list")
                found = self.wait_for(lambda: len((self.org(c).get("list") or {}).get("games") or []) >= 1, 8.0)
                lst = self.org(c).get("list") or {}
                step("copy b finds the game in its list of games (UDP, port %d)" % LOBBY_PORT, found, lst)
                if found:
                    steps[-1]["found"] = [{k: g.get(k) for k in ("name", "host", "address", "port", "players", "slots")} for g in lst.get("games")]
                    steps[-1]["asked"] = lst.get("asked")
                    c.act("org", op="join", game=0)
                else:
                    c.act("org", op="list_close")
                    c.act("org", op="join", address="127.0.0.1:%d" % LOBBY_PORT)
            else:
                c.act("org", op="join", address="127.0.0.1:%d" % LOBBY_PORT)
            step("copy %s is in the game" % LETTERS[i], self.wait_for(lambda: self.org(c).get("in_game"), 10.0), self.org(c).get("problem"))
        if phase() == "lobby":
            step("every copy sees %d players" % len(cs), self.wait_for(lambda: all(len((self.org(c).get("game") or {}).get("players") or {}) == len(cs) for c in cs), 6.0))
            pl = (self.org(host).get("game") or {}).get("players") or {}
            step("every player has a colour of its own", len({p.get("colour") for p in pl.values()}) == len(pl), {k: p.get("colour_name") for k, p in pl.items()})
            if len(others) >= 2:
                # the last copy asks for the host's colour: refused (stays unique); then takes a free one
                last, taken = others[-1], pl.get("0", {}).get("colour")
                before = (self.org(last).get("game") or {}).get("players", {}).get(str(self.org(last).get("my_id")), {}).get("colour")
                last.act("org", op="colour", colour=taken)
                time.sleep(0.6)
                after = (self.org(host).get("game") or {}).get("players", {}).get(str(self.org(last).get("my_id")), {}).get("colour")
                step("asking for a colour somebody has changes nothing", after == before, {"before": before, "after": after, "asked": taken})
            if until == "lobby":
                return out("lobby")
            for c in others:
                c.act("org", op="ready", on=True)
            step("everybody ready: the host can start", self.wait_for(lambda: (self.org(host).get("game") or {}).get("can_start"), 6.0), (self.org(host).get("game") or {}).get("cannot_start_why"))
            # ---- start
            host.act("org", op="start")
            want = "draft" if draft else "playing"
            step("the host starts: every copy is in the %s" % want, self.wait_for(lambda: all((self.org(c).get("game") or {}).get("phase") == want for c in cs), 10.0), [(self.org(c).get("game") or {}).get("phase") for c in cs])
        if until in ("lobby", "draft") or (until == "picked" and not draft):
            return out("draft" if phase() == "draft" else phase())
        # ---- the draft: each copy takes another place of its offer
        if phase() == "draft":
            pl = (self.org(host).get("game") or {}).get("players") or {}
            offered = [o.get("ship") for p in pl.values() for o in p.get("offers") or []]
            step("three ships offered to each player, none twice", len(offered) == 3 * len(pl) and len(set(offered)) == len(offered), offered)
            for i, c in enumerate(cs):
                c.act("org", op="pick", index=i % 3)
            step("everybody picked: round 1 begins on every copy", self.wait_for(lambda: all((self.org(c).get("game") or {}).get("phase") == "playing" for c in cs), 10.0))
            g = self.org(host).get("game") or {}
            base, floor, bad = g.get("settings", {}).get("scrap", 0), g.get("settings", {}).get("scrap_floor", 0), {}
            ref = g.get("settings", {}).get("draft_reference", 0)
            for pid, p in (g.get("players") or {}).items():
                vals = [o["value"] for o in p.get("offers") or []]
                if not vals or p.get("pick", -1) < 0:
                    bad[pid] = "no pick"
                    continue
                limit = (base * 3 + 2) // 4
                d = vals[p["pick"]] - ref
                d = abs(d) // 2 * (1 if d >= 0 else -1)  # 1 scrap per 2 points of value, rounded towards the reference (C++ division)
                want_scrap = max(floor, base - max(-limit, min(limit, d)))
                if p.get("scrap") != want_scrap or p.get("ship") != p["offers"][p["pick"]]["ship"]:
                    bad[pid] = {"scrap": p.get("scrap"), "expected": want_scrap, "values": vals, "pick": p.get("pick")}
            step("starting scrap = %d - (ship value - %d, the median of the whole pool) / 2; limited to +-3/4 of %d, floor %d, for every player" % (base, ref, base, floor), not bad and ref > 0, bad or {"draft_reference": ref})
            same = [json.dumps((self.org(c).get("game") or {}).get("players"), sort_keys=True) for c in cs]
            step("every copy has the same player table (ships, values, scrap, colours)", len(set(same)) == 1)
        if until == "picked":
            return out("picked")
        # ---- the shop: each copy's run starts by itself with the drafted ship (no draft: start one in the hangar)
        if not draft:
            for c in cs:
                if c.info().get("screen") != "game":
                    c.act("lobby", op="start")
        def in_shop(c):
            lob = c.state().get("lobby") or {}
            return c.info().get("screen") == "game" and lob.get("shop_open")
        ok = step("every copy is in its shop (the run started with the drafted ship)", self.wait_for(lambda: all(in_shop(c) or c.info().get("fighting") for c in cs), 60.0, 1.0),
                  [{"screen": c.info().get("screen"), "status": c.info().get("arena")} for c in cs])
        if ok and not any(c.info().get("fighting") for c in cs):
            g = self.org(host).get("game") or {}
            bad = {}
            for c in cs:
                st = c.state()
                me = str(self.org(c).get("my_id"))
                p = (g.get("players") or {}).get(me, {})
                ship = ((st.get("lobby") or {}).get("players") or {}).get(me, {})
                have = (ship.get("base") or {}).get("scrap")
                blueprint = ship.get("ship")
                if have != p.get("scrap") or (p.get("ship") and blueprint != p.get("ship")):
                    bad[me] = {"shop_scrap": have, "organiser_scrap": p.get("scrap"), "ship": blueprint, "drafted": p.get("ship")}
            step("each copy's shop begins with ITS scrap and its drafted ship", not bad, bad)
            first = {str(self.org(c).get("my_id")): (c.state().get("lobby") or {}).get("upgrade_only") for c in cs}
            step("round 1 is the game's first fight: upgrades only, no store (the shop opens after every fight)", all(v is True for v in first.values()), first)
            pairs = (g.get("round") or {}).get("pairings") or []
            step("round 1 is everybody against an AI of its own", all(pr["b"] < 0 for pr in pairs) and len(pairs) == len(cs), pairs)
            if any(pr["b"] >= 0 for pr in pairs):
                links = self.wait_for(lambda: all((self.org(c).get("fight_link") or {}).get("ready") for c in cs if self.org(c).get("my_id") in [x for pr in pairs if pr["b"] >= 0 for x in (pr["a"], pr["b"])]), 30.0, 0.5)
                g = self.org(host).get("game") or {}
                pairs = (g.get("round") or {}).get("pairings") or []
                step("every pair has its fight link up, hosted by the player the organiser named", links, {"pairings": pairs, "links": [self.org(c).get("fight_link") for c in cs]})
                ports = [pr.get("host_port") for pr in pairs if pr["b"] >= 0]
                step("each fight has a port of its own, none the lobby's", len(set(ports)) == len(ports) and all(ports) and LOBBY_PORT not in ports, ports)
        if until == "shop":
            return out("shop")
        # ---- ready -> the fights
        g = self.org(host).get("game") or {}
        pairs = (g.get("round") or {}).get("pairings") or []
        paired = {x for pr in pairs if pr["b"] >= 0 for x in (pr["a"], pr["b"])}
        by_id = {self.org(c).get("my_id"): c for c in cs}
        fighters = [by_id[i] for i in sorted(paired) if i in by_id]
        if not paired:
            # An AI round: everybody READY, then each copy fights an ordinary enemy of its own.
            if not all(((self.org(c).get("game") or {}).get("round") or {}).get("ai_fight") for c in cs):
                for c in cs:
                    c.act("lobby", op="ready", on=True)
                step("everybody READY: GO, and every copy has an AI ship to fight (round 1)",
                     self.wait_for(lambda: all(((self.org(c).get("game") or {}).get("round") or {}).get("ai_fight") for c in cs), 45.0, 0.5),
                     [{"ai_fight": ((self.org(c).get("game") or {}).get("round") or {}).get("ai_fight"), "arena": c.info().get("arena")} for c in cs])
        elif not all(c.info().get("fighting") for c in fighters):
            for c in fighters:
                if not c.info().get("fighting"):
                    c.act("lobby", op="ready", on=True)
            step("everybody READY and checked by the organiser: the fights start (%s)" % ", ".join("%d v %d" % (pr["a"], pr["b"]) for pr in pairs if pr["b"] >= 0),
                 self.wait_for(lambda: all(c.info().get("fighting") and c.info().get("roster_done") for c in fighters), 45.0, 0.5),
                 [{"arena": c.info().get("arena"), "lobby": (c.state().get("lobby") or {}).get("status"), "audit": {k: (v.get("audit"), v.get("audit_why")) for k, v in ((c.state().get("lobby") or {}).get("players") or {}).items()}} for c in fighters])
            time.sleep(1.5)
            tags, tint = {}, {}
            for c in fighters:
                o = self.org(c)
                lob = c.state().get("lobby") or {}
                tags[str(o.get("my_id"))] = [t.get("name") for t in lob.get("name_tags") or []]
                tint[str(o.get("my_id"))] = o.get("crew_tint")
            pl = g.get("players") or {}
            bad = {}
            for pr in pairs:
                if pr["b"] < 0:
                    continue
                for me, opp in ((pr["a"], pr["b"]), (pr["b"], pr["a"])):
                    t = tint.get(str(me)) or {}
                    cols = {x.get("ship"): x for x in t.get("ship_colours") or []}
                    want_me, want_opp = pl[str(me)]["colour_name"], pl[str(opp)]["colour_name"]
                    if tags.get(str(me)) != [pl[str(me)]["name"], pl[str(opp)]["name"]] or not cols.get("own", {}).get("have") or not cols.get("opponent", {}).get("have") or t.get("state") != "found" or not t.get("calls"):
                        bad[str(me)] = {"tags": tags.get(str(me)), "tint": t, "colours": [want_me, want_opp]}
            step("in every fight: both name tags, and the crew outline drawn in the owners' colours on both screens (crew_tint found, calls > 0)", not bad, bad)
        if until == "fight":
            return out("fight")
        # ---- a result: in each pair the fight's host destroys the other ship (test setup, by Lua on the copy that runs the fight);
        # in an AI round every copy destroys its AI ship
        number = (g.get("round") or {}).get("number")
        if not paired:
            for c in cs:
                try:
                    c.lua("local s = Hyperspace.ships.enemy; if s then s:DamageHull(s.ship.hullIntegrity.first + 5, true) end; return 1")
                except GameError as e:
                    step("ending an AI fight by Lua", False, str(e))
            step("every AI fight's result reached the organiser: round 2 begins on every copy",
                 self.wait_for(lambda: all(((self.org(c).get("game") or {}).get("round") or {}).get("number") == number + 1 for c in cs), 40.0, 0.5), (self.org(host).get("game") or {}).get("round"))
            g = self.org(host).get("game") or {}
            won = {pid: (p.get("wins"), p.get("losses"), p.get("scrap"), p.get("missiles")) for pid, p in (g.get("players") or {}).items()}
            step("everybody is recorded as a winner against the AI, with its income and the missiles it has left", all(w[0] == 1 and w[1] == 0 and w[3] is not None and w[3] >= 0 for w in won.values()), won)
            return out("result")
        for pr in pairs:
            if pr["b"] < 0 or pr.get("done"):
                continue
            fh = by_id.get(pr["host"])
            try:
                fh.lua("local s = Hyperspace.ships.enemy; if s then s:DamageHull(s.ship.hullIntegrity.first + 5, true) end; return 1")
            except GameError as e:
                step("ending fight %d v %d by Lua" % (pr["a"], pr["b"]), False, str(e))
        step("every fight's result reached the organiser: the next round begins on every copy",
             self.wait_for(lambda: all(((self.org(c).get("game") or {}).get("round") or {}).get("number") == number + 1 or (self.org(c).get("game") or {}).get("phase") == "over" for c in cs), 40.0, 0.5),
             (self.org(host).get("game") or {}).get("round"))
        g = self.org(host).get("game") or {}
        won = {pid: (p.get("wins"), p.get("losses")) for pid, p in (g.get("players") or {}).items()}
        step("the fight hosts are recorded as winners, once", all(won.get(str(pr["host"]))[0] >= 1 for pr in pairs if pr["b"] >= 0), won)
        return out("result")

    def org_loop(self, progress=None, rounds=4, shop_s=15, fight_s=120, meta_hp=30):
        """A whole organised game to its end with every running copy (from the lobby, or from wherever org_game left it):
        each round's shop (the first: upgrades only), READY, the fights (AI rounds: every copy against its own AI ship;
        player rounds: the pairs), each fight ended by Lua - the copy with the highest id loses every fight, every other
        wins - then the checks: meta HP lost, scrap paid, missiles kept, an upgrade bought in round 1 still on the ship
        later, the loser eliminated, the end of the game with a winner on every copy."""
        progress = progress or (lambda t: None)
        cs = list(self.refresh())
        steps = []
        def step(what, ok, detail=None):
            steps.append({"step": what, "ok": bool(ok), **({"detail": detail} if detail is not None and not ok else {})})
            progress(("ok   " if ok else "FAIL ") + what)
            return ok
        host = cs[0]
        game = lambda c=host: (self.org(c).get("game") or {})
        if game().get("phase") in (None, "lobby"):
            if not self.org(host).get("in_game"):
                self.org_game("lobby", progress, slots=max(2, len(cs)))
            host.act("org", op="settings", rounds=rounds, shop_seconds=shop_s, fight_seconds=fight_s, meta_hp=meta_hp)
            st = game().get("settings") or {}
            step("settings: %d rounds, shop %d s, fight limit %d s, meta HP %d" % (rounds, shop_s, fight_s, meta_hp),
                 st.get("rounds") == rounds and st.get("shop_seconds") == shop_s and st.get("fight_seconds") == fight_s and st.get("meta_hp") == meta_hp, st)
            self.org_game("picked", progress)
        by_id = {self.org(c).get("my_id"): c for c in cs}
        loser = max(by_id)
        upgraded = None
        upgraded_name = None
        bought = None
        seen_rounds = []
        for guard in range(rounds + 2):
            g = game()
            if g.get("phase") != "playing":
                break
            rd = g.get("round") or {}
            n = rd.get("number")
            seen_rounds.append((n, rd.get("kind_name")))
            alive = [i for i, p in ((int(k), v) for k, v in (g.get("players") or {}).items()) if not p.get("eliminated")]
            before = {int(k): v for k, v in (g.get("players") or {}).items()}
            # the shop of this round on every copy still in the game
            ok = self.wait_for(lambda: all((by_id[i].state().get("lobby") or {}).get("shop_open") for i in alive), 60.0, 1.0)
            step("round %d (%s): every player still in the game is in its shop" % (n, rd.get("kind_name")), ok,
                 {i: (by_id[i].state().get("lobby") or {}).get("status") for i in alive})
            me0 = lambda: ((by_id[0].state().get("lobby") or {}).get("players") or {}).get("0") or {}
            if n == 1 and upgraded is None:
                # a system this ship has (not every ship has shields): the first one an upgrade raises
                base_sys = (me0().get("base") or {}).get("systems", {}) or {}
                order = ["shields", "engines", "weapons", "oxygen", "piloting", "sensors", "doors", "medbay", "clonebay", "drones"]
                tried = []
                was = upgraded = 0
                for name in [x for x in order if x in base_sys] + [x for x in base_sys if x not in order]:
                    was = ((me0().get("now") or {}).get("systems", {}) or {}).get(name, 0)
                    try:
                        by_id[0].act("lobby", op="upgrade", system=name)
                    except GameError as e:
                        tried.append("%s: %s" % (name, e))
                        continue
                    time.sleep(1.0)
                    upgraded = ((me0().get("now") or {}).get("systems", {}) or {}).get(name, 0)
                    tried.append("%s %s -> %s" % (name, was, upgraded))
                    if upgraded > was:
                        upgraded_name = name
                        break
                step("round 1: copy a upgrades a system (%s)" % "; ".join(tried), upgraded > was, me0().get("now"))
            if n == 2:
                # the reroll (20 scrap, doubling) and the mixed stock; a look at another player's ship
                lob0 = lambda: by_id[0].state().get("lobby") or {}
                stock = lob0().get("stock") or {}
                kinds = {}
                for it in stock.get("items") or []:
                    kinds[it["kind"]] = kinds.get(it["kind"], 0) + 1
                step("round 2's shop: 12 items, at least 2 weapons and 1 of each other kind (%s)" % kinds,
                     sum(kinds.values()) == 12 and kinds.get("weapon", 0) >= 2 and all(kinds.get(k, 0) >= 1 for k in ("drone", "augment", "crew")), stock)
                scrap0 = (me0().get("now") or {}).get("scrap")
                names0 = [it["name"] for it in stock.get("items") or []]
                try:
                    by_id[0].act("lobby", op="reroll")
                except GameError as e:
                    step("copy a rerolls its shop", False, str(e))
                ok = self.wait_for(lambda: (lob0().get("stock") or {}).get("rerolls_paid") == 1, 10.0, 0.5)
                time.sleep(1.5)
                st2 = lob0().get("stock") or {}
                scrap1 = (me0().get("now") or {}).get("scrap")
                step("the reroll: a new stock, 20 scrap paid (%s -> %s), the next one costs 40" % (scrap0, scrap1),
                     ok and scrap0 is not None and scrap1 == scrap0 - 20 and st2.get("next_reroll_fee") == 40 and [it["name"] for it in st2.get("items") or []] != names0, st2)
                step("the host still accepts copy a's ship after the reroll", self.wait_for(lambda: me0().get("audit") == "ok", 10.0, 0.5), me0().get("audit_why"))
                r = by_id[0].act("lobby", op="inspect")
                step("OTHER SHIPS shows another player's ship", (r or {}).get("inspecting", -1) >= 1, r)
                by_id[0].act("lobby", op="inspect", player=-1)
                # a purchase that must still be on the ship next round: the cheapest weapon of the new stock
                weps = sorted([it for it in (lob0().get("stock") or {}).get("items") or [] if it["kind"] == "weapon"], key=lambda it: it.get("price", 999))
                if weps:
                    try:
                        rb = by_id[0].act("lobby", op="buy", name=weps[0]["name"], kind="weapon")
                        bought = weps[0]["name"]
                        step("copy a buys %s (%s scrap)" % (bought, weps[0].get("price")), (rb or {}).get("scrap_after", 0) < (rb or {}).get("scrap_before", 0), rb)
                    except GameError as e:
                        step("copy a buys a weapon", False, str(e))
                    step("the host accepts copy a's ship with the purchase", self.wait_for(lambda: me0().get("audit") == "ok", 10.0, 0.5), me0().get("audit_why"))
            if n == 3 and bought:
                base = me0().get("base") or {}
                step("round 3: the %s bought in round 2 is still on copy a's ship (weapons or the hold)" % bought,
                     bought in (base.get("weapons") or []) + (base.get("cargo") or []), base)
            if n == 3 and upgraded_name:
                base = me0().get("base") or {}
                step("round 3: the %s level bought in round 1 (%s) is still on copy a's ship (the loadout is put back every round)" % (upgraded_name, upgraded),
                     base.get("systems", {}).get(upgraded_name, 0) >= upgraded, base)
            for i in alive:
                by_id[i].act("lobby", op="ready", on=True)
            step("round %d: everybody READY: GO" % n, self.wait_for(lambda: (game().get("round") or {}).get("fighting"), 40.0, 0.5), game().get("round"))
            pairs = (game().get("round") or {}).get("pairings") or []
            if rd.get("kind_name") == "the tournament":
                # one fight after another: betting (a player out of the fight bets), the fight, the bets paid
                for _ in range(len(pairs) + 1):
                    r2 = game().get("round") or {}
                    if game().get("phase") != "playing" or (r2.get("number") != n):
                        break
                    cur = r2.get("current", -1)
                    if cur < 0:
                        break
                    f = dict(r2["pairings"][cur])
                    if f.get("host", -1) < 0:
                        f["host"] = f["a"]  # a fight against a ghost: the player's own copy runs it
                    step("tournament fight %d: %d v %s - betting is open" % (cur + 1, f["a"], f["b"] if f["b"] >= 0 else "a ghost"), r2.get("betting"), r2)
                    bettors = [i for i in alive if i not in (f["a"], f["b"])]
                    favourite = f["a"] if (f["a"] != loser or f["b"] < 0) else f["b"]
                    if bettors:
                        by_id[bettors[0]].act("org", op="bet", on=favourite, amount=10)
                        time.sleep(0.8)
                        bp = (game().get("players") or {}).get(str(bettors[0])) or {}
                        step("player %d bets 10 scrap on player %d" % (bettors[0], favourite), bp.get("bet_on") == favourite and bp.get("bet_amount") == 10, bp)
                    step("tournament fight %d begins after the betting" % (cur + 1),
                         self.wait_for(lambda: by_id[f["host"]].info().get("fighting") and by_id[f["host"]].info().get("roster_done"), 60.0, 0.5),
                         {"round": game().get("round"), "arena": by_id[f["host"]].info().get("arena")})
                    if bettors:
                        spec = lambda: (((self.org(by_id[bettors[0]]).get("game") or {}).get("round") or {}).get("spectate") or {})
                        step("the player who bet watches the fight by itself", self.wait_for(lambda: spec().get("watching", -1) >= 0, 10.0, 0.5), spec())
                    time.sleep(2.0)
                    who = "player" if f["host"] == loser else "enemy"
                    by_id[f["host"]].lua("local s = Hyperspace.ships.%s; if s then s:DamageHull(s.ship.hullIntegrity.first + 5, true) end; return 1" % who)
                    ok = self.wait_for(lambda: ((game().get("round") or {}).get("pairings") or [{}] * (cur + 1))[cur].get("done") or (game().get("round") or {}).get("number") != n, 60.0, 0.5)
                    step("tournament fight %d's result reached the organiser" % (cur + 1), ok, game().get("round"))
                    if bettors:
                        bp = (game().get("players") or {}).get(str(bettors[0])) or {}
                        step("the bet was settled (result %s)" % bp.get("bet_result"), bp.get("bet_result") is not None, bp)
                ok = self.wait_for(lambda: (game().get("round") or {}).get("number") != n or game().get("phase") != "playing", 60.0, 0.5)
                step("round %d (the tournament) is over" % n, ok, game().get("round"))
                g2 = game()
                after = {int(k): v for k, v in (g2.get("players") or {}).items()}
                if loser in before and not before[loser].get("eliminated"):
                    step("the tournament cost no meta HP", after[loser].get("meta_hp") == before[loser].get("meta_hp"), {"before": before[loser].get("meta_hp"), "after": after[loser].get("meta_hp")})
                continue
            # every fight on screen
            def on(pr):
                c = by_id[pr["a"]]
                if pr["b"] < 0:
                    return ((self.org(c).get("game") or {}).get("round") or {}).get("ai_fight")
                return by_id[pr["host"]].info().get("fighting") and by_id[pr["host"]].info().get("roster_done")
            step("round %d: every fight is on (%s)" % (n, ", ".join("%d v %s" % (pr["a"], "AI" if pr["b"] < 0 else pr["b"]) for pr in pairs)),
                 self.wait_for(lambda: all(on(pr) for pr in pairs), 45.0, 0.5), [{"pair": pr, "arena": by_id[pr["a"]].info().get("arena")} for pr in pairs])
            time.sleep(2.0)
            for pr in pairs:
                if pr["b"] < 0:
                    c, who = by_id[pr["a"]], ("player" if pr["a"] == loser else "enemy")
                else:
                    c = by_id[pr["host"]]
                    who = "player" if pr["host"] == loser else "enemy"
                try:
                    c.lua("local s = Hyperspace.ships.%s; if s then s:DamageHull(s.ship.hullIntegrity.first + 5, true) end; return 1" % who)
                except GameError as e:
                    step("round %d: ending a fight by Lua" % n, False, str(e))
            ok = self.wait_for(lambda: (game().get("round") or {}).get("number") != n or game().get("phase") != "playing", 60.0, 0.5)
            g2 = game()
            step("round %d: every result reached the organiser; %s" % (n, "next round" if g2.get("phase") == "playing" else "the game is " + str(g2.get("phase"))), ok, g2.get("round"))
            after = {int(k): v for k, v in (g2.get("players") or {}).items()}
            if loser in before and not before[loser].get("eliminated"):
                lp = after[loser]
                hurt = rd.get("kind_name") != "the tournament"
                step("round %d: the loser lost meta HP (%s)" % (n, "as the round's damage says" if hurt else "none: the tournament"),
                     (lp.get("meta_hp") < before[loser].get("meta_hp")) == hurt and lp.get("last_damage", 0) == (before[loser].get("meta_hp") - lp.get("meta_hp")),
                     {"before": before[loser].get("meta_hp"), "after": lp.get("meta_hp"), "last_damage": lp.get("last_damage")})
            winners = [i for i in alive if after[i].get("wins", 0) > before.get(i, {}).get("wins", 0)]  # (a pair without the loser still has a loser of its own)
            step("round %d: everybody was paid (income 40 base, +20 a win, streaks)" % n,
                 all(after[i].get("last_income", 0) >= 40 for i in alive) and all(after[i].get("last_income", 0) >= 60 for i in winners),
                 {i: (after[i].get("last_income"), after[i].get("scrap")) for i in alive})
            step("round %d: the missiles each player had left were reported" % n, all(after[i].get("missiles", -1) >= 0 for i in alive), {i: after[i].get("missiles") for i in alive})
        g = game()
        ended = self.wait_for(lambda: all((self.org(c).get("game") or {}).get("phase") == "over" for c in cs), 20.0, 0.5)
        step("the game is over on every copy (%s)" % ", ".join("%s: %s" % x for x in seen_rounds), ended, [(self.org(c).get("game") or {}).get("phase") for c in cs])
        g = game()
        pl = {int(k): v for k, v in (g.get("players") or {}).items()}
        w = g.get("winner")
        step("a winner (place 1) is crowned, and the always-losing player is last", w is not None and w >= 0 and pl.get(w, {}).get("place") == 1 and pl[loser].get("place") == len(pl),
             {i: (p.get("name"), p.get("place"), p.get("meta_hp"), p.get("eliminated")) for i, p in pl.items()})
        step("every copy shows the end of the game (the winner screen)", self.wait_for(lambda: all(self.org(c).get("screen") == "over" for c in cs), 20.0, 1.0),
             [(self.org(c).get("screen"), c.info().get("screen")) for c in cs])
        return {"all_ok": all(x["ok"] for x in steps), "steps": steps, "rounds": seen_rounds, "winner": w,
                "players": {i: {k: p.get(k) for k in ("name", "place", "meta_hp", "wins", "losses", "scrap", "eliminated")} for i, p in pl.items()}}

    def relaunch(self, relay=False, extra=None):
        """Scenarios that need another config (relay, hazard): close both, start both again."""
        res = self.launch_pair(restart=True, relay=relay, extra=extra, wait_s=START_WAIT_S)
        if not res.get("ready"):
            raise scenarios.Blocked("could not relaunch the two copies: %s" % json.dumps(res.get("copies")))
        return res

    def close_all(self, restore=True):
        closed = []
        with self.lock:
            for c in list(self.refresh()):
                try:
                    c.request("quit", timeout=2.0)
                    closed.append(c.port)
                except GameError:
                    pass
                c.close()
            self.clients = []
            time.sleep(1.0)
            pids = [info.get("pid") for _, info in discover(self.ftl_dir)]
            for p in self.procs:
                if p and p.poll() is None:
                    try:
                        p.wait(4)
                    except subprocess.TimeoutExpired:
                        p.kill()
            self.procs = []
            # Copies we did not start ourselves (or that ignored the request), by the pid in their file.
            for pid in pids:
                if not pid:
                    continue
                try:
                    if os.name == "nt":
                        subprocess.run(["taskkill", "/PID", str(pid), "/F"], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=10)
                    else:
                        os.kill(int(pid), 9)
                except (OSError, subprocess.SubprocessError, ValueError):
                    pass
            for path, _ in discover(self.ftl_dir):
                try:
                    os.remove(path)
                except OSError:
                    pass
            self.relay_stop()
            out = {"closed_ports": closed}
            if restore:
                out["config"] = self.restore_config()
            return out


# ---------------------------------------------------------------- background runs (long tools)

class Runs:
    def __init__(self):
        self.runs = {}
        self.next = 1
        self.lock = threading.Lock()

    def start(self, kind, fn):
        with self.lock:
            rid = "%s-%d" % (kind, self.next)
            self.next += 1
            run = {"id": rid, "done": threading.Event(), "result": None, "progress": [], "started": time.time()}
            self.runs[rid] = run
        def work():
            try:
                run["result"] = fn(lambda text: run["progress"].append("%5.1fs %s" % (time.time() - run["started"], text)))
            except (ToolError, GameError, scenarios.Blocked) as e:
                run["result"] = {"error": str(e)}
            except Exception as e:  # noqa: BLE001
                import traceback
                run["result"] = {"error": "%s\n%s" % (e, traceback.format_exc(limit=6))}
            run["done"].set()
        threading.Thread(target=work, daemon=True).start()
        return rid

    def wait(self, rid, wait_s):
        run = self.runs.get(rid)
        if not run:
            raise ToolError("no run '%s'" % rid)
        if run["done"].wait(max(0.0, min(float(wait_s), 50.0))):
            return run["result"]
        return {"running": True, "run_id": rid, "seconds": round(time.time() - run["started"], 1), "progress": run["progress"][-12:],
                "note": "still running - call run_result with this run_id to wait for it"}


# ---------------------------------------------------------------- tools

def tool(name, description, properties=None, required=None):
    def wrap(fn):
        TOOLS[name] = {"fn": fn, "description": description,
                       "schema": {"type": "object", "properties": properties or {}, "required": required or [], "additionalProperties": True}}
        return fn
    return wrap


TOOLS = {}
COPY = {"type": "string", "description": "Which copy: 'host' or 'guest' (their part in the fight, once connected; two copies), or 'a' / 'b' / 'c' / ... (launch order), or a test port."}
SESSION = None
RUNS = Runs()

ACT_HELP = (
    "Press a control of that copy's own ship, through the function the mouse click or hotkey calls (so the guest's go to the host as real orders and the host's wait for the fair delay). "
    "Ship numbers are the host's everywhere: 0 = the host's ship, 1 = the guest's. Rooms, doors, slots and crew ids are the numbers `state` shows. Actions and their arguments:\n"
    "  power     system (name or number), delta (+n / -n) or set (level)    e.g. {action: power, system: shields, delta: -1}\n"
    "  weapon    slot, on (true / false)             power a weapon on / off\n"
    "  fire      slot, ship (target ship), room [, room2 for a beam's direction] [, autofire_toggle: true = Ctrl+click]   powers the weapon if needed, then aims it\n"
    "  aim_clear slot                                 take a weapon's aim away\n"
    "  autofire  on                                   the autofire button\n"
    "  drone     slot, on\n"
    "  door      door [, open]   or   all: true / false (open all / close all)\n"
    "  cloak / battery                                the system's button\n"
    "  crew_move crew (id of one of this copy's own crew), room [, square]   on the ship the crew member is aboard\n"
    "  hack      room or system (on the opponent's ship)   or   pulse: true\n"
    "  mind      ship, room   (or crew + owner: the room that crew member is in)\n"
    "  teleport  mode: send | return, room (on the opponent's ship)\n"
    "  temporal  ship, room, speed: fast | slow       (Hyperspace's temporal system)\n"
    "  ability   crew, index                          a crew ability button\n"
    "  luabox    system, x, y [, key] [, shift]       a script's system-box button (position relative to the box)\n"
    "  lobby     op: name (name) | scrap (value; host only) | hangar [ship] | start [ship] (hangar -> START -> the shop) | ready (on) | open_shop | close_shop | page (page) |\n"
    "            buy (name [, kind: system | weapon | drone | augment | crew | resource] [, count]) | upgrade (system [, count]) | reactor ([count]) | ships_view (all, fresh)\n"
    "            the lobby before a fight; buy / upgrade / reactor press the store box's / upgrade box's own button. state(copy, 'lobby') shows players, stock, store boxes, verdicts.\n"
    "  mouse     x, y [, button: left | right] [, do: click | down | up | move]   raw mouse in game coordinates (1280 x 720). FTL's own buttons want the mouse over them a frame earlier: do=move first, then click\n"
    "  key       key (name, character or SDL number) [, do: press | down | up]   raw key")


def text(obj):
    if isinstance(obj, str):
        return [{"type": "text", "text": obj}]
    s = json.dumps(obj, indent=1, ensure_ascii=False)
    if len(s) > 9000:
        s = json.dumps(obj, separators=(",", ":"), ensure_ascii=False)
    return [{"type": "text", "text": s}]


@tool("launch_pair",
      "Start two copies of FTL on this PC with the PvP test interface on (each on its own test port), wait until both answer and are connected to each other, "
      "and say which is HOST and which is GUEST, with their build and game-data hashes. Writes a test pvp_config.txt (the player's own is kept and put back by close_all). "
      "If two copies are already running it only reports them, unless restart is true. May answer 'running': then call run_result.",
      {"restart": {"type": "boolean", "description": "Close running copies and start fresh."},
       "relay": {"type": "boolean", "description": "Connect the two through a local relay.py (needed for the connection-loss scenarios)."},
       "hazard": {"type": "string", "description": "The arena's environment: none (default), asteroids, sun, pulsar, nebula, storm."},
       "via_steam": {"type": "boolean", "description": "Start the first copy through Steam (steam://rungameid) instead of running FTLGame.exe directly."},
       "wait_s": {"type": "number", "description": "How long to wait in this call (default 40; the work goes on in the background)."},
       "ftl_dir": {"type": "string", "description": "Use another FTL folder from now on (e.g. a test install made by the player installer); running copies are closed and their config put back first. Omit to keep the current one (status shows it)."}})
def t_launch_pair(a):
    new_dir = (a.get("ftl_dir") or "").strip().strip('"')
    if new_dir and os.path.abspath(new_dir) != SESSION.ftl_dir:
        if not os.path.isfile(os.path.join(new_dir, "FTLGame.exe")):
            raise ToolError("no FTLGame.exe in %s" % new_dir)
        SESSION.close_all(restore=True)
        SESSION.ftl_dir = os.path.abspath(new_dir)
        SESSION.config_backup_made = False
        log("FTL folder is now", SESSION.ftl_dir)
    extra = {"hazard": a["hazard"]} if a.get("hazard") and a["hazard"] != "none" else None
    rid = RUNS.start("launch", lambda progress: SESSION.launch_pair(bool(a.get("restart")), bool(a.get("relay")), extra, bool(a.get("via_steam")), START_WAIT_S, progress))
    return text(RUNS.wait(rid, a.get("wait_s", 40)))


@tool("launch_group",
      "Start N copies of FTL on this PC (default 4, up to 8) for an ORGANISED game: mode=lobby, so nothing is connected until one copy hosts and the others join. "
      "Each copy takes the next free test port (27100, 27101, ...) and is named a, b, c, ... in launch order; state / act / screenshot / log take those letters. "
      "Then: org(copy, op, ...) for single steps or org_game(until) for the whole flow. Copies already running in this mode are kept (more are added up to count). May answer 'running': then call run_result.",
      {"count": {"type": "integer", "description": "How many copies (2 - 8, default 4)."},
       "restart": {"type": "boolean", "description": "Close running copies and start fresh."},
       "settings": {"type": "object", "description": "Extra pvp_config.txt lines, e.g. {\"scrap\": 200, \"slots\": 4, \"draft\": 3, \"shop_seed\": 7}."},
       "wait_s": {"type": "number", "description": "How long to wait in this call (default 60; the work goes on in the background)."}})
def t_launch_group(a):
    rid = RUNS.start("launch", lambda progress: SESSION.launch_group(int(a.get("count") or 4), bool(a.get("restart")), a.get("settings") or None, START_WAIT_S * 2, progress))
    return text(RUNS.wait(rid, a.get("wait_s", 60)))


ORG_HELP = (
    "One step of an organised game on one copy, through the function its menu button calls, then that copy's view of the game (role, screen, players, round). ops:\n"
    "  host                      HOST GAME\n"
    "  list / list_close         JOIN GAME (the list of games found on the network) / BACK\n"
    "  join                      game: n (the n-th row of the list)   or   address: \"ip[:port]\" (JOIN BY ADDRESS)\n"
    "  name (name) / colour (colour: 0 - 7) / ready (on)\n"
    "  settings                  slots, rounds, scrap, draft (3 / 0) - the host only\n"
    "  kick (player) / start / back (results -> lobby) - the host only\n"
    "  pick (index: 0 - 2)       take a ship in the draft\n"
    "  leave                     LEAVE / CLOSE GAME\n"
    "  state                     nothing is pressed: only the view")


@tool("org", ORG_HELP, {"copy": COPY, "op": {"type": "string"}}, ["copy", "op"])
def t_org(a):
    c = SESSION.copy(a["copy"])
    res = None
    if a["op"] != "state":
        res = c.act("org", **{k: v for k, v in a.items() if k not in ("copy",)})
        time.sleep(0.4)
    o = SESSION.org(c)
    if not a.get("full"):
        o.pop("buttons", None)
    return text({"did": res, "org": o})


@tool("org_game",
      "Run an organised game with every running copy (launch_group first), stage by stage, with checks: lobby (a hosts, b joins from the game list, the rest by address; names, unique colours) -> "
      "draft (ready, the host starts) -> picked (everybody takes a ship; the balanced scrap is checked) -> shop (each run starts with the drafted ship and its own scrap; the fight links come up) -> "
      "fight (READY, the fights start; name tags and crew outline colours) -> result (each fight is ended by Lua; the organiser has the results). "
      "Stops after `until`; call again with a later stage to carry on (take screenshots in between). May answer 'running': then call run_result.",
      {"until": {"type": "string", "description": "lobby | draft | picked | shop | fight | result (default fight)"},
       "scrap": {"type": "integer", "description": "The host's starting scrap setting."}, "slots": {"type": "integer"},
       "draft": {"type": "boolean", "description": "false: no draft (everybody starts the hangar's ship)."},
       "wait_s": {"type": "number"}})
def t_org_game(a):
    rid = RUNS.start("org", lambda progress: SESSION.org_game(a.get("until") or "fight", progress, a.get("scrap"), a.get("slots"), a.get("draft") is not False))
    return text(RUNS.wait(rid, a.get("wait_s", 50)))


@tool("org_loop",
      "A whole organised game to its end with every running copy (launch_group first): lobby, draft, then every round - the shop (round 1: upgrades only), READY, "
      "the fights (AI rounds: each copy against an ordinary enemy of its own; player rounds: the pairs), each fight ended by Lua (the copy with the highest id loses every fight) - "
      "with checks of meta HP, scrap, missiles, elimination, and the end of the game with its winner on every copy. May answer 'running': then call run_result.",
      {"rounds": {"type": "integer", "description": "default 4: AI, players, AI, tournament"}, "shop_s": {"type": "integer"}, "fight_s": {"type": "integer"},
       "meta_hp": {"type": "integer", "description": "default 30: one loss to the AI and one to a player eliminate"}, "wait_s": {"type": "number"}})
def t_org_loop(a):
    rid = RUNS.start("loop", lambda progress: SESSION.org_loop(progress, a.get("rounds") or 4, a.get("shop_s") or 15, a.get("fight_s") or 120, a.get("meta_hp") or 30))
    return text(RUNS.wait(rid, a.get("wait_s", 50)))


@tool("ship_values",
      "What every ship the hangar offers is worth (the draft's ship value: weapons, drones, augments, systems, reactor, crew, hull, consumables at the game's own store prices), from one running copy. "
      "Saves the table as pvp_ship_values.csv in the FTL folder and returns it (csv) with the lowest / highest ships and a few known ships; ship=<blueprint> gives one ship with the parts of the sum.",
      {"copy": COPY, "ship": {"type": "string"}, "csv": {"type": "boolean", "description": "false: only the summary, not the whole table."}}, ["copy"])
def t_ship_values(a):
    c = SESSION.copy(a["copy"])
    if a.get("ship"):
        return text(c.request("ship_values", timeout=30.0, ship=a["ship"], format="json"))
    ans = c.request("ship_values", timeout=30.0, format="csv")
    csv_text = ans.get("csv") or ""
    path = os.path.join(SESSION.ftl_dir, "pvp_ship_values.csv")
    with open(path, "w", newline="\n") as f:
        f.write(csv_text)
    rows = [r.split(",") for r in csv_text.strip().split("\n")[1:] if r]
    vals = sorted(((int(r[3]), r[0]) for r in rows if len(r) > 3))
    n = len(vals)
    mean = sum(v for v, _ in vals) / n if n else 0
    sd = (sum((v - mean) ** 2 for v, _ in vals) / n) ** 0.5 if n else 0
    out = {"count": ans.get("count"), "file": path, "mean": round(mean), "sd": round(sd), "median": vals[n // 2][0] if n else None, "lowest": vals[:8], "highest": vals[-8:],
           "outliers_beyond_2sd": [(v, s) for v, s in vals if abs(v - mean) > 2 * sd]}
    if a.get("csv") is not False:
        out["csv"] = csv_text
    return text(out)


def fetch(url, accept=None, timeout=60):
    req = urllib.request.Request(url, headers={"User-Agent": "ftl-pvp-test-mcp", "Cache-Control": "no-cache", **({"Accept": accept} if accept else {})})
    with urllib.request.urlopen(req, timeout=timeout) as r:  # noqa: S310 - fixed https GitHub addresses
        return r.read()


def update_build(ftl_dir, repo=REPO):
    """What the launcher's update step does for the 'latest' channel: the newest Hyperspace.dll of the pvp branch, checked against its sha256."""
    if discover(ftl_dir) or SESSION.refresh():
        raise ToolError("FTL is running - close_all first (the DLL can't be replaced while the game has it open)")
    # Through the API by asset id: the plain download link kept serving the previous build for minutes after a new one.
    rel = json.loads(fetch("https://api.github.com/repos/%s/releases/tags/pvp-latest?t=%d" % (repo, int(time.time()))).decode("utf-8"))
    assets = {a["name"]: a["url"] for a in rel.get("assets", [])}
    for need in ("version.txt", "Hyperspace.dll", "Hyperspace.dll.sha256"):
        if need not in assets:
            raise ToolError("the pvp-latest release has no %s yet (a build may be running: try again in a few minutes)" % need)
    remote = fetch(assets["version.txt"], "application/octet-stream").decode("ascii", "replace").strip()
    build_file = os.path.join(ftl_dir, "pvp_build.txt")
    local = open(build_file).read().strip() if os.path.exists(build_file) else ""
    out = {"release": rel.get("name"), "published": rel.get("published_at"), "build": remote, "had": local or "unknown"}
    if remote and remote == local:
        out["updated"] = False
        return out
    dll = fetch(assets["Hyperspace.dll"], "application/octet-stream", 180)
    want = fetch(assets["Hyperspace.dll.sha256"], "application/octet-stream").decode("ascii", "replace").strip().lower()
    got = hashlib.sha256(dll).hexdigest()
    if got != want:
        raise ToolError("download check failed (sha256 %s, the release says %s) - nothing was changed" % (got, want))
    target = os.path.join(ftl_dir, "Hyperspace.dll")
    if os.path.exists(target):
        with open(target, "rb") as f, open(target + ".previous", "wb") as g:
            g.write(f.read())
    tmp = target + ".new"
    with open(tmp, "wb") as f:
        f.write(dll)
    os.replace(tmp, target)
    with open(build_file, "w") as f:
        f.write(remote)
    out.update({"updated": True, "bytes": len(dll), "sha256": got, "notes": (rel.get("body") or "")[:600]})
    return out


@tool("update_build", "Install the newest PvP test build (the rolling pvp-latest release CI makes from every push to the pvp branch) into the FTL folder, as the launcher does: "
                      "downloads Hyperspace.dll, checks its sha256, keeps the old one as Hyperspace.dll.previous. Both copies must be closed. Says which build is installed either way.")
def t_update_build(a):
    return text(update_build(SESSION.ftl_dir))


@tool("close_all", "Close every copy of FTL the test started (and the local relay if one runs) and put the player's own pvp_config.txt back.",
      {"keep_config": {"type": "boolean", "description": "Leave the test pvp_config.txt in place."}})
def t_close_all(a):
    return text(SESSION.close_all(restore=not a.get("keep_config")))


@tool("status", "The copies that are running: test port, part (HOST / GUEST), screen (menu / hangar / game), build, connection and fight status lines.")
def t_status(a):
    return text({"copies": SESSION.describe(), "ftl_dir": SESSION.ftl_dir})


@tool("state",
      "The state of one copy: PvP info (role, build, game-data hash, fight number, buffer / jitter, problem counters, status lines) and both ships in the host's numbering "
      "(hull, shields, reactor, systems with power / health / manned / hack / ion, rooms with oxygen and whether this player sees them, crew with id / race / room / square / hp / task / mind control / ship aboard, "
      "weapons with charge / power / autofire / aim, drones, doors, fires, breaches, cloak, battery, hacking, mind, teleporter, clone bay, temporal, augments), projectiles in space, environment. "
      "`section` narrows it, e.g. 'info', 'ships.0.crew', 'ships.1.weapons', 'projectiles'.",
      {"copy": COPY, "section": {"type": "string", "description": "A dotted path into the state to return only that part."}}, ["copy"])
def t_state(a):
    st = SESSION.copy(a["copy"]).state()
    st.pop("id", None)
    for part in [p for p in str(a.get("section") or "").split(".") if p]:
        if isinstance(st, list):
            st = st[int(part)]
        elif isinstance(st, dict) and part in st:
            st = st[part]
        else:
            raise ToolError("no '%s' in that part of the state (keys: %s)" % (part, list(st)[:30] if isinstance(st, dict) else "a list"))
    return text(st)


@tool("act", ACT_HELP, {"copy": COPY, "action": {"type": "string"}}, ["copy", "action"])
def t_act(a):
    args = {k: v for k, v in a.items() if k not in ("copy", "action")}
    return text(SESSION.copy(a["copy"]).act(a["action"], **args))


@tool("console", "Run a console command in one copy, as typed into Hyperspace's console in a run (test setup): SYS <system>, WEAPON <blueprint>, DRONE <blueprint>, AUG <name>, CREW <race>, "
                 "DAMAGESYS <system>, KILL, ... It changes that copy's own ship; the opponent's copy follows through the Loadout message.",
      {"copy": COPY, "cmd": {"type": "string"}}, ["copy", "cmd"])
def t_console(a):
    return text(SESSION.copy(a["copy"]).console(a["cmd"]))


@tool("lua", "Run Lua in one copy's Hyperspace Lua state and return what it returns (test setup and inspection). An expression gives its value. "
             "The HOST runs the real fight: to change the fight (damage, charge, kill) run it on the host; on the guest it only changes that copy's picture until the next frame.",
      {"copy": COPY, "code": {"type": "string"}}, ["copy", "code"])
def t_lua(a):
    return text(SESSION.copy(a["copy"]).lua(a["code"]).get("results"))


@tool("screenshot", "A screenshot of one copy, read from the game's own frame (not the desktop): works when the window is covered or behind another. Returned as an image.",
      {"copy": COPY, "scale": {"type": "integer", "description": "1 = full size (1280 x 720), 2 = half size (default 1)."},
       "flip": {"type": "boolean", "description": "Turn the picture upside down (if screenshots come out that way on this PC)."}}, ["copy"])
def t_screenshot(a):
    c = SESSION.copy(a["copy"])
    scale = int(a.get("scale") or 1)
    for attempt in range(2):
        ans = c.request("capture", timeout=8.0, scale=scale, flip=True if a.get("flip") else None)
        with open(ans["path"], "rb") as f:
            png, w, h = recompress_png(f.read())
        if len(png) <= 900000 or scale >= 4:
            break
        scale *= 2  # too big to hand over: take it smaller
    note = "%s copy (port %d), %s screen, %d x %d, file %s" % (a["copy"], c.port, ans.get("screen"), ans.get("width"), ans.get("height"), ans.get("path"))
    return [{"type": "image", "data": base64.b64encode(png).decode("ascii"), "mimeType": "image/png"}, {"type": "text", "text": note}]


@tool("log", "The last lines one copy wrote to pvp_netlog.txt (both copies write to the same file; this returns only that copy's). "
             "`contains` keeps lines with that text; `from` (a byte position, the `end` of an earlier call) returns only what was written since.",
      {"copy": COPY, "n": {"type": "integer", "description": "How many lines (default 80)."}, "contains": {"type": "string"}, "from": {"type": "integer"}}, ["copy"])
def t_log(a):
    ans = SESSION.copy(a["copy"]).log(n=int(a.get("n") or 80), contains=a.get("contains"), **({"from": a["from"]} if a.get("from") is not None else {}))
    return text({"tag": ans.get("tag"), "end": ans.get("end"), "matched": ans.get("matched"), "lines": ans.get("lines")})


@tool("compare", "Take the state of both copies and report what differs between the two screens. Ships, crew (by owner and id), weapons, drones, doors and systems are lined up in the host's numbering. "
                 "'hard' differences are values that must be equal (hull, power, health, who is where, on which square, what is open / on / dead); 'soft' are values that move with time, beyond a tolerance for the guest's delay. "
                 "Several samples are taken; only what differs in all of them is reported as hard (the rest is listed as seen in passing).",
      {"samples": {"type": "integer", "description": "How many samples (default 3)."}, "interval_ms": {"type": "integer", "description": "Time between samples (default 300)."}})
def t_compare(a):
    h, g = SESSION.copy("host"), SESSION.copy("guest")
    n = max(1, min(10, int(a.get("samples") or 3)))
    results = []
    for i in range(n):
        results.append(cmp.compare_states(h.state(), g.state()))
        if i + 1 < n:
            time.sleep(max(50, int(a.get("interval_ms") or 300)) / 1000.0)
    return text(cmp.persistent(results))


@tool("start_fight", "Both copies start a new run (optionally with a ship blueprint each, e.g. PLAYER_SHIP_HARD, PLAYER_SHIP_HARD_2 for layout B), which starts a fight; waits until the guest shows the host's frames. "
                     "May answer 'running': then call run_result.",
      {"ship_host": {"type": "string"}, "ship_guest": {"type": "string"}, "wait_s": {"type": "number"}})
def t_start_fight(a):
    def work(progress):
        c = scenarios.Ctx(SESSION, {}, progress)
        hs, gs = c.start_fight(a.get("ship_host") or "", a.get("ship_guest") or "")
        return {"fight": hs["info"].get("fight"), "host_ship": hs["ships"]["0"]["blueprint"], "guest_ship": hs["ships"]["1"]["blueprint"],
                "guest_behind_ms": gs["info"].get("behind_ms"), "compare": cmp.compare_states(hs, gs)["summary"]}
    return text(RUNS.wait(RUNS.start("fight", work), a.get("wait_s", 40)))


@tool("list_scenarios", "The scripted sync tests run_scenario knows, with what each checks and which rows of DESIGN.md's checklist it covers.")
def t_list_scenarios(a):
    return text([{"name": n, "checks": s["summary"], "checklist": s["checklist"]} for n, s in scenarios.SCENARIOS.items()])


@tool("run_scenario", "Run one scripted sync test on the two running copies. It starts a fresh fight, sets up what it needs (console / Lua), presses the controls through the real click paths, "
                      "and checks three things: the two copies' states agree, the log lines DESIGN.md expects are there, and each of the host's `sync:` lines has its twin in the guest's log. "
                      "Result: pass, fail (with the evidence) or blocked (the setup could not be made - says nothing about the sync). 'all' runs every scenario that needs no relaunch. "
                      "May answer 'running': then call run_result.",
      {"name": {"type": "string"}, "params": {"type": "object", "description": "Scenario parameters, e.g. {\"ship\": \"PLAYER_SHIP_HARD\"}, {\"weapons\": [\"LASER_BURST_2\"]}, {\"hazard\": \"sun\"}."},
       "wait_s": {"type": "number", "description": "How long to wait in this call (default 40)."}}, ["name"])
def t_run_scenario(a):
    name, params = a["name"], a.get("params") or {}
    def work(progress):
        if name == "all":
            out = []
            for n in scenarios.SCENARIOS:
                if n in ("link_pause_resume", "link_timeout", "hazards"):
                    continue
                progress("scenario " + n)
                r = scenarios.run(SESSION, n, params, progress)
                out.append({"name": n, "status": r["status"], "seconds": r["seconds"], "failed_steps": r.get("failed_steps"), "error": r.get("error")})
            return {"results": out, "passed": sum(1 for r in out if r["status"] == "pass"), "failed": sum(1 for r in out if r["status"] == "fail"),
                    "blocked": sum(1 for r in out if r["status"] == "blocked")}
        return scenarios.run(SESSION, name, params, progress)
    return text(RUNS.wait(RUNS.start("scenario", work), a.get("wait_s", 40)))


@tool("run_result", "Wait for (or fetch) the result of a launch_pair / start_fight / run_scenario that answered 'running'.",
      {"run_id": {"type": "string"}, "wait_s": {"type": "number", "description": "How long to wait in this call (default 40)."}}, ["run_id"])
def t_run_result(a):
    return text(RUNS.wait(a["run_id"], a.get("wait_s", 40)))


# ---------------------------------------------------------------- MCP over stdio (JSON-RPC 2.0, one message per line)

class Stdio:
    def __init__(self, rfile, wfile):
        self.rfile, self.wfile = rfile, wfile
        self.wlock = threading.Lock()

    def send(self, msg):
        data = (json.dumps(msg, separators=(",", ":"), ensure_ascii=False) + "\n").encode("utf-8")
        with self.wlock:
            self.wfile.write(data)
            self.wfile.flush()

    def result(self, rid, result):
        self.send({"jsonrpc": "2.0", "id": rid, "result": result})

    def error(self, rid, code, message):
        self.send({"jsonrpc": "2.0", "id": rid, "error": {"code": code, "message": message}})


def call_tool(io, rid, params):
    name = params.get("name")
    args = params.get("arguments") or {}
    t = TOOLS.get(name)
    if not t:
        io.error(rid, -32602, "Unknown tool: %s" % name)
        return
    try:
        missing = [k for k in t["schema"]["required"] if k not in args]
        if missing:
            raise ToolError("missing argument(s): %s" % ", ".join(missing))
        io.result(rid, {"content": t["fn"](args), "isError": False})
    except (ToolError, GameError, scenarios.Blocked) as e:
        io.result(rid, {"content": [{"type": "text", "text": "Error: %s" % e}], "isError": True})
    except Exception as e:  # noqa: BLE001 - a tool must never take the server down
        import traceback
        log(traceback.format_exc())
        io.result(rid, {"content": [{"type": "text", "text": "Error: %s: %s" % (type(e).__name__, e)}], "isError": True})


def serve(io):
    while True:
        line = io.rfile.readline()
        if not line:
            break
        line = line.strip()
        if not line:
            continue
        try:
            msg = json.loads(line.decode("utf-8"))
        except ValueError:
            io.error(None, -32700, "Parse error")
            continue
        if isinstance(msg, list):
            io.error(None, -32600, "Batches are not supported")
            continue
        method, rid, params = msg.get("method"), msg.get("id"), msg.get("params") or {}
        if method is None:
            continue  # a response to something we never asked
        if rid is None:
            continue  # notifications (initialized, cancelled ...): nothing to do
        if method == "initialize":
            want = params.get("protocolVersion")
            io.result(rid, {"protocolVersion": want if want in PROTOCOLS else PROTOCOLS[0], "capabilities": {"tools": {"listChanged": False}},
                            "serverInfo": {"name": SERVER_NAME, "version": SERVER_VERSION},
                            "instructions": "Tests the FTL PvP mod's sync by talking to two copies of the game directly. Start with launch_pair, then run_scenario (list_scenarios names them) "
                                            "or state / act / compare / log / screenshot by hand. Ship numbers are the host's: 0 = the host's ship, 1 = the guest's. Finish with close_all."})
        elif method == "ping":
            io.result(rid, {})
        elif method == "tools/list":
            io.result(rid, {"tools": [{"name": n, "description": t["description"], "inputSchema": t["schema"]} for n, t in TOOLS.items()]})
        elif method == "tools/call":
            # On its own thread: a long tool must not stop the server answering pings.
            threading.Thread(target=call_tool, args=(io, rid, params), daemon=True).start()
        elif method in ("resources/list", "prompts/list", "resources/templates/list"):
            io.result(rid, {method.split("/")[0]: []} if method != "resources/templates/list" else {"resourceTemplates": []})
        else:
            io.error(rid, -32601, "Method not found: %s" % method)


def main():
    global SESSION
    ap = argparse.ArgumentParser(description="FTL PvP test MCP server (stdio)")
    ap.add_argument("--ftl-dir", default=os.environ.get("FTL_PVP_DIR", ""), help="the folder FTLGame.exe is in")
    ap.add_argument("--launch-cmd", default=os.environ.get("FTL_PVP_LAUNCH_CMD", ""), help="(tests) JSON list: the command that starts one copy")
    args = ap.parse_args()
    ftl_dir = args.ftl_dir
    if not ftl_dir:
        for d in DEFAULT_DIRS:
            if os.path.exists(os.path.join(d, "FTLGame.exe")):
                ftl_dir = d
                break
    if not ftl_dir:
        ftl_dir = os.getcwd()
        log("no --ftl-dir given and FTL not found in the usual Steam folders; using", ftl_dir)
    SESSION = Session(os.path.abspath(ftl_dir), json.loads(args.launch_cmd) if args.launch_cmd else None)
    log("serving; FTL folder:", SESSION.ftl_dir)
    io = Stdio(sys.stdin.buffer, sys.stdout.buffer)
    try:
        serve(io)
    finally:
        # The desktop app closed us: leave no relay behind (the games stay up unless close_all was called).
        SESSION.relay_stop()


if __name__ == "__main__":
    main()
