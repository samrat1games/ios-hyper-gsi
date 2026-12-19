#!/usr/bin/env python3
# gen-doc-pages.py OUT.h -- the Files screen's two document icons (trash_screen.m: doc_page_png, doc_zip_png), drawn
# here: a white page with a folded top-right corner and a thin grey outline, and the same page with a zipper down its
# top half. 118 x 155 px with 2 px of white around, the size trash_screen.m lays out. Nothing of Apple's: a stand-in for
# the iOS look (your own picture instead: DOC_PAGES_H=FILE, a header with the same two arrays, for inj26.sh).
import struct, sys, zlib

W, H, M = 118, 155, 2              # image size, margin
FOLD = 26                          # the folded corner's size
LINE = (199, 199, 204)             # outline grey
FOLDC = (229, 229, 234)            # the fold's back
ZIP_D, ZIP_L = (142, 142, 147), (209, 209, 214)

def page(zipper):
    px = [[(255, 255, 255, 0)] * W for _ in range(H)]
    x0, y0, x1, y1 = M, M, W - 1 - M, H - 1 - M
    for y in range(y0, y1 + 1):
        for x in range(x0, x1 + 1):
            dx, dy = x - (x1 - FOLD), y - y0        # inside the corner square when dx >= 0 and dy <= FOLD
            if dx > 0 and dy < FOLD and dx > dy:     # cut away above the fold's diagonal
                continue
            edge = x in (x0, x1) or y in (y0, y1)
            fold = dx >= 0 and dy <= FOLD and dx <= dy
            diag = dx > 0 and dy < FOLD and abs(dx - dy) <= 1
            inner = dx >= 0 and dy == FOLD or dx == 0 and dy <= FOLD
            if edge or diag:
                c = LINE
            elif fold:
                c = LINE if inner else FOLDC
            else:
                c = (255, 255, 255)
            px[y][x] = c + (255,)
    if zipper:
        cx = (x0 + x1 - FOLD) // 2
        for i, y in enumerate(range(y0 + 1, y0 + (y1 - y0) * 9 // 20, 4)):
            off = -4 if i % 2 == 0 else 0
            for yy in (y, y + 1):
                for x in range(cx + off, cx + off + 4):
                    px[yy][x] = ZIP_D + (255,)
        by = y0 + (y1 - y0) * 9 // 20
        for y in range(by, by + 14):
            for x in range(cx - 5, cx + 5):
                px[y][x] = (ZIP_D if x in (cx - 5, cx + 4) or y in (by, by + 13) else ZIP_L) + (255,)
    return px

def png(px):
    raw = b''.join(b'\0' + bytes(v for p in row for v in p) for row in px)
    def chunk(t, d):
        return struct.pack('>I', len(d)) + t + d + struct.pack('>I', zlib.crc32(t + d) & 0xffffffff)
    return (b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', W, H, 8, 6, 0, 0, 0)) +
            chunk(b'IDAT', zlib.compress(raw, 9)) + chunk(b'IEND', b''))

def array(name, data):
    rows = [', '.join('0x%02x' % b for b in data[i:i + 16]) for i in range(0, len(data), 16)]
    return ('unsigned char %s[] = {\n  %s\n};\nunsigned int %s_len = %d;\n'
            % (name, ',\n  '.join(rows), name, len(data)))

out = ('/* doc_pages.h: made by components/files/gen-doc-pages.py -- do not edit */\n' +
       array('doc_page_png', png(page(False))) + array('doc_zip_png', png(page(True))))
open(sys.argv[1], 'w').write(out)
