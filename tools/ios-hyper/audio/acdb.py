"""Read a Qualcomm AudioReach .acdb file (format per audioreach-graphservices/acdb/src/acdb_parser.c): a header of
three words (id 'ACDB', type, data size), then chunks: id (four characters), size, data. Lists the chunks."""
import struct, sys, tarfile

def load(tar_path, member):
    import os
    if os.path.isdir(tar_path):                 # (12-09) an unpacked tree, e.g. ~/port/ref/audio-config
        with open(os.path.join(tar_path, member), 'rb') as f:
            return f.read()
    with tarfile.open(tar_path) as t:
        return t.extractfile(member).read()

def chunks(data):
    file_id, file_type, size = struct.unpack_from('<3I', data, 0)
    assert file_id == 0x42444341, hex(file_id)
    at, out = 12, {}
    while at + 8 <= len(data):
        cid, csize = struct.unpack_from('<2I', data, at)
        out[struct.pack('<I', cid).decode('latin-1')] = (at + 8, csize)
        at += 8 + csize
    return file_type, size, out

if __name__ == '__main__':
    data = load(sys.argv[1], 'odm/etc/acdbdata/Mi/Mi_acdb_cal.acdb')
    ftype, size, cs = chunks(data)
    print('file type %d, data %d bytes (file %d)' % (ftype, size, len(data)))
    for name, (off, n) in cs.items():
        print('  %s at %#x, %d bytes' % (name, off, n))
