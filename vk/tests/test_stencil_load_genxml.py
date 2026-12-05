# SPDX-License-Identifier: MIT
"""Verify both existing fake-v13 stencil LOAD traces without assuming pixel contents."""
import hashlib
import importlib.util
import itertools
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

if len(sys.argv) != 3:
    raise SystemExit('usage: test_stencil_load_genxml.py PRELOAD_TRACE_DIR ORACLE')
trace_dir=Path(sys.argv[1])
oracle=Path(sys.argv[2]).resolve()
here=Path(__file__).resolve().parent
spec=importlib.util.spec_from_file_location('openmali_golden',here/'golden.py')
golden=importlib.util.module_from_spec(spec)
spec.loader.exec_module(golden)

def reach(d, va, length):
    """Prove that the full span is contained in exactly one live BO."""
    if va <= 0 or length <= 0:
        raise ValueError('null or out-of-range witness')
    regions=[r for r in d.reg.values() if r['live'] and r['va'] <= va and va+length <= r['va']+r['len']]
    if len(regions)!=1:
        raise ValueError('witness does not lie in exactly one live BO')
    r=regions[0]
    return (r['id'],va-r['va'],length)

def captured(d, va, length):
    """Prove every descriptor byte is present; never fall back to Mem.read's zeros."""
    reach(d, va, length)
    pieces=[]
    while length:
        offset=va&4095
        size=min(length,4096-offset)
        page=d.mem.pg.get(va>>12)
        if page is None or len(page)<offset+size:
            raise ValueError('witness bytes not captured')
        pieces.append(page[offset:offset+size])
        va+=size; length-=size
    return b''.join(pieces)

def verify_intervals(spans):
    for (a,n),(b,m) in itertools.combinations(spans, 2):
        if not (a+n <= b or b+m <= a):
            raise ValueError('overlapping attachment planes')

def run(raw, fail_for=None):
    cmd=[str(oracle)]
    p=subprocess.run(cmd,input=raw,capture_output=True,timeout=4)
    if fail_for:
        if p.returncode!=1 or fail_for.encode() not in p.stderr:
            raise ValueError(f'negative control not correctly rejected: {fail_for}: {p}')
        return None
    if p.returncode != 0 or p.stderr:
        raise ValueError(f'independent v13 decoder: {p.stderr.decode()}')
    return json.loads(p.stdout)

def parse(mode):
    frames, idvs, evidence = [], 0, []
    def hook(d, e):
        nonlocal idvs
        ring=bytes.fromhex(e['hex'])
        evs=[]
        golden.ds.interp(struct.unpack('<%dQ'%(len(ring)//8),ring),d.mem,evs,0,{})
        for ev in evs:
            if ev['op']==12:
                idvs+=1
            if ev['op']!=7:
                continue
            raw=golden.ds.pair(ev['regs'],40)
            va=raw & golden.MASK48 & ~63
            frame_raw=struct.pack('<Q',raw)+captured(d,va,256)
            f=run(frame_raw)
            assert f['fbd']==va
            spans=[(f[k],f[k+'_bytes']) for k in ('depth','stencil','color')]
            verify_intervals([(va,256)]+spans)
            refs=[reach(d,va,n) for va,n in spans]
            frames.append((f['z_clear'],f['s_clear'],refs))
            evidence.append(frame_raw)
            # Present only a missing page to the independent byte witness;
            # fake attachment pixel snapshots are neither required nor inferred.
            if len(evidence)==1:
                idx = va>>12
                page=d.mem.pg.pop(idx)
                try:
                    try:
                        captured(d,va,256)
                    except ValueError as exc:
                        assert str(exc)=='witness bytes not captured'
                    else:
                        raise AssertionError('missing-page corruption was accepted')
                finally:
                    d.mem.pg[idx]=page
    with tempfile.TemporaryDirectory() as scratch:
        report=golden.process(str(trace_dir/f'v13-load_stencil-{mode}.jsonl'),
                              str(Path(scratch)/'checked.trace'),hook=hook)
    assert report[0]>0 and not report[1], report
    return frames,idvs,evidence

off, idvs_off, raw_off=parse(0)
on, idvs_on, raw_on=parse(1)
assert off and off==on and idvs_on==idvs_off
assert any(z==1 for z,s,refs in on) and on[-1][0]==0, on
# Every mutation changes only an in-memory copy given to the host decoder.
raw=raw_on[-1]
bad=bytearray(raw); bad[8+49]&=~1
run(bytes(bad),'f.s_write_enable')
bad=bytearray(raw); bad[8+128+48:8+128+56]=bad[8+128+32:8+128+40]
run(bytes(bad),'z.zs.base!=z.s.base')
bad=bytearray(raw); bad[8+128]&=~15; bad[8+128]|=4
run(bytes(bad),'z.zs.write_format')
try:
    verify_intervals([(0x4000,0x10000),(0x5000,0x1000)])
except ValueError as exc:
    assert str(exc)=='overlapping attachment planes'
else:
    raise AssertionError('overlapping-but-distinct ranges passed')
artifact=dict(run_fragment_count={'off':len(off),'on':len(on)},mode='actual D32 plus separate active S8 and RGBA8 LOAD, pre-frame NEVER',
              idvs_count={'off':idvs_off,'on':idvs_on}, plane_bytes=dict(depth=262144,stencil=65536,color=262144),
              distinct_full_plane_ranges=True, fully_captured_descriptor_bytes=256,
              clear_and_load_packed_z_clear=[r[0] for r in on],
              negative_controls=['missing descriptor page','disabled stencil store','aliased depth/stencil base',
                                 'wrong depth format','overlapping distinct plane ranges'],
              hardware_or_pixel_validation=False,
              fbd_load_sha256=hashlib.sha256(raw[8:]).hexdigest())
print(json.dumps(artifact,indent=2))
