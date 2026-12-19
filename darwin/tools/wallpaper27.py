#!/usr/bin/env python3
"""
wallpaper27.py SYSROOT PICTURE [--type still|animation] [--points 440x956] [--no-default]

The user's own picture as a built-in iOS 27 wallpaper, and the wallpaper a new device gets (DefaultWallpapers~iphone.plist).

Why this shape: WallpaperKit drops every wallpaper whose Wallpaper.plist logicalScreenClass is neither "any" nor the
device's own class, '%.0fw-%.0fh@%@x~%@' (-[WKDefaultWallpaperManager deviceLogicalScreenClass]: the standard display
mode's size in points, scale 3 on an iPhone -- here "440w-956h@3x~iphone"); Apple's picture wallpapers on the system
volume (7565 iOS 17, 7420 Clownfish) are all "414w-896h@2x~iphone", so "No compatible wallpaper found on disk" and
PosterBoard's synthesized fallback draws with Metal: black. The Stripe and Bokeh ones are "any", hence they show.

So: a new collection with one wallpaper, logicalScreenClass "any", of the type WallpaperKit has for plain pictures,
"LayeredStill" (-[WKWallpaperBundle _layeredStillWallpaperWithMetadataDictionary:...], drawn by
WKLayeredStillPosterContentProvider in CollectionsPoster): keys identifier, name, background{FullSize,Thumbnail}ImageFileName
(every *FileName is optional, a named file must exist in the .wallpaper directory). PNG, not HEIC/JPEG, so the picture is
decoded in software. --type animation instead makes a "LayeredAnimation" wallpaper whose background .ca holds the picture as
a CGImage layer (the 16.5 wallpaper-ca.py way), a fallback in case LayeredStill turns out not to draw here.

Files written (all new, except the two plists, which are REPLACED -- unlinked first: the sysroot's files are hard links to
the extracted rootfs and must never be written through):
  Library/Wallpaper/Collections/Personal.wallpaperCollection/{Info.plist,WallpaperCollection.plist,picture.sha1}
  .../Wallpapers/9000.Personal.wallpaper/{Info.plist,Wallpaper.plist,Background.png,Thumbnail.png | Background.ca/...}
  Library/Wallpaper/Collections/Collections~iphone.plist      (the collection first in "order")
  Library/Wallpaper/DefaultWallpapers~iphone.plist            ("default" -> 9000 / the collection; --no-default leaves it)
PIL is used when importable (RGB copy + a quarter-size thumbnail); without it the picture is copied as it is and serves as
its own thumbnail.
"""
import hashlib, os, plistlib, shutil, sys

# (11-24) the way the picture is laid out, in the marker too: a change re-runs the poster reset (2: files named @3x --
# as 1x the 1320-pixel picture was 1320 points wide on a 440-point screen: the user saw it zoomed in)
LAYOUT = b"@3x-2"

COLLECTION_ID = 'C1A0D3E5-7A11-4F27-9E00-5EED0F1E2868'     # fixed: the same collection in every build
WALLPAPER_ID = 9000                                         # above Apple's (5010..7650)
NAME = 'Personal'
DIR = 'Library/Wallpaper'


def args():
    a = sys.argv[1:]
    opts = {'type': 'still', 'points': '440x956', 'default': True}
    pos = []
    i = 0
    while i < len(a):
        if a[i] == '--type':
            opts['type'] = a[i + 1]; i += 2
        elif a[i] == '--points':
            opts['points'] = a[i + 1]; i += 2
        elif a[i] == '--no-default':
            opts['default'] = False; i += 1
        else:
            pos.append(a[i]); i += 1
    if len(pos) != 2 or opts['type'] not in ('still', 'animation'):
        sys.exit(__doc__)
    return pos[0], pos[1], opts


def replace_plist(path, data):
    """write PATH anew (a hard link to the rootfs is unlinked, never written through)"""
    if os.path.lexists(path):
        os.remove(path)
    with open(path, 'wb') as f:
        plistlib.dump(data, f, fmt=plistlib.FMT_BINARY)


def pictures(src, dst_dir):
    """Background.png (+ Thumbnail.png); returns (full name, thumbnail name, '#RRGGBB' mean colour or None)"""
    full = os.path.join(dst_dir, 'Background@3x.png')
    try:
        from PIL import Image, ImageStat
    except ImportError:
        shutil.copyfile(src, full)
        return 'Background@3x.png', 'Background@3x.png', None
    im = Image.open(src).convert('RGB')          # opaque: the user's picture has alpha 255 everywhere
    im.save(full, optimize=True)
    w, h = im.size
    im.resize((max(1, w // 4), max(1, h // 4)), Image.LANCZOS).save(os.path.join(dst_dir, 'Thumbnail@3x.png'), optimize=True)
    r, g, b = (round(x) for x in ImageStat.Stat(im).mean)
    return 'Background@3x.png', 'Thumbnail@3x.png', '#%02X%02X%02X' % (r, g, b)


STATES = [f'{m} {o} {a}' for a in ('Light', 'Dark') for o in ('PortraitUp', 'LandscapeLeft', 'PortraitDown', 'LandscapeRight')
          for m in ('Sleep', 'Lock', 'Home')]


def animation(dst_dir, full, points):
    """Background.ca: Apple's 2230x2230 document (7565's), the picture centred in it at screen size in points"""
    pw, ph = (float(x) for x in points.lower().split('x'))
    ca = os.path.join(dst_dir, 'Background.ca')
    os.makedirs(os.path.join(ca, 'assets'))
    os.replace(os.path.join(dst_dir, full), os.path.join(ca, 'assets', full))
    states = ''.join(
        f'      <LKState name="{s}">\n\t<elements>\n\t  <LKStateSetValue targetId="#1" keyPath="opacity">\n'
        f'\t    <value type="integer" value="1"/>\n\t  </LKStateSetValue>\n\t</elements>\n      </LKState>\n' for s in STATES)
    caml = f'''<?xml version="1.0" encoding="UTF-8"?>

<caml xmlns="http://www.apple.com/CoreAnimation/1.0">
  <CALayer allowsEdgeAntialiasing="1" allowsGroupOpacity="1" bounds="0 0 2230 2230" contentsFormat="RGBA8" hidden="0" name="_BACKGROUND" position="2000 2000">
    <sublayers>
      <CALayer id="#1" allowsEdgeAntialiasing="1" bounds="0 0 {pw:g} {ph:g}" position="1115 1115" contentsGravity="resizeAspectFill" masksToBounds="1" hidden="0" opacity="1" name="Picture">
        <contents type="CGImage" src="assets/{full}"/>
      </CALayer>
    </sublayers>
    <states>
{states}    </states>
  </CALayer>
</caml>
'''
    with open(os.path.join(ca, 'main.caml'), 'w', encoding='utf-8') as f:
        f.write(caml)
    with open(os.path.join(ca, 'assetManifest.caml'), 'w', encoding='utf-8') as f:
        f.write('<?xml version="1.0" encoding="UTF-8"?>\n\n<caml xmlns="http://www.apple.com/CoreAnimation/1.0">\n'
                '  <MicaAssetManifest>\n    <modules type="NSArray"/>\n  </MicaAssetManifest>\n</caml>\n')
    with open(os.path.join(ca, 'index.xml'), 'wb') as f:
        plistlib.dump({'assetManifest': 'assetManifest.caml', 'documentHeight': 2230.0, 'documentWidth': 2230.0,
                       'documentResizesToView': False, 'geometryFlipped': False, 'loopingEnabled': False,
                       'rootDocument': 'main.caml', 'scalesToFitInPlayer': False, 'unitsInPixelsInPlayer': True}, f)
    return 'Background.ca'


def main():
    sysroot, picture, opts = args()
    base = os.path.join(sysroot, DIR)
    cols = os.path.join(base, 'Collections')
    if not os.path.isdir(cols):
        sys.exit(f'wallpaper27.py: no {cols}')
    coll = os.path.join(cols, NAME + '.wallpaperCollection')
    if os.path.lexists(coll):
        shutil.rmtree(coll)
    wp = os.path.join(coll, 'Wallpapers', f'{WALLPAPER_ID}.{NAME}.wallpaper')
    os.makedirs(wp)
    bundle = {'CFBundleDevelopmentRegion': 'en', 'CFBundleInfoDictionaryVersion': '6.0', 'CFBundlePackageType': 'BNDL',
              'CFBundleShortVersionString': '1.0', 'CFBundleVersion': '1'}
    with open(os.path.join(coll, 'Info.plist'), 'wb') as f:
        plistlib.dump(dict(bundle, CFBundleIdentifier='com.ioshyper.wallpaper.' + NAME, CFBundleName=NAME), f)
    with open(os.path.join(coll, 'WallpaperCollection.plist'), 'wb') as f:
        plistlib.dump({'identifier': COLLECTION_ID, 'isLegacyContent': False, 'name': NAME, 'order': [WALLPAPER_ID],
                       'source': 'Apple', 'depthEffectDisabled': True}, f)
    with open(os.path.join(wp, 'Info.plist'), 'wb') as f:
        plistlib.dump(dict(bundle, CFBundleIdentifier=f'com.ioshyper.wallpaper.{NAME}.{WALLPAPER_ID}', CFBundleName=NAME), f)

    full, thumb, colour = pictures(picture, wp)
    asset = {'identifier': WALLPAPER_ID, 'name': NAME}
    if opts['type'] == 'still':
        asset.update(type='LayeredStill', backgroundFullSizeImageFileName=full, backgroundThumbnailImageFileName=thumb)
    else:
        asset.update(type='LayeredAnimation', backgroundAnimationFileName=animation(wp, full, opts['points']))
        if thumb != full:
            asset['thumbnailImageFileName'] = thumb
    meta = {'appearanceAware': False, 'assets': {'lockAndHome': {'default': asset}}, 'contentVersion': 1.0,
            'disableAdaptiveTime': True, 'family': NAME, 'identifier': WALLPAPER_ID, 'logicalScreenClass': 'any',
            'name': NAME, 'version': 1}
    if colour:
        meta['preferredProminentColor'] = {'default': colour, 'dark': colour}
    with open(os.path.join(wp, 'Wallpaper.plist'), 'wb') as f:
        plistlib.dump(meta, f)

    # the collection first in the order WallpaperKit lists collections in
    order_path = os.path.join(cols, 'Collections~iphone.plist')
    with open(order_path, 'rb') as f:
        order = plistlib.load(f)
    order['order'] = [COLLECTION_ID] + [c for c in order.get('order', []) if c != COLLECTION_ID]
    replace_plist(order_path, order)

    if opts['default']:
        dpath = os.path.join(base, 'DefaultWallpapers~iphone.plist')
        with open(dpath, 'rb') as f:
            defaults = plistlib.load(f)
        defaults['default'] = {'wallpaperIdentifier': WALLPAPER_ID, 'collectionIdentifier': COLLECTION_ID}
        replace_plist(dpath, defaults)

    with open(picture, 'rb') as f:
        digest = hashlib.sha1(f.read() + LAYOUT).hexdigest()[:12]
    # what wallpaper-reset.sh compares with the stamp it left in /private/var: a new picture -> one more poster reset
    with open(os.path.join(coll, 'picture.sha1'), 'w') as f:
        f.write(f'{digest} {asset["type"]}\n')
    print(f'wallpaper27.py: {NAME} ({WALLPAPER_ID}, {asset["type"]}, picture {digest}) in {os.path.relpath(wp, sysroot)}'
          + ('; the default wallpaper' if opts['default'] else ''))


if __name__ == '__main__':
    main()
