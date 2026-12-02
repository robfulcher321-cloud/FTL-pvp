#!/usr/bin/env python3
"""Read pvp_netlog.txt from a two-copies test and report how far apart the
two games are (host-authoritative build, 0.6+).

  * Host -> guest: every change the host logs ("sync: host ship S ...") is
    matched to the first time the guest shows the same value. Expect about
    the guest delay (150 ms) plus a few ms.
  * Guest -> host: changes the guest makes to its own ship (host ship 1) are
    matched to when the host applies them (the guest's input lag).
  * Shots: every impact the host logs ("shot N hit/shield") is matched to the
    guest replaying it; problems the guest logged while replaying are listed.

Usage: sync_report.py pvp_netlog.txt [--since TIMESTAMP]
"""
import re
import sys
from collections import defaultdict

LINE = re.compile(r"^\[(\d+)\]\[([0-9A-F]+)\] (.*)$")
SYNC = re.compile(r"^sync: (host|guest) ship (\d) (crew|system|shield|hull|door|cloak|battery|shot|fire|drone|aboard|hack|stock|temporal|clone|ability|lockdown|room|crewfx) (\d+)(?: (.*?))? = (-?\d+)$")
PROBLEM = re.compile(r"^(?:guest|crew|drone): (?:guest )?(REPLAY MISMATCH|impact of shot|shot #\d+ never left|shot #\d+ reached its target before|our copy of the weapon never fired|volley #\d+: host made|can't make a copy of host projectile|removed a projectile only our copy made|.*COULDN'T TRANSFORM|the host has a fire on grid square|.*our copy of that drone hasn't made one)")


def match(events, src_role, dst_role, ship_filter=None, window=5000):
    out = defaultdict(list)
    for i, e in enumerate(events):
        t, role, ship, what, idx, extra, val = e
        if role != src_role or (ship_filter is not None and ship != ship_filter):
            continue
        found = None
        for e2 in events[i + 1:]:
            t2 = e2[0]
            if t2 - t > window:
                break
            if e2[1] == dst_role and e2[2:6] == (ship, what, idx, extra) and e2[6] == val:
                found = t2 - t
                break
        out[what].append((found, ship, idx, extra, val, t))
    return out


def show(title, rows):
    print(title)
    for what, lst in sorted(rows.items()):
        got = [r[0] for r in lst if r[0] is not None]
        miss = [r for r in lst if r[0] is None]
        if got:
            print(f"  {what:7s} n={len(got):3d}  avg {sum(got)/len(got):6.0f} ms  max {max(got):6d} ms")
        if miss:
            print(f"  {what:7s} {len(miss)} never shown on the other side, e.g. ship {miss[0][1]} {what} {miss[0][2]} {miss[0][3]} = {miss[0][4]}")
        slow = [r for r in lst if r[0] is not None and r[0] > 400]
        for r in slow[:5]:
            print(f"     slow: ship {r[1]} {what} {r[2]} {r[3]} = {r[4]}: {r[0]} ms")


def main():
    path = sys.argv[1]
    since = int(sys.argv[sys.argv.index("--since") + 1]) if "--since" in sys.argv else 0
    events, problems = [], []
    with open(path, errors="replace") as f:
        for raw in f:
            m = LINE.match(raw.strip())
            if not m or int(m.group(1)) < since:
                continue
            t, msg = int(m.group(1)), m.group(3)
            s = SYNC.match(msg)
            if s:
                events.append((t, s.group(1), int(s.group(2)), s.group(3), int(s.group(4)), s.group(5) or "", int(s.group(6))))
            if PROBLEM.match(msg):
                problems.append((t, msg))

    show("== host -> guest (expect ~150 ms: the guest's deliberate delay; 'shot' = impacts) ==", match(events, "host", "guest"))
    print()
    show("== guest's own actions -> host (guest input lag) ==", match(events, "guest", "host", ship_filter=1))
    print()
    print(f"== shot playback problems logged by the guest: {len(problems)} ==")
    for t, msg in problems[:20]:
        print(f"  [{t}] {msg}")


if __name__ == "__main__":
    main()
