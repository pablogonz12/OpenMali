# SPDX-License-Identifier: MIT
"""Same-build fake-v13 meta resolve identity and framebuffer linkage; no pixels or GPU."""
import contextlib
from dataclasses import dataclass, replace
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile

if len(sys.argv) != 6:
    raise SystemExit('usage: replay.py GOLDEN.PY PRELOAD_DIR CONTROL_TRACE CONTROL_STDOUT ORACLE')
golden_path, trace_dir, control_trace, control_stdout, oracle = (Path(arg).resolve() for arg in sys.argv[1:])
spec = importlib.util.spec_from_file_location('openmali_golden', golden_path)
golden = importlib.util.module_from_spec(spec)
spec.loader.exec_module(golden)

def require(cond, detail):
    if not cond:
        raise ValueError(detail)

def expect_failure(fn, expected):
    try:
        fn()
    except ValueError as exc:
        require(str(exc) == expected, str(exc))
    else:
        raise ValueError('negative witness was accepted: '+expected)

@dataclass(frozen=True)
class Span:
    address: int
    length: int
    obj: int
    object_address: int
    object_length: int
    flags: int

def reach(d, va, length):
    require(0 < va < 1<<48 and 0 < length <= (1<<48)-va, 'invalid witness range')
    regs = [r for r in d.reg.values() if r['live'] and r['va'] <= va and va+length <= r['va']+r['len']]
    require(len(regs) == 1, 'witness does not lie in exactly one live BO')
    r = regs[0]
    return Span(va, length, r['id'], r['va'], r['len'], r['flags'])

def captured(d, va, length):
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

def missing_page(d, va, length):
    idx = va >> 12
    page = d.mem.pg.pop(idx)
    try:
        expect_failure(lambda: captured(d, va, length), 'witness bytes not captured')
    finally:
        d.mem.pg[idx] = page

def decode(kind, raw):
    p = subprocess.run([str(oracle), kind], input=raw, capture_output=True, timeout=4)
    require(p.returncode == 0 and not p.stderr, 'Mesa '+kind+' descriptor: '+p.stderr.decode())
    return json.loads(p.stdout)

@dataclass(frozen=True)
class Dispatch:
    order: int
    shader: bytes
    src: Span
    dst: Span
    args: tuple
    groups: tuple
    wg: tuple

def dispatch(d, event, order, check_missing=False):
    regs = event['regs']
    pair = lambda r: golden.ds.pair(regs, r)
    srt, fau, spd = pair(0), pair(8), pair(16)
    count = fau >> 56
    require(srt & 15 == 4 and 0 < count <= 64 and 0 < spd < 1<<48 and not spd & 31,
            'invalid SRT/FAU/SPD register provenance')
    srt = srt & golden.MASK48 & ~15
    fau = fau & golden.MASK48
    info = decode('job', captured(d, spd, 32) + captured(d, srt, 32))
    buf = decode('buffers', captured(d, info['set'], 64))
    src = reach(d, buf['src'], buf['src_len'])
    dst = reach(d, buf['dst'], buf['dst_len'])
    prog = info['binary']
    codebo = reach(d, prog, 1)
    # Each public meta_upload_shader gets a dedicated EXEC BO. Hashing or
    # comparing its full captured extent needs neither driver cache nor ABI.
    require(codebo.address == codebo.object_address and codebo.flags & (1<<3) and
            0 < codebo.object_length <= 1<<20, 'program is not a dedicated captured EXEC BO')
    shader = captured(d, prog, codebo.object_length)
    require(any(shader), 'empty meta executable')
    args = struct.unpack('<%dI' % (2*count), captured(d, fau, count*8))
    if check_missing and len(args) >= 24 and args[21:23] == (2,4):
        # Mutate only isolated host-side decoder memory and restore it immediately.
        missing_page(d, prog, codebo.object_length)
        missing_page(d, fau, count*8)
    groups = tuple(regs.get(i, 0) for i in (37,38,39))
    wg = tuple(((regs.get(33, 0) >> shift) & 1023)+1 for shift in (0,10,20))
    return Dispatch(order, shader, src, dst, args, groups, wg)

def fragment(d, event, order):
    tag = golden.ds.pair(event['regs'], 40)
    ptr = tag & golden.MASK48 & ~63
    f = decode('fbd', struct.pack('<Q',tag) + captured(d,ptr,192))
    require(ptr == f['fbd'], 'FBD pointer differs from register witness')
    return order, reach(d, f['base'], f['stride']*4), f['stride']

def trace(path, control=False):
    rows = []
    def hook(d, record):
        ring = bytes.fromhex(record['hex'])
        events = []
        golden.ds.interp(struct.unpack('<%dQ'%(len(ring)//8),ring),d.mem,events,0,{})
        fs = [fragment(d, ev, i) for i, ev in enumerate(events) if ev['op']==7]
        cs = [dispatch(d, ev, i, control) for i, ev in enumerate(events) if ev['op']==4]
        rows.append((d.n, record['n'], fs, cs))
    with tempfile.TemporaryDirectory() as work, contextlib.redirect_stdout(io.StringIO()):
        kicks, bad = golden.process(str(path), str(Path(work)/'checked.txt'), hook=hook)
    require(kicks == len(rows) and rows and not bad and len({x[0] for x in rows})==1,
            f'incomplete or invalid dedicated fake trace: {kicks=} {bad=}')
    return rows

def resolve_shape(p, n, stride):
    # Independent parse of the public meta_blit push-constant ABI. Only
    # full, zero-offset RGBA8 average sample resolves are in this fixture.
    return (p.wg == (64,1,1) and p.groups == ((n*n)//64,1,1) and len(p.args) >= 32 and
            p.args[:6] == (0,n*4,stride,0,n*4,0) and
            p.args[6:18] == (0,0,n,n)*3 and p.args[18:24] == (n,n,3,2,4,n))

def disjoint(a, b):
    return a.obj!=b.obj and (a.address+a.length<=b.address or b.address+b.length<=a.address)

def choose_control(ps):
    matches = [p for p in ps if resolve_shape(p, 32, 4096)]
    require(len(matches)==1, 'explicit resolve control is missing or ambiguous')
    r = matches[0]
    require(len(ps)==3 and ps[1] is r, 'expected one four-plane clear, one resolve and one readback')
    require(r.src.length==16384 and r.dst.length==4096 and disjoint(r.src,r.dst),
            'explicit resolve bindings overlap or are incomplete')
    # One 32x32x4 pitched clear must write the entire resolve source.
    # Check the launch as well as the arguments: four slices need 4096 lanes.
    clear, _, rd = ps
    require(clear.src == clear.dst == r.src and clear.wg == (64,1,1) and clear.groups == (64,1,1) and
            len(clear.args) >= 13 and clear.args[:11] == (0,0,0,0,128,4096,32,32,4,4,3) and
            clear.args[12] == 0xff00ff00, 'case_resolve clear does not cover its four source planes')
    require(rd.src==r.dst and rd.dst.length==4096 and disjoint(rd.dst,r.dst) and
            rd.args[:11]==(0,128,4096,0,128,4096,32,32,1,4,1),
            'case_resolve readback does not read the resolved destination')
    require(clear.shader == rd.shader and rd.shader != r.shader,
            'explicit resolve program not distinct from clear/copy program')
    return r.shader

def validate_receipt():
    records = [json.loads(line) for line in control_stdout.read_text().splitlines() if line.strip()]
    require(len(records)==3 and 'Mali-G925' in records[0]['device'] and 'fake backend' in records[0]['device'] and
            records[1]==dict(test='resolve',n=1,ok=True,skipped='results: fake backend') and
            records[2]=={'pass': True}, 'invalid case_resolve receipt')

def linkage(fs, cs, shader):
    matches=[p for p in cs if p.shader==shader]
    require(len(matches)==1, 'identified resolve dispatch is missing or ambiguous')
    p = matches[0]
    require(len(fs)==1, 'paired fragment job is missing or ambiguous')
    order, stored, stride = fs[0]
    require(order < p.order, 'resolve is not after its fragment')
    require(resolve_shape(p,256,stride), 'wrong deferred resolve shape')
    require(p.src == stored and p.src.length == 4*stride, 'resolve does not read the preceding stored planes')
    require(p.dst.length == stride and p.dst.object_length == stride and disjoint(p.src,p.dst),
            'resolve destination is not a distinct complete single-sample target')
    return p.src.obj,p.dst.obj

validate_receipt()
ctrl = trace(control_trace, control=True)
require(len(ctrl)==1 and ctrl[0][1]==1 and not ctrl[0][2], 'unexpected explicit control submission count or mode')
ctrl_jobs = ctrl[0][3]
shader = choose_control(ctrl_jobs)
clear, resolve, readback = ctrl_jobs
expect_failure(lambda: choose_control([clear, resolve, resolve, readback]),
               'explicit resolve control is missing or ambiguous')
expect_failure(lambda: choose_control([clear, readback]),
               'explicit resolve control is missing or ambiguous')
for damaged in (replace(clear, args=clear.args[:8]+(3,)+clear.args[9:]),
                replace(clear, args=clear.args[:5]+(0,)+clear.args[6:]),
                replace(clear, groups=(63,1,1))):
    expect_failure(lambda: choose_control([damaged, resolve, readback]),
                   'case_resolve clear does not cover its four source planes')

paired = []
for toggle in (0,1):
    rows = trace(trace_dir/f'v13-msaa_load_resolve-{toggle}.jsonl')
    require([row[1] for row in rows] == list(range(1,9)), 'incomplete deferred-resolve trace')
    pairs = [linkage(fs,cs,shader) for _,_,fs,cs in rows]
    require(pairs == [pairs[0]]*5 + [pairs[-1]]*3 and pairs[0][0]!=pairs[-1][0] and pairs[0][1]!=pairs[-1][1],
            'expected two separate source/destination image pairs')
    if not paired:
        _,_,fs,cs=rows[0]
        p=next(x for x in cs if x.shader==shader)
        expect_failure(lambda: linkage(fs,[replace(p,shader=ctrl_jobs[-1].shader)],shader),
                       'identified resolve dispatch is missing or ambiguous')
        expect_failure(lambda: linkage(fs,[p,p],shader), 'identified resolve dispatch is missing or ambiguous')
        expect_failure(lambda: linkage(fs,[replace(p,order=fs[0][0])],shader), 'resolve is not after its fragment')
        expect_failure(lambda: linkage(fs,[replace(p,src=replace(p.src,length=p.src.length-1))],shader),
                       'resolve does not read the preceding stored planes')
        alias = replace(p.dst,address=p.src.address,obj=p.src.obj,object_address=p.src.object_address)
        expect_failure(lambda: linkage(fs,[replace(p,dst=alias)],shader),
                       'resolve destination is not a distinct complete single-sample target')
    paired.append(pairs)
require(paired[0]==paired[1], 'resolve linkage differs with preload toggle')

print(json.dumps(dict(resolve_commands_each_toggle=len(paired[0]), control='explicit same-build fake-v13 case_resolve',
    full_exec_bo_bytes=len(shader), dynamic_exec_bo_sha256=hashlib.sha256(shader).hexdigest(),
    distinct_source_destination_pairs=len(set(paired[0])), src_bytes=1048576,dst_bytes=262144,
    negative_controls=['missing executable page','missing FAU page','missing control','ambiguous control',
                       'missing clear plane','zero clear stride','short clear launch',
                       'wrong executable','duplicate matching job','wrong order','short source','aliased destination'],
    physical_or_pixel_validation=False),indent=2))
