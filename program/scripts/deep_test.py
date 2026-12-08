"""Deep test: plays every supported version of Final Fantasy IV: The Complete Collection through the same
scripted routes and compares the result with the last accepted run. Standard library only. Needs your own
dumps and decrypted EBOOT.BINs; nothing it makes may be committed (it all lands in recompiled/deep-test,
which git ignores).

    python program/scripts/deep_test.py                 run everything, compare with the baseline
    python program/scripts/deep_test.py --accept        also make this run the new baseline
    python program/scripts/deep_test.py --only ULES01521 --scenarios title
    python program/scripts/deep_test.py --interp        the interpreter alone (no recompiled code)

For each version that "--cli scan" reports ready (a dump and its decrypted EBOOT.BIN in the games folder):
  1. copies the built programs (builds/ by default) to <out>/bin, so a running builds\\rw.exe is never
     locked;
  2. runs each scenario headless ("--cli boot <version> --vblanks N" with scripted buttons) in a fresh data
     folder (an empty memory stick, or the one another scenario left: "load" starts from the save "save"
     wrote, so it runs after it): screenshots every few seconds and the boot report;
  2b. (unless --interp) before the scenarios, recompiles each version's code once into <out>/recomp, with
     the entry points earlier runs found on the interpreter (hints.txt), and the scenarios run on it;
  3. checks health (exit code, a picture that isn't blank at the end, no "not written yet" stops, no
     unknown system calls, a save where the scenario saves) and lists the GE features drawn only
     approximately; compares every screenshot
     with the baseline: the run is deterministic (the clock is the vblank count), so any change shows up.
     Sound is silent until phase 6 and isn't checked yet.

<out>/report.html shows the summary and, for each changed screenshot, baseline / now / the changed pixels.
Exit code: 0 all healthy (changes are listed for review), 1 a health check failed, 2 setup problem.
"""
import argparse
import concurrent.futures
import hashlib
import html
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import time
import zlib

ROOT = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
EXE = '.exe' if os.name == 'nt' else ''

# ---- buttons (PSP_CTRL_* bits, pspsdk pspctrl.h) -----------------------------------------------------------
START, CROSS, CIRCLE, TRIANGLE = 0x0008, 0x4000, 0x2000, 0x1000
L_TRIGGER, R_TRIGGER = 0x0100, 0x0200
UP, RIGHT, DOWN, LEFT = 0x0010, 0x0020, 0x0040, 0x0080
# Confirm and cancel: Cross and Circle on a European or American console, the other way round on a Japanese
# one (the game asks the console, sceImposeGetLanguageMode). Scenarios use these; for_version maps them.
OK, BACK = 0x10000, 0x20000
JAPANESE = ('NPJH50414',)


def presses(vblanks, mask, length=6):
    return [(v, v + length - 1, mask) for v in vblanks]


def hold(a, b, mask):
    return [(a, b, mask)]


def mash(a, b, mask, every=12):
    """mask pressed for the first half of every `every` vblanks from a to b."""
    return [(a, b, mask, every)]


def dash(a, b, direction):
    """Walking while Cross is held runs (twice as fast). Cross is confirm or cancel depending on the
    console, so both are held: the same on every version."""
    return [(a, b, direction | OK | BACK)]


def for_version(events, ver):
    ok, back = (CIRCLE, CROSS) if ver in JAPANESE else (CROSS, CIRCLE)
    return [(e[0], e[1], (e[2] & 0xFFFF) | (ok if e[2] & OK else 0) | (back if e[2] & BACK else 0)) + tuple(e[3:])
            for e in events]


def input_string(events):
    return ','.join('%d-%d:%X' % e[:3] + ''.join('/%d' % x for x in e[3:]) for e in sorted(events))


# ---- scenarios -------------------------------------------------------------------------------------------
# name: (vblanks, screenshot every, first screenshot, presses, versions or None[, options])
# options: 'saves': the scenario must leave a save on the memory stick; 'from': start with the memory stick
# that scenario left (it runs after it); 'draw_from': draw nothing before that vblank (--draw-from), which
# runs a long scenario about five times faster and changes nothing else.
# Start on "PRESS ANY BUTTON" opens the collection menu, confirm picks Final Fantasy IV, then New Game (or
# Load Game, where the cursor starts once there is a save), and confirm pulses go through the opening
# (airships, the Red Wings, Mysidia).
OPENING = presses([2400], START) + presses([2700], OK)

# The save route, the same on every version (only confirm and cancel swap). Confirm every 12 vblanks
# through the opening; free control in Baron Castle by 26,720 (Europe, USA) or 26,840 (Japan: longer
# texts), so the walk starts at S. Cecil's tile (x, y at 0x08C4F5F8 / 0x08C4F5FA in the USA game) showed
# the way. Each scene (Rosa, Cid, the maid, the night) lasts a different time per language, so the leg
# after one ends against a wall (A, B, C) and the versions are in step again from there.
S, A, B, C, T = 26870, 29230, 31600, 31940, 47080


def save_menu(t):
    """On the world map: Triangle opens the menu, Save is its 9th entry, then Data 01."""
    return presses([t], TRIANGLE) + presses(range(t + 60, t + 188, 16), DOWN) + presses([t + 200, t + 500], OK)


TO_SAVE = (OPENING + mash(3300, 26860, OK)
           # throne-room hall down to 1F, row 11; left to the wall; up the stairs; left along the corridor
           + dash(S, S + 300, DOWN) + dash(S + 301, S + 420, LEFT) + dash(S + 421, S + 510, UP)
           + dash(S + 511, S + 660, LEFT)
           # down the West Tower (Rosa) and out into the yard, to its south wall
           + hold(S + 661, A, DOWN) + mash(S + 661, A, OK | BACK)
           # two left, up past Cid into the maid's room, to its top wall
           + dash(A + 1, A + 30, LEFT) + hold(A + 31, B, UP) + mash(A + 31, B, OK | BACK)
           # right to (8,4); the maid speaks and leaves; down to the wall
           + hold(B + 1, B + 40, RIGHT) + hold(B + 41, C, DOWN) + mash(B + 1, C, OK | BACK)
           # up two, right into Cecil's room, left to the bed; the night, the morning, the prologue
           + dash(C + 1, C + 25, UP) + dash(C + 26, C + 200, RIGHT) + hold(C + 201, C + 500, LEFT)
           + mash(C + 201, 46900, OK | BACK)
           # the world map (control at about 47,010, Japan 47,060): menu, Save, Data 01
           + save_menu(T))

THREE = ['ULUS10560', 'ULES01521', 'NPJH50414']


def overwrite(t):
    """Data 01 holds a save already: "Overwrite?" with the cursor on No; up to Yes."""
    return presses([t + 600], UP) + presses([t + 650], OK)

# ---- the story route (load the save, Mist cave, Mist Dragon, village of Mist, Titan) ---------------------
# A route this long can't be timed: random battles, scenes and dialogs last a different time on every
# version. So from FREE_FROM the input timeline runs only while the game gives the player control (the
# field is active, no battle scene, no window open), confirm pulses play in between, and the walk is steered
# by Cecil's tile (--walk legs end on a tile, a map change or a wall). Addresses: DESIGN.md, "Scripted
# walking".
FIELD, WINDOW, TILE, STEP = 0x08BF8004, 0x08BF7560, 0x08C4F5F8, 0x08C4F5EA
BATTLE = {'ULUS10560': 0x08ABE11C, 'ULES01521': 0x08ABE0DC, 'NPJH50414': 0x08ABE1EC}
# non-zero while the Mist Dragon is mist: it counters every attack then, so the confirm pulses stop
MIST = {'ULUS10560': 0x08AE6084, 'ULES01521': 0x08AE6044, 'NPJH50414': 0x08AE6154}
FREE_FROM = 4450


def absolute(start, path):
    """'U9 L3' from (x, y) as legs to absolute tiles: ['U<y-9>', 'L<x-3>']."""
    x, y = start
    out = []
    for leg in path.split():
        d, n = leg[0], int(leg[1:])
        if d in 'UD':
            y += n if d == 'D' else -n
            out.append('%s%d' % (d, y))
        else:
            x += n if d == 'R' else -n
            out.append('%s%d' % (d, x))
    return out


# Baron's gate (107,145) to the Mist cave; the last leg ends in the cave's entrance (a map change)
WORLD = absolute((107, 145), 'D1 L3 U9 D1 R2 U4 L10 U2 L4 D1 L15 U10 R4 U4')[:-1] + ['U100']
# the cave (32x32) from (2,28) to the exit at (27,4), the Mist Dragon on the way
CAVE = absolute((2, 28), 'U1 R9 D1 R1 D1 R1 D1 R7 U5 L7 U1 L1 U3 L6 U2 L1 U1 L1 U9 R1 U1 R2 U1 R9 D1 R3 '
                         'D6 R2 D1 R1 D1 R1 D2 R1 D2 R3 U19')
# out at (89,107), east and north to the village of Mist; into it at (4,13) and east along row 13 until the
# bomb ring goes off (legs against a wall end after a second)
VILLAGE = ['R96', 'U106', 'R200', 'D14', 'U13', 'R13', 'D18', 'R20', 'U13', 'R28']
# from (108,105) up the gap at x 109 to the desert at row 96, east to x 130 and north into Kaipo by the oasis
# (130,91); through its gate the inn scene starts by itself (Cecil carries Rydia in; the night, the General)
KAIPO = ['U104', 'R109', 'U96', 'R130', 'U80', 'U21']


def patient(legs, n=4):
    """Each leg but the last n times over: a leg already reached ends at once, so a townsperson in the way
    (a leg also ends after a second without a step) holds Cecil up to n seconds instead of sending him
    on to the next leg from the wrong tile. The last leg (through a door: a map change) once."""
    return [l for leg in legs[:-1] for l in [leg] * n] + legs[-1:]


def exact(legs):
    """Lowercase legs walk back a step too far (a random battle that starts as a step ends can add one);
    the last leg (into a cave: a map change) stays as it is."""
    return [l.lower() for l in legs[:-1]] + legs[-1:]


# After the night attack (2026-12-07, DESIGN.md "Scripted walking"): from the inn's counter (15,8) out of its
# door (21,13) to Kaipo at (15,14); Rosa's house is the door at (29,9) (the kitchen; her room is up the
# corridor, and stepping in starts her scene, which takes Cecil to her bed at (7,4)); out again at (29,10),
# down through the town to its way out (16,27), past wandering townspeople (patient legs).
INN_OUT = patient(['R19', 'D10', 'R21', 'D20'])
TO_ROSA = patient(['R19', 'U13', 'R22', 'U12', 'R25', 'U11', 'R29', 'U0'])
ROSA_OUT = patient(['D5', 'L5', 'D30'])
KAIPO_OUT = patient(['L24', 'D12', 'L19', 'D14', 'L17', 'D21', 'L16', 'D30'])
# the world map from Kaipo (130,92) north-east through the desert to the Underground Waterway's cave at
# (143,70) (tile 0x40, terrain class 6: DESIGN.md "Scripted walking")
TO_WATERWAY = exact(['R131', 'U91', 'R132', 'U77', 'R135', 'U76', 'R138', 'U75', 'R139', 'U73', 'R140', 'U71', 'R143', 'U60'])
# in the cave from (26,29) along the bottom and up the ladder at x 7 to Tellah, who stands at its top (7,15);
# confirm there and he joins ("Return to Kaipo! Begone!" until Rosa's scene has been seen)
TO_TELLAH = exact(['U28', 'L21', 'U26', 'L19', 'U25', 'L15', 'U23', 'L14', 'U22', 'L7', 'U16']) + ['U16']
# the clock values of these walks: each one after the scene before it (the inn's night ends at clock 8073 on
# USA, Rosa's scene at 8358)
ROSA_WALKS = [(4500, KAIPO), (8300, INN_OUT), (8320, TO_ROSA), (8330, ['U6']), (8370, ROSA_OUT), (8380, KAIPO_OUT),
              (8390, TO_WATERWAY), (8460, TO_TELLAH)]
# Past Tellah (2026-12-08, DESIGN.md "Scripted walking"), each walk one map; "W" legs wait for control after a
# scene or a ladder, and from LAKE_FLEE on the party runs from random battles (L+R held for the first 1,500
# vblanks of each; Attack alone loses to the Red Mousses). Tellah's "joined the party" first; up his ladder to
# (7,13), onto the ledge and up the ladder at (6,12) to the upper level (layer B), round to the exit (2,1)
PAST_TELLAH = ['W200', 'u13', 'l6', 'U11', 'W60', 'u10', 'r7', 'u7', 'l5', 'u6', 'l3', 'u4', 'l2', 'U1']
# Underground Waterway B2 (32x31) from (26,28), over the bridges to the save room's door (2,17)
B2_TO_SAVE_ROOM = ['W30', 'u21', 'r27', 'u20', 'r28', 'u17', 'r29', 'u13', 'l28', 'u9', 'l26', 'd11', 'd12', 'l25',
                   'd23', 'l24', 'd25', 'l22', 'u24', 'u20', 'l20', 'd21', 'l18', 'd25', 'l12', 'd27', 'l10', 'd28', 'l6',
                   'u27', 'l5', 'u19', 'l4', 'u18', 'l2', 'U17']
# the save room (9x14) from (4,11): up onto the save point starts the camp scene ("Who is Anna?"), which
# revives Rydia; then out at the top (4,1). The scene gives control between its lines (about 780 vblanks of
# it on USA), so the walk out waits 1,000; the pad is ignored for a while after the scene: repeated legs
SAVE_ROOM = [['W30', 'U1'], ['W1000', 'U1', 'U1', 'U1']]
# back on B2 at (2,8), round to its door (16,7); then B3 (34x30) from (25,7) to (8,7); then Underground
# Waterway North (33x37) from (12,27) to (6,10), and (33x32) from (13,23) out to the world map at (143,65)
B2_NORTH = ['W30', 'r10', 'd12', 'l8', 'd14', 'd15', 'r12', 'd16', 'r13', 'd17', 'r16', 'U7']
B3 = ['W60', 'l24', 'd11', 'l19', 'd12', 'l18', 'd16', 'l10', 'u14', 'l8', 'U7']
NORTH = [['W60', 'u18', 'l11', 'u17', 'l10', 'u15', 'l7', 'u13', 'l6', 'U10'],
         ['W60', 'u17', 'r14', 'u16', 'r15', 'u10', 'r24', 'd12', 'r27', 'U8']]
# the world map's grass ringed by mountains, to the cave (139,59): the lake above the falls (map 0x47), whose
# water carries the party down the falls (the pad is ignored for about 250 vblanks after); the basin (31x37)
# from (14,11) to its door (9,15) by the upper
# layer; Underground Lake B1 (36x28) from (9,19) into the water at (20,12), short of the tile where
# Octomammoth rises (20,8), which confirm pulses can't beat
TO_LAKE = [['W60', 'l141', 'u64', 'l140', 'u60', 'l139', 'U59'], ['W60', 'D30'],
           ['W200', 'r17', 'u9', 'r20', 'd12', 'r21', 'd14', 'l20', 'd15', 'l19', 'd25', 'l14', 'u24', 'l12', 'u23',
            'l10', 'u16', 'l9', 'U15'],
           ['W60', 'r12', 'u18', 'r24', 'u16', 'r25', 'u13', 'l23', 'd15', 'd16', 'l21', 'u15', 'l20', 'u12']]
LAKE_FLEE = 8700
FLEE_FOR = 3000   # vblanks of L+R at the start of each battle from LAKE_FLEE (1,500 didn't flee two Tiny Mages)
LAKE_WALKS = ROSA_WALKS + [(LAKE_FLEE, w) for w in [PAST_TELLAH, B2_TO_SAVE_ROOM] + SAVE_ROOM + [B2_NORTH, B3] + NORTH
                           + TO_LAKE]
LOAD = OPENING + presses([3400, 3700, 4000, 4300], OK)
# the timeline's clock reaches this only while the player has control, after the walk: from there it runs
# every vblank, for the menu (which the control test takes for a scene)
SAVE_CLOCK = 5000


def scenarios():
    return {
        'title': (3000, 300, 300, [], None, {'movies': True}),   # plays the intro movie (FF4TA_DEMO.pmf)
        'newgame': (7200, 300, 2400, OPENING + presses(range(3300, 7200, 150), OK), THREE),
        # saves in Data 01 from the world map (about 13 minutes of play); the FF4 title then puts the
        # cursor on Load Game
        'save': (47800, 150, 47200, TO_SAVE, THREE, {'saves': True, 'draw_from': 47100}),
        'load': (5200, 200, 3400, LOAD, THREE, {'from': 'save'}),
        # from the save: the Mist cave, the Mist Dragon, the village of Mist, Rydia and Titan; ends on the
        # world map by the mountains at (108,105) (USA about 42,000 vblanks, Japan 51,000) and saves there
        # over Data 01 (done at about 43,300, Japan 52,300)
        'mist': (55000, 1000, 20000, LOAD + save_menu(SAVE_CLOCK) + overwrite(SAVE_CLOCK), THREE,
                 {'from': 'save', 'draw_from': 19900, 'walk': [(4500, WORLD + CAVE + VILLAGE)], 'free_until': SAVE_CLOCK,
                  'end_at': (108, 105), 'saves': True}),
        # from mist's save: across the desert to Kaipo, the inn, the night attack (the General and Baron's
        # soldiers); ends in the inn at the counter (15,8)
        'kaipo': (30000, 500, 13000, LOAD, THREE,
                  {'from': 'mist', 'draw_from': 12900, 'walk': [(4500, KAIPO)], 'end_at': (15, 8)}),
        # from the same memory stick: Kaipo again, then out of the inn to Rosa's sickbed, out of the town and
        # across the desert to the Underground Waterway, where Tellah joins on the ladder (7,16); on through
        # the waterway (the save room's camp scene), out to the world map and down the falls into Underground
        # Lake B1, where Cecil stops in the water at (20,12), short of Octomammoth
        'waterway': (100000, 2000, 48000, LOAD + mash(8470, 8650, OK, 24), THREE,
                     {'from': 'kaipo', 'draw_from': 47900, 'walk': LAKE_WALKS, 'flee_from': LAKE_FLEE,
                      'end_at': (20, 12)}),
        # the collection's second and third games, from the same menu: Interlude's opening (the Lunar
        # Whale's crystal room, "I've found it") to Cecil's room in Baron, where it gives control
        'interlude': (9000, 500, 4500, other_game(1), THREE, {'draw_from': 4200}),
        # The After Years: the prologue's text, the title of Ceodore's Tale, the world map and the Red
        # Wings' airship deck
        'afteryears': (12000, 500, 4500, other_game(2), THREE, {'draw_from': 4200}),
    }


def other_game(downs):
    """Start, Down `downs` times on the collection menu, confirm, New Game (where the cursor starts) and
    confirm pulses through the opening."""
    return (presses([2400], START) + presses([2600 + 40 * i for i in range(downs)], DOWN) + presses([2700, 4200], OK) +
            mash(4300, 12000, OK, 24))


# PSP title ID: the name "--cli scan" gives the version
VERSIONS = {'ULUS10560': 'USA 1.00', 'ULES01521': 'Europe 1.00', 'NPJH50414': 'Japan 1.01'}
ORDER = ['ULUS10560', 'ULES01521', 'NPJH50414']


# ---- PNG (8-bit RGB/RGBA, as Red-Wings writes them) ------------------------------------------------------------
def png_read(path):
    d = open(path, 'rb').read()
    i, idat = 8, b''
    w = h = ct = 0
    while i < len(d):
        n = struct.unpack('>I', d[i:i + 4])[0]
        t, c = d[i + 4:i + 8], d[i + 8:i + 8 + n]
        if t == b'IHDR':
            w, h, _, ct = struct.unpack('>IIBB', c[:10])
        elif t == b'IDAT':
            idat += c
        i += 12 + n
    bpp = 4 if ct == 6 else 3
    raw = zlib.decompress(idat)
    st = w * bpp
    prev = bytearray(st)
    rows, o = [], 0
    for _ in range(h):
        f = raw[o]
        line = bytearray(raw[o + 1:o + 1 + st])
        o += 1 + st
        if f == 1:
            for x in range(bpp, st):
                line[x] = (line[x] + line[x - bpp]) & 255
        elif f == 2:
            for x in range(st):
                line[x] = (line[x] + prev[x]) & 255
        elif f == 3:
            for x in range(st):
                line[x] = (line[x] + ((line[x - bpp] if x >= bpp else 0) + prev[x]) // 2) & 255
        elif f == 4:
            for x in range(st):
                a = line[x - bpp] if x >= bpp else 0
                b = prev[x]
                c = prev[x - bpp] if x >= bpp else 0
                p = a + b - c
                pa, pb, pc = abs(p - a), abs(p - b), abs(p - c)
                line[x] = (line[x] + (a if pa <= pb and pa <= pc else b if pb <= pc else c)) & 255
        rows.append(bytes(line) if bpp == 3 else bytes(v for k, v in enumerate(line) if k % 4 < 3))
        prev = line
    return w, h, rows


def png_write(path, w, h, rows):
    def chunk(t, c):
        return struct.pack('>I', len(c)) + t + c + struct.pack('>I', zlib.crc32(t + c) & 0xFFFFFFFF)
    data = b''.join(b'\0' + r for r in rows)
    with open(path, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 2, 0, 0, 0)) +
                chunk(b'IDAT', zlib.compress(data, 6)) + chunk(b'IEND', b''))


def colours(path):
    w, h, rows = png_read(path)
    return len({r[x:x + 3] for r in rows[::4] for x in range(0, w * 3, 12)})


def diff_image(a, b, out):
    """Changed pixels in red over a dimmed copy of the new picture; returns the count."""
    wa, ha, ra = png_read(a)
    wb, hb, rb = png_read(b)
    if (wa, ha) != (wb, hb):
        return -1
    rows, n = [], 0
    for y in range(hb):
        r = bytearray(rb[y])
        for x in range(0, wb * 3, 3):
            if ra[y][x:x + 3] != rb[y][x:x + 3]:
                r[x:x + 3] = b'\xff\x00\x00'
                n += 1
            else:
                r[x:x + 3] = bytes(v // 3 for v in r[x:x + 3])
        rows.append(bytes(r))
    png_write(out, wb, hb, rows)
    return n


# ---- running ----------------------------------------------------------------------------------------------
def run(cmd, timeout=3600):
    e = dict(os.environ)
    for k in list(e):
        if k.startswith('RW_') or k == 'RECOMPLAUNCHER_DATA':
            del e[k]   # nothing from the user's environment
    p = subprocess.run(cmd, env=e, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout)
    return p.returncode, p.stdout.decode('utf-8', 'replace')


def fresh_data(path, games):
    shutil.rmtree(path, ignore_errors=True)
    os.makedirs(path)
    with open(os.path.join(path, 'rw.ini'), 'w', encoding='utf-8') as f:
        f.write('games_dir=%s\n' % games.replace(os.sep, '/'))


def find_versions(cli, games, out):
    data = os.path.join(out, 'data', 'scan')
    fresh_data(data, games)
    rc, txt = run([cli, '--data', data, '--cli', 'scan'], timeout=900)
    ready = [v for v in ORDER if re.search(r'^%s\s+ready' % re.escape(VERSIONS[v]), txt, re.M)]
    return ready, txt


def output_metrics(txt):
    m = {}
    m['approx'] = sorted(set(re.findall(r'GE: (.+?) \(drawn approximately\)', txt)))
    m['stops'] = sorted(set(l.strip() for l in re.findall(r'^stopped: .*', txt, re.M)))
    m['unwritten'] = sorted(set(l.strip() for l in re.findall(r'^.*not (?:written|handled) yet.*$', txt, re.M)))
    m['native'] = not re.search(r'^native:\s+none', txt, re.M) and bool(re.search(r'^native:', txt, re.M))
    x = re.search(r'^code:\s+([\d.]+)%', txt, re.M)
    m['code'] = float(x.group(1)) if x else None
    x = re.search(r'^steps:\s+(\d+) instructions, (\d+) system calls, (\d+) vblanks', txt, re.M)
    m['instructions'], m['syscalls'], m['vblanks'] = (int(v) for v in x.groups()) if x else (-1, -1, -1)
    return m


def sound_summary(wav):
    """The recorded sound in a few numbers (the WAV itself is not kept: 17 MB a minute): its SHA-1, and the
    loudest sample of each second, to say where it changed."""
    if not os.path.isfile(wav):
        return None
    data = open(wav, 'rb').read()[44:]
    peaks = []
    for s in range(0, len(data), 44100 * 4):
        chunk = data[s:s + 44100 * 4]
        sec = memoryview(chunk[:len(chunk) & ~1]).cast('h')
        peaks.append(max(max(sec), -min(sec)) if len(sec) else 0)
    return {'sha1': hashlib.sha1(data).hexdigest(), 'peaks': peaks, 'seconds': sum(1 for x in peaks if x > 32)}


def recompile(ver, cli, games, out):
    """The version's code as a library, shared by its scenarios (in <out>/recomp, with the hints earlier runs
    learned). Returns (ok, output)."""
    data = os.path.join(out, 'data', ver, 'recompile')
    fresh_data(data, games)
    rc, txt = run([cli, '--data', data, '--cli', 'recompile', ver, '--recomp-dir', os.path.join(out, 'recomp')], timeout=3600)
    shutil.rmtree(data, ignore_errors=True)
    return rc == 0, txt


def options(sc):
    return sc[5] if len(sc) > 5 else {}


def save_names(memstick):
    d = os.path.join(memstick, 'PSP', 'SAVEDATA')
    return sorted(os.listdir(d)) if os.path.isdir(d) else []


def run_scenario(ver, name, sc, cli, games, out, interp=False):
    vblanks, every, first, events = sc[:4]
    opt = options(sc)
    run_dir = os.path.join(out, 'runs', ver, name)
    data = os.path.join(out, 'data', ver, name)
    kept = os.path.join(out, 'memstick', ver)   # the memory stick each scenario left, for the ones after it
    shutil.rmtree(run_dir, ignore_errors=True)
    os.makedirs(run_dir)
    fresh_data(data, games)
    loaded = []
    if opt.get('from'):
        src = os.path.join(kept, opt['from'])
        loaded = save_names(src)
        if os.path.isdir(src):
            shutil.copytree(src, os.path.join(data, 'memstick'))
    cmd = [cli, '--data', data, '--cli', 'boot', ver, '--vblanks', str(vblanks), '--shots', str(every),
           '--shot-from', str(first)]
    if events:
        cmd += ['--input', input_string(for_version(events, ver))]
    if opt.get('draw_from'):
        cmd += ['--draw-from', str(opt['draw_from'])]
    if opt.get('walk'):
        busy = for_version([(0, 0, OK)], ver)[0][2]
        hold_ = for_version([(0, 0, OK | BACK)], ver)[0][2]   # walking with Cross held runs
        until = '-%d' % opt['free_until'] if opt.get('free_until') else ''
        cmd += ['--free', '%X,!%X,!%X@%d%s' % (FIELD, BATTLE[ver], WINDOW, FREE_FROM, until), '--busy-input', '%X/12' % busy,
                '--idle', '%X&FF' % MIST[ver], '--settle', '300', '--walker', '%X,%X/%X' % (TILE, STEP, hold_)]
        for t, legs in opt['walk']:
            cmd += ['--walk', '%d:%s' % (t, ','.join(legs))]
        if opt.get('flee_from'):   # L+R held at the start of each battle: the party runs (a boss is fought after)
            cmd += ['--hold', '%X:%X/%d@%d' % (BATTLE[ver], L_TRIGGER | R_TRIGGER, FLEE_FOR, opt['flee_from'])]
    if opt.get('end_at'):
        cmd += ['--watch', '%X' % TILE]
    if not opt.get('movies'):
        cmd += ['--skip-movies']   # the routes were timed with movies ending at once
    cmd += ['--interp'] if interp else ['--recomp-dir', os.path.join(out, 'recomp')]
    wav = os.path.join(data, 'sound.wav')
    cmd += ['--wav', wav]
    t0 = time.time()
    rc, txt = run(cmd)
    res = {'exit': rc, 'seconds': round(time.time() - t0, 1), 'shots': [], 'interp': interp,
           'saves': save_names(os.path.join(data, 'memstick')), 'loaded': loaded,
           'needs_save': bool(opt.get('saves')), 'from': opt.get('from')}
    shutil.rmtree(os.path.join(kept, name), ignore_errors=True)
    if os.path.isdir(os.path.join(data, 'memstick')):
        shutil.copytree(os.path.join(data, 'memstick'), os.path.join(kept, name))
    shots = os.path.join(data, 'shots')
    for f in sorted(os.listdir(shots)) if os.path.isdir(shots) else []:
        if f.endswith('.png'):
            shutil.move(os.path.join(shots, f), os.path.join(run_dir, f))
            res['shots'].append(f)
    open(os.path.join(run_dir, 'output.txt'), 'w', encoding='utf-8').write(txt)
    res['metrics'] = output_metrics(txt)
    res['sound'] = sound_summary(wav)
    if opt.get('end_at'):
        w = re.findall(r'^watch v\d+ [0-9A-F]+: (\w\w) (\w\w) (\w\w) (\w\w)', txt, re.M)
        res['end_at'], res['end_tile'] = list(opt['end_at']), [int(w[-1][1] + w[-1][0], 16), int(w[-1][3] + w[-1][2], 16)] if w else None
    res['last_colours'] = colours(os.path.join(run_dir, res['shots'][-1])) if res['shots'] else 0
    json.dump(res, open(os.path.join(run_dir, 'result.json'), 'w'), indent=1)
    shutil.rmtree(data, ignore_errors=True)
    code = res['metrics']['code']
    print('  %-10s %-8s exit %d, %d shots, %.0f s, %s' % (ver, name, rc, len(res['shots']), res['seconds'],
          'interpreter only' if interp else 'code %.2f%%' % code if code is not None else 'NO recompiled code'), flush=True)
    return res


def health(sc):
    """Problems that are bugs whatever the baseline says."""
    p = []
    if sc['exit'] != 0:
        p.append('exit code %d' % sc['exit'])
    if not sc['shots']:
        p.append('no screenshots')
    elif sc['last_colours'] < 4:
        p.append('last picture is blank (%d colours)' % sc['last_colours'])
    m = sc['metrics']
    if not sc.get('interp') and not m.get('native'):
        p.append('the recompiled code was not used')
    for line in m['stops'] + [u for u in m['unwritten'] if u not in m['stops']]:
        p.append(line.strip())
    if sc.get('needs_save') and not sc.get('saves'):
        p.append('no save on the memory stick')
    if sc.get('end_at') and sc.get('end_tile') != sc['end_at']:
        p.append('ended at tile %s, not %s' % (sc.get('end_tile'), sc['end_at']))
    if sc.get('from') and not sc.get('loaded'):
        p.append('nothing to load: %s left no save' % sc['from'])
    return p


def compare(ver, name, sc, out):
    """Differences from the baseline: [(kind, text, shot or None)], None when there is no baseline."""
    base = os.path.join(out, 'baseline', ver, name)
    cur = os.path.join(out, 'runs', ver, name)
    if not os.path.isfile(os.path.join(base, 'result.json')):
        return None
    old = json.load(open(os.path.join(base, 'result.json')))
    ch = []
    for f in sorted(set(old['shots']) | set(sc['shots'])):
        a, b = os.path.join(base, f), os.path.join(cur, f)
        if not os.path.isfile(a) or not os.path.isfile(b):
            ch.append(('shot', '%s only in the %s run' % (f, 'new' if os.path.isfile(b) else 'baseline'), None))
        elif png_read(a) != png_read(b):
            n = diff_image(a, b, os.path.join(cur, 'diff_' + f))
            ch.append(('shot', '%s: %s pixels changed' % (f, n if n >= 0 else 'size'), f))
    a, b = old.get('sound'), sc.get('sound')
    if (a or {}).get('sha1') != (b or {}).get('sha1'):
        if not a or not b:
            ch.append(('sound', 'sound recorded only in the %s run' % ('new' if b else 'baseline'), None))
        else:
            secs = [i for i in range(max(len(a['peaks']), len(b['peaks'])))
                    if (a['peaks'][i] if i < len(a['peaks']) else -1) != (b['peaks'][i] if i < len(b['peaks']) else -1)]
            ch.append(('sound', ('SILENT now, had %d s with sound' % a['seconds']) if a['seconds'] and not b['seconds'] else
                       'sound changed: %d s with sound, was %d s; loudness differs in %d second(s)%s' % (
                           b['seconds'], a['seconds'], len(secs), (' from %d s' % secs[0]) if secs else ''), None))
    if old['metrics']['approx'] != sc['metrics']['approx']:
        ch.append(('ge', 'approximate GE features %s -> %s' % (old['metrics']['approx'], sc['metrics']['approx']), None))
    return ch


def write_report(out, results, problems, changes, args):
    def rel(p):
        return os.path.relpath(p, out).replace(os.sep, '/')
    h = ['<!doctype html><meta charset="utf-8"><title>Red-Wings deep test</title><style>',
         'body{font:14px system-ui,sans-serif;margin:16px;background:#fff;color:#111}',
         '@media(prefers-color-scheme:dark){body{background:#151515;color:#ddd}td,th{border-color:#444!important}}',
         'table{border-collapse:collapse}td,th{border:1px solid #ccc;padding:4px 8px;text-align:left}',
         '.ok{color:#1a7f37}.ch{color:#b26b00}.bad{color:#d1242f;font-weight:600}',
         'img{image-rendering:pixelated;width:320px;margin:2px}.row{display:flex;flex-wrap:wrap;gap:4px}</style>',
         '<h1>Red-Wings deep test</h1><p>%s · programs from %s</p>' % (time.strftime('%Y-%m-%d %H:%M'), html.escape(args.exe_dir))]
    names = list(scenarios())
    h.append('<table><tr><th>Version</th><th></th>' + ''.join('<th>%s</th>' % n for n in names) + '</tr>')
    for ver in ORDER:
        r = results.get(ver)
        if not r:
            continue
        h.append('<tr><td>%s</td><td>-</td>' % ver)
        for n in names:
            if n not in r['scenarios']:
                h.append('<td>-</td>')
                continue
            p, c = problems.get((ver, n), []), changes.get((ver, n))
            cell = ('<span class="bad">FAIL</span>' if p else '<span class="ch">changed (%d)</span>' % len(c) if c
                    else '<span class="ok">new baseline</span>' if c is None else '<span class="ok">same</span>')
            h.append('<td><a href="#%s-%s">%s</a></td>' % (ver, n, cell))
        h.append('</tr>')
    h.append('</table>')
    for ver in ORDER:
        r = results.get(ver)
        if not r:
            continue
        for n, sc in r['scenarios'].items():
            cur = os.path.join(out, 'runs', ver, n)
            h.append('<h2 id="%s-%s">%s · %s</h2>' % (ver, n, ver, n))
            m = sc['metrics']
            code = ('interpreter only' if sc.get('interp') else 'code %.2f%%' % m['code'] if m.get('code') is not None
                    else 'no recompiled code')
            snd = sc.get('sound')
            h.append('<p>exit %d · %d shots · %.0f s · %s · sound in %s · drawn approximately: %s</p>' % (
                sc['exit'], len(sc['shots']), sc['seconds'], code, '%d of %d s' % (snd['seconds'], len(snd['peaks'])) if snd else 'no recording',
                html.escape(', '.join(m['approx']) or 'nothing')))
            if sc.get('loaded') or sc.get('saves'):
                h.append('<p>memory stick: %s</p>' % html.escape(('started with %s; ' % ', '.join(sc['loaded']) if sc.get('loaded') else '')
                                                                 + 'left %s' % (', '.join(sc.get('saves', [])) or 'no save')))
            for p in problems.get((ver, n), []):
                h.append('<p class="bad">%s</p>' % html.escape(p))
            c = changes.get((ver, n)) or []
            for kind, text, shot in c:
                h.append('<p class="ch">%s</p>' % html.escape(text))
                if shot:
                    base = os.path.join(out, 'baseline', ver, n, shot)
                    h.append('<div class="row"><img src="%s" title="baseline"><img src="%s" title="now"><img src="%s" title="changed pixels"></div>'
                             % (rel(base), rel(os.path.join(cur, shot)), rel(os.path.join(cur, 'diff_' + shot))))
            if not c:
                h.append('<div class="row">' + ''.join('<img src="%s" title="%s">' % (rel(os.path.join(cur, s)), s)
                                                     for s in sc['shots'][::max(1, len(sc['shots']) // 8)]) + '</div>')
    open(os.path.join(out, 'report.html'), 'w', encoding='utf-8').write('\n'.join(h))


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('--games', default=os.path.join(ROOT, 'games'), help='folder with your dumps and EBOOT.BINs')
    ap.add_argument('--exe-dir', default=os.path.join(ROOT, 'builds'), help='built Red-Wings (rw-cli, rw-tcc, tcc/)')
    ap.add_argument('--out', default=os.path.join(ROOT, 'recompiled', 'deep-test'))
    ap.add_argument('--only', help='title IDs, e.g. ULES01521,NPJH50414')
    ap.add_argument('--scenarios', help='scenarios, e.g. title,newgame')
    ap.add_argument('--jobs', type=int, default=max(1, min(4, (os.cpu_count() or 2) // 2)))
    ap.add_argument('--accept', action='store_true', help='make this run the baseline')
    ap.add_argument('--interp', action='store_true', help='run on the interpreter alone (no recompile)')
    args = ap.parse_args()
    args.scenarios = set(args.scenarios.split(',')) if args.scenarios else None
    out = os.path.abspath(args.out)
    games = os.path.abspath(args.games)
    os.makedirs(out, exist_ok=True)

    bin_dir = os.path.join(out, 'bin')   # a private copy: never lock the user's builds\\ programs
    shutil.rmtree(bin_dir, ignore_errors=True)
    os.makedirs(bin_dir)
    for n in ('rw-cli' + EXE, 'rw' + EXE, 'rw-tcc' + EXE):
        src = os.path.join(args.exe_dir, n)
        if os.path.isfile(src) and not (n == 'rw' + EXE and os.name == 'nt'):
            shutil.copy2(src, bin_dir)
    if os.path.isdir(os.path.join(args.exe_dir, 'tcc')):
        shutil.copytree(os.path.join(args.exe_dir, 'tcc'), os.path.join(bin_dir, 'tcc'))
    cli = os.path.join(bin_dir, ('rw-cli' if os.name == 'nt' else 'rw') + EXE)
    if not os.path.isfile(cli):
        print('no %s in %s: build Red-Wings first' % (os.path.basename(cli), args.exe_dir))
        return 2

    ready, scan = find_versions(cli, games, out)
    if args.only:
        ready = [v for v in ready if v in args.only.split(',')]
    if not ready:
        print('no version ready (a dump and its decrypted EBOOT.BIN) in %s:\n%s' % (games, scan))
        return 2
    missing = [v for v in ORDER if v not in ready and not args.only]
    print('versions: %s%s' % (', '.join(ready), ' (not ready: %s)' % ', '.join(missing) if missing else ''), flush=True)

    if not args.interp:
        for v in ready:
            t1 = time.time()
            ok, txt = recompile(v, cli, games, out)
            last = txt.strip().splitlines()[-1] if txt.strip() else ''
            print('  %-10s recompile: %s (%.0f s)' % (v, last if ok else 'FAILED', time.time() - t1), flush=True)
            if not ok:
                print(txt)
                return 2

    wanted = set(args.scenarios) if args.scenarios else None
    if wanted:   # a scenario that loads needs the one that saved, and that one its own
        while True:
            more = {options(sc)['from'] for n, sc in scenarios().items() if n in wanted and options(sc).get('from')}
            if more <= wanted:
                break
            wanted |= more
    jobs = [(v, n, sc) for v in ready for n, sc in scenarios().items()
            if (sc[4] is None or v in sc[4]) and (not wanted or n in wanted)]
    t0 = time.time()
    results = {v: {'scenarios': {}} for v in ready}
    # in waves: a scenario that starts from another one's memory stick runs after it (save, then load and
    # mist, then kaipo, then waterway)
    def depth(n):
        f = options(scenarios()[n]).get('from')
        return depth(f) + 1 if f else 0
    for wave in sorted({depth(n) for _, n, _ in jobs}):
        with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as ex:
            futs = {(v, n): ex.submit(run_scenario, v, n, sc, cli, games, out, args.interp)
                    for v, n, sc in jobs if depth(n) == wave}
            for (v, n), f in futs.items():
                results[v]['scenarios'][n] = f.result()
    shutil.rmtree(os.path.join(out, 'data'), ignore_errors=True)

    problems, changes = {}, {}
    failed = False
    for ver, r in results.items():
        for n, sc in r['scenarios'].items():
            problems[(ver, n)] = health(sc)
            changes[(ver, n)] = compare(ver, n, sc, out)
            failed |= bool(problems[(ver, n)])
    write_report(out, results, problems, changes, args)

    print()
    for ver in ORDER:
        r = results.get(ver)
        if not r:
            continue
        for n, sc in r['scenarios'].items():
            p, c = problems[(ver, n)], changes[(ver, n)]
            state = 'FAIL: ' + '; '.join(p) if p else ('changed: ' + '; '.join(t for _, t, _ in c[:3]) + (' ...' if len(c) > 3 else '')) if c \
                else 'new baseline' if c is None else 'same'
            print('%-12s %-8s %s' % (ver, n, state))
            if sc['metrics'].get('code') is not None:
                print('%-12s %-8s code: %.2f%% of the instructions ran as recompiled code' % ('', '', sc['metrics']['code']))
            if sc['metrics']['approx']:
                print('%-12s %-8s drawn approximately: %s' % ('', '', ', '.join(sc['metrics']['approx'])))
            if sc.get('saves') or sc.get('loaded'):
                print('%-12s %-8s memory stick: %s%s' % ('', '', 'loaded %s, ' % ', '.join(sc['loaded']) if sc.get('loaded') else '',
                                                        'left %s' % (', '.join(sc.get('saves', [])) or 'no save')))
    print('\nreport: %s  (%.0f s)' % (os.path.join(out, 'report.html'), time.time() - t0))

    if args.accept or any(c is None for c in changes.values()):
        for ver, r in results.items():
            for n in r['scenarios']:
                if (args.accept or changes[(ver, n)] is None) and not problems[(ver, n)]:
                    dst = os.path.join(out, 'baseline', ver, n)
                    shutil.rmtree(dst, ignore_errors=True)
                    shutil.copytree(os.path.join(out, 'runs', ver, n), dst, ignore=shutil.ignore_patterns('diff_*'))
        print('baseline %s (healthy runs only)' % ('updated' if args.accept else 'started for new scenarios'))
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
