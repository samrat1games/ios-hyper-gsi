import struct, sys
sys.path.insert(0, sys.argv[0].rsplit('/', 1)[0])
from acdb import load, chunks

data = load(sys.argv[1], 'odm/etc/acdbdata/Mi/Mi_acdb_cal.acdb')
_, _, cs = chunks(data)
print('chunks:', ' '.join(sorted(cs)))
ours = [0x0700100e, 0x0700105b, 0x07001098, 0x07001011, 0x07001010, 0x07001038, 0x07001014, 0x07001017]
for name in ('MODM', 'BTUP'):
    if name not in cs:
        print(name, 'absent'); continue
    off, size = cs[name]
    words = struct.unpack_from('<%dI' % (size // 4), data, off)
    print('%s: %d bytes; first words: %s' % (name, size, ' '.join('%08x' % w for w in words[:48])))
    for m in ours:
        hits = [i for i, w in enumerate(words) if w == m]
        if hits:
            print('  module %#x at word %s' % (m, hits[:6]))
