#!/usr/bin/env python3
"""A stand-in for one copy of FTL with the PvP test interface, for testing the MCP server offline.

It speaks the same line protocol as src/features/pvp/PvpTestApi.cpp (hello +
token, info, state, act, console, lua, log, capture, new_game / hangar /
main_menu, quit), writes the same pvp_test_api_<port>.json and the same kind of
pvp_netlog.txt lines, and gives its state in the same shape.

Two of them make a pair the way the real copies do with mode=auto: the first
listens on the PvP port and is the HOST and runs a (very small) fight; the
second connects, is the GUEST, sends its player's orders to the host and shows
the host's state 60 ms late. Enough of a fight is modelled for the scenarios
to run: weapons that charge and fire, shields and hull, crew that walk and man
stations, doors and air, power bars, added systems / weapons / augments.

FAKE_FAULT in the environment breaks the sync on purpose, to prove the checks
see it:  square (the guest shows a crew member on the wrong square),
hull (the guest's hull is one off), nofirelog (the guest never logs that it
fired), dropclick (the host ignores the guest's power clicks).
"""
import json
import os
import socket
import struct
import sys
import threading
import time
import zlib

DIR = os.getcwd()
FAULT = os.environ.get("FAKE_FAULT", "")
TOKEN = "tok%d" % os.getpid()
TAG = "%04X" % (os.getpid() & 0xFFFF)
DELAY = 0.06      # the guest shows the fight this late
FAIR = 0.06       # the host holds its own orders this long
LOCK = threading.RLock()


def now_ms():
    return int(time.monotonic() * 1000)


def cfg():
    out = {}
    try:
        with open(os.path.join(DIR, "pvp_config.txt")) as f:
            for line in f:
                line = line.strip()
                if "=" in line and not line.startswith("#"):
                    k, v = line.split("=", 1)
                    out[k.strip().lower()] = v.strip()
    except OSError:
        pass
    return out


CFG = cfg()
LOGFILE = os.path.join(DIR, CFG.get("log_file", "pvp_netlog.txt"))


def note(text):
    with LOCK:
        with open(LOGFILE, "a") as f:
            f.write("[%d][%s] %s\n" % (now_ms(), TAG, text))


SYSTEMS = {"shields": 0, "engines": 1, "oxygen": 2, "weapons": 3, "drones": 4, "medbay": 5, "pilot": 6, "sensors": 7, "doors": 8,
           "teleporter": 9, "cloaking": 10, "artillery": 11, "battery": 12, "clonebay": 13, "mind": 14, "hacking": 15}


def make_ship(key, blueprint):
    layout = [("pilot", 1), (None, 2), ("doors", 2), ("sensors", 2), ("medbay", 4), ("shields", 4), ("weapons", 4), ("engines", 4), ("oxygen", 2), (None, 4), (None, 2), (None, 2)]
    power = {"shields": 2, "engines": 1, "oxygen": 1, "weapons": 0, "medbay": 1, "pilot": 1, "sensors": 1, "doors": 1}
    systems = []
    rooms = []
    for i, (name, squares) in enumerate(layout):
        rooms.append({"room": i, "system": SYSTEMS[name] if name else -1, "squares": squares, "o2": 100.0, "seen": True})
        if name:
            mx = {"shields": 2, "engines": 2, "weapons": 3}.get(name, 1)
            systems.append({"type": SYSTEMS[name], "name": name, "room": i, "power": power[name], "power_max": mx, "health": mx, "health_max": mx, "manned": False,
                            "manned_level": 0, "effective_power": power[name], "hack": 0, "under_attack": False, "ion": 0, "ion_timer": 0.0, "ion_goal": 0.0, "bonus": 0,
                            "battery": 0, "cap": 1000, "loss": 0, "divide": 1, "repair": 0.0, "damage": 0.0})
    crew = []
    for n, (race, room) in enumerate((("human", 0), ("human", 7), ("engi", 6))):
        crew.append({"id": n + 1, "owner": key, "aboard": key, "race": race, "name": "Crew %d" % (n + 1), "drone": False, "room": room, "dest_room": room, "square": 0,
                     "at_square": 0, "x": 100.0 + 35 * room, "y": 80.0, "moving": False, "hp": 100.0, "hp_max": 100.0, "dead": False, "mind_controlled": False, "stun": 0.0,
                     "fighting": False, "repairing": False, "suffocating": False, "on_fire": 0, "manning": -1, "task": {"id": 4, "room": -1, "system": -1}, "abilities": [],
                     "_arrive": 0.0})
    doors = [{"door": 0, "open": False, "room1": 1, "room2": 2, "health": 20, "hacked": 0, "ioned": False, "held_open": False},
             {"door": 1, "open": False, "room1": 2, "room2": 3, "health": 20, "hacked": 0, "ioned": False, "held_open": False},
             {"door": 2, "open": False, "room1": 10, "room2": -1, "health": 20, "hacked": 0, "ioned": False, "held_open": False}]
    return {"ship": key, "local_id": key, "is_mine": key == 0, "blueprint": blueprint, "hull": 30, "hull_max": 30, "destroyed": False, "hostile": key == 1,
            "missiles": 8, "drone_parts": 2, "shields": {"layers": 1, "max": 1, "super": 0, "super_max": 0, "charge": 0.0},
            "reactor": {"used": 8, "max": 10, "cap": 1000, "loss": 0, "divide": 1, "hacked": 0, "battery": 0, "battery_max": 0},
            "systems": systems, "rooms": rooms, "rooms_seen": len(rooms), "crew": crew,
            "weapons": [weapon(0, "LASER_BURST_2", 11.0), weapon(1, "MISSILES_1", 9.0)], "artillery": [], "drones": [], "doors": doors, "fires": [], "breaches": [],
            "cloak": {}, "battery": {}, "hacking": {}, "mind": {}, "teleporter": {}, "clone": {}, "temporal": {}, "augments": {}}


def weapon(slot, name, cd):
    return {"slot": slot, "name": name, "type": 1 if name.startswith("MISSILES") else 0, "powered": False, "power_needed": 2 if "BURST" in name else 1, "autofire": False,
            "charge": 0.0, "charge_max": cd, "charges": 0, "boost": 0, "ammo": 0, "queued_shots": 0, "fire_when_ready": False, "armed": False, "aimed": False,
            "_shots": 3 if "BURST_2" in name else 1}


def sys_of(ship, name):
    for s in ship["systems"]:
        if s["name"] == name or s["type"] == name:
            return s
    return None


class World:
    """The fight. Lives on the HOST; the guest gets snapshots of it."""
    def __init__(self):
        self.ships = {}
        self.projectiles = []
        self.fight = 0
        self.entered = {0: None, 1: None}   # blueprint each player started a run with
        self.over = ""
        self.next_shot = 1
        self.shots_fired = 0
        self.orders_done = 0
        self.guest_buffer = -1
        self.pending = []                   # (due time, fn): the host's own orders, held
        self.last = None

    def snapshot(self):
        def clean(o):
            if isinstance(o, dict):
                return {k: clean(v) for k, v in o.items() if not k.startswith("_")}
            if isinstance(o, list):
                return [clean(v) for v in o]
            return o
        return {"ships": {str(k): clean(v) for k, v in self.ships.items()}, "projectiles": clean(self.projectiles), "fight": self.fight, "over": self.over,
                "names": {str(k): v for k, v in getattr(self, "names", {}).items()},
                "shots_fired": self.shots_fired, "t": now_ms()}

    def maybe_start(self):
        if self.fight == 0 and self.entered[0] and self.entered[1]:
            self.ships = {0: make_ship(0, self.entered[0]), 1: make_ship(1, self.entered[1])}
            for k, now in (getattr(self, "loadout", None) or {}).items():
                apply_loadout(self.ships[k], now)
            self.loadout = None
            self.projectiles = []
            self.over = ""
            self.fight = (now_ms() & 0xffff) | 1
            self.last = None
            note("host: this is fight #%d" % self.fight)
            note("env: host: arena environment = %s%s" % (CFG.get("hazard", "none"), " (open space)" if CFG.get("hazard", "none") == "none" else ""))
            note("combat: fight started as HOST (runs the real fight)")
            note("crew: host took the guest's roster (3 crew)")
            note("host: took the guest's starting controls (power, weapons, doors, drones) - from here on only its clicks")
            note("host: frame self-check ok (812 bytes)")
            note("host: own orders are held %d ms (ping 1 + guest buffer %d), as long as the guest's take" % (int(FAIR * 1000), int(DELAY * 1000) - 1))

    def tick(self, dt):
        t = time.monotonic()
        due = [p for p in self.pending if p[0] <= t]
        self.pending = [p for p in self.pending if p[0] > t]
        for _, fn in due:
            fn()
        if not self.fight or self.over:
            return
        for key, ship in self.ships.items():
            other = self.ships[1 - key]
            used = 0
            for s in ship["systems"]:
                used += s["power"]
                in_room = [c for c in ship["crew"] if c["owner"] == key and c["room"] == s["room"] and not c["moving"] and not c["dead"]]
                s["manned"] = bool(in_room) and s["name"] in ("pilot", "engines", "weapons", "shields", "sensors", "doors")
                s["manned_level"] = 1 if s["manned"] else 0
                s["effective_power"] = s["power"] + s["bonus"] + (1 if s["manned"] and s["health"] == s["health_max"] else 0)
            ship["reactor"]["used"] = used
            for c in ship["crew"]:
                if c["moving"] and t >= c["_arrive"]:
                    c["moving"] = False
                    c["room"] = c["dest_room"]
                    c["at_square"] = c["square"]
                    c["x"], c["y"] = 100.0 + 35 * c["room"] + 35 * c["square"], 80.0
                c["manning"] = next((s["type"] for s in ship["systems"] if s["manned"] and s["room"] == c["room"] and not c["moving"]), -1)
            for d in ship["doors"]:
                if d["open"] and (d["room1"] < 0 or d["room2"] < 0):
                    r = ship["rooms"][max(d["room1"], d["room2"])]
                    r["o2"] = max(0.0, r["o2"] - 30.0 * dt)
            sh = ship["shields"]
            if sh["layers"] < sh["max"]:
                sh["charge"] += dt / 2.0
                if sh["charge"] >= 1.0:
                    sh["charge"], sh["layers"] = 0.0, sh["layers"] + 1
            for w in ship["weapons"]:
                if not w["powered"]:
                    w["charge"] = 0.0
                    continue
                w["charge"] = min(w["charge_max"], w["charge"] + dt)
                if w["aimed"] and w["charge"] >= w["charge_max"]:
                    w["charge"] = 0.0
                    n = w["_shots"]
                    room = w["target_room"]
                    note("host: ship %d weapon %d (%s) fires %d projectile(s) #%d.. at ship %d room %d" % (key, w["slot"], w["name"], n, self.next_shot, 1 - key, room))
                    for i in range(n):
                        self.projectiles.append({"id": self.next_shot, "type": 1, "owner": key, "space": key, "dest_space": 1 - key, "x": 300.0, "y": 100.0 + 10 * i,
                                                 "target_x": 0.0, "target_y": 0.0, "heading": 0.0, "damage": 1, "dying": False, "_hit": t + 0.8 + 0.15 * i, "_room": room,
                                                 "_vol": self.next_shot - i, "_n": n, "_w": w["slot"], "_wn": w["name"]})
                        self.next_shot += 1
                    self.shots_fired += 1
                    if not w["autofire"]:
                        w["aimed"] = False
                        w.pop("target_ship", None)
                        w.pop("target_room", None)
        for p in list(self.projectiles):
            if t >= p["_hit"]:
                target = self.ships[p["dest_space"]]
                self.projectiles.remove(p)
                if target["shields"]["layers"] > 0:
                    target["shields"]["layers"] -= 1
                    target["shields"]["charge"] = 0.0
                    note("sync: host ship %d shot %d shield = 1" % (target["ship"], p["id"]))
                else:
                    target["hull"] -= p["damage"]
                    note("sync: host ship %d shot %d hit = 1" % (target["ship"], p["id"]))
        self.diff_log("host")

    def diff_log(self, who, snap=None, state=None):
        """`sync:` lines for what changed since the last look (the same code on both copies, like the real audit)."""
        snap = snap or self.snapshot()
        holder = state if state is not None else self.__dict__
        last = holder.get("last")
        holder["last"] = snap
        if not last or last.get("fight") != snap.get("fight"):
            return
        for key in ("0", "1"):
            a, b = last["ships"].get(key), snap["ships"].get(key)
            if not a or not b:
                continue
            if a["hull"] != b["hull"]:
                note("sync: %s ship %s hull 0 points = %d" % (who, key, b["hull"]))
            if a["shields"]["layers"] != b["shields"]["layers"]:
                note("sync: %s ship %s shield 0 layers = %d" % (who, key, b["shields"]["layers"]))
            for sa, sb in zip(a["systems"], b["systems"]):
                if sa["power"] != sb["power"]:
                    note("sync: %s ship %s system %d power = %d" % (who, key, sb["type"], sb["power"]))
                if sa["manned"] != sb["manned"]:
                    note("sync: %s ship %s system %d manned = %d" % (who, key, sb["type"], 1 if sb["manned"] else 0))
            for da, db in zip(a["doors"], b["doors"]):
                if da["open"] != db["open"]:
                    note("sync: %s ship %s door %d open = %d" % (who, key, db["door"], 1 if db["open"] else 0))
            ca = {c["id"]: c for c in a["crew"]}
            for c in b["crew"]:
                o = ca.get(c["id"])
                if o and o["room"] != c["room"]:
                    note("sync: %s ship %s crew %d %s room = %d" % (who, key, c["id"], c["race"], c["room"]))
                if o and (o["at_square"] != c["at_square"] or o["room"] != c["room"]) and not c["moving"]:
                    note("sync: %s ship %s crew %d %s square = %d" % (who, key, c["id"], c["race"], c["at_square"]))


WORLD = World()
ROLE = "NONE"
SCREEN = "menu"
PEER = None            # socket to the other fake copy
PEER_LOCK = threading.Lock()
GUEST = {"snaps": [], "shown": None, "last": None, "fired_seen": set(), "problems": 0, "orders": 0, "mark_fight": 0, "forfeit": ""}
HOST_FORFEIT = {"text": ""}
CAPTURES = [0]
PORT = [0]


def peer_send(obj):
    global PEER
    with PEER_LOCK:
        if PEER is None:
            return
        try:
            PEER.sendall((json.dumps(obj) + "\n").encode())
        except OSError:
            PEER = None


# ---------------------------------------------------------------- the player's actions

def do_action(key, a, by_guest=False):
    """Perform an order on ship `key` in the host's world. Returns what the game would log about a guest's click."""
    ship = WORLD.ships.get(key)
    if not ship or WORLD.over:
        return
    what = a["action"]
    if what == "power":
        s = sys_of(ship, a["system"])
        if not s:
            return
        if by_guest and FAULT == "dropclick":
            return
        was = s["power"]
        want = a["set"] if a.get("set") is not None else was + int(a.get("delta", 1))
        free = ship["reactor"]["max"] - ship["reactor"]["used"]
        s["power"] = max(0, min(s["power_max"], min(want, was + free)))
        ship["reactor"]["used"] += s["power"] - was
        if by_guest:
            note("host: guest click: system %d power %+d -> %d to %d%s" % (s["type"], want - was, was, s["power"], "" if s["power"] != was else " (refused)"))
    elif what == "weapon":
        w = ship["weapons"][a["slot"]]
        w["powered"] = bool(a.get("on", True))
        if not w["powered"]:
            w["aimed"] = False
        if by_guest:
            note("host: guest click: weapon %d power %s -> powered=%d autofire=%d" % (w["slot"], "on" if w["powered"] else "off", 1 if w["powered"] else 0, 1 if w["autofire"] else 0))
    elif what == "autofire":
        for w in ship["weapons"]:
            w["autofire"] = bool(a.get("on", True))
            if by_guest:
                note("host: guest click: weapon %d autofire %s -> powered=%d autofire=%d" % (w["slot"], "on" if w["autofire"] else "off", 1 if w["powered"] else 0, 1 if w["autofire"] else 0))
    elif what == "fire":
        w = ship["weapons"][a["slot"]]
        w["powered"] = True
        w["aimed"], w["target_ship"], w["target_room"] = True, a["ship"], a["room"]
        if by_guest:
            note("host: guest weapon %d (%s) aimed at ship %d room %d" % (w["slot"], w["name"], a["ship"], a["room"]))
    elif what == "door":
        if "all" in a and a["all"] is not None:
            for d in ship["doors"]:
                if d["room1"] >= 0 and d["room2"] >= 0:
                    d["open"] = bool(a["all"])
            return
        d = ship["doors"][a["door"]]
        d["open"] = (not d["open"]) if a.get("open") is None else bool(a["open"])
        if by_guest:
            note("host: guest door %d %s" % (d["door"], "opened" if d["open"] else "closed"))
    elif what == "crew_move":
        c = next((m for m in ship["crew"] if m["id"] == a["crew"] and m["owner"] == key), None)
        if not c:
            return
        room = a["room"]
        taken = {m["square"] for m in ship["crew"] if m is not c and m["dest_room"] == room}
        square = a.get("square")
        if square is None:
            square = next(i for i in range(8) if i not in taken)
        c["dest_room"], c["square"], c["moving"], c["_arrive"] = room, square, True, time.monotonic() + 1.2
        if by_guest:
            note("host: guest crew #%d (%s) ordered to ship 1 room %d slot %d -> ok, going to room %d square %d" % (c["id"], c["race"], room, a.get("square", -1) if a.get("square") is not None else -1, room, square))


def console(key, command):
    ship = WORLD.ships.get(key)
    parts = command.split()
    if not ship or not parts:
        return
    cmd, arg = parts[0].upper(), parts[1] if len(parts) > 1 else ""
    if cmd == "SYS" and arg.lower() in SYSTEMS and not sys_of(ship, arg.lower()):
        room = next(r for r in ship["rooms"] if r["system"] == -1)
        room["system"] = SYSTEMS[arg.lower()]
        ship["systems"].append({"type": SYSTEMS[arg.lower()], "name": arg.lower(), "room": room["room"], "power": 0, "power_max": 1, "health": 1, "health_max": 1, "manned": False,
                                "manned_level": 0, "effective_power": 0, "hack": 0, "under_attack": False, "ion": 0, "ion_timer": 0.0, "ion_goal": 0.0, "bonus": 0, "battery": 0,
                                "cap": 1000, "loss": 0, "divide": 1, "repair": 0.0, "damage": 0.0})
        note("loadout: our ship changed - sent again")
    elif cmd == "WEAPON" and arg and len(ship["weapons"]) < 4 and arg in ("LASER_BURST_2", "LASER_BURST_3", "ION_1", "MISSILES_1", "BIG_ION"):
        ship["weapons"].append(weapon(len(ship["weapons"]), arg, 8.0))
        note("loadout: our ship changed - sent again")
    elif cmd == "AUG" and arg:
        ship["augments"][arg] = ship["augments"].get(arg, 0) + 1
        note("loadout: our ship changed - sent again")


def enter(key, blueprint):
    """A player started a new run."""
    WORLD.entered[key] = blueprint or "PLAYER_SHIP_HARD"
    WORLD.maybe_start()


def leave(key, why):
    if WORLD.fight and not WORLD.over and WORLD.entered[key]:
        WORLD.over = "the opponent left (%s)" % why
        WORLD.left_by = key
    WORLD.entered[key] = None
    if WORLD.entered[0] is None and WORLD.entered[1] is None:
        WORLD.fight = 0
        WORLD.over = ""


# ---------------------------------------------------------------- the lobby before a fight (0.11)

STOCK = [("weapon", "ION_1", 30), ("weapon", "LASER_BURST_3", 80), ("drone", "COMBAT_1", 50), ("augment", "SCRAP_COLLECTOR", 50), ("augment", "ANTI_VIRUS", 30),
         ("crew", "human", 40), ("crew", "mantis", 45)]
SHOP_SYSTEMS = {"teleporter": 90, "cloaking": 150}
RESOURCES = {"missiles": 6, "drones": 8}
LOB = {"scrap": 150, "round": 1, "name": "", "ship": "", "shop": False, "ready": False, "base": None, "now": None, "window": False,
       "peer": {}, "verdict": {}, "go": 0, "note": ""}


def fresh_ship_snapshot(scrap):
    sh = make_ship(0, "X")
    return {"scrap": scrap, "reactor": sh["reactor"]["max"], "hull": 30, "fuel": 0, "missiles": sh["missiles"], "drone_parts": sh["drone_parts"],
            "systems": {x["name"]: x["health_max"] for x in sh["systems"]}, "system_levels": {str(x["type"]): x["health_max"] for x in sh["systems"]},
            "weapons": [w["name"] for w in sh["weapons"]], "drones": [], "cargo": [], "crew": sorted(c["race"] for c in sh["crew"]), "augments": {}}


def lobby_cost(base, now):
    """What `now` must have cost from `base` (the host's own price list)."""
    cost, why = 0, ""
    for name, level in now["systems"].items():
        if name not in base["systems"]:
            if name not in SHOP_SYSTEMS:
                why = why or "system %s is not on sale" % name
            cost += SHOP_SYSTEMS.get(name, 0)
            start = 1
        else:
            start = base["systems"][name]
        cost += 15 * max(0, level - start)
    cost += 20 * max(0, now["reactor"] - base["reactor"])
    prices = {(k, n): p for k, n, p in STOCK}
    for kind, key in (("weapon", "weapons"), ("crew", "crew")):
        extra = list(now[key])
        for x in base[key]:
            if x in extra:
                extra.remove(x)
        for x in extra:
            if (kind, x) not in prices:
                why = why or "%s %s is not in this round's stock" % (kind, x)
            cost += prices.get((kind, x), 0)
    for x, n in now["augments"].items():
        cost += prices.get(("augment", x), 0) * (n - base["augments"].get(x, 0))
    cost += RESOURCES["missiles"] * max(0, now["missiles"] - base["missiles"]) + RESOURCES["drones"] * max(0, now["drone_parts"] - base["drone_parts"])
    return cost, why


def lobby_record():
    stage = {"menu": "menu", "hangar": "hangar"}.get(SCREEN, "fight" if not LOB["shop"] else "shop")
    return {"name": LOB["name"] or ("Host" if ROLE == "HOST" else "Player 2"), "ship": LOB["ship"], "stage": stage, "ready": LOB["ready"], "round": LOB["round"] if LOB["base"] else 0,
            "base": LOB["base"], "now": LOB["now"]}


def lobby_audit(rec):
    if not rec or not rec.get("base") or not rec.get("now"):
        return {"audit": "none", "audit_why": "", "spent": 0, "accounted": 0}
    cost, why = lobby_cost(rec["base"], rec["now"])
    spent = LOB["scrap"] - rec["now"]["scrap"]
    if not why and spent < cost:
        why = "has %d scrap left, but what was added to the ship costs %d of the %d" % (rec["now"]["scrap"], cost, LOB["scrap"])
    return {"audit": "refused" if why else "ok", "audit_why": why, "spent": spent, "accounted": cost}


def lobby_sync():
    """Tell the other copy where this player is; the host also says what it made of both ships, and GO."""
    peer_send({"lobby": lobby_record()})
    if ROLE == "HOST":
        mine, theirs = lobby_audit(lobby_record()), lobby_audit(LOB["peer"])
        LOB["verdict"] = {"0": mine, "1": theirs}
        peer_send({"lobby_set": {"scrap": LOB["scrap"], "round": LOB["round"], "verdict": LOB["verdict"]}})
        if LOB["shop"] and LOB["ready"] and LOB["peer"].get("ready") and LOB["peer"].get("stage") == "shop" and mine["audit"] == "ok" and theirs["audit"] == "ok":
            note("lobby: host: both ready and checked - GO for round %d (pairing 0 v 1)" % LOB["round"])
            peer_send({"go": LOB["round"]})
            WORLD.loadout = {0: LOB["now"], 1: LOB["peer"]["now"]}
            WORLD.names = {0: lobby_record()["name"], 1: LOB["peer"].get("name", "")}
            LOB["shop"] = LOB["ready"] = False
            enter(0, LOB["ship"])
            enter(1, LOB["peer"].get("ship"))
            LOB["round"] += 1
    if ROLE == "GUEST" and LOB["verdict"].get("1", {}).get("audit") == "refused" and LOB["ready"]:
        LOB["ready"] = False
        LOB["note"] = "The host refused this ship: " + LOB["verdict"]["1"]["audit_why"]
        peer_send({"lobby": lobby_record()})


def apply_loadout(ship, now):
    """The ship of the shop, in the fight."""
    free = [r for r in ship["rooms"] if r["system"] == -1]
    for name, level in now["systems"].items():
        x = sys_of(ship, name)
        if not x:
            room = free.pop(0)
            room["system"] = SYSTEMS[name]
            x = {"type": SYSTEMS[name], "name": name, "room": room["room"], "power": 0, "power_max": level, "health": level, "health_max": level, "manned": False,
                 "manned_level": 0, "effective_power": 0, "hack": 0, "under_attack": False, "ion": 0, "ion_timer": 0.0, "ion_goal": 0.0, "bonus": 0,
                 "battery": 0, "cap": 1000, "loss": 0, "divide": 1, "repair": 0.0, "damage": 0.0}
            ship["systems"].append(x)
        x["power_max"] = x["health"] = x["health_max"] = level
    ship["reactor"]["max"] = now["reactor"]
    ship["missiles"], ship["drone_parts"] = now["missiles"], now["drone_parts"]
    for i, name in enumerate(now["weapons"]):
        if i >= len(ship["weapons"]):
            ship["weapons"].append(weapon(i, name, 10.0))
    races = [c["race"] for c in ship["crew"]]
    for race in now["crew"]:
        if race in races:
            races.remove(race)
            continue
        n = len(ship["crew"])
        c = dict(ship["crew"][0])
        c.update({"id": n + 1, "race": race, "name": "Crew %d" % (n + 1), "room": 9, "dest_room": 9, "square": n % 4, "at_square": n % 4, "x": 100.0 + 35 * 9, "manning": -1})
        ship["crew"].append(c)
    ship["augments"] = dict(now["augments"])


def lobby_state():
    mine = "1" if ROLE == "GUEST" else "0"
    other = "0" if mine == "1" else "1"
    players = {}
    me = lobby_record()
    me.update(LOB["verdict"].get(mine, {"audit": "none", "audit_why": "", "spent": 0, "accounted": 0}))
    players[mine] = me
    if LOB["peer"]:
        o = dict(LOB["peer"])
        o.update(LOB["verdict"].get(other, {"audit": "none", "audit_why": "", "spent": 0, "accounted": 0}))
        players[other] = o
    for p in players.values():
        for k in ("base", "now"):
            if p.get(k) is None:
                p.pop(k, None)
    boxes = []
    if LOB["shop"] and LOB["now"]:
        for name, price in SHOP_SYSTEMS.items():
            if name not in LOB["now"]["systems"]:
                boxes.append({"kind": "system", "name": name, "page": 0, "price": price, "count": 1, "can_buy": True})
        for kind, name, price in STOCK:
            boxes.append({"kind": kind, "name": name, "page": 1, "price": price, "count": 0 if (kind, name) in LOB.get("sold", set()) else 1, "can_buy": True})
        for name, price in RESOURCES.items():
            boxes.append({"kind": "resource", "name": name, "page": -1, "price": price, "count": 15, "can_buy": True})
    tags = []
    ships, _ = view()
    if ships and (WORLD_NAMES() or {}):
        names = WORLD_NAMES()
        tags = [{"ship": int(k), "name": names.get(k, ""), "x": 300 if k == mine else 900, "y": 150, "side": "own (left)" if k == mine else "opponent (right)"} for k in ("0", "1")]
    return {"on": True, "active": PEER is not None, "my_id": int(mine), "round": LOB["round"], "scrap": LOB["scrap"], "stock_mode": "shared", "seed": 1,
            "shopping": LOB["shop"], "shop_open": LOB["shop"], "upgrade_only": bool(LOB["shop"] and CFG.get("mode") == "lobby" and (org_view() or {}).get("in_game")), "shop_round": LOB["round"], "ready": LOB["ready"], "go_round": LOB["go"], "note": LOB["note"],
            "status": "Shop: buy what you want, then press READY" if LOB["shop"] else "", "editing_name": False, "name_tags": tags,
            "unlocks": {"view_all": SCREEN == "hangar", "all_ships_setting": True, "real_hash": "0BADF00D"},
            "players": players,
            "stock": {"have": True, "round": LOB["round"] if LOB["shop"] else LOB["round"], "items": [{"kind": k, "name": n, "price": p} for k, n, p in STOCK],
                      "missiles": 15, "missile_price": 6, "drone_parts": 15, "drone_part_price": 8},
            "store": {"window_open": LOB["window"], "ship_screen_open": False, "custom": True, "pages": 2, "page": 0, "boxes": boxes} if LOB["shop"] else {}}


def WORLD_NAMES():
    if ROLE == "HOST":
        return {str(k): v for k, v in getattr(WORLD, "names", {}).items()}
    return (GUEST["shown"] or {}).get("names") or {}


def lobby_act(req):
    global SCREEN
    op = req.get("op")
    if op == "name":
        LOB["name"] = str(req.get("name", ""))[:16]
    elif op == "scrap":
        if ROLE != "HOST":
            raise ValueError("only the host sets the starting scrap")
        LOB["scrap"] = int(req.get("value", LOB["scrap"]))
    elif op in ("hangar", "start"):
        if SCREEN == "game":
            if ROLE == "HOST":
                leave(0, "left the arena")
            else:
                peer_send({"leave": "left the arena"})
        LOB["ship"] = req.get("ship") or LOB["ship"] or "PLAYER_SHIP_HARD"
        LOB["shop"] = LOB["ready"] = False
        LOB["base"] = LOB["now"] = None
        SCREEN = "hangar"
        if op == "start":
            SCREEN = "game"
            LOB["shop"] = LOB["window"] = True
            LOB["sold"] = set()
            LOB["base"] = fresh_ship_snapshot(LOB["scrap"])
            LOB["now"] = json.loads(json.dumps(LOB["base"]))
            note("lobby: run started with %s - the shop comes first" % LOB["ship"])
            note("lobby: shop: store opened (Hyperspace custom store) for round %d; systems on offer: teleporter cloaking" % LOB["round"])
        lobby_sync()
        return {"screen": SCREEN, "ship": LOB["ship"], "took_ms": 5}
    elif op == "ready":
        if not LOB["shop"]:
            raise ValueError("READY is for the shop")
        LOB["ready"] = bool(req.get("on", True))
        LOB["window"] = False
    elif op in ("buy", "reactor", "upgrade"):
        if not LOB["shop"]:
            raise ValueError("not in the shop")
        now = LOB["now"]
        before = now["scrap"]
        out = {"op": op, "scrap_before": before}
        if op == "reactor":
            price = 20 * int(req.get("count", 1))
            if now["scrap"] >= price:
                now["scrap"] -= price
                now["reactor"] += int(req.get("count", 1))
        elif op == "upgrade":
            name = req.get("system")
            if name not in now["systems"]:
                raise ValueError("the upgrade screen has no box for '%s'" % name)
            out.update({"system": name, "level_before": now["systems"][name]})
            if now["scrap"] >= 15:
                now["scrap"] -= 15
                now["systems"][name] += 1
                now["system_levels"][str(SYSTEMS[name])] += 1
            out["level_after"] = now["systems"][name]
        else:
            name, kind = req.get("name"), req.get("kind") or ""
            n = int(req.get("count", 1))
            if name in SHOP_SYSTEMS and kind in ("", "system") and name not in now["systems"]:
                price, kind = SHOP_SYSTEMS[name], "system"
            elif name in RESOURCES and kind in ("", "resource"):
                price, kind = RESOURCES[name] * n, "resource"
            else:
                hit = [(k, x, p) for k, x, p in STOCK if x == name and (not kind or k == kind) and (k, x) not in LOB["sold"]]
                if not hit:
                    raise ValueError("the store has no box '%s' that can be bought" % name)
                kind, _, price = hit[0]
            if now["scrap"] >= price:
                now["scrap"] -= price
                if kind == "system":
                    now["systems"][name] = 1
                    now["system_levels"][str(SYSTEMS[name])] = 1
                elif kind == "resource":
                    now["missiles" if name == "missiles" else "drone_parts"] += n
                else:
                    LOB["sold"].add((kind, name))
                    if kind == "weapon":
                        now["weapons"].append(name)
                    elif kind == "crew":
                        now["crew"] = sorted(now["crew"] + [name])
                    elif kind == "augment":
                        now["augments"][name] = now["augments"].get(name, 0) + 1
            out.update({"kind": kind, "name": name, "price": price, "clicks": 1})
        out["scrap_after"] = now["scrap"]
        if LOB["ready"] and now["scrap"] != before:
            LOB["ready"] = False
        lobby_sync()
        return out
    elif op in ("open_shop", "close_shop", "page", "ships_view"):
        LOB["window"] = op == "open_shop"
    else:
        raise ValueError("lobby: unknown op '%s'" % op)
    lobby_sync()
    return {"op": op, "ready": LOB["ready"], "scrap": LOB["scrap"], "name": LOB["name"], "note": LOB["note"]}


# ---------------------------------------------------------------- the two parts

def host_loop():
    last = time.monotonic()
    sent = 0.0
    told = False
    while True:
        time.sleep(0.01)
        snap = None
        with LOCK:
            t = time.monotonic()
            WORLD.tick(t - last)
            last = t
            if WORLD.over and not told and getattr(WORLD, "left_by", None) == 1:
                told = True
                note("link: fight OVER - %s - ours by forfeit" % WORLD.over)
                HOST_FORFEIT["text"] = "VICTORY BY FORFEIT - %s (Esc > Hangar for a new fight)" % WORLD.over
            if not WORLD.over:
                told = False
                HOST_FORFEIT["text"] = ""
            if t - sent >= 0.02:
                sent = t
                snap = WORLD.snapshot()
                snap["left_by"] = getattr(WORLD, "left_by", None) if WORLD.over else None
        if snap is not None and PEER is not None:
            peer_send({"frame": snap})


def host_reader(sock):
    f = sock.makefile("rb")
    for line in f:
        msg = json.loads(line)
        with LOCK:
            if "order" in msg:
                WORLD.orders_done += 1
                do_action(1, msg["order"], by_guest=True)
            elif "console" in msg:
                console(1, msg["console"])
            elif "enter" in msg:
                enter(1, msg["enter"])
            elif "leave" in msg:
                leave(1, msg["leave"])
            elif "timing" in msg:
                WORLD.guest_buffer = msg["timing"]
            elif "lobby" in msg:
                LOB["peer"] = msg["lobby"]
                lobby_sync()


def guest_reader(sock):
    f = sock.makefile("rb")
    for line in f:
        msg = json.loads(line)
        if "frame" in msg:
            with LOCK:
                GUEST["snaps"].append((time.monotonic(), msg["frame"]))
        elif "lobby" in msg:
            with LOCK:
                LOB["peer"] = msg["lobby"]
        elif "lobby_set" in msg:
            with LOCK:
                LOB["scrap"], LOB["round"], LOB["verdict"] = msg["lobby_set"]["scrap"], msg["lobby_set"]["round"], msg["lobby_set"]["verdict"]
                if LOB["verdict"].get("1", {}).get("audit") == "refused" and LOB["ready"]:
                    LOB["ready"] = False
                    LOB["note"] = "The host refused this ship: " + LOB["verdict"]["1"]["audit_why"]
                    peer_send({"lobby": lobby_record()})
        elif "go" in msg:
            with LOCK:
                note("lobby: guest: GO for round %d - final ship" % msg["go"])
                LOB["shop"] = LOB["ready"] = False
                LOB["go"] = msg["go"]


def guest_loop():
    announced = 0
    while True:
        time.sleep(0.01)
        with LOCK:
            t = time.monotonic()
            due = [s for s in GUEST["snaps"] if s[0] <= t - DELAY]
            if not due:
                continue
            GUEST["snaps"] = [s for s in GUEST["snaps"] if s[0] > t - DELAY]
            snap = due[-1][1]
            if snap.get("fight") and snap["fight"] != announced:
                announced = snap["fight"]
                GUEST["fired_seen"] = set()
                note("guest: this is fight #%d" % announced)
                note("combat: fight started as GUEST (plays back the host's fight, a jitter buffer behind)")
            if FAULT == "hull" and snap["ships"].get("1"):
                snap["ships"]["1"]["hull"] -= 1
            if FAULT == "square" and snap["ships"].get("1"):
                c = snap["ships"]["1"]["crew"][0]
                if not c["moving"]:
                    c["at_square"] += 1
            GUEST["shown"] = snap
            WORLD.diff_log("guest", snap, GUEST)
            if snap.get("over") and snap.get("left_by") == 0 and not GUEST["forfeit"]:
                GUEST["forfeit"] = "VICTORY BY FORFEIT - %s (Esc > Hangar for a new fight)" % snap["over"]
                note("link: fight OVER - %s - ours by forfeit" % snap["over"])
            if not snap.get("over"):
                GUEST["forfeit"] = ""


def guest_watch_log():
    """The guest logs that it fired its copy of a weapon when the host's log says the host fired (stands in for the volley event)."""
    seen = 0
    while True:
        time.sleep(0.03)
        try:
            with open(LOGFILE) as f:
                f.seek(seen)
                data = f.read()
                nl = data.rfind("\n")
                if nl < 0:
                    continue
                seen += nl + 1
                lines = data[:nl].split("\n")
        except OSError:
            continue
        for line in lines:
            if "] host: ship " in line and " fires " in line and "][%s]" % TAG not in line:
                # host: ship K weapon S (NAME) fires N projectile(s) #V.. at ship T room R
                import re
                m = re.search(r"host: ship (\d) weapon (\d+) \((.*?)\) fires (\d+) projectile\(s\) #(\d+)\.\. at ship (\d) room (\d+)", line)
                if m and FAULT != "nofirelog":
                    k, s, name, n, v, tk, r = m.groups()
                    time.sleep(DELAY)
                    note("guest: firing our ship %d weapon %s (%s) for host volley #%s (%s projectile(s)) at ship %d room %s" % (1 - int(k), s, name, v, n, 1 - int(tk), r))
            if "] sync: host ship " in line and " shot " in line and "][%s]" % TAG not in line:
                time.sleep(DELAY)
                note(line[line.index("sync: host"):].replace("sync: host", "sync: guest"))


# ---------------------------------------------------------------- the test interface

def info():
    connected = PEER is not None
    snap = GUEST["shown"] if ROLE == "GUEST" else None
    fight = (snap or {}).get("fight", 0) if ROLE == "GUEST" else WORLD.fight
    fighting = bool(fight) and SCREEN == "game" and not LOB["shop"]
    over = WORLD.over if ROLE == "HOST" else (snap or {}).get("over", "")
    forfeit = HOST_FORFEIT["text"] if ROLE == "HOST" else GUEST["forfeit"]
    out = {"api": 1, "role": ROLE if connected else "NONE", "my_ship": 1 if ROLE == "GUEST" else 0, "connected": connected, "phase": "ready" if connected else "searching",
           "tag": TAG, "pid": os.getpid(), "port": PORT[0], "build": "fake0001", "branch": "pvp", "hyperspace": "1.23.2 fake", "pvp_version": "0.10.0", "protocol": 20,
           "data_hash": "00C0FFEE00C0FFEE", "data_kind": "package contents", "data_files": 189, "ping_ms": 1, "now_ms": now_ms(), "screen": SCREEN, "fighting": fighting,
           "fight": fight, "link": "over" if over and fighting else "ok", "link_why": over, "reconnects": 0, "roster_done": fighting, "shots_fired": 0, "live_shots": 0,
           "problems": {"replay": 0, "lost_shots": 0, "late_results": 0, "crew": 0, "drones": 0, "local_only_shots": 0, "frame_self_check": 0},
           "status": "PvP: READY vs 127.0.0.1 (1 ms)" if connected else "PvP: looking for opponent at 127.0.0.1:27015...",
           "arena": "Arena: vs X" if fighting else "", "paused": False, "event_window": False, "game_over": False}
    ov = org_view() if CFG.get("mode") == "lobby" else None
    out["org"] = {"role": ov["role"], "in_game": ov["in_game"], "my_id": ov["my_id"], "phase": (ov.get("game") or {}).get("phase", ""), "players": len((ov.get("game") or {}).get("players", {})), "round": 0} if ov else {"role": "none", "in_game": False}
    if ROLE == "GUEST":
        out.update({"buffer_ms": 40, "jitter_ms": 3, "behind_ms": int(DELAY * 1000) if snap and fighting else -1, "frames_queued": len(GUEST["snaps"]), "frames_shown": 100,
                    "ms_since_frame": 10, "orders_sent": GUEST["orders"], "orders_unconfirmed": 0, "clicks_sent": GUEST["orders"]})
        out["combat"] = forfeit or ("GUEST | shots 0 | %d ms behind (buffer 40, jitter 3), 1 queued" % int(DELAY * 1000) if fighting else "")
    else:
        out.update({"fair_delay_ms": int(FAIR * 1000) if fighting else 0, "guest_buffer_ms": 40, "frames_sent": 1000, "bytes_per_frame": 45, "orders_done": WORLD.orders_done,
                    "own_orders_held": 0, "own_orders_waiting": len(WORLD.pending)})
        out["combat"] = forfeit or ("HOST | shots %d | own orders +%d ms | frames 1000 | 45 B/frame" % (WORLD.shots_fired, int(FAIR * 1000)) if fighting else "")
    return out


def view():
    """Both ships as this copy shows them (host numbering), plus what this copy's player sees."""
    if SCREEN != "game":
        return {}, []
    if ROLE == "GUEST":
        snap = GUEST["shown"]
        if not snap or not snap.get("fight"):
            return {}, []
        ships, proj = json.loads(json.dumps(snap["ships"])), snap["projectiles"]
        mine = "1"
    else:
        snap = WORLD.snapshot()
        if not snap["fight"]:
            return {}, []
        ships, proj = snap["ships"], snap["projectiles"]
        mine = "0"
    for key, s in ships.items():
        s["local_id"] = 0 if key == mine else 1
        s["is_mine"] = key == mine
    theirs = "1" if mine == "0" else "0"
    if mine in ships and theirs in ships:
        sens = sys_of(ships[mine], "sensors")
        sees = bool(sens) and sens["effective_power"] >= 2
        for r in ships[theirs]["rooms"]:
            r["seen"] = sees
        ships[theirs]["rooms_seen"] = len(ships[theirs]["rooms"]) if sees else 0
        key = (sees, sens["effective_power"] if sens else 0)
        if GUEST.get("view_key") != key:
            GUEST["view_key"] = key
            note("view: %s sees %d of %d rooms of the other ship (own sensors: effective power %d, manned %d)" %
                 (ROLE.lower(), ships[theirs]["rooms_seen"], len(ships[theirs]["rooms"]), key[1], sens["manned_level"] if sens else 0))
    return ships, proj


def tiny_png(path, w=64, h=36):
    rows = b""
    for y in range(h):
        rows += b"\x00" + b"".join(bytes([(x * 4) & 255, (y * 7) & 255, 90]) for x in range(w))
    # stored (uncompressed) deflate blocks, as the game writes them
    z = b"\x78\x01"
    at = 0
    while True:
        part = rows[at:at + 65535]
        at += len(part)
        z += bytes([1 if at >= len(rows) else 0]) + struct.pack("<HH", len(part), len(part) ^ 0xffff) + part
        if at >= len(rows):
            break
    z += struct.pack(">I", zlib.adler32(rows) & 0xffffffff)
    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body) & 0xffffffff)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) + chunk(b"IDAT", z) + chunk(b"IEND", b""))


def read_log(req):
    with open(LOGFILE, "rb") as f:
        data = f.read()
    size = len(data)
    start = req.get("from")
    tail = start is None or start < 0 or start > size
    if tail:
        start = max(0, size - (512 << 10))
    body = data[start:]
    nl = body.rfind(b"\n")
    end = start + (nl + 1 if nl >= 0 else 0)
    lines = body[:nl].decode("utf-8", "replace").split("\n") if nl >= 0 else []
    mark = "][%s] " % TAG
    lines = [l for l in lines if mark in l[:30] and (not req.get("contains") or req["contains"] in l)]
    n = int(req.get("n", 200))
    return {"tag": TAG, "file": LOGFILE, "from": start, "end": end, "size": size, "matched": len(lines), "dropped": max(0, len(lines) - n), "lines": lines[-n:]}


def handle(req):
    global SCREEN
    cmd = req.get("cmd")
    mine = 1 if ROLE == "GUEST" else 0
    with LOCK:
        if cmd in ("hello", "info"):
            return info()
        if cmd == "state":
            ships, proj = view()
            return {"info": info(), "ships": ships, "projectiles": proj, "lobby": lobby_state(),
                    "environment": {"asteroids": CFG.get("hazard") == "asteroids", "sun": False, "pulsar": False, "nebula": False, "storm": False} if ships else {}}
        if cmd == "org":
            return {"org": org_view()}
        if cmd == "ship_values":
            rows = [("PLAYER_SHIP_HARD", "Kestrel Cruiser", "The Kestrel", 812), ("PLAYER_SHIP_HARD_2", "Kestrel Cruiser", "Red-Tail", 790), ("FAKE_SHIP_BIG", "Big", "Big One", 2400)]
            if req.get("format") == "json" or req.get("ship"):
                return {"count": len(rows), "ships": [{"ship": r[0], "class": r[1], "name": r[2], "value": r[3]} for r in rows if not req.get("ship") or r[0] == req.get("ship")]}
            return {"count": len(rows), "csv": "ship,class,name,value,weapons\n" + "".join("%s,%s,%s,%d,100\n" % r for r in rows)}
        if cmd == "log":
            return read_log(req)
        if cmd == "capture":
            CAPTURES[0] += 1
            path = os.path.join(DIR, "pvp_capture_%d_%d.png" % (PORT[0], CAPTURES[0] % 20))
            tiny_png(path)
            return {"path": path, "width": 64, "height": 36, "scale": req.get("scale", 1), "screen": SCREEN}
        if cmd == "lua":
            import re
            m = re.search(r"GetShipManager\((\d)\).*weapons\[(\d+)\].*cooldown", req.get("code", ""), re.S)
            if m and ROLE == "HOST" and WORLD.ships:
                w = WORLD.ships[int(m.group(1))]["weapons"][int(m.group(2))]
                if w["powered"]:
                    w["charge"] = max(w["charge"], w["charge_max"] - 1.0)
                return {"results": [w["charge"]]}
            m = re.search(r"ModifyScrapCount\((-?\d+)", req.get("code", ""))
            if m and LOB["now"]:
                LOB["now"]["scrap"] += int(m.group(1))
                if LOB["ready"]:
                    LOB["ready"] = False
                lobby_sync()
                return {"results": [LOB["now"]["scrap"]]}
            if req.get("code") == "1+1":
                return {"results": [2]}
            return {"results": [None]}
        if cmd in ("hangar", "new_game", "main_menu"):
            was = SCREEN
            SCREEN = {"hangar": "hangar", "new_game": "game", "main_menu": "menu"}[cmd]
            if was == "game" and SCREEN != "game":
                if ROLE == "HOST":
                    leave(0, "left the arena")
                else:
                    peer_send({"leave": "left the arena"})
            if cmd == "new_game":
                ship = req.get("ship") or "PLAYER_SHIP_HARD"
                if ship == "NO_SUCH_SHIP":
                    SCREEN = "hangar"
                    raise ValueError("the hangar has no ship with the blueprint name 'NO_SUCH_SHIP' (now selected: PLAYER_SHIP_HARD)")
                LOB["shop"] = False
                LOB["ship"] = ship
                note("arena: entering with " + ship)
                if ROLE == "HOST":
                    enter(0, ship)
                else:
                    peer_send({"enter": ship})
                return {"screen": "game", "ship": ship, "took_ms": 5}
            return {"screen": SCREEN, "took_ms": 5}
        if cmd == "console":
            if SCREEN != "game":
                raise ValueError("not in a run (the console belongs to the game screen)")
            if ROLE == "HOST":
                console(0, req["command"])
            else:
                if req["command"].split()[0].upper() in ("SYS", "WEAPON", "AUG"):
                    note("loadout: our ship changed - sent again")
                peer_send({"console": req["command"]})
            return {"command": req["command"]}
        if cmd == "act":
            a = dict(req)
            what = a.get("action")
            if what == "lobby":
                return lobby_act(a)
            if what == "org":
                return org_act(a)
            ships, _ = view()
            if not ships:
                raise ValueError("not in a run")
            if what not in ("power", "weapon", "fire", "autofire", "door", "crew_move"):
                raise ValueError("the fake game has no action '%s'" % what)
            me = ships[str(mine)]
            if what == "power":
                a["system"] = a["system"] if isinstance(a["system"], str) else next(s["name"] for s in me["systems"] if s["type"] == a["system"])
                s = sys_of(me, a["system"])
                if not s:
                    raise ValueError("this ship has no such system")
            if what in ("weapon", "fire") and not (0 <= a.get("slot", -1) < len(me["weapons"])):
                raise ValueError("no weapon in that slot")
            if what == "crew_move" and not [c for c in me["crew"] if c["id"] == a.get("crew")]:
                raise ValueError("no living crew member of this copy's own has that id (ids are in state: ships[my_ship].crew[].id)")
            order = {k: v for k, v in a.items() if k not in ("cmd", "id")}
            if ROLE == "HOST":
                WORLD.pending.append((time.monotonic() + FAIR, lambda: do_action(0, order)))
            else:
                GUEST["orders"] += 1
                if what == "power":
                    s = sys_of(me, a["system"])
                    d = (a["set"] - s["power"]) if a.get("set") is not None else int(a.get("delta", 1))
                    note("guest: click: system power (%d, %d, %d) sent to the host" % (me["systems"].index(s), s["type"], d))
                if what == "crew_move":
                    c = [c for c in me["crew"] if c["id"] == a["crew"]][0]
                    note("guest: ordered crew #%d (%s) to room %d slot %d" % (c["id"], c["race"], a["room"], a.get("square", -1) if a.get("square") is not None else -1))
                peer_send({"order": order})
            return {"action": what, "at_ms": now_ms(), "role": ROLE}
        if cmd == "quit":
            threading.Timer(0.2, lambda: os._exit(0)).start()
            return {"quitting": True}
    raise ValueError("unknown cmd '%s'" % cmd)


# ---------------------------------------------------------------- an organised game (mode=lobby), faked
#
# The real thing is pvp::Organiser (tested by pvp/tests/organiser_test.cpp). Here the "organiser" is a JSON file
# every fake copy in the folder reads and writes: enough for the MCP's launch_group / org / org_game plumbing.
ORG_FILE = os.path.join(DIR, "fake_org.json")
ORG_ME = {"id": -1, "role": "none", "name": "", "list": False, "problem": ""}
ORG_COLOURS = ["Blue", "Green", "Yellow", "Orange", "Purple", "Cyan", "Pink", "White"]


def org_load():
    try:
        with open(ORG_FILE) as f:
            return json.load(f)
    except (OSError, ValueError):
        return None


def org_save(g):
    tmp = ORG_FILE + ".%d" % os.getpid()
    with open(tmp, "w") as f:
        json.dump(g, f)
    os.replace(tmp, ORG_FILE)


def org_view():
    g = org_load()
    me = ORG_ME
    if g and me["id"] >= 0 and str(me["id"]) not in g["players"]:
        me.update({"id": -1, "role": "none", "problem": "the host removed you from the game"})
    if not g and me["id"] >= 0:
        me.update({"id": -1, "role": "none", "problem": "the host closed the game"})
    in_game = me["id"] >= 0 and g is not None
    out = {"on": True, "role": me["role"], "in_game": in_game, "joining": False, "my_id": me["id"], "problem": me["problem"], "name_field": me["name"], "lobby_port": int(CFG.get("lobby_port", 27016)),
           "screen": "choice" if not in_game else {"lobby": "lobby", "results": "lobby", "draft": "draft", "playing": "round"}[g["phase"]],
           "fight_link": {"started": False, "listen_port": 0, "ready": False}, "crew_tint": {"state": "not looked yet", "calls": 0, "ship_colours": []},
           "list": {"open": me["list"], "problem": "", "asked": ["any -> 127.0.0.1"] if me["list"] else [],
                    "games": [{"name": g["name"], "host": g["players"]["0"]["name"], "address": "127.0.0.1", "port": int(CFG.get("lobby_port", 27016)), "players": len(g["players"]), "slots": g["settings"]["slots"],
                               "phase": g["phase"]}] if me["list"] and g else []}}
    if in_game:
        others_ready = all(p["ready"] for k, p in g["players"].items() if k != "0")
        game = dict(g)
        game["can_start"] = g["phase"] == "lobby" and len(g["players"]) >= 2 and others_ready
        game["cannot_start_why"] = "" if game["can_start"] else ("waiting for players" if len(g["players"]) < 2 else "waiting for somebody to be ready")
        out["game"] = game
    return out


def org_act(req):
    me = ORG_ME
    op = req.get("op")
    g = org_load()
    def player(name, colour):
        return {"name": name, "colour": colour, "colour_name": ORG_COLOURS[colour], "ready": False, "connected": True, "ship": "", "ship_value": 0, "scrap": 0, "pick": -1, "offers": [], "wins": 0, "losses": 0}
    if op == "name":
        me["name"] = req.get("name", "")
        if g and me["id"] >= 0:
            g["players"][str(me["id"])]["name"] = me["name"]
            org_save(g)
    elif op == "host":
        g = {"id": os.getpid(), "name": (me["name"] or "Host") + "'s game", "phase": "lobby", "draft_no": 0,
             "settings": {"slots": int(CFG.get("slots", 4)), "rounds": 8, "scrap": int(CFG.get("scrap", 150)), "scrap_floor": 30, "draft": 3},
             "players": {"0": player(me["name"] or "Host", 0)}, "round": {"number": 0, "pairings": []}}
        me.update({"id": 0, "role": "host", "problem": "", "list": False})
        org_save(g)
        note("org: hosting game %d '%s'" % (g["id"], g["name"]))
    elif op in ("list", "list_close"):
        me["list"] = op == "list"
    elif op == "join":
        if not g:
            me["problem"] = "nobody answers at 127.0.0.1"
            raise ValueError(me["problem"])
        if g["phase"] != "lobby":
            raise ValueError("the game has already started")
        free = [i for i in range(1, g["settings"]["slots"]) if str(i) not in g["players"]]
        if not free:
            me["problem"] = "the game is full"
            raise ValueError(me["problem"])
        used = {p["colour"] for p in g["players"].values()}
        g["players"][str(free[0])] = player(me["name"] or "Player %d" % (free[0] + 1), [c for c in range(8) if c not in used][0])
        me.update({"id": free[0], "role": "client", "problem": "", "list": False})
        org_save(g)
    elif not g or me["id"] < 0:
        raise ValueError("not in a game")
    elif op == "colour":
        c = int(req.get("colour", 0))
        if c not in {p["colour"] for k, p in g["players"].items() if k != str(me["id"])}:
            g["players"][str(me["id"])].update({"colour": c, "colour_name": ORG_COLOURS[c]})
            org_save(g)
    elif op == "ready":
        g["players"][str(me["id"])]["ready"] = bool(req.get("on", True))
        org_save(g)
    elif op == "leave":
        if me["id"] == 0:
            os.remove(ORG_FILE)
        else:
            g["players"].pop(str(me["id"]), None)
            org_save(g)
        me.update({"id": -1, "role": "none"})
    elif me["id"] != 0 and op in ("settings", "kick", "start", "back"):
        raise ValueError("only the host")
    elif op == "settings":
        for k in ("slots", "rounds", "scrap", "draft"):
            if k in req:
                g["settings"][k] = int(req[k])
        for k, p in g["players"].items():
            p["ready"] = False
        org_save(g)
    elif op == "kick":
        if str(req.get("player")) not in g["players"] or str(req.get("player")) == "0":
            raise ValueError("nobody to kick in that slot")
        g["players"].pop(str(req.get("player")))
        org_save(g)
    elif op == "start":
        if len(g["players"]) < 2 or not all(p["ready"] for k, p in g["players"].items() if k != "0"):
            raise ValueError("waiting for players")
        g["draft_no"] += 1
        g["settings"]["draft_reference"] = 500
        n = 0
        for k in sorted(g["players"]):
            g["players"][k]["offers"] = [{"ship": "FAKE_SHIP_%d" % (n + i), "name": "Fake %d" % (n + i), "value": 400 + 37 * (n + i)} for i in range(3)]
            g["players"][k]["pick"] = -1
            n += 3
        g["phase"] = "draft"
        org_save(g)
    elif op == "pick":
        p = g["players"][str(me["id"])]
        i = int(req.get("index", 0))
        if g["phase"] != "draft" or not 0 <= i < len(p["offers"]) or p["pick"] >= 0:
            raise ValueError("not one of the ships offered")
        vals = [o["value"] for o in p["offers"]]
        p.update({"pick": i, "ship": p["offers"][i]["ship"], "ship_value": vals[i], "scrap": max(g["settings"]["scrap_floor"], g["settings"]["scrap"] - max(-((g["settings"]["scrap"] * 3 + 2) // 4), min((g["settings"]["scrap"] * 3 + 2) // 4, int((vals[i] - g["settings"]["draft_reference"]) / 2))))})
        if all(q["pick"] >= 0 for q in g["players"].values()):
            ids = sorted(int(k) for k in g["players"])
            g["round"] = {"number": 1, "pairings": [{"a": ids[i], "b": ids[i + 1] if i + 1 < len(ids) else -1, "host": ids[i], "host_addr": "", "host_port": 0, "done": False, "winner": -1} for i in range(0, len(ids), 2)]}
            g["phase"] = "playing"
        org_save(g)
    elif op == "back":
        g["phase"] = "lobby"
        org_save(g)
    else:
        raise ValueError("org: unknown op '%s'" % op)
    v = org_view()
    return {"op": op, "screen": v["screen"], "in_game": v["in_game"], "phase": (v.get("game") or {}).get("phase", "lobby")}


def serve_client(conn):
    f = conn.makefile("rwb")
    authed = False
    try:
        for line in f:
            try:
                req = json.loads(line)
                assert isinstance(req, dict)
            except (ValueError, AssertionError):
                f.write(b'{"ok":false,"error":"not a JSON object"}\n'); f.flush()
                return
            if not authed:
                if req.get("cmd") != "hello" or req.get("token") != TOKEN:
                    f.write((json.dumps({"id": req.get("id"), "ok": False, "error": "say hello first"}) + "\n").encode()); f.flush()
                    return
                authed = True
            try:
                ans = handle(req)
                ans = dict(ans, id=req.get("id"), ok=True)
            except (ValueError, KeyError, IndexError, StopIteration, TypeError) as e:
                ans = {"id": req.get("id"), "ok": False, "error": str(e) or type(e).__name__}
            f.write((json.dumps(ans) + "\n").encode()); f.flush()
    except OSError:
        pass
    finally:
        conn.close()


def main():
    global ROLE, PEER
    if CFG.get("test_api") != "1" or not CFG.get("test_api_port"):
        print("test interface is off (pvp_config.txt needs test_api=1 and test_api_port=)")
        while True:
            time.sleep(1)
    srv = None
    for port in range(int(CFG["test_api_port"]), int(CFG["test_api_port"]) + 8):
        try:
            srv = socket.socket()
            srv.bind(("127.0.0.1", port))
            srv.listen(4)
            PORT[0] = port
            break
        except OSError:
            srv = None
    if srv is None:
        sys.exit("no free test port")
    path = os.path.join(DIR, "pvp_test_api_%d.json" % PORT[0])
    with open(path, "w") as f:
        json.dump({"port": PORT[0], "pid": os.getpid(), "token": TOKEN, "tag": TAG, "api": 1, "build": "fake0001"}, f)
    import atexit
    atexit.register(lambda: os.path.exists(path) and os.remove(path))
    note("=== PvP session start, mod 0.10.0, protocol 20, Hyperspace fake")
    note("game data 00C0FFEE00C0FFEE (189 files under data/, by content), art and sound 0000000000000001 (3030 files, by name and size), from ftl.dat")
    note("=== TEST INTERFACE IS ON - 127.0.0.1:%d" % PORT[0])
    # mode=auto: connect to a host if there is one, else be the host.
    pvp_port = int(CFG.get("port", 27015))
    def link():
        global ROLE, PEER
        try:
            s = socket.create_connection(("127.0.0.1", pvp_port), timeout=0.5)
            s.settimeout(None)
            ROLE, PEER = "GUEST", s
            note("connected to 127.0.0.1 (we are GUEST)")
            note("handshake complete - ready")
            threading.Thread(target=guest_reader, args=(s,), daemon=True).start()
            threading.Thread(target=guest_loop, daemon=True).start()
            threading.Thread(target=guest_watch_log, daemon=True).start()
        except OSError:
            ls = socket.socket()
            ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            ls.bind(("127.0.0.1", pvp_port))
            ls.listen(1)
            ROLE = "HOST"
            threading.Thread(target=host_loop, daemon=True).start()
            conn, _ = ls.accept()
            PEER = conn
            note("connected to 127.0.0.1 (we are HOST)")
            note("handshake complete - ready")
            host_reader(conn)
    if CFG.get("mode") == "lobby":
        note("mode=lobby: nothing is connected until a game is hosted or joined")  # (an organised game: org_act)
    else:
        threading.Thread(target=link, daemon=True).start()
    while True:
        conn, _ = srv.accept()
        threading.Thread(target=serve_client, args=(conn,), daemon=True).start()


if __name__ == "__main__":
    main()
