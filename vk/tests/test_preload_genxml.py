# SPDX-License-Identifier: MIT
"""Independently verify the existing fake-v13 color LOAD trace; no hardware.

Read the current job’s switch off/on traces from vk/check.sh. Keep this limited
to single-sample color LOAD without depth/stencil (NEVER and INTERSECT only).
Missing memory bytes are not zeros and cannot satisfy the oracle.
"""
import hashlib
import importlib.util
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

if len(sys.argv) != 3:
    raise SystemExit('usage: test_preload_genxml.py PRELOAD_TRACE_DIR ORACLE')
trace_dir=Path(sys.argv[1])
oracle=Path(sys.argv[2]).resolve()
here=Path(__file__).resolve().parent
spec=importlib.util.spec_from_file_location('openmali_golden',here/'golden.py')
golden=importlib.util.module_from_spec(spec)
spec.loader.exec_module(golden)

def captured(d, va, length):
    """Require one live BO and every requested byte in a captured page."""
    if va <= 0 or length <= 0:
        raise ValueError('null or out-of-range witness')
    regions=[r for r in d.reg.values() if r['live'] and r['va'] <= va and va+length <= r['va']+r['len']]
    if len(regions)!=1:
        raise ValueError('witness does not lie in exactly one live BO')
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

def run(mode, raw, fail_for=None):
    cmd=[str(oracle),mode]
    p=subprocess.run(cmd,input=raw,capture_output=True,timeout=4)
    if fail_for:
        if p.returncode!=1 or fail_for.encode() not in p.stderr:
            raise ValueError(f'negative control not correctly rejected: {fail_for}: {p}')
        return None
    if p.returncode != 0 or p.stderr:
        raise ValueError(f'independent v13 decoder: {p.stderr.decode()}')
    return json.loads(p.stdout)

def parse(mode):
    frames, idvs, positive = [], 0, []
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
            frame_raw=struct.pack('<Q',raw)+captured(d,va,192)
            f=run('frame',frame_raw)
            assert f['fbd']==va
            frames.append(f['mode0'])
            if f['dcd']:
                dcd_raw=captured(d,f['dcd'],384)
                desc=run('draw',dcd_raw)
                resource=captured(d,desc['resources'],desc['resource_bytes'])
                fragment_shader=captured(d,desc['shader'],32)
                thread_storage=captured(d,desc['tsd'],32)
                fau=captured(d,desc['fau'],desc['fau_bytes'])
                assert len(resource)>0 and any(fragment_shader) and len(thread_storage)==32 and len(fau)>0
                positive.append((frame_raw,dcd_raw,desc, f['dcd']))
                # Demonstrate the byte witness rejects missing pages rather than
                # accepting the original golden.py Mem.read zero-fill behavior.
                idx = f['dcd']>>12
                page=d.mem.pg.pop(idx)
                try:
                    try:
                        captured(d,f['dcd'],384)
                    except ValueError as exc:
                        assert str(exc)=='witness bytes not captured'
                    else:
                        raise AssertionError('missing-page corruption was accepted')
                finally:
                    d.mem.pg[idx]=page
    with tempfile.TemporaryDirectory() as scratch:
        report=golden.process(str(trace_dir/f'v13-load_colour_argb8-{mode}.jsonl'),
                              str(Path(scratch)/'checked.trace'),hook=hook)
    assert report[0]>0 and not report[1], report
    return frames,idvs,positive

off, idvs_off, off_pos=parse(0)
on, idvs_on, on_pos=parse(1)
assert off and len(off)==len(on), (off,on)
assert not off_pos and off==[0]*len(off)
assert len(on_pos)==1 and on.count(2)==1 and on.count(0)==len(on)-1
assert idvs_on==idvs_off-1 and idvs_on>0
raw,dcd_raw,desc,dp=on_pos[0]
# Each altered copy is never submitted, only passed to the host decoder.
bad=bytearray(raw); bad[8+24:8+32]=bytes(8)
run('frame',bytes(bad),'f.frame_shader_dcds')
bad=bytearray(raw); bad[8]=(bad[8]&~7)|6
run('frame',bytes(bad),'f.pre_frame_0==MALI_PRE_POST_FRAME_SHADER_MODE_NEVER')
bad=bytearray(raw); bad[8+128+7]|=0x80
run('frame',bytes(bad),'!c.clean_tile_write_enable')
bad=bytearray(dcd_raw); bad[128]=1
run('draw',bytes(bad),'memcmp(a+1,&zero')
artifact=dict(run_fragment_count={'off':len(off),'on':len(on)},pre_frame_0_modes={'off':off,'on':on},
              idvs_count={'off':idvs_off,'on':idvs_on}, dcd_table_bytes=len(dcd_raw),
              dcd_alignment=64, captured_fragment_targets=list(desc.keys()),
              negative_controls=['missing page','null DCD pointer','unsupported fixture mode 6','RT clean tile on','unexpected slot 1'],
              fbd_sha256=hashlib.sha256(raw[8:]).hexdigest(),dcd_sha256=hashlib.sha256(dcd_raw).hexdigest(),
              warning_unchanged=True,hardware_validation=False)
print(json.dumps(artifact,indent=2))
