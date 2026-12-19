#!/usr/bin/env python3
"""gen-menu-images.py (2026-12-12): the owner's boot menu mockups -> hakios27/arch/arm64/boot/src/menu_images.h.

  menu/Select.png (1290 x 2796): the menu -- rows "Boot into HyperOS", "Boot into iOS" (a toggle each), then a box with
      "Restart" and "Shut Down". The toggles are cut out (on = the iOS row's, off = the HyperOS row's), their places filled
      with the row colour; the loader draws the background, then one toggle on and the other off (never both the same).
      Restart / Shut Down have no toggle: the selected one gets the iOS checkmark (from the owner's menu/Check.png), and
      both toggles are off meanwhile.
  menu/Boot.png: shown after the power button.
Everything is scaled to the phone's screen (1200 x 2608, centred), cut to 256 colours each (own palette) and run-length
coded as (count, index) pairs. Run again after changing a mockup; then rebuild the loader. Also writes previews of every
selection to work/ios-hyper/preview-*.png.
"""
from PIL import Image

import os
REPO = os.path.abspath(os.path.join(os.path.dirname(__file__), '..', '..'))
SRC = os.path.join(REPO, 'arch/arm64/boot/menu') + '/'     # Select.png, Boot.png, Check.png
OUT = os.path.join(REPO, 'arch/arm64/boot/src/menu_images.h')
PRE = os.path.join(REPO, 'build/menu-preview-')
SW, SH = 1200, 2608

# measured on Select.png (work/ios-hyper/mockpeek5.py, 6): rows 1793-1952 (HyperOS), 2075-2234 (iOS); toggles 189 x 84,
# 38 below a row's top; off at x 986 (HyperOS row), on at x 984 (iOS row); row colour (28, 28, 30). Action box x 60-1229:
# Restart y 2358-2516, divider 2517-2519, Shut Down 2520-2681; its text (11, 131, 253).
ROW_Y = {'hyperos': 1793, 'ios': 2075}
TOG_W, TOG_H, TOG_DY = 189, 84, 38
OFF_X, ON_X = 986, 984
ROW_RGB = (28, 28, 30)
ACT = {'restart': (2358, 2516), 'shutdown': (2520, 2681)}
# the selected action gets the iOS checkmark (owner 12-12, menu/Check.png): in Check.png the mark is at x 1114-1156,
# y 452-492, on a row whose text line is centred at y 471.5; cut with 4 px of row colour round it. The rows' text lines
# in Select.png are centred at 2438.5 (Restart) and 2600.5 (Shut Down).
CHECK = Image.open(SRC + 'Check.png').convert('RGB')
CHECK_BOX = (1110, 448, 1161, 497)
CHECK_MID = 471.5
TEXT_MID = {'restart': 2438.5, 'shutdown': 2600.5}
M = 6                                   # margin of row colour kept round a toggle cut


def scaled(im):
    s = SW / im.width
    h = round(im.height * s)
    im = im.resize((SW, h), Image.LANCZOS)
    out = Image.new('RGB', (SW, SH), (0, 0, 0))
    out.paste(im, (0, (SH - h) // 2))
    return out, s, (SH - h) // 2


def checked(im, row):
    """IM with the owner's iOS checkmark (menu/Check.png: Settings > Auto-Lock, the same 1290 px wide screen and row
    style) at the right end of ROW, centred on the row's text line exactly as on the iPhone"""
    im = im.copy()
    mark = CHECK.crop(CHECK_BOX)
    im.paste(mark, (CHECK_BOX[0], round(CHECK_BOX[1] + TEXT_MID[row] - CHECK_MID)))
    return im


def code(name, im):
    q = im.quantize(colors=256, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.NONE)
    pal = q.getpalette()[:768]
    data = q.tobytes()
    rle = bytearray()
    i = 0
    while i < len(data):
        v, n = data[i], 1
        while i + n < len(data) and data[i + n] == v and n < 255:
            n += 1
        rle += bytes((n, v))
        i += n
    lines = ['static const uint32_t %s_pal[256] = {' % name]
    cols = ['0x%06x' % (pal[3 * k] << 16 | pal[3 * k + 1] << 8 | pal[3 * k + 2]) if 3 * k + 2 < len(pal) else '0'
            for k in range(256)]
    for k in range(0, 256, 12):
        lines.append('\t' + ', '.join(cols[k:k + 12]) + ',')
    lines.append('};')
    lines.append('static const uint8_t %s_rle[%d] = {' % (name, len(rle)))
    for k in range(0, len(rle), 32):
        lines.append('\t' + ','.join(str(x) for x in rle[k:k + 32]) + ',')
    lines.append('};')
    lines.append('static const struct menu_image %s = { %d, %d, %d, %s_pal, %s_rle };' % (
        name, im.width, im.height, len(rle), name, name))
    return lines, len(rle), q.convert('RGB')


import sys
# (12-12) --boot PNG / --out HEADER / --no-preview: the public repository's set (PublicBoot.png) without touching ours
args = sys.argv[1:]
if '--boot' in args:
    BOOT_PNG = args[args.index('--boot') + 1]
else:
    BOOT_PNG = SRC + 'Boot.png'
if '--out' in args:
    OUT = args[args.index('--out') + 1]
PREVIEW = '--no-preview' not in args
sel = Image.open(SRC + 'Select.png').convert('RGB')
boot = Image.open(BOOT_PNG).convert('RGB')
assert sel.size == (1290, 2796), sel.size

tog_off = sel.crop((OFF_X - M, ROW_Y['hyperos'] + TOG_DY - M, OFF_X + TOG_W + M, ROW_Y['hyperos'] + TOG_DY + TOG_H + M))
tog_on = sel.crop((ON_X - M, ROW_Y['ios'] + TOG_DY - M, ON_X + TOG_W + M, ROW_Y['ios'] + TOG_DY + TOG_H + M))
bg = sel.copy()
for row, x in (('hyperos', OFF_X), ('ios', ON_X)):
    bg.paste(ROW_RGB, (x - M, ROW_Y[row] + TOG_DY - M, x + TOG_W + M, ROW_Y[row] + TOG_DY + TOG_H + M))

bg_s, s, top = scaled(bg)
boot_s, _, _ = scaled(boot)
tw, th = round(tog_on.width * s), round(tog_on.height * s)
tog_on_s = tog_on.resize((tw, th), Image.LANCZOS)
tog_off_s = tog_off.resize((tw, th), Image.LANCZOS)
tx = round((ON_X - M) * s)
ty = {r: top + round((ROW_Y[r] + TOG_DY - M) * s) for r in ROW_Y}

# the action rows, normal and selected: cut from the scaled pictures (no seams), whole width
act = {}
for a, (y0, y1) in ACT.items():
    hl_s, _, _ = scaled(checked(bg, a))
    sy0, sy1 = top + int(y0 * s), top + int(y1 * s) + 1
    act[a] = (sy0, bg_s.crop((0, sy0, SW, sy1 + 1)), hl_s.crop((0, sy0, SW, sy1 + 1)))

out = ['/* menu_images.h: GENERATED by work/ios-hyper/gen-menu-images.py from the owner\'s menu/Select.png + Boot.png',
       ' * mockups -- do not edit. 256-colour palette per picture, run-length coded (count, index). */',
       'struct menu_image { uint16_t w, h; uint32_t n; const uint32_t *pal; const uint8_t *rle; };',
       '#define MENU_TOGGLE_X          %d' % tx,
       '#define MENU_TOGGLE_Y_HYPEROS  %d' % ty['hyperos'],
       '#define MENU_TOGGLE_Y_IOS      %d' % ty['ios'],
       '#define MENU_RESTART_Y         %d' % act['restart'][0],
       '#define MENU_SHUTDOWN_Y        %d' % act['shutdown'][0], '']
total = 0
dec = {}
for name, im in (('img_select', bg_s), ('img_boot', boot_s), ('img_toggle_on', tog_on_s), ('img_toggle_off', tog_off_s),
                 ('img_restart', act['restart'][1]), ('img_restart_sel', act['restart'][2]),
                 ('img_shutdown', act['shutdown'][1]), ('img_shutdown_sel', act['shutdown'][2])):
    lines, n, back = code(name, im)
    out += lines + ['']
    total += n
    dec[name] = back
open(OUT, 'w').write('\n'.join(out))
print('%s: %d bytes of pictures; toggles %dx%d at x %d, y %d (HyperOS) / %d (iOS); restart y %d, shut down y %d' % (
    OUT, total, tw, th, tx, ty['hyperos'], ty['ios'], act['restart'][0], act['shutdown'][0]))


# previews, the way the loader draws them (from the 256-colour pictures): selection 0 HyperOS .. 3 Shut Down; the
# toggles both off while Restart / Shut Down is selected (owner 12-12)
def preview(sel_i, os_i, fn):
    p = dec['img_select'].copy()
    p.paste(dec['img_toggle_on' if os_i == 0 else 'img_toggle_off'], (tx, ty['hyperos']))
    p.paste(dec['img_toggle_on' if os_i == 1 else 'img_toggle_off'], (tx, ty['ios']))
    p.paste(dec['img_restart_sel' if sel_i == 2 else 'img_restart'], (0, act['restart'][0]))
    p.paste(dec['img_shutdown_sel' if sel_i == 3 else 'img_shutdown'], (0, act['shutdown'][0]))
    os.makedirs(os.path.dirname(PRE), exist_ok=True)
    p.save(PRE + fn)


if not PREVIEW:
    raise SystemExit(0)
preview(0, 0, '1-hyperos.png')
preview(1, 1, '2-ios.png')
preview(2, -1, '3-restart.png')
preview(3, -1, '4-shutdown.png')
print('previews written')