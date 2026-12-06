import re, glob, os, sys, json
D = sys.argv[1]
txt = ''
for f in glob.glob(os.path.join(D, '*.xml*')):
    txt += open(f, errors='ignore').read()
bps = {}
for m in re.finditer(r'<shipBlueprint\s+name="([^"]+)"([^>]*)>', txt):
    a = m.group(2)
    lay = re.search(r'layout="([^"]+)"', a)
    if lay: bps.setdefault(m.group(1), lay.group(1))
lists = {}
for m in re.finditer(r'<blueprintList\s+name="([^"]+)"[^>]*>(.*?)</blueprintList>', txt, re.S):
    lists.setdefault(m.group(1), re.findall(r'<name[^>]*>\s*([^<\s]+)\s*</name>', m.group(2)))
def expand(n, seen=None):
    seen = seen or set()
    if n in seen: return set()
    seen.add(n)
    if n in lists:
        out = set()
        for x in lists[n]: out |= expand(x, seen)
        return out
    return {n}
AI_LISTS = """LIST_SHIPS_PIRATE_ALL LIST_SHIPS_SLAVER_ALL LIST_SHIPS_REBEL_FIGHT LIST_SHIPS_AUTO_FIGHT LIST_SHIPS_MANTIS_FIGHT
LIST_SHIPS_FREEMANTIS_FIGHT LIST_SHIPS_SLUG_FIGHT LIST_SHIPS_ZOLTAN_FIGHT LIST_SHIPS_LANIUS_FIGHT LIST_SHIPS_ENGI_FIGHT
LIST_SHIPS_ROCK_FIGHT LIST_SHIPS_CRYSTAL_FIGHT LIST_SHIPS_FED_FIGHT LIST_SHIPS_LOSTSUN_FIGHT LIST_SHIPS_COALITION_FIGHT
LIST_SHIPS_DUSKBRINGER_FIGHT LIST_SHIPS_ORCHID_FIGHT LIST_SHIPS_VAMPWEED_FIGHT LIST_SHIPS_DYNASTY_FIGHT LIST_SHIPS_SUZERAIN_FIGHT
LIST_SHIPS_MILITIA_FIGHT LIST_SHIPS_CULTIST_FIGHT LIST_SHIPS_CLAN_FIGHT LIST_SHIPS_SEPARATIST_FIGHT LIST_SHIPS_LEECH_FIGHT
LIST_SHIPS_SHELL_FIGHT LIST_SHIPS_SIREN_FIGHT LIST_SHIPS_MORPH_FIGHT LIST_SHIPS_OUTCAST_FIGHT LIST_SHIPS_UNION_FIGHT
LIST_SHIPS_HEKTAR_FIGHT LIST_SHIPS_SSLG_FIGHT LIST_SHIPS_BISHOP_FIGHT LIST_SHIPS_ALKRAM_FIGHT LIST_SHIPS_CARETAKER_FIGHT
LIST_SHIPS_INFERNUM_FIGHT LIST_SHIPS_GHOST LIST_SHIPS_HACKER LIST_SHIPS_KNIGHT""".split()
ai = set()
for l in AI_LISTS: ai |= expand(l)
def layout(name):
    lay = bps.get(name)
    if not lay: return None
    t = os.path.join(D, lay + '.txt'); x = os.path.join(D, lay + '.xml')
    if not os.path.exists(t) or not os.path.exists(x): return None
    tok = open(t, errors='ignore').read().split()
    ell = None; rooms = []
    i = 0
    while i < len(tok):
        if tok[i] == 'ELLIPSE': ell = tuple(int(v) for v in tok[i+1:i+5]); i += 5; continue
        if tok[i] == 'ROOM': rooms.append(tuple(int(v) for v in tok[i+1:i+6])); i += 6; continue
        i += 1
    xm = open(x, errors='ignore').read()
    im = re.search(r'<img\s+x="(-?\d+)"\s+y="(-?\d+)"\s+w="(\d+)"\s+h="(\d+)"', xm)
    if not rooms or not im or not ell: return None
    minx = min(r[1] for r in rooms); miny = min(r[2] for r in rooms)
    rw = (max(r[1] + r[3] for r in rooms) - minx) * 35; rh = (max(r[2] + r[4] for r in rooms) - miny) * 35
    ix, iy, iw, ih = (int(v) for v in im.groups())
    a, b = ell[0], ell[1]
    L = min(ix, 0, rw // 2 - a); R = max(ix + iw, rw, rw // 2 + a)
    T = min(iy, 0, rh // 2 - b); B = max(iy + ih, rh, rh // 2 + b)
    return dict(w=R - L, h=B - T, img=(ix, iy, iw, ih), rooms=(minx, miny, rw, rh), ell=(a, b), offgrid=(minx, miny) != (0, 0))
players = [n for n in bps if re.match(r'(PLAYER_SHIP|CREW_SHIP|VANILLA_SHIP|ELITE_SHIP|SECRET_SHIP|SPECIAL_SHIP)', n)]
P = {n: layout(n) for n in players}; P = {k: v for k, v in P.items() if v}
A = {n: layout(n) for n in ai}; missingA = sorted(n for n, v in A.items() if not v); A = {k: v for k, v in A.items() if v}
def scale(o, e):
    sc = 1.0
    if o['w'] + e['w'] > 1278: sc = 1258 / (o['w'] + e['w'])
    mh = max(o['h'], e['h'])
    if mh > 558: sc = min(sc, 558 / mh)
    import math
    sc = math.floor(sc * 100) / 100
    return sc
res = {}
for group, S in (('ai', A), ('player', P)):
    for n, e in S.items():
        worst = min((scale(o, e), on) for on, o in P.items())
        res[n] = dict(group=group, w=e['w'], h=e['h'], worst_scale=worst[0], worst_with=worst[1], offgrid=e['offgrid'], img=e['img'], rooms=e['rooms'], ell=e['ell'])
json.dump(dict(res=res, missing_ai=missingA, n_ai=len(A), n_player=len(P)), open('/home/claude/sweep/result.json', 'w'), indent=1)
print('AI ships measured', len(A), 'missing layout', len(missingA), '| player ships', len(P))
bad = [(v['worst_scale'], n) for n, v in res.items() if v['worst_scale'] < 0.5]
print('need scale below 0.5 (would NOT fit):', len(bad), bad[:20])
for g in ('ai', 'player'):
    xs = sorted((v['worst_scale'], n, v['w'], v['h'], v['worst_with']) for n, v in res.items() if v['group'] == g)
    print(g, 'smallest worst-case scales:', xs[:6])
print('ships whose room grid does not start at 0,0:', sum(1 for v in res.values() if v['offgrid']))
