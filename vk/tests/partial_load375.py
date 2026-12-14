# SPDX-License-Identifier: MIT
"""Draft scratch replay for the default (no pre-frame DCD) fake-v13 path."""
import importlib.util
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

if len(sys.argv) != 4:
    raise SystemExit('usage: partial_load375.py EACH_COPY.jsonl LAST_COPY.jsonl ORACLE')
spec = importlib.util.spec_from_file_location('openmali_golden', Path(__file__).with_name('golden.py'))
golden = importlib.util.module_from_spec(spec)
spec.loader.exec_module(golden)
oracle = Path(sys.argv[3]).resolve()

def live(d, va, length):
    regions = [r for r in d.reg.values() if r['live'] and r['va'] <= va and va + length <= r['va'] + r['len']]
    if va <= 0 or length <= 0 or len(regions) != 1:
        raise ValueError('not wholly inside one live BO')
    r = regions[0]
    return (r['id'], va - r['va'], length)

def captured(d, va, length):
    live(d, va, length)
    fragments = []
    while length:
        off = va & 4095
        take = min(length, 4096 - off)
        page = d.mem.pg.get(va >> 12)
        if page is None or len(page) < off + take:
            raise ValueError('uncaptured descriptor bytes')
        fragments.append(page[off:off + take])
        va += take
        length -= take
    return b''.join(fragments)

def decode(raw):
    p = subprocess.run([oracle], input=raw, capture_output=True, timeout=4)
    if p.returncode != 0 or p.stderr:
        raise ValueError(p.stderr.decode())
    return json.loads(p.stdout)

def expected(i):
    x, y = 64 * (i % 4), 64 * (i // 4)
    return [x, y, x + 63, y + 63]

def require_box(got, wanted):
    if got != wanted:
        raise ValueError(f'wrong FBD bounds: {got}, expected {wanted}')

def replay(path):
    selected, all_frames = [], []
    def hook(d, event):
        ring = bytes.fromhex(event['hex'])
        events = []
        golden.ds.interp(struct.unpack('<%dQ' % (len(ring) // 8), ring), d.mem, events, 0, {})
        for job in events:
            if job['op'] != 7:
                continue
            raw_ptr = golden.ds.pair(job['regs'], 40)
            va = raw_ptr & golden.MASK48 & ~63
            raw = struct.pack('<Q', raw_ptr) + captured(d, va, 192)
            f = decode(raw)
            assert f['fbd'] == va
            rgba = live(d, f['color'], f['span'])
            if not (va + 192 <= f['color'] or f['color'] + f['span'] <= va):
                raise ValueError('framebuffer aliases its descriptor')
            all_frames.append((f['box'], rgba))
            if f['box'] == [0, 0, 255, 255]:
                assert len(all_frames) == 1, 'more than one full-target render'
                continue
            require_box(f['box'], expected(len(selected)))
            selected.append(raw)
            if len(selected) == 1:
                idx = va >> 12
                page = d.mem.pg.pop(idx)
                try:
                    try:
                        captured(d, va, 192)
                    except ValueError as exc:
                        assert str(exc) == 'uncaptured descriptor bytes'
                    else:
                        raise AssertionError('missing-page control accepted')
                finally:
                    d.mem.pg[idx] = page
    with tempfile.TemporaryDirectory() as tmp:
        kicks, violations = golden.process(path, str(Path(tmp) / 'checked.trace'), hook=hook)
    assert kicks > 0 and not violations, violations
    assert len(selected) == 16 and len(all_frames) == 17, all_frames
    assert len(set(rgba for box, rgba in all_frames)) == 1, 'target changed between passes'
    return all_frames, selected[0]

each, raw = replay(sys.argv[1])
last, _ = replay(sys.argv[2])
# Numeric addresses can differ across processes; compare region IDs and relative offsets.
assert each == last, 'render layout changed with copy schedule'
bad = bytearray(raw)
bad[8 + 40] ^= 1  # host-only control, corrupt just Bound Max X in copied FBD bytes
try:
    require_box(decode(bytes(bad))['box'], expected(0))
except ValueError as exc:
    assert str(exc).startswith('wrong FBD bounds:'), str(exc)
else:
    raise AssertionError('corrupted bound accepted')
print(json.dumps({'layout_proof': True, 'partial_frames_per_route': 16,
                  'controls_rejected': ['missing capture', 'wrong bound'],
                  'pixel_persistence_verified': False}))
