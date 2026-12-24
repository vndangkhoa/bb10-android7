#!/usr/bin/env python3
"""Shortest GC-root retention paths for sample instances of given classes.
Usage: hprof_paths.py file Class1[,Class2] [samples]"""
import mmap, struct, sys, collections
import numpy as np
from array import array

path = sys.argv[1]
want = set(sys.argv[2].split(','))
samples = int(sys.argv[3]) if len(sys.argv) > 3 else 3
f = open(path, 'rb'); m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
buf = np.frombuffer(m, dtype=np.uint8)
he = m.find(b'\x00') + 1
idsz = struct.unpack('>I', m[he:he + 4])[0]; pos = he + 12
assert idsz == 4
def rid(p): return struct.unpack('>I', m[p:p + 4])[0]
val_sz = {2: 4, 4: 1, 5: 2, 6: 4, 7: 8, 8: 1, 9: 2, 10: 4, 11: 8}
prim_sz = {4: 1, 5: 2, 6: 4, 7: 8, 8: 1, 9: 2, 10: 4, 11: 8}

strings = {}; cname_id = {}; segs = []
n = len(m)
while pos < n:
    tag = m[pos]; ln = struct.unpack('>I', m[pos + 5:pos + 9])[0]; b = pos + 9
    if tag == 0x01: strings[rid(b)] = m[b + 4:b + ln].decode('utf8', 'replace')
    elif tag == 0x02: cname_id[rid(b + 4)] = rid(b + 12)
    elif tag in (0x0C, 0x1C): segs.append((b, b + ln))
    pos = b + ln
cname = {k: strings.get(v, '?').replace('/', '.') for k, v in cname_id.items()}

classes = {}
roots = array('I')
obj_cls = {}            # oid -> class id (instances & arrays)
def scan(cb_inst=None, cb_arr=None, cls=False):
    for (p, end) in segs:
        while p < end:
            st = m[p]; p += 1
            if st in (0xFF, 0x05, 0x07, 0x89, 0x8A, 0x8B, 0x8D, 0x90, 0x91, 0x92, 0x93, 0x94):
                if cls: roots.append(rid(p))
                p += 4
            elif st == 0x01:
                if cls: roots.append(rid(p))
                p += 8
            elif st in (0x02, 0x03, 0x08, 0x8E):
                if cls: roots.append(rid(p))
                p += 12
            elif st in (0x04, 0x06):
                if cls: roots.append(rid(p))
                p += 8
            elif st == 0xFE: p += 8
            elif st == 0x20:
                cid = rid(p); sup = rid(p + 8); p += 8 + 24 + 4
                cp = struct.unpack('>H', m[p:p + 2])[0]; p += 2
                for _ in range(cp):
                    t = m[p + 2]; p += 3 + val_sz[t]
                sf = struct.unpack('>H', m[p:p + 2])[0]; p += 2
                statics = []
                for _ in range(sf):
                    nid = rid(p); t = m[p + 4]
                    if t == 2: statics.append(rid(p + 5))
                    p += 5 + val_sz[t]
                ifc = struct.unpack('>H', m[p:p + 2])[0]; p += 2
                flds = []
                for _ in range(ifc):
                    flds.append((rid(p), m[p + 4])); p += 5
                if cls: classes[cid] = (sup, flds, statics)
            elif st == 0x21:
                oid = rid(p); cid = rid(p + 8)
                nb = struct.unpack('>I', m[p + 12:p + 16])[0]; d = p + 16
                if cb_inst: cb_inst(oid, cid, d, nb)
                p = d + nb
            elif st == 0x22:
                oid = rid(p); cnt = struct.unpack('>I', m[p + 8:p + 12])[0]; d = p + 16
                if cb_arr: cb_arr(oid, rid(p + 12), d, cnt)
                p = d + cnt * 4
            elif st == 0x23:
                cnt = struct.unpack('>I', m[p + 8:p + 12])[0]; t = m[p + 12]
                p += 13 + cnt * prim_sz[t]
            else: raise SystemExit('bad subtag %#x' % st)

scan(cls=True)
print('classes', len(classes), 'roots', len(roots), file=sys.stderr)
lay = {}
def layout(cid):
    r = lay.get(cid)
    if r is None:
        r = []; c = cid
        while c and c in classes:
            r.extend(classes[c][1]); c = classes[c][0]
        # offsets of reference fields
        offs = []; q = 0
        for nid, t in r:
            if t == 2: offs.append(q)
            q += val_sz[t]
        lay[cid] = r = offs
    return r

E_src = array('I'); E_dst = array('I'); ids = array('I'); samples_ids = []
inst_cls = {}
def on_inst(oid, cid, d, nb):
    ids.append(oid); inst_cls[oid] = cid
    if cname.get(cid) in want and len(samples_ids) < 50000: samples_ids.append(oid)
    for off in layout(cid):
        v = struct.unpack('>I', m[d + off:d + off + 4])[0]
        if v: E_src.append(oid); E_dst.append(v)
def on_arr(oid, cid, d, cnt):
    ids.append(oid); inst_cls[oid] = cid
    if cnt:
        a = np.frombuffer(m, dtype='>u4', count=cnt, offset=d).astype(np.uint32)
        a = a[a != 0]
        if a.size:
            E_src.extend(array('I', [oid]) * a.size); E_dst.extend(array('I', a.tobytes()) if False else array('I', a.tolist()))
scan(on_inst, on_arr)
for cid, (sup, flds, statics) in classes.items():
    ids.append(cid); inst_cls[cid] = cid
    for v in statics:
        if v: E_src.append(cid); E_dst.append(v)
print('objects', len(ids), 'edges', len(E_src), file=sys.stderr)

src = np.frombuffer(E_src, dtype=np.uint32); dst = np.frombuffer(E_dst, dtype=np.uint32)
allids = np.unique(np.frombuffer(ids, dtype=np.uint32))
si = np.searchsorted(allids, src); di = np.searchsorted(allids, dst)
ok = (di < allids.size) & (allids[np.minimum(di, allids.size - 1)] == dst)
si = si[ok]; di = di[ok]
order = np.argsort(si, kind='stable'); si = si[order]; di = di[order]
starts = np.searchsorted(si, np.arange(allids.size + 1))
parent = np.full(allids.size, -2, dtype=np.int64)
rt = np.unique(np.frombuffer(roots, dtype=np.uint32)); rt = np.concatenate([rt, np.array(list(classes), dtype=np.uint32)])
ri = np.searchsorted(allids, rt); ri = ri[(ri < allids.size) & (allids[np.minimum(ri, allids.size - 1)] == rt)]
parent[ri] = -1
frontier = np.unique(ri)
while frontier.size:
    cnts = starts[frontier + 1] - starts[frontier]
    idx = np.repeat(starts[frontier], cnts) + (np.arange(cnts.sum()) - np.repeat(np.cumsum(cnts) - cnts, cnts))
    kids = di[idx]; par = np.repeat(frontier, cnts)
    new = parent[kids] == -2
    kids = kids[new]; par = par[new]
    kids, first = np.unique(kids, return_index=True)
    parent[kids] = par[first]; frontier = kids

def name(i):
    oid = int(allids[i]); c = inst_cls.get(oid)
    if oid in classes: return '<class %s>' % cname.get(oid, '?')
    return '%s@%x' % (cname.get(c, '?'), oid)

import random
random.seed(1)
shown = 0
cnt_reach = 0; chain_sig = collections.Counter()
for oid in samples_ids:
    i = int(np.searchsorted(allids, oid))
    if parent[i] == -2: continue
    cnt_reach += 1
    chain = []; j = i
    while j >= 0 and len(chain) < 60:
        chain.append(j); j = int(parent[j])
    sig = ' <- '.join(cname.get(inst_cls.get(int(allids[k])), '?') if int(allids[k]) not in classes else '<class %s>' % cname.get(int(allids[k])) for k in chain[-8:])
    chain_sig[sig] += 1
print('reachable samples:', cnt_reach, 'of', len(samples_ids))
for sig, c in chain_sig.most_common(samples):
    print('\n%d samples via (root-side last 8): %s' % (c, sig))
oid = samples_ids[len(samples_ids) // 2]
i = int(np.searchsorted(allids, oid)); chain = []; j = i
while j >= 0 and len(chain) < 80:
    chain.append(j); j = int(parent[j])
print('\nFULL PATH for one sample (target -> root):')
for k in chain: print('  ', name(k))
