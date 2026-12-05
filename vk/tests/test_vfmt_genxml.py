# SPDX-License-Identifier: MIT
"""Replay existing fake-v13 mutable-format attachment and draw conversion fields."""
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

if len(sys.argv) != 4:
    raise SystemExit('usage: replay.py EXACT_MAIN_GOLDEN.PY VFMT_TRACE ORACLE')
golden_path, trace, oracle = (Path(arg).resolve() for arg in sys.argv[1:])
spec = importlib.util.spec_from_file_location('openmali_golden', golden_path)
golden = importlib.util.module_from_spec(spec)
spec.loader.exec_module(golden)

def require(cond, detail):
    if not cond:
        raise ValueError(detail)

def reach(d, va, n):
    require(0 < va < 1<<48 and 0 < n <= (1<<48)-va, 'invalid witness range')
    regs = [r for r in d.reg.values() if r['live'] and r['va'] <= va and va+n <= r['va']+r['len']]
    require(len(regs) == 1, 'witness does not lie in exactly one live BO')
    r = regs[0]
    return (r['id'],va-r['va'],n)

def capture(d, va, length):
    reach(d, va, length)
    parts = []
    while length:
        off = va & 4095
        take = min(length, 4096-off)
        page = d.mem.pg.get(va >> 12)
        require(page is not None and len(page) >= off+take, 'witness bytes not captured')
        parts.append(page[off:off+take])
        va += take
        length -= take
    return b''.join(parts)

def decode(raw, mode, neg=None):
    p = subprocess.run([str(oracle),mode],input=raw,capture_output=True,timeout=4)
    if neg:
        require(p.returncode == 1 and neg.encode() in p.stderr, 'decoder did not reject '+neg)
    else:
        require(p.returncode == 0 and not p.stderr, 'Mesa descriptor: '+p.stderr.decode())
        return json.loads(p.stdout)

def exclude_overlaps(spans):
    for (a,n),(b,m) in itertools.combinations(spans,2):
        require(a+n<=b or b+m<=a, 'captured ranges overlap')

views = [
    ('view_srgb_over_unorm','srgb'),
    ('view_unorm_over_srgb','linear'),
    ('view_sample_srgb','quarter'),
    ('view_sample_unorm','quarter')
]
rows, raw_witnesses, devices = [], [], set()

def hook(d, record):
    devices.add(d.n)
    ring = bytes.fromhex(record['hex'])
    jobs = []
    golden.ds.interp(struct.unpack('<%dQ'%(len(ring)//8),ring),d.mem,jobs,0,{})
    fs = [(i,e) for i,e in enumerate(jobs) if e['op']==7]
    ds = [(i,e) for i,e in enumerate(jobs) if e['op']==12]
    if not fs:
        require(not ds, 'unpaired format draw')
        return
    require(len(fs)==len(ds)==1 and ds[0][0]<fs[0][0] and len(rows)<len(views), 'ambiguous format draw and fragment pair')
    name,mode = views[len(rows)]
    dr,fr = ds[0][1]['regs'],fs[0][1]['regs']
    tag = golden.ds.pair(fr,40)
    ptr = tag & golden.MASK48 & ~63
    btag = golden.ds.pair(dr,54)
    bptr = btag & golden.MASK48 & ~15
    ftag = golden.ds.pair(dr,10)
    fptr = ftag & golden.MASK48
    count = ftag >> 56
    require(btag & 15 == 1 and 3<=count<=64 and not fptr&63, 'invalid blend pointer or Fragment FAU')
    fb, blend, fau = capture(d,ptr,192), capture(d,bptr,16), capture(d,fptr,count*8)
    raw = struct.pack('<Q',tag)+fb+blend+fau[16:24]
    obs = decode(raw,mode)
    require(obs['fbd']==ptr, 'Mesa FBD pointer differs from register witness')
    img = obs['attachment']
    require(not img&63, 'unaligned color attachment')
    span = reach(d,img,obs['bytes'])
    exclude_overlaps([(ptr,192),(bptr,16),(fptr,count*8),(img,obs['bytes'])])
    rows.append(dict(case=name,kick=record['n'],color_span=span,**{k:v for k,v in obs.items() if k not in ('fbd','attachment')}))
    raw_witnesses.append(raw)
    if len(rows)==1:
        page_index = ptr>>12
        pg = d.mem.pg.pop(page_index)
        try:
            try:
                capture(d,ptr,192)
            except ValueError as exc:
                require(str(exc)=='witness bytes not captured',str(exc))
            else:
                raise ValueError('missing captured descriptor accepted')
        finally:
            d.mem.pg[page_index]=pg

with tempfile.TemporaryDirectory() as work, contextlib.redirect_stdout(io.StringIO()):
    kicks,bad=golden.process(str(trace),str(Path(work)/'checked.txt'),hook=hook)
require(kicks>=4 and len(rows)==4 and len(devices)==1 and not bad,'incomplete or invalid mutable-format trace')
require(len({r['color_span'] for r in rows})==4,'mutable-format color attachments were not distinct')

# These copies are sent only to the independent host decoder, never to a driver.
got = raw_witnesses[0]
rt_offset = 8+128
clear_offset = rt_offset+48
blend_offset = 8+192
fau_offset = blend_offset+16
bad=bytearray(got); bad[clear_offset+3] ^= 0x80
decode(bad,'srgb','r.clear.color_0 == clear')
bad=bytearray(got); bad[clear_offset+4] ^= 1
decode(bad,'srgb','r.clear.color_1 == clear')
bad=bytearray(got); bad[clear_offset:clear_offset+16]=struct.pack('<4I',*([0xff808080]*4))
struct.pack_into('<I',bad,rt_offset+36,0xffbcbcbc)
decode(bad,'srgb','r.clear.color_0 == clear')
bad=bytearray(got); bad[blend_offset+14] ^= 0x10; bad[fau_offset+6] ^= 0x10
decode(bad,'srgb','fmt == want')
bad=bytearray(got); bad[fau_offset+6] ^= 0x10
decode(bad,'srgb','i.fixed_function.conversion.memory_format == fmt')
print(json.dumps(dict(kicks=kicks,paired_frames=len(rows),fields=rows,trace_sha256=hashlib.sha256(trace.read_bytes()).hexdigest(),
    negative_controls=['missing capture','wrong clear alpha','one corrupted clear lane','decoy outside clear',
                       'wrong blend conversion','stale Fragment FAU conversion'],
    sampled_texture_encoding_validated=False,pixels_or_hardware_validated=False),indent=2))
