import struct, sys
sys.path.insert(0, sys.argv[0].rsplit('/', 1)[0])
from acdb import load, chunks
from acdbgraph import GKV, find_gkv

data = load(sys.argv[1], 'odm/etc/acdbdata/Mi/Mi_acdb_cal.acdb')
_, _, cs = chunks(data)
sgl, sgprop = find_gkv(data, cs, GKV)
pool, psize = cs['POOL']
print('POOL at %#x size %#x; sgprop %#x' % (pool, psize, sgprop))
base = pool + sgprop
w = struct.unpack_from('<64I', data, base)
for i in range(0, 64, 8):
    print('%04x: ' % (i * 4) + ' '.join('%08x' % x for x in w[i:i + 8]))
