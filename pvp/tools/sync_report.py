#!/usr/bin/env python3
"""Read pvp_netlog.txt from a two-copies test and report how far behind the
copy is for each synced mechanic, and how far apart shots land.

Usage: sync_report.py pvp_netlog.txt [--since TIMESTAMP]
"""
import re
import sys
from collections import defaultdict

LINE = re.compile(r"^\[(\d+)\]\[([0-9A-F]+)\] (.*)$")
SYNC = re.compile(r"^sync: (mine|copy) (crew|system|shield) (\d+)(?: (.*))? = (-?\d+)$")
SHOT = re.compile(r"^combat: (my|their) shot #(\d+) (\S+) landed after (\d+) ms$")


def main():
    path = sys.argv[1]
    since = 0
    if "--since" in sys.argv:
        since = int(sys.argv[sys.argv.index("--since") + 1])

    events = []  # (t, inst, kind, what, idx, value)
    shots = defaultdict(dict)  # (attacker inst, shotNo) -> {"my": t, "their": t}
    instances = []
    with open(path, errors="replace") as f:
        for raw in f:
            m = LINE.match(raw.strip())
            if not m:
                continue
            t, inst, msg = int(m.group(1)), m.group(2), m.group(3)
            if t < since:
                continue
            if inst not in instances:
                instances.append(inst)
            s = SYNC.match(msg)
            if s:
                events.append((t, inst, s.group(1), s.group(2), int(s.group(3)), s.group(4) or "", int(s.group(5))))
                continue
            s = SHOT.match(msg)
            if s:
                shots[(inst, s.group(1), int(s.group(2)))] = (t, s.group(3))

    # Changes made by the owner, matched to the first time the other game's
    # copy shows the same value afterwards.
    print("== sync latency (owner change -> copy shows it) ==")
    rows = defaultdict(list)
    for i, (t, inst, who, what, idx, extra, val) in enumerate(events):
        if who != "mine":
            continue
        for (t2, inst2, who2, what2, idx2, extra2, val2) in events[i + 1:]:
            if inst2 != inst and who2 == "copy" and what2 == what and idx2 == idx and val2 == val:
                rows[what].append((t2 - t, inst, idx, extra, val))
                break
            if t2 - t > 15000:
                rows[what].append((None, inst, idx, extra, val))
                break
    for what, lst in rows.items():
        got = [r[0] for r in lst if r[0] is not None]
        missing = [r for r in lst if r[0] is None]
        if got:
            print(f"{what:7s} n={len(got):3d}  avg {sum(got)/len(got):6.0f} ms  max {max(got):6d} ms")
        for r in missing:
            print(f"{what:7s} NEVER SHOWN on copy: {r[1]} {what} {r[2]} {r[3]} = {r[4]}")
    for what, lst in rows.items():
        for lat, inst, idx, extra, val in lst:
            if lat is not None and lat > 400:
                print(f"   slow: {inst} {what} {idx} {extra} = {val}: {lat} ms")

    print("\n== shots (attacker 'my shot' vs defender 'their shot', same number) ==")
    if len(instances) >= 2:
        for (inst, kind, no), (t, weapon) in sorted(shots.items()):
            if kind != "my":
                continue
            other = [k for k in shots if k[0] != inst and k[1] == "their" and k[2] == no]
            if not other:
                print(f"{inst} shot #{no} {weapon}: no matching landing on the other game")
                continue
            t2, _ = shots[other[0]]
            print(f"{inst} shot #{no:3d} {weapon:20s} defender lands {t2 - t:+5d} ms vs attacker")


if __name__ == "__main__":
    main()
