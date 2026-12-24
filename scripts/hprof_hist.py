#!/usr/bin/env python3
"""Class histogram for an ART .hprof (no conversion needed). Usage: hprof_hist.py file [topN]"""
import mmap, struct, sys, collections

path = sys.argv[1]
topn = int(sys.argv[2]) if len(sys.argv) > 2 else 40
f = open(path, 'rb')
m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ)
hdr_end = m.find(b'\x00') + 1
idsz = struct.unpack('>I', m[hdr_end:hdr_end + 4])[0]
pos = hdr_end + 12
assert idsz in (4, 8), idsz
IDF = '>I' if idsz == 4 else '>Q'

def rid(p):
    return struct.unpack(IDF, m[p:p + idsz])[0]

strings = {}
classname = {}          # classObjId -> name
cls_inst_size = {}      # classObjId -> instance size (from CLASS_DUMP)
prim_names = {4: 'boolean', 5: 'char', 6: 'float', 7: 'double', 8: 'byte', 9: 'short', 10: 'int', 11: 'long'}
prim_sz = {4: 1, 5: 2, 6: 4, 7: 8, 8: 1, 9: 2, 10: 4, 11: 8}
val_sz = {2: idsz, 4: 1, 5: 2, 6: 4, 7: 8, 8: 1, 9: 2, 10: 4, 11: 8}

inst_cnt = collections.Counter()
inst_bytes = collections.Counter()
arr_cnt = collections.Counter()
arr_bytes = collections.Counter()
big_prim = collections.Counter()   # (type,len) for primitive arrays >= 64KB
n = len(m)
segs = []
while pos < n:
    tag = m[pos]
    length = struct.unpack('>I', m[pos + 5:pos + 9])[0]
    body = pos + 9
    if tag == 0x01:
        strings[rid(body)] = m[body + idsz:body + length].decode('utf8', 'replace')
    elif tag == 0x02:
        cid = rid(body + 4)
        classname[cid] = rid(body + 4 + idsz + 4)
    elif tag in (0x0C, 0x1C):
        segs.append((body, body + length))
    pos = body + length

for k, v in list(classname.items()):
    classname[k] = strings.get(v, '?').replace('/', '.')

for (p, end) in segs:
    while p < end:
        st = m[p]; p += 1
        if st == 0xFF or st in (0x05, 0x07, 0x89, 0x8A, 0x8B, 0x8D, 0x90, 0x91, 0x92, 0x93, 0x94):
            p += idsz
        elif st in (0x01,):
            p += 2 * idsz
        elif st in (0x02, 0x03, 0x08, 0x8E):
            p += idsz + 8
        elif st in (0x04, 0x06):
            p += idsz + 4
        elif st == 0xFE:
            p += 4 + idsz
        elif st == 0x20:
            cid = rid(p); p += idsz + 4
            p += idsz * 6 + 4  # super, loader, signers, domain, res1, res2, instsize
            isz = struct.unpack('>I', m[p - 4:p])[0]
            cls_inst_size[cid] = isz
            cp = struct.unpack('>H', m[p:p + 2])[0]; p += 2
            for _ in range(cp):
                t = m[p + 2]; p += 3 + val_sz[t]
            sf = struct.unpack('>H', m[p:p + 2])[0]; p += 2
            for _ in range(sf):
                t = m[p + idsz]; p += idsz + 1 + val_sz[t]
            ifc = struct.unpack('>H', m[p:p + 2])[0]; p += 2
            p += ifc * (idsz + 1)
        elif st == 0x21:
            cid = rid(p + idsz + 4)
            nb = struct.unpack('>I', m[p + 2 * idsz + 4:p + 2 * idsz + 8])[0]
            nm = classname.get(cid, '?')
            inst_cnt[nm] += 1; inst_bytes[nm] += nb + 8
            p += 2 * idsz + 8 + nb
        elif st == 0x22:
            cnt = struct.unpack('>I', m[p + idsz + 4:p + idsz + 8])[0]
            ecid = rid(p + idsz + 8)
            nm = classname.get(ecid, '?') + '[]'
            arr_cnt[nm] += 1; arr_bytes[nm] += cnt * idsz + 12
            p += 2 * idsz + 8 + cnt * idsz
        elif st == 0x23:
            cnt = struct.unpack('>I', m[p + idsz + 4:p + idsz + 8])[0]
            t = m[p + idsz + 8]
            nm = prim_names[t] + '[]'
            b = cnt * prim_sz[t]
            arr_cnt[nm] += 1; arr_bytes[nm] += b + 12
            if b >= 65536:
                big_prim[(nm, cnt)] += 1
            p += idsz + 9 + b
        else:
            print('unknown subtag %#x at %d' % (st, p), file=sys.stderr)
            break

tot = collections.Counter()
for k in inst_bytes: tot[k] += inst_bytes[k]
for k in arr_bytes: tot[k] += arr_bytes[k]
print('TOTAL MB %.1f' % (sum(tot.values()) / 1048576.0))
print('%-60s %9s %10s' % ('class', 'count', 'MB'))
for k, v in tot.most_common(topn):
    print('%-60s %9d %10.2f' % (k[:60], inst_cnt[k] + arr_cnt[k], v / 1048576.0))
print('\nLarge primitive arrays (>=64KB): (type,len) x count -> MB')
for (nm, cnt), c in sorted(big_prim.items(), key=lambda x: -x[0][1] * x[1])[:15]:
    print('  %s len=%d x%d  (%.1f MB)' % (nm, cnt, c, cnt * c / 1048576.0 * (4 if nm.startswith(('int', 'float')) else 1)))
