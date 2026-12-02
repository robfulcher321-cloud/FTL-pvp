"""Compares what the two copies of a PvP fight show.

Both copies give their state in the HOST's numbering (ships "0" = the host's
ship, "1" = the guest's; DESIGN.md, PvpTestApi.cpp `Num`), crew carry the
number both copies use for them on the wire plus their owner, weapons / drones
/ doors / systems are in ship order. So the two states line up key by key; this
module walks them and sorts what differs into

  hard   values that must be the same once the fight has stood still for a
         moment (hull, power, health, who is where, what is open / on / dead)
  soft   values that move with time (charge, timers, health while it changes,
         positions on the way, oxygen): reported only beyond a tolerance that
         allows for the guest showing the fight `behind_ms` late
  info   what one copy's player sees and the other's doesn't have to (which
         weapon is armed, where the opponent's weapons are aimed, what the
         sensors show): never a difference

Python standard library only; used by the MCP server and tested offline.
"""

HARD, SOFT = "hard", "soft"

# Fields of each object: name -> None (hard) or a tolerance (soft). Anything
# not listed is info and is not compared.
SHIP_FIELDS = {"blueprint": None, "hull": None, "hull_max": None, "destroyed": None, "missiles": None, "drone_parts": None}
SHIELD_FIELDS = {"layers": None, "max": None, "super": None, "super_max": None, "charge": 0.35}
REACTOR_FIELDS = {"used": None, "max": None, "cap": None, "loss": None, "divide": None, "hacked": None, "battery": None, "battery_max": None}
SYSTEM_FIELDS = {"type": None, "power": None, "power_max": None, "health": None, "health_max": None, "manned": None, "manned_level": None,
                 "hack": None, "ion": None, "bonus": None, "battery": None, "cap": None, "loss": None, "divide": None,
                 "ion_timer": 0.6, "repair": 0.25, "damage": 0.25}
CREW_FIELDS = {"race": None, "aboard": None, "dead": None, "mind_controlled": None, "drone": None,
               "hp": 6.0, "hp_max": 0.5, "stun": 0.6}
WEAPON_FIELDS = {"name": None, "powered": None, "autofire": None, "charges": None, "boost": None, "charge": 0.6, "charge_max": 0.05}
DRONE_FIELDS = {"name": None, "type": None, "powered": None, "deployed": None, "dead": None, "hack": None}
DOOR_FIELDS = {"open": None, "health": None, "hacked": None, "ioned": None}
SIMPLE_BLOCKS = {
    "cloak": {"on": None, "cloaked": None, "timer": 0.6, "goal": 0.05},
    "battery": {"on": None, "timer": 0.6, "goal": 0.05},
    "hacking": {"active": None, "target": None, "timer": 0.6, "goal": 0.05},
    "mind": {"timer": 0.6, "goal": 0.05},
    "teleporter": {"charge": 0.6},
    "clone": {"cloning": None, "timer": 0.6, "goal": 0.05},
    "temporal": {"on": None, "fast": None, "room": None, "in_ship": None, "strength": None},
}


class Diffs:
    def __init__(self, slack):
        self.items = []
        self.slack = slack  # extra tolerance factor for the guest's delay

    def add(self, kind, path, host, guest, note=""):
        d = {"kind": kind, "path": path, "host": host, "guest": guest}
        if note:
            d["note"] = note
        self.items.append(d)

    def fields(self, path, h, g, spec):
        h, g = h or {}, g or {}
        for name, tol in spec.items():
            a, b = h.get(name), g.get(name)
            if a is None and b is None:
                continue
            if tol is None:
                if a != b:
                    self.add(HARD, path + "." + name, a, b)
            else:
                if not isinstance(a, (int, float)) or not isinstance(b, (int, float)) or isinstance(a, bool) or isinstance(b, bool):
                    if a != b:
                        self.add(HARD, path + "." + name, a, b, "one side has no value")
                elif abs(a - b) > tol * self.slack:
                    self.add(SOFT, path + "." + name, a, b, "differs by %.2f (allowed %.2f)" % (abs(a - b), tol * self.slack))


def crew_key(c):
    """The key that names the same crew member on both copies."""
    if c.get("id") is not None:
        return (c.get("owner"), c.get("id"))
    return None


def align_crew(host_list, guest_list):
    """Pairs crew of the two copies: by (owner, id); those without a number by (owner, race, room), in order."""
    pairs, only_host, only_guest = [], [], []
    g_by_key = {}
    g_unkeyed = []
    for c in guest_list:
        k = crew_key(c)
        if k is not None and k not in g_by_key:
            g_by_key[k] = c
        else:
            g_unkeyed.append(c)
    h_unkeyed = []
    for c in host_list:
        k = crew_key(c)
        if k is not None and k in g_by_key:
            pairs.append((c, g_by_key.pop(k)))
        elif k is None:
            h_unkeyed.append(c)
        else:
            only_host.append(c)
    g_left = g_unkeyed + list(g_by_key.values())
    for c in h_unkeyed + only_host:
        match = None
        if crew_key(c) is None:
            for o in g_left:
                if crew_key(o) is None and o.get("owner") == c.get("owner") and o.get("race") == c.get("race") and o.get("room") == c.get("room"):
                    match = o
                    break
        if match is not None:
            g_left.remove(match)
            pairs.append((c, match))
        elif c not in only_host:
            only_host.append(c)
    # (those of only_host that were looked at above stay there)
    only_host = [c for c in only_host if not any(c is p[0] for p in pairs)]
    only_guest = g_left
    return pairs, only_host, only_guest


def _crew_label(c):
    return "crew[owner %s #%s %s]" % (c.get("owner"), c.get("id"), c.get("race"))


def compare_ship(d, key, h, g):
    p = "ships.%s" % key
    d.fields(p, h, g, SHIP_FIELDS)
    d.fields(p + ".shields", h.get("shields"), g.get("shields"), SHIELD_FIELDS)
    d.fields(p + ".reactor", h.get("reactor"), g.get("reactor"), REACTOR_FIELDS)

    hs, gs = h.get("systems") or [], g.get("systems") or []
    if [s.get("type") for s in hs] != [s.get("type") for s in gs]:
        d.add(HARD, p + ".systems", [s.get("type") for s in hs], [s.get("type") for s in gs], "the two copies of this ship have different systems")
    else:
        seen = {}
        for a, b in zip(hs, gs):
            n = seen.get(a.get("type"), 0)
            seen[a.get("type")] = n + 1
            label = "%s.system[%s%s]" % (p, a.get("name") or a.get("type"), "" if n == 0 else " #%d" % (n + 1))
            d.fields(label, a, b, SYSTEM_FIELDS)

    # oxygen per room
    hr, gr = h.get("rooms") or [], g.get("rooms") or []
    if len(hr) != len(gr):
        d.add(HARD, p + ".rooms", len(hr), len(gr), "different number of rooms")
    else:
        for a, b in zip(hr, gr):
            if isinstance(a.get("o2"), (int, float)) and isinstance(b.get("o2"), (int, float)) and abs(a["o2"] - b["o2"]) > 4.0 * d.slack:
                d.add(SOFT, "%s.room[%s].o2" % (p, a.get("room")), a["o2"], b["o2"])

    pairs, only_h, only_g = align_crew(h.get("crew") or [], g.get("crew") or [])
    for c in only_h:
        d.add(HARD, "%s.%s" % (p, _crew_label(c)), "aboard (room %s)" % c.get("room"), None, "only the host has this crew member aboard this ship")
    for c in only_g:
        d.add(HARD, "%s.%s" % (p, _crew_label(c)), None, "aboard (room %s)" % c.get("room"), "only the guest has this crew member aboard this ship")
    for a, b in pairs:
        label = "%s.%s" % (p, _crew_label(a))
        spec = dict(CREW_FIELDS)
        if not a.get("moving") and not a.get("dead"):
            # Standing still on the host: the same room, the same square (the one
            # under its feet on each screen, and the one it was sent to), the same spot.
            # While it walks, where it is right now is a matter of the guest's delay.
            # (The guest's copy never "moves": it is put where the host's is every frame.)
            spec.update({"room": None, "square": None, "at_square": None, "x": 3.0, "y": 3.0})
        if a.get("dead") or b.get("dead"):
            spec.pop("hp", None)
        d.fields(label, a, b, spec)

    for name, spec in (("weapons", WEAPON_FIELDS), ("artillery", {"name": None, "charge": 0.6, "charge_max": 0.05}), ("drones", DRONE_FIELDS), ("doors", DOOR_FIELDS)):
        hl, gl = h.get(name) or [], g.get(name) or []
        if len(hl) != len(gl):
            d.add(HARD, "%s.%s" % (p, name), len(hl), len(gl), "different number of %s" % name)
            continue
        for i, (a, b) in enumerate(zip(hl, gl)):
            d.fields("%s.%s[%d]" % (p, name, i), a, b, spec)

    hf = sorted((f[0], f[1]) for f in h.get("fires") or [])
    gf = sorted((f[0], f[1]) for f in g.get("fires") or [])
    if hf != gf:
        d.add(HARD, p + ".fires", hf, gf, "burning squares differ")
    hb = sorted((b[0], b[1]) for b in h.get("breaches") or [])
    gb = sorted((b[0], b[1]) for b in g.get("breaches") or [])
    if hb != gb:
        d.add(HARD, p + ".breaches", hb, gb, "hull breaches differ")

    for name, spec in SIMPLE_BLOCKS.items():
        a, b = h.get(name) or {}, g.get(name) or {}
        if bool(a) != bool(b):
            d.add(HARD, "%s.%s" % (p, name), "present" if a else "absent", "present" if b else "absent", "only one copy of this ship has the system")
        else:
            d.fields("%s.%s" % (p, name), a, b, spec)
    if "drone" in (h.get("hacking") or {}) or "drone" in (g.get("hacking") or {}):
        d.fields(p + ".hacking.drone", (h.get("hacking") or {}).get("drone"), (g.get("hacking") or {}).get("drone"), {"powered": None, "deployed": None, "dead": None, "arrived": None, "x": 6.0, "y": 6.0})
    if (h.get("augments") or {}) != (g.get("augments") or {}):
        d.add(HARD, p + ".augments", h.get("augments"), g.get("augments"))


def compare_states(host, guest):
    """Returns {"equal", "hard", "soft", "notes", "summary"} for two `state` answers (host's first)."""
    notes = []
    hi, gi = host.get("info") or {}, guest.get("info") or {}
    if hi.get("role") != "HOST" or gi.get("role") != "GUEST":
        notes.append("roles are %s / %s, expected HOST / GUEST: the first state must be the host's" % (hi.get("role"), gi.get("role")))
    behind = gi.get("behind_ms")
    behind = behind if isinstance(behind, (int, float)) and behind > 0 else 100
    # The guest shows the fight `behind` ms late; timers move 1 per second.
    d = Diffs(slack=1.0 + min(behind, 600) / 400.0)
    for name in ("build", "pvp_version", "protocol", "data_hash", "fight"):
        if hi.get(name) != gi.get(name):
            d.add(HARD, "info." + name, hi.get(name), gi.get(name))
    hs, gs = host.get("ships") or {}, guest.get("ships") or {}
    if not hs or not gs:
        notes.append("no ships: host has %d, guest has %d (are both copies in a fight?)" % (len(hs), len(gs)))
    for key in sorted(set(hs) | set(gs)):
        if key not in hs or key not in gs:
            d.add(HARD, "ships." + key, "present" if key in hs else "missing", "present" if key in gs else "missing")
            continue
        if hs[key].get("ship") != int(key) or gs[key].get("ship") != int(key):
            notes.append("ships.%s: a copy numbered it %s / %s" % (key, hs[key].get("ship"), gs[key].get("ship")))
        compare_ship(d, key, hs[key], gs[key])
    # Projectiles: positions are the host's, shown later; only how many there are per owner is compared.
    def count(st):
        out = {}
        for pr in st.get("projectiles") or []:
            if not pr.get("dying"):
                out[pr.get("owner")] = out.get(pr.get("owner"), 0) + 1
        return out
    if count(host) != count(guest):
        d.add(SOFT, "projectiles (alive, by owner)", count(host), count(guest), "in flight; the guest's are a moment behind")
    he, ge = host.get("environment") or {}, guest.get("environment") or {}
    for k in sorted(set(he) | set(ge)):
        if he.get(k) != ge.get(k):
            d.add(HARD, "environment." + k, he.get(k), ge.get(k))
    hard = [x for x in d.items if x["kind"] == HARD]
    soft = [x for x in d.items if x["kind"] == SOFT]
    problems = gi.get("problems") or {}
    bad = {k: v for k, v in problems.items() if v}
    if bad:
        notes.append("the guest counts sync problems: %s" % bad)
    if (hi.get("problems") or {}).get("frame_self_check"):
        notes.append("the host's frame self-check failed %s time(s)" % hi["problems"]["frame_self_check"])
    return {"equal": not hard, "hard": hard, "soft": soft, "notes": notes, "behind_ms": gi.get("behind_ms"),
            "summary": "%d hard difference(s), %d soft, guest %s ms behind" % (len(hard), len(soft), gi.get("behind_ms"))}


def persistent(results):
    """Of several compare_states results taken a moment apart, what differed every time (timing noise drops out)."""
    if not results:
        return {"equal": False, "hard": [], "soft": [], "notes": ["no samples"], "summary": "no samples"}
    def keys(r, kind):
        return {x["path"] for x in r[kind]}
    last = results[-1]
    hard_paths = set.intersection(*[keys(r, "hard") for r in results])
    soft_paths = set.intersection(*[keys(r, "soft") | keys(r, "hard") for r in results]) - hard_paths
    out = dict(last)
    out["hard"] = [x for x in last["hard"] if x["path"] in hard_paths]
    out["soft"] = [x for x in last["soft"] + last["hard"] if x["path"] in soft_paths]
    out["transient"] = sorted(set().union(*[keys(r, "hard") for r in results]) - hard_paths)
    out["samples"] = len(results)
    out["equal"] = not out["hard"]
    out["summary"] = "%d hard difference(s) in all %d samples, %d soft, %d seen only in passing" % (len(out["hard"]), len(results), len(out["soft"]), len(out["transient"]))
    return out


# ---- the log: `sync:` lines

def sync_key(line):
    """'[t][TAG] sync: host ship 0 hull 0 points = 28' -> ('ship 0 hull 0 points = 28', t). None for other lines."""
    at = line.find("] sync: ")
    if at < 0:
        return None
    rest = line[at + 8:]
    for who in ("host ", "guest "):
        if rest.startswith(who):
            rest = rest[len(who):]
            break
    else:
        return None
    try:
        t = int(line[1:line.index("]")])
    except ValueError:
        t = 0
    return rest.strip(), t


def pair_sync(host_lines, guest_lines):
    """Pairs the host's and the guest's `sync:` lines (same text after 'host' / 'guest'), in order.
    Returns {"paired", "delay_ms" (median), "host_only", "guest_only"}."""
    waiting = {}
    for line in guest_lines:
        k = sync_key(line)
        if k:
            waiting.setdefault(k[0], []).append(k[1])
    paired, delays, host_only = 0, [], []
    for line in host_lines:
        k = sync_key(line)
        if not k:
            continue
        q = waiting.get(k[0])
        if q:
            delays.append(q.pop(0) - k[1])
            paired += 1
        else:
            host_only.append(k[0])
    guest_only = [text for text, q in waiting.items() for _ in q]
    delays.sort()
    return {"paired": paired, "delay_ms": delays[len(delays) // 2] if delays else None, "host_only": host_only, "guest_only": guest_only}
