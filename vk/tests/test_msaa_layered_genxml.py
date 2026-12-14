# SPDX-License-Identifier: MIT
"""Replay existing fake-v13 MSAA traces: descriptor store fields only, never resolve or pixels."""
import contextlib
import hashlib
import importlib.util
import io
import itertools
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

if len(sys.argv) != 3:
    raise SystemExit('usage: test_msaa_layered_genxml.py PRELOAD_TRACE_DIR ORACLE')
golden_file = Path(__file__).with_name('golden.py').resolve()
trace_dir = Path(sys.argv[1]).resolve()
oracle = Path(sys.argv[2]).resolve()
spec = importlib.util.spec_from_file_location('openmali_golden', golden_file)
golden = importlib.util.module_from_spec(spec)
spec.loader.exec_module(golden)

def require(condition, detail):
    if not condition:
        raise ValueError(detail)

def reach(dev, va, length):
    require(0 < va < 1<<48 and 0 < length <= (1<<48)-va, 'invalid witness range')
    regs = [r for r in dev.reg.values() if r['live'] and r['va'] <= va and va+length <= r['va']+r['len']]
    require(len(regs) == 1, 'witness does not lie in exactly one live BO')
    r = regs[0]
    return (r['id'], va-r['va'], length)

def captured(dev, va, length):
    reach(dev, va, length)
    pieces = []
    while length:
        off = va & 4095
        take = min(length, 4096-off)
        page = dev.mem.pg.get(va >> 12)
        require(page is not None and len(page) >= off+take, 'witness bytes not captured')
        pieces.append(page[off:off+take])
        va += take
        length -= take
    return b''.join(pieces)

def distinct(spans):
    for (a, n), (b, m) in itertools.combinations(spans, 2):
        require(a+n <= b or b+m <= a, 'witness ranges overlap')

def planes(dev, color, size, samples):
    whole = reach(dev, color, size*samples)
    split = [reach(dev, color+i*size, size) for i in range(samples)]
    require(split == [(whole[0], whole[1]+i*size, size) for i in range(samples)],
            'sample planes must be separate, contiguous and live in the same BO')
    return whole

def decode(raw, expect=None):
    cmd = subprocess.run([str(oracle)], input=raw, capture_output=True, timeout=4)
    if expect is not None:
        require(cmd.returncode == 1 and expect.encode() in cmd.stderr, 'decoder did not reject '+expect)
        return None
    require(cmd.returncode == 0 and not cmd.stderr, 'Mesa decoder rejected descriptor: '+cmd.stderr.decode())
    return json.loads(cmd.stdout)

def rejected(call, expected):
    try:
        call()
    except ValueError as exc:
        require(str(exc) == expected, str(exc))
    else:
        raise ValueError('negative witness was accepted: '+expected)

def parse(mode):
    rows = []
    witness = None
    trace = trace_dir/f'v13-msaa_load_resolve-{mode}.jsonl'
    def hook(dev, record):
        nonlocal witness
        ring = bytes.fromhex(record['hex'])
        events = []
        golden.ds.interp(struct.unpack('<%dQ'%(len(ring)//8), ring), dev.mem, events, 0, {})
        for ev in events:
            if ev['op'] != 7:
                continue
            tag = golden.ds.pair(ev['regs'], 40)
            va = tag & golden.MASK48 & ~63
            raw = struct.pack('<Q', tag) + captured(dev, va, 192)
            f = decode(raw)
            require(f['fbd'] == va, 'Mesa FBD pointer differs from register witness')
            positions = f['sample_locations']
            locs = captured(dev, positions, 256)
            require(any(locs), 'rotated sample-location block is empty')
            color = f['color']
            full = planes(dev, color, f['plane_bytes'], f['samples'])
            distinct([(va, 192), (positions, 256), (color, full[2])])
            shape = tuple(f[k] for k in ('samples', 'sample_pattern', 'tile_pixels', 'row_stride', 'plane_bytes'))
            rows.append(dict(kick=record['n'], attachment=full, shape=shape,
                             positions_sha256=hashlib.sha256(locs).hexdigest()))
            if witness is None:
                witness = raw
                # One missing captured FBD page must fail even while the descriptor's BO is live.
                page_idx = va >> 12
                page = dev.mem.pg.pop(page_idx)
                try:
                    rejected(lambda: captured(dev, va, 192), 'witness bytes not captured')
                finally:
                    dev.mem.pg[page_idx] = page
                # A plausible-looking base and three full sample planes are not sufficient.
                bo = dev.reg[full[0]]
                before = bo['len']
                bo['len'] = full[1]+full[2]-1
                try:
                    rejected(lambda: planes(dev, color, f['plane_bytes'], f['samples']),
                             'witness does not lie in exactly one live BO')
                finally:
                    bo['len'] = before
    with tempfile.TemporaryDirectory() as work, contextlib.redirect_stdout(io.StringIO()):
        kicks, violations = golden.process(str(trace), str(Path(work)/'checked.txt'), hook=hook)
    require(kicks > 0 and rows and not violations, f'incomplete or invalid fake trace: {kicks=} {violations=}')
    return rows, witness, kicks, hashlib.sha256(trace.read_bytes()).hexdigest()

off, _, off_kicks, off_hash = parse(0)
on, on_raw, on_kicks, on_hash = parse(1)
require(off == on and off_kicks == on_kicks, 'MSAA framebuffer evidence differs with preload toggle')
# test_load() has five passes; load_roundtrip() has three in a different image.
require(off_kicks == 8 and [r['kick'] for r in off] == list(range(1, 9)), 'incomplete MSAA framebuffer trace')
attachments = [r['attachment'] for r in off]
require(attachments == [attachments[0]]*5 + [attachments[-1]]*3 and attachments[0] != attachments[-1],
        'expected five passes in the first attachment and three in the roundtrip attachment')
# Mutations never leave this host decoder. No fake or real GPU consumes them.
bad = bytearray(on_raw); bad[8+44] &= ~7
decode(bad, 'f.sample_count == 4')
bad = bytearray(on_raw); bad[8+44] &= ~0x38
decode(bad, 'f.sample_pattern == MALI_SAMPLE_PATTERN_ROTATED_4X_GRID')
bad = bytearray(on_raw); bad[8+128+5] = (bad[8+128+5] & ~0x30) | 0x10
decode(bad, 'c.writeback_msaa == MALI_MSAA_LAYERED')

print(json.dumps(dict(kicks=[off_kicks, on_kicks], fragment_jobs=len(off), trace_sha256=[off_hash, on_hash],
    sample_planes=off[0]['shape'][0], pattern=off[0]['shape'][1], pixels_per_tile=off[0]['shape'][2],
    row_stride=off[0]['shape'][3], bytes_per_plane=off[0]['shape'][4], bytes_for_samples=off[0]['attachment'][2],
    fully_captured_descriptor_bytes=192, fully_captured_sample_location_bytes=256,
    consistent_with_toggle=True, distinct_attachments=len({r['attachment'] for r in off}),
    sample_location_witness=sorted({r['positions_sha256'] for r in off}),
    negative_controls=['missing descriptor page', 'fourth plane short by one byte',
                       'wrong sample count', 'wrong sample pattern', 'Average instead of Layered'],
    hardware_pixels_validated=False, separate_resolve_validated=False), indent=2))
