#!/usr/bin/env python3
"""Every kingdom scanned for hitches: each frame's time, each long frame's cause, and which ones come back in every run.

  tools/hitch_scan.py run --exe <exe> --data-root <copy> --save <save with every kingdom open> --out <new folder>
                          [--kingdoms metro sand ...] [--runs 3] [--fps 60] [--env KEY=VALUE] [--setting "key = value"]
  tools/hitch_scan.py report <out folder>... [--over 25]

One game process per kingdom and run: the arrival, a full camera turn, a run with jumps and a cap throw, then the same at
each of the kingdom's busy places (the checkpoint flags of tools/deck_spots.sh). Hidden, on a copy of the save.

A frame counts as long over --over ms (default: 1.5 x the frame budget). The first SKIP frames after a scene starts are the
fade in from the loading screen and are listed apart. A long frame that comes at the same place in most runs is the game's
or the port's; one that comes once is chance (another program, the driver).
The data root, saves and output are private game data: keep them out of the repository.
"""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import statistics
import subprocess
import sys
import time

from kingdom_tour import KINGDOMS, stop_test_process

SPOTS = {
    'metro': '0:300:10300 250:300:-7100 -7500:300:-8850 17865:200:-10650 5850:200:9200 4700:6200:-11400',
    'sand': '-8800:-1100:3300 -3500:300:-20200 4650:-1000:-13150 20700:5800:7150 -30250:-1400:12100',
    'wooded': '500:3100:-17650 -5950:6000:-19000 6500:14400:-6000 -3700:10800:-2850',
    'luncheon': '1350:2400:7750 3600:400:-900 -9550:2500:-1600 -17350:6700:-4650',
    'seaside': '-15000:800:-4500 14000:1000:-4800 -21750:5200:-1050',
    'bowser': '-26500:7100:21950 -27800:22000:-30900 19450:42700:20650 -55778:3800:27344',
    'mushroom': '-1700:2200:20600 -1700:2900:-9200 1200:300:-22800',
    'lost': '1600:2400:-3600 -2750:7500:4550', 'snow': '-1344:2100:-1131 -7800:6600:11950',
    'cascade': '12940:800:4738 5020:9100:10394', 'cap': '5711:5400:-2510 -3536:-100:11172',
    'moon': '-3450:3400:-12350 -4200:300:7450',
}
SKIP = 60
FRAME = re.compile(r'\[slow\] frame (\d+): ([\d.]+) ms')
HERE = re.compile(r'\[warp\] stage scene \w+ running at frame (\d+) stage "([^"]+)"')
PLACE = re.compile(r'\[test-place\] frame (\d+): Mario at (-?\d+) (-?\d+) (-?\d+)')
HITCH = re.compile(r'\[hitch\] frame (\d+): ([\d.]+) ms = (.*)')
BAD = re.compile(r'^FATAL|^\*\*\* (?:exception|signal)', re.M)


def field(text, name):
    m = re.search(re.escape(name) + r' ([\d.]+)', text)
    return float(m[1]) if m else 0.0


def cause(ms, text):
    """The largest share of a [hitch] line, in words."""
    if not text:
        return 'no [hitch] line'
    idle, gate, sync = field(text, 'rq_idle'), field(text, 'gate'), field(text, 'sync')
    shares = {
        "the game's own code": max(0.0, idle - gate), 'game thread waiting for its core': min(idle, gate),
        'new texture memory': field(text, 'tex_new'), 'texture upload': field(text, 'tex_up'),
        'waiting for the GPU': field(text, 'GPU waits'), 'texture prefetch': field(text, 'prefetch'),
        'submit': field(text, 'submit'), 'present': field(text, '+ present'), 'textures freed': field(text, 'tex_free'),
        'end of frame': field(text, 'frame_done'), 'unmeasured': max(0.0, field(text, '+ other')),
    }
    shares['translating draws'] = max(0.0, field(text, '(list') - shares['new texture memory'] - shares['texture upload'])
    top = sorted(shares.items(), key=lambda kv: -kv[1])[:2]
    draws = re.search(r'; (\d+) draws', text)
    return ', '.join(f'{k} {v:.0f}' for k, v in top if v >= 1) + (f' ({draws[1]} draws)' if draws else '')


def route(kingdom, warp_at, turbo):
    """(ODYSSEY_INPUT, ODYSSEY_TEST_PLACE, last frame), in frames at 60 FPS times turbo."""
    f = lambda n: int(n * turbo)
    inp, places = [f'{f(n)}:A:{f(8)}' for n in (900, 1050, 1200, 1350)], []
    at = warp_at + 900  # (the flight, then the arrival)

    def moves(at):
        for d, b, n in ((0, 'RSTICK_RIGHT', 240), (250, 'STICK_UP', 200), (300, 'B', 10), (360, 'Y', 6), (410, 'B', 10),
                        (460, 'STICK_LEFT', 90), (470, 'RSTICK_LEFT', 90)):
            inp.append(f'{f(at + d)}:{b}:{f(n)}')
        return at + 580
    at = moves(at)
    for q in SPOTS.get(kingdom, '').split():
        places.append(f'{f(at)}:{q}')
        at = moves(at + 90)
    return ','.join(inp), ';'.join(places), f(at + 30)


def run(a):
    out, turbo = a.out.resolve(), max(1.0, a.fps / 60)
    if out.exists():
        sys.exit('--out must be a new folder')
    out.mkdir(parents=True)
    ini = out / 'scan.ini'
    ini.write_text('window_mode = windowed\nresolution = match\nvolume = 0.00\nmovie_audio = 0\nvibration = 0\nmotion = 0\n'
                   f'frame_rate = {a.fps}\nframe_interp = 0\nvsync = 0\nmouse_camera = 0\nskip_intro = 1\ncheck_updates = 0\n'
                   'config_at_start = 0\n' + ''.join(s + '\n' for s in a.setting), encoding='ascii')
    (out / 'scan.json').write_text(json.dumps({'exe': str(a.exe), 'fps': a.fps, 'runs': a.runs, 'env': a.env,
                                               'setting': a.setting}, indent=1), encoding='utf-8')
    base = {k: v for k, v in os.environ.items() if not k.upper().startswith('ODYSSEY_')}
    for n in range(a.runs):
        for k in a.kingdoms:
            name = f'{k}-{n + 1}'
            save = out / f'{name}-save'
            shutil.copytree(a.save, save)
            inp, places, end = route(k, a.warp_frame, turbo)
            env = dict(base, ODYSSEY_DATA_ROOT=str(a.data_root.resolve()), ODYSSEY_SAVE_DIR=str(save), ODYSSEY_SETTINGS=str(ini),
                       ODYSSEY_NO_CONFIG='1', ODYSSEY_NO_UPDATE_CHECK='1', ODYSSEY_PREPARE='0', ODYSSEY_DISCORD='0',
                       ODYSSEY_NO_USER_INPUT='1', ODYSSEY_WINDOW=a.window, ODYSSEY_LOG_STAGES='1', ODYSSEY_LOG_SLOW_FRAMES='0',
                       ODYSSEY_HITCH_MS=str(a.over or round(1500 / a.fps)), ODYSSEY_INPUT=inp,
                       ODYSSEY_WARP=f'world:{KINGDOMS[k]}@{int(a.warp_frame * turbo)}', ODYSSEY_WINDOW_SHOT=str(end),
                       ODYSSEY_WINDOW_SHOT_PATH=str(out / f'{name}.png'), ODYSSEY_EXIT_AFTER_SHOT='1')
            if places:
                env['ODYSSEY_TEST_PLACE'] = places
            if not a.visible:
                env['ODYSSEY_HIDDEN'] = '1'
            for kv in a.env:
                key, _, v = kv.partition('=')
                env[key] = v
            t0 = time.monotonic()
            with (out / f'{name}.log').open('wb') as log:
                p = subprocess.Popen([str(a.exe.resolve())], cwd=str(a.exe.resolve().parent), env=env, stdout=log,
                                     stderr=subprocess.STDOUT)
                try:
                    code = p.wait(timeout=a.timeout)
                except subprocess.TimeoutExpired:
                    stop_test_process(p, log)
                    code = 'timeout'
            shutil.rmtree(save, ignore_errors=True)
            print(f'{name}: exit {code}, {time.monotonic() - t0:.0f} s', flush=True)
    return report([out], a.over)


def read(path, stage):
    """The kingdom's frames of one run: [(place, frames since it, ms, cause)], and what went wrong."""
    text = path.read_text(encoding='utf-8', errors='replace')
    marks = [(int(f), s) for f, s in HERE.findall(text)]
    arrive = next((f for f, s in marks if s == stage and f > 1000), None)
    if arrive is None:
        return [], 'never arrived' + (', crashed' if BAD.search(text) else '')
    marks = [(f, 'arrival' if s == stage else s) for f, s in marks if f >= arrive]
    marks += [(int(f), f'at {x} {y} {z}') for f, x, y, z in PLACE.findall(text) if int(f) >= arrive]
    marks.sort()
    why = {int(f): t for f, _, t in HITCH.findall(text)}
    rows, i = [], 0
    for f, ms in ((int(f), float(ms)) for f, ms in FRAME.findall(text)):
        if f < arrive:
            continue
        while i + 1 < len(marks) and marks[i + 1][0] <= f:
            i += 1
        rows.append((marks[i][1], f - marks[i][0], ms, next((why[g] for g in (f, f - 1, f + 1) if g in why), '')))
    return rows, 'crashed' if BAD.search(text) else ''


def report(folders, over):
    bad = 0
    for out in folders:
        scan = json.loads((out / 'scan.json').read_text(encoding='utf-8'))
        limit = over or 1500 / scan['fps']
        print(f'\n{out.name}: {scan["fps"]} FPS, long = over {limit:.0f} ms {" ".join(scan["env"] + scan["setting"])}')
        print(f'{"kingdom":10}{"runs":>5}{"frames":>8}{"fps":>7}{"1% low":>8}{"longest":>9}{"long/run":>10}{"fade in":>9}')
        details = []
        for k, stage in KINGDOMS.items():
            logs = sorted(out.glob(f'{k}-*.log'))
            play, long_, fade, notes, used = [], [], 0, [], 0
            for n, log in enumerate(logs):
                rows, note = read(log, stage)
                if note:
                    notes.append(f'run {n + 1} {note}')
                used += bool(rows)
                for place, since, ms, why in rows:
                    if since < SKIP and not place.startswith('at '):
                        fade += ms > limit
                        continue
                    play.append(ms)
                    if ms > limit:
                        long_.append((place, since, ms, n, why))
            if not logs:
                continue
            bad += len(long_) + len(notes)
            if not play:
                print(f'{k:10}{len(logs):5}  {"; ".join(notes)}')
                continue
            worst = sorted(play, reverse=True)
            low = 1000 / statistics.fmean(worst[:max(1, len(worst) // 100)])
            print(f'{k:10}{used:5}{len(play):8}{1000 * len(play) / sum(play):7.1f}{low:8.1f}{worst[0]:9.1f}'
                  f'{len(long_) / max(1, used):10.1f}{fade / max(1, used):9.1f}  {"; ".join(notes)}')
            groups = []  # (the same place within 20 frames: one hitch, seen in several runs)
            for h in sorted(long_):
                if groups and groups[-1][0][0] == h[0] and h[1] - groups[-1][-1][1] <= 20:
                    groups[-1].append(h)
                else:
                    groups.append([h])
            for g in sorted(groups, key=lambda g: (-len({h[3] for h in g}), -max(h[2] for h in g))):
                w = max(g, key=lambda h: h[2])
                details.append(f'  {k:9} {w[0]:24} +{g[0][1]:<5} {w[2]:5.0f} ms  {len(g):2} frames in {len({h[3] for h in g})}/{used} '
                               f'runs: {cause(w[2], w[4])}')
        print('\n'.join(details))
    return 1 if bad else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    r = sub.add_parser('run')
    r.add_argument('--exe', type=Path, required=True)
    r.add_argument('--data-root', type=Path, required=True)
    r.add_argument('--save', type=Path, required=True)
    r.add_argument('--out', type=Path, required=True)
    r.add_argument('--kingdoms', nargs='+', choices=KINGDOMS, default=list(KINGDOMS))
    r.add_argument('--runs', type=int, default=1)
    r.add_argument('--fps', type=int, default=60)
    r.add_argument('--over', type=float, default=0)
    r.add_argument('--window', default='1280x720')
    r.add_argument('--warp-frame', type=int, default=1700)
    r.add_argument('--timeout', type=float, default=300, help='seconds for each kingdom')
    r.add_argument('--env', action='append', default=[], metavar='KEY=VALUE')
    r.add_argument('--setting', action='append', default=[], metavar='"key = value"')
    r.add_argument('--visible', action='store_true')
    p = sub.add_parser('report')
    p.add_argument('folders', nargs='+', type=Path)
    p.add_argument('--over', type=float, default=0)
    a = ap.parse_args()
    return run(a) if a.cmd == 'run' else report(a.folders, a.over)


if __name__ == '__main__':
    sys.exit(main())
