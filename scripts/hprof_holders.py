#!/usr/bin/env python3
"""Who holds instances of class(es)? Usage: hprof_holders.py file Class1[,Class2...] [topN]
Prints (holderClass.field -> refs) for references pointing at instances of the given classes."""
import mmap, struct, sys, collections

path = sys.argv[1]
want = set(sys.argv[2].split(','))
topn = int(sys.argv[3]) if len(sys.argv) > 3 else 12
f = open(path, 'rb'); m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
he = m.find(b'\x00') + 1
idsz = struct.unpack('>I', m[he:he + 4])[0]; pos = he + 12
IDF = '>I' if idsz == 4 else '>Q'
def rid(p): return struct.unpack(IDF, m[p:p + idsz])[0]
val_sz = {2: idsz, 4: 1, 5: 2, 6: 4, 7: 8, 8: 1, 9: 2, 10: 4, 11: 8}
prim_sz = {4: 1, 5: 2, 6: 4, 7: 8, 8: 1, 9: 2, 10: 4, 11: 8}

strings = {}; cname_id = {}; segs = []
n = len(m)
while pos < n:
    tag = m[pos]; ln = struct.unpack('>I', m[pos + 5:pos + 9])[0]; b = pos + 9
    if tag == 0x01: strings[rid(b)] = m[b + idsz:b + ln].decode('utf8', 'replace')
    elif tag == 0x02: cname_id[rid(b + 4)] = rid(b + 8 + idsz)
    elif tag in (0x0C, 0x1C): segs.append((b, b + ln))
    pos = b + ln
cname = {k: strings.get(v, '?').replace('/', '.') for k, v in cname_id.items()}

classes = {}   # cid -> (super, [(nameId,type)], [(nameId,valueId)] statics refs)
def walk(callback_inst=None, callback_arr=None, collect_classes=False):
    for (p, end) in segs:
        while p < end:
            st = m[p]; p += 1
            if st == 0xFF or st in (0x05, 0x07, 0x89, 0x8A, 0x8B, 0x8D, 0x90, 0x91, 0x92, 0x93, 0x94): p += idsz
            elif st == 0x01: p += 2 * idsz
            elif st in (0x02, 0x03, 0x08, 0x8E): p += idsz + 8
            elif st in (0x04, 0x06): p += idsz + 4
            elif st == 0xFE: p += 4 + idsz
            elif st == 0x20:
                cid = rid(p); sup = rid(p + idsz + 4); p += idsz + 4 + idsz * 6 + 4
                cp = struct.unpack('>H', m[p:p + 2])[0]; p += 2
                for _ in range(cp):
                    t = m[p + 2]; p += 3 + val_sz[t]
                sf = struct.unpack('>H', m[p:p + 2])[0]; p += 2
                statics = []
                for _ in range(sf):
                    nid = rid(p); t = m[p + idsz]
                    if t == 2: statics.append((nid, rid(p + idsz + 1)))
                    p += idsz + 1 + val_sz[t]
                ifc = struct.unpack('>H', m[p:p + 2])[0]; p += 2
                flds = []
                for _ in range(ifc):
                    flds.append((rid(p), m[p + idsz])); p += idsz + 1
                if collect_classes: classes[cid] = (sup, flds, statics)
                elif callback_inst: callback_inst('STATIC', cid, statics, None)
            elif st == 0x21:
                oid = rid(p); cid = rid(p + idsz + 4)
                nb = struct.unpack('>I', m[p + 2 * idsz + 4:p + 2 * idsz + 8])[0]
                d = p + 2 * idsz + 8
                if callback_inst: callback_inst('INST', cid, oid, (d, nb))
                p = d + nb
            elif st == 0x22:
                oid = rid(p)
                cnt = struct.unpack('>I', m[p + idsz + 4:p + idsz + 8])[0]
                ecid = rid(p + idsz + 8); d = p + 2 * idsz + 8
                if callback_arr: callback_arr(oid, ecid, d, cnt)
                p = d + cnt * idsz
            elif st == 0x23:
                cnt = struct.unpack('>I', m[p + idsz + 4:p + idsz + 8])[0]; t = m[p + idsz + 8]
                p += idsz + 9 + cnt * prim_sz[t]
            else: raise SystemExit('bad subtag %#x' % st)

walk(collect_classes=True)
# pass 1: target object ids
targets = set()
def pass1(kind, cid, oid, info):
    if kind == 'INST' and cname.get(cid) in want: targets.add(oid)
walk(callback_inst=pass1)
print('targets:', len(targets), file=sys.stderr)

def layout(cid):
    res = []
    while cid and cid in classes:
        sup, flds, _ = classes[cid]
        res.extend(flds); cid = sup
    return res
lay_cache = {}
holders = collections.Counter(); holder_inst = collections.Counter()
def pass2(kind, cid, a, info):
    if kind == 'STATIC':
        for nid, v in a:
            if v in targets: holders[('<static> ' + cname.get(cid, '?'), strings.get(nid, '?'))] += 1
        return
    oid = a; d, nb = info
    lay = lay_cache.get(cid)
    if lay is None: lay = lay_cache[cid] = layout(cid)
    q = d; hit = False
    for nid, t in lay:
        if t == 2:
            v = rid(q)
            if v in targets:
                holders[(cname.get(cid, '?'), strings.get(nid, '?'))] += 1; hit = True
            q += idsz
        else: q += val_sz[t]
def pass2a(oid, ecid, d, cnt):
    for i in range(cnt):
        if rid(d + i * idsz) in targets:
            holders[(cname.get(ecid, '?') + '[] elements', '[]')] += 1
walk(callback_inst=pass2, callback_arr=pass2a)
for (c, fld), k in holders.most_common(topn):
    print('%8d  %s . %s' % (k, c, fld))
