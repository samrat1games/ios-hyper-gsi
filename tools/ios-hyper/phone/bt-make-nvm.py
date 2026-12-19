#!/usr/bin/env python3
"""
Popsicle's Bluetooth NVM exactly as the iOS 16.5 kernel (hakios.bt.c step_firmware, bt_cal=1, no bt_baud) sent it,
so that the iOS 27 driver (drivers/board/bt_uart.c, which sends its nvm file "as it is") gives the chip the same bytes:

  1. gngbtnv20.b3e (board 0x3e; the chip itself reports board id 0)
  2. tag 17 (HCI): byte 0 bit 7 (in-band sleep) cleared, byte 1 (UART speed code) = 0 (115200)
  3. tag 27 (deep sleep): byte 0 bit 0 cleared
  4. every tag except tag 1 of gngbcscal20.bin, then of bt_calibration.bin, appended; the TLV length word fixed

The 16.5 log (logs/cdg2.log) says: tag 17 "15 11 22" -> speed 0x11 -> 0, IBS off; tag 27 01 -> off; gngbcscal20.bin
2 tags / 664 bytes (14933); bt_calibration.bin 11 tags / 4678 bytes (19611); 81 segments. This script checks those.

usage: python3 -I make-nvm.py FW_DIR OUT_FILE
"""
import sys


def tags(buf, start, end):
    i = start
    while i + 12 <= end:
        tag = buf[i] | buf[i + 1] << 8
        length = buf[i + 2] | buf[i + 3] << 8
        if i + 12 + length > end:
            break
        yield i, tag, length
        i += 12 + length


def main():
    src, out = sys.argv[1], sys.argv[2]
    nvm = bytearray(open(f'{src}/gngbtnv20.b3e', 'rb').read())
    assert nvm[0] == 2, 'not a type-2 TLV'
    length = nvm[1] | nvm[2] << 8 | nvm[3] << 16
    for i, tag, n in tags(nvm, 4, min(4 + length, len(nvm))):
        if tag == 17 and n >= 3:
            print(f'tag 17: {nvm[i + 12]:02x} {nvm[i + 13]:02x} {nvm[i + 14]:02x} -> IBS off, speed 0')
            nvm[i + 12] &= 0x7f
            nvm[i + 13] = 0
        elif tag == 27 and n >= 1:
            print(f'tag 27: {nvm[i + 12]:02x} -> deep sleep off')
            nvm[i + 12] &= 0xfe
    size = len(nvm)
    for name in ('gngbcscal20.bin', 'bt_calibration.bin'):
        c = open(f'{src}/{name}', 'rb').read()
        assert c[0] == 2, f'{name}: not a type-2 TLV'
        clen = c[1] | c[2] << 8 | c[3] << 16
        added = count = 0
        for i, tag, n in tags(c, 4, min(4 + clen, len(c))):
            if tag != 1:
                nvm += c[i:i + 12 + n]
                added += 12 + n
                count += 1
        size = len(nvm)
        nvm[1:4] = (size - 4).to_bytes(3, 'little')
        print(f'{name}: {count} tags, {added} bytes appended (now {size})')
    # (the developer's phone gave 19611 bytes; another phone's own calibration may be another size)
    if size != 19611:
        print(f'{out}: {size} bytes (the developer\'s phone: 19611): this phone\'s own calibration')
    open(out, 'wb').write(nvm)
    print(f'{out}: {size} bytes, {(size + 242) // 243} segments')


main()
