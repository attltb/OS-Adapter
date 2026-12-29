#!/usr/bin/env python3
"""ccd2cue.py — CloneCD .ccd (+ .img) → .cue pointing at the same .img.

86Box has no CloneCD reader (src/cdrom has no .ccd path), so tools/86run.sh
converts a pre-inserted .ccd into a cue it can open.  The .img is raw 2352-byte
sectors from LBA 0, which is exactly a single-FILE BINARY cue; the per-track
[TRACK n] sections of the .ccd give MODE (1 = data, 0 = audio, 2 = XA) and the
INDEX positions, already as LBAs into that file.  The .sub is not carried —
a cue has no subchannel (our own cd_backend ignores it too).

  tools/ccd2cue.py <in.ccd> [out.cue]      (default: same name, .cue)
"""
import os
import re
import sys

MODES = {0: 'AUDIO', 1: 'MODE1/2352', 2: 'MODE2/2352'}


def msf(lba):
    m, r = divmod(lba, 60 * 75)
    s, f = divmod(r, 75)
    return '%02d:%02d:%02d' % (m, s, f)


def find_img(ccd_path):
    stem = os.path.splitext(ccd_path)[0]
    for ext in ('.img', '.IMG', '.Img'):
        if os.path.exists(stem + ext):
            return os.path.basename(stem + ext)
    sys.exit(f'ccd2cue: no .img next to {ccd_path}')


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    ccd = sys.argv[1]
    out = sys.argv[2] if len(sys.argv) > 2 else os.path.splitext(ccd)[0] + '.cue'
    text = open(ccd, 'rb').read().decode('latin-1').replace('\r', '')
    tracks, cur = {}, None
    for line in text.split('\n'):
        m = re.match(r'\[TRACK (\d+)\]', line)
        if m:
            cur = int(m.group(1))
            tracks[cur] = {'mode': None, 'idx': {}}
            continue
        if line.startswith('['):
            cur = None
            continue
        if cur is None:
            continue
        m = re.match(r'MODE=(\d+)', line)
        if m:
            tracks[cur]['mode'] = int(m.group(1))
        m = re.match(r'INDEX (\d+)=(-?\d+)', line)
        if m:
            tracks[cur]['idx'][int(m.group(1))] = int(m.group(2))
    if not tracks:
        sys.exit(f'ccd2cue: no [TRACK n] sections in {ccd}')
    lines = [f'FILE "{find_img(ccd)}" BINARY']
    for n in sorted(tracks):
        t = tracks[n]
        if t['mode'] not in MODES or 1 not in t['idx']:
            sys.exit(f'ccd2cue: track {n}: unsupported MODE={t["mode"]} or no INDEX 1')
        lines.append(f'  TRACK {n:02d} {MODES[t["mode"]]}')
        for i in sorted(t['idx']):
            if t['idx'][i] >= 0:
                lines.append(f'    INDEX {i:02d} {msf(t["idx"][i])}')
    open(out, 'w').write('\n'.join(lines) + '\n')
    print(out)


if __name__ == '__main__':
    main()
