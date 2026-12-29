#!/usr/bin/env python3
"""Runs tests/nup_test.c on .nup files packed by the format's own tool: nup_test.py <nup_test program> <nup repo's tools/nup>
(github.com/a55uka/nup; its zstandard module). The game files in them are made up."""
import os
from pathlib import Path
import random
import shutil
import struct
import subprocess
import sys
import tempfile

BASE = 0x0100000000010000


def tree(root, files):
    for name, data in files.items():
        p = root / name
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(data)


def npdm(title):
    d = bytearray(0x400)
    d[:4] = b'META'
    struct.pack_into('<4I', d, 0x70, 0x100, 0x40, 0x200, 0x40)  # ACI0, ACID: offset, size
    d[0x100:0x104] = b'ACI0'
    struct.pack_into('<Q', d, 0x110, title)
    return bytes(d)


def main():
    exe, tool = Path(sys.argv[1]).resolve(), Path(sys.argv[2]).resolve()
    rnd = random.Random(1)
    noise = lambda n: bytes(rnd.getrandbits(8) for _ in range(n))
    tmp = Path(tempfile.mkdtemp(prefix='nup-'))
    bad = 0

    def pack(dump, out, title=BASE):
        subprocess.run([sys.executable, '-m', 'nup.cli', 'pack', str(dump), str(out), '--title-id', f'{title:016X}', '-q'],
                       env=dict(os.environ, PYTHONPATH=str(tool)), check=True)

    def check(name, nup, want, code, text=''):
        nonlocal bad
        r = subprocess.run([str(exe), str(nup), str(want), str(tmp / f'out-{name}')], capture_output=True, text=True)
        ok = r.returncode == code and text in r.stdout
        bad += not ok
        print(f'[{"PASS" if ok else "FAIL"}] {name}: exit {r.returncode}, {r.stdout.strip()}')
        if not ok:
            print(r.stderr)

    base = {'exefs/main': noise(5000), 'exefs/main.npdm': npdm(BASE), 'exefs/sdk': b'sdk' * 4000,
            'romfs/StageData/A.szs': b'stage ' * 700000, 'romfs/StageData/B.szs': noise(3 << 20), 'romfs/StageData/Empty.szs': b'',
            'romfs/SystemData/Sub/x.byml': b'x', 'romfs/MovieData/m.mp4': noise(100001)}
    upd = {'exefs/main': noise(5100), 'exefs/main.npdm': npdm(BASE), 'exefs/sdk': b'new' * 4000,
           'romfs/StageData/A.szs': b'newer ' * 600000, 'romfs/StageData/Added.szs': noise(77), 'romfs/NewData/y': b'yy'}
    tree(tmp / 'only/base', base)
    tree(tmp / 'both/base', base)
    tree(tmp / 'both/updates/327680', {k: b'old' if k.startswith('romfs') else v for k, v in upd.items()})
    tree(tmp / 'both/updates/393216', upd)
    tree(tmp / 'merged', {**base, **upd})
    pack(tmp / 'only', tmp / 'only.nup')
    pack(tmp / 'both', tmp / 'both.nup')
    pack(tmp / 'only', tmp / 'other.nup', 0x0100F2C0115B6000)
    check('base', tmp / 'only.nup', tmp / 'only/base', 0, 'update 0')
    check('update', tmp / 'both.nup', tmp / 'merged', 0, 'update 1')
    check('other-game', tmp / 'other.nup', tmp / 'merged', 3, "isn't Super Mario Odyssey")
    d = bytearray((tmp / 'only.nup').read_bytes())
    (tmp / 'short.nup').write_bytes(d[:-100])
    check('cut-short', tmp / 'short.nup', tmp / 'only/base', 3, 'incomplete')
    d[-5000] ^= 1
    (tmp / 'flip.nup').write_bytes(d)
    check('damaged-data', tmp / 'flip.nup', tmp / 'only/base', 3, 'damaged')
    d[0x100] ^= 1
    (tmp / 'toc.nup').write_bytes(d)
    check('damaged-table', tmp / 'toc.nup', tmp / 'only/base', 3, 'hash check')
    shutil.rmtree(tmp, ignore_errors=True)
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main())
