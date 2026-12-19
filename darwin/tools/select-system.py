#!/usr/bin/env python3
"""Choose the part of the iOS root filesystem that goes into the in-memory system image.

darwin/tools/mkimage26.py applies these rules (wanted_file) to an unpacked iOS 26 or 27; as a program, this
is how the first generation chose from iOS 16.5's listing:

usage: select-system.py rootfs.slt system.files system.manifest

rootfs.slt is the technical listing of the root filesystem image ("7z l -slt rootfs.dmg").
Two files are written:
  system.files      the regular files to extract ("7z x -orootfs rootfs.dmg @system.files")
  system.manifest   every chosen file, directory and symbolic link with its owner, group and mode,
                    tab separated: mode(octal, with the type bits) uid gid path [link target].
                    tools/apfs/mkapfs.py builds the image from the extracted files and this manifest,
                    because extraction on Linux keeps neither owners nor all of the symlinks.

The whole root is 7.9 GB and the kernel on the phone has about 4 GB of RAM for everything, so:
  - programs, libraries and their data outside the framework directories are taken whole;
  - from the framework directories (the code itself is in the dyld shared cache) what a
    program may open at run time and is not huge: property lists, string tables, resources,
    plug-ins, and the XPC services and helper executables bundled with frameworks;
  - the applications (the home screen is made of their icons), without their media; those that Darwin
    keeps in /private/var/staged_system_apps until its first boot installs them (Maps, Notes,
    Weather, ...) are put straight into /Applications, where they are system applications like
    the rest: system.files names them where they are in the image, system.manifest where they go
    (userland/build.sh moves the extracted files);
  - machine-learning models, the localizations of languages not asked for (LANGUAGES, below), media and GPU
    shader libraries
    are left out, and so are a few very big daemons that have nothing to do with the display;
  - /Library (the wallpapers, regional tables) without its sounds;
  - of pictures, what the user interface itself is drawn with: small images, asset catalogs of
    moderate size; the fonts, the two biggest (colour emoji and Chinese) made smaller by unpack.sh;
  - the empty LANGUAGE.lproj directories of the bundles whose strings are in one .loctable file
    for all languages: they are how CoreFoundation knows which languages a bundle has, and
    without them every string comes out as its key.
"""
import os
import re
import stat
import sys

WHOLE = ('usr/libexec/', 'usr/sbin/', 'usr/bin/', 'usr/lib/', 'usr/share/', 'sbin/', 'bin/', 'private/etc/',
         'System/Library/', 'Applications/', 'Library/')
# ... except these parts of /System/Library: big, and not needed to get a picture on the screen
# (not OnBoardingBundles, the privacy notices: an application's first screen links to its notice, and
# News refuses to start without its own -- "a legal requirement"; nor Health, the plug-ins the Health
# application and its daemon are made of: both stop with a fatal error when the directory is not there.
# Of Health only the pictures and films of the activity awards are left out, see SKIP_PREFIX and HEALTH)
SKIP_SYSTEM_LIBRARY = ('PreinstalledAssetsV2', 'NanoTimeKit', 'Audio',
                       'Assistant', 'AccessibilityBundles',
                       'VideoProcessors', 'ScreenReader', 'Photos', 'NanoPreferenceBundles',
                       'ImagingNetworks', 'ProductDocuments', 'AppPlaceholders',
                       'Caches')
# ('UserNotifications' taken again 2026-11-26, 41 MB: the system's notification bundles, Bundles/<bundle id>.bundle, whose
# Info.plist UNDefaultSettings grant Apple's own senders their notifications without asking -- without them "Wallet would
# like to send you notifications" (com.apple.Passbook, from passd) came at every boot, Allow or not)
# ('Carrier Bundles' taken again 2026-11-24, 42 MB: Settings > About's carrier is the bundle of the network the modem is on
# -- name and version, e.g. Swisscom_ch.bundle "Swisscom" 72.0.1 for 22801 -- found the way CommCenter finds it,
# components/cellular/cellular.m)
FRAMEWORKS = ('System/Library/Frameworks/', 'System/Library/PrivateFrameworks/')
SMALL = 4 << 20
# what finds dates, addresses and phone numbers in text, one file for each part of the world (DataDetectorsCore, 4 to
# 6 MB; only India's and the default one are under SMALL). Without its region's, DDScannerCreate fails with EINVAL and
# suggestd ends by signal 6 again and again (DDScannerCreationError; issue #10, a phone in Chinese)
DETECTORS = 'System/Library/PrivateFrameworks/DataDetectorsCore.framework/com.apple.datadetectorscore.cache.'
# never from frameworks: machine-learning models, shader libraries, sound and video, big tables.
# (Not the data models, .mom: an application that keeps its data with Core Data dies without its
# model -- Notes did; nor the animations and vector pictures the interface is drawn with.)
SKIP_EXT = ('.weights', '.weights_nonane', '.metallib', '.mov', '.pcm', '.scnz', '.espresso.net',
            '.espresso.shape', '.caf', '.m4a', '.aiff', '.mp4', '.heic', '.wav', '.art', '.scube',
            '.ds', '.dat', '.bin')
# ... except Vision's face models (16.5, 2026-11-18, face unlock: without them every face request failed with "Unable to
# locate resource anodv4_drop6_fp16.espresso"; taken again 2026-11-26 for the built-in Face ID, components/faceid): the
# face detectors (anodv4, anodv5), the landmarks, the capture quality and the faceprints (facerec), 28 MB of 27's; the
# weights its IPSW leaves out come from 16.5's (mkimage26.py); the rest of Vision (scenes, documents, bodies) stays out
VISION = 'System/Library/Frameworks/Vision.framework/'
FACE_MODELS = re.compile(r'^[^/]*(anod|face|landmark|fingerprint_144|goldilocks_144)', re.I)
# ... and whole, models included: (2026-12-01) Spotlight's ranking models -- typing in the home screen's search ranks the
# results with -[L3ModelManager loadModel] (SpotlightServices), which makes an NSURL of the path of
# RequiredAssets_root.bundle/AssetData/spotlightservices/spotlight_l3_ios.mlmodelc: without it the path is nil, "-[NSURL
# initFileURLWithPath:]: nil string parameter", and the Spotlight process aborts at the first letter. The root bundle (the
# models, ranking rules and policies, 30 MB) and English's (9 MB); not the other languages'. And Mail's categorization
# (MCCKitCategorization, BlackPearl): BloomFilterSerDe.swift:70 is a fatal error without NER_bloom_V1.bin (4 MB).
WHOLE_MODELS = ('System/Library/PrivateFrameworks/SpotlightResources.framework/RequiredAssets_root.bundle/',
                'System/Library/PrivateFrameworks/SpotlightResources.framework/RequiredAssets_en.bundle/',
                'System/Library/PrivateFrameworks/MCCKitCategorization.framework/BlackPearlAssets/',
                # (2026-12-01) the tones' catalog and its own tones (.caf/.m4r, left out by SKIP_EXT): with Library/Ringtones
                'System/Library/PrivateFrameworks/ToneLibrary.framework/')
# ... but '.dat' and '.bin' are also what these keep the tables in that the user interface is made with:
# the layouts of the on-screen keyboard, the emoji, the list of public domain suffixes
DATA_FRAMEWORKS = tuple(f'System/Library/{name}.framework/' for name in (
    'PrivateFrameworks/TextInputUI', 'PrivateFrameworks/CoreEmoji', 'Frameworks/CFNetwork'))
# never from applications: their sound, video and 3D content
SKIP_APP_EXT = ('.mov', '.mp4', '.m4a', '.caf', '.wav', '.heic', '.aiff', '.metallib', '.scnz', '.usdz')
# pictures the user interface is drawn with: small images, and asset catalogs up to this size
# (the one with all the SF Symbols alone is 170 MB and is left out)
# (2026-11-24: 4 MB -> 32 MB. Settings showed rows without icons -- their pictures are in framework catalogs over 4 MB:
# DisplayAndBrightnessSettings 8.2, AuthKitUI 5.9, SiriSetup 9.1, VoiceTriggerUI 5.5, HeadphoneConfigs 8.7, GameStoreKit 9.5,
# HomeUI 26 ...; ChatKit's 21 MB (Messages' colours) was the first case. Catalogs compress well: ChatKit added 2 MB.)
MAX_ASSET_CATALOG = 32 << 20
# fonts: all but the very big ones; those two -- the colour emoji, 130 MB, and PingFang, the Chinese faces, 74 MB --
# are taken and made smaller after extraction (unpack.sh, ../tools/font_trim.py): the emoji without their biggest
# bitmaps (59 MB), PingFang with the regular and semibold faces for simplified, traditional and Hong Kong Chinese,
# both those programs name and the hidden ones (".PingFangSC-Regular") the system font falls back to
# (26 MB). Without them Safari and the rest drew emoji and Chinese characters as boxes with a question mark.
MAX_FONT = 25 << 20
TRIMMED_FONTS = ('System/Library/Fonts/CoreAddition/AppleColorEmoji-160px.ttc',
                 'System/Library/Fonts/LanguageSupport/PingFang.ttc')
# (2026-12-08) and whole, whatever their size: the Chinese, Japanese and Korean faces the system draws its own text with
# (without them such text showed as boxes with a question mark): PingFang UI (FontServices' private fonts), Korean,
# Japanese (Kaku Gothic), and the two the applications ask for (Mincho, AppleGothic); ~167 MB
CJK_FONTS = ('System/Library/PrivateFrameworks/FontServices.framework/CorePrivate/PingFangUI.ttc',
             'System/Library/Fonts/Core/AppleSDGothicNeo.ttc',
             'System/Library/Fonts/Core/HiraginoKakuGothic.ttc',
             'System/Library/Fonts/AppFonts/HiraginoMincho.ttc',
             'System/Library/Fonts/AppFonts/AppleGothic.otf')
# string tables hold every language; the biggest (Shortcuts' actions, Home) are 5-12 MB
MAX_STRING_TABLE = 16 << 20
# applications waiting here to be installed by the first boot go to /Applications instead
STAGED_APPS = 'private/var/staged_system_apps/'
# frameworks whose pictures are wanted whatever their size
ALL_PICTURES = ('System/Library/PrivateFrameworks/ProgressUI.framework/',)
# ... and asset catalogs: the SF Symbols (UIKit crashes on the first system image without them)
BIG_CATALOGS = ('System/Library/PrivateFrameworks/SFSymbols.framework/',
                # (2026-11-24) Messages: ChatKit's colours (balloons, send button) and images are in its 21 MB catalog;
                # without it -[CKUITheme blue_balloonColors] gets nil -> NSArray abort on composing / opening a chat
                'System/Library/PrivateFrameworks/ChatKit.framework/',
                'System/Library/PrivateFrameworks/UnifiedMessagingKit.framework/')
# taken whole in principle, but not these: big and of no use until much later
# (/Library is the wallpapers and a few tables of regional settings, apart from the sounds)
HEALTH = 'System/Library/Health/'
# ('Library/Ringtones/' taken again 2026-12-01, 44 MB: the ringtones AND the alarm tones -- Alarm, Radar, Beacon, ... -- are
# there; without them alarms and calls rang silent. With them ToneLibrary.framework whole: WHOLE_MODELS)
SKIP_PREFIX = ('usr/share/firmware/', 'usr/share/mecabra/',
               'usr/standalone/', 'Library/Audio/',
               HEALTH + 'Assets/FitnessUIAssets.bundle/') + \
    tuple(f'System/Library/{name}/' for name in SKIP_SYSTEM_LIBRARY)
BIG_PROGRAM = 10 << 20           # daemons bigger than this (locationd, lskdd, ...) are not on the way to the screen
# sound, outside the directories above: the virtual audio device, a plug-in that all of mediaserverd's
# audio goes through, with its generic tunings (signal processing chains), and the system's own sounds.
# Not the tunings of the IPSW's own models (11 MB for the iPhone 11's: they are for its speakers, not the
# phone's), nor the neural networks among the tunings, nor the sounds of the watch.
# The tunings are the IPSW's own phone's as well (Library/Audio/Tunings/N104/ for iPhone12,1: an IPSW has only
# its own): its VAD strips name the haptic chain n104_actuator_general and its Haptics/ the engine's
# hapticengineconfig.plist. Without them audiomxd played nothing on the actuator ("Cannot find strips file
# N104/VAD/n104_actuator_general") and CoreHaptics made no engine.
# (2026-11-24) The Bluetooth headphones' device is a plug-in of the HAL as well, in /System/Library/Audio (the client of
# bluetoothd's com.apple.BTAudioHALPlugin.xpc): without it headphones connect and nothing plays, on 16.5 (2026-11-08) as here.
AUDIO = ('Library/Audio/Plug-Ins/', 'Library/Audio/Tunings/',
         'System/Library/Audio/Plug-Ins/HAL/BTAudioHALPlugin.driver/',
         'System/Library/Audio/UISounds/')
SKIP_AUDIO = ('System/Library/Audio/UISounds/nano/',)
# (ios-hyper, 2026-12-14) The languages the image has: LANGUAGES, codes separated by spaces or commas ("en zh ja"), each
# with every country and script of it (zh: Simplified, Traditional and Hong Kong Chinese, with Cantonese, yue), or "all".
# Default English and Chinese. English and Base are always kept (the system falls back to them). Of a language: its
# .lproj directories and strings, its part of the string tables (.loctable), the keyboard's dictionaries and models
# (LinguisticData/RequiredAssets_LANG.bundle, Chinese pinyin among them) and the word tokenizer (usr/share/tokenizer/LANG).
# Before, only English was kept (KEEP_LANG): Settings offered no other language and the Chinese keyboards had no dictionary.
DEFAULT_LANGUAGES = 'en zh'
LANGUAGE_FAMILY = {'zh': ('zh', 'yue')}
PLATFORMS = ('iphoneos', 'macos', 'osx', 'visionos', 'xros', 'watchos', 'tvos', 'appletvos')
LINGUISTIC = 'System/Library/LinguisticData/'
TOKENIZER = 'usr/share/tokenizer/'
_kept = []


def kept_languages():
    """the base language codes LANGUAGES asks for (always with en), or None for all"""
    if not _kept:
        words = [w for w in re.split(r'[\s,]+', os.environ.get('LANGUAGES', DEFAULT_LANGUAGES)) if w]
        if 'all' in words:
            _kept.append(None)
        else:
            for w in words:
                if not re.fullmatch(r'[a-z]{2,3}', w):
                    sys.exit(f'LANGUAGES: "{w}" is not a language code (two or three small letters: en, zh, ja, ...) '
                             'nor "all"')
            _kept.append(frozenset({'en'}.union(*(LANGUAGE_FAMILY.get(w, (w,)) for w in words))))
    return _kept[0]


def language_kept(name):
    """
    Whether a language, as an .lproj directory or a .loctable key names it, is kept: "zh_CN", "zh-Hans", "zh_HK~iphone",
    "en_GB-iphoneos" (other platforms' entries, "-macos", "-visionos", are not), "Base", "English".
    """
    kept = kept_languages()
    lang = name.split('~')[0]
    parts = lang.split('-')
    if len(parts) > 1 and parts[-1] in PLATFORMS:
        if parts[-1] != 'iphoneos':
            return False
        lang = '-'.join(parts[:-1])
    if kept is None or lang in ('Base', 'English'):
        return True
    return re.split(r'[-_]', lang)[0] in kept


def linguistic_wanted(path):
    """LinguisticData and the tokenizer: their small top files and scripts' tables, and the kept languages' parts"""
    if path.startswith(LINGUISTIC):
        rest = path[len(LINGUISTIC):]
        top = rest.split('/')[0]
        bundle = re.fullmatch(r'RequiredAssets_(.+)\.bundle', top)
        if bundle:
            return bundle.group(1) == 'root' or language_kept(bundle.group(1))
        if '/' in rest and re.fullmatch(r'[a-z]{2,3}', top):
            return language_kept(top)
        return True
    rest = path[len(TOKENIZER):]
    return '/' not in rest or language_kept(rest.split('/')[0])


def entries(listing):
    """Yield one dict per entry of a 7z technical listing."""
    entry = {}
    for line in open(listing, errors='replace'):
        line = line.rstrip('\n')
        if not line:
            if 'Path' in entry and 'Mode' in entry:
                yield entry
            entry = {}
        elif ' = ' in line or line.endswith(' ='):
            key, _, value = line.partition(' =')
            entry[key] = value[1:] if value.startswith(' ') else value
    if 'Path' in entry and 'Mode' in entry:
        yield entry


def mode_bits(text):
    """'-rwsr-xr-x' -> st_mode"""
    kinds = {'-': stat.S_IFREG, 'd': stat.S_IFDIR, 'l': stat.S_IFLNK}
    if text[0] not in kinds:
        return None
    mode = kinds[text[0]]
    for i, ch in enumerate(text[1:10]):
        if ch in 'rwxst':
            mode |= 0o400 >> i
        if ch in 'sS' and i == 2:
            mode |= stat.S_ISUID
        if ch in 'sS' and i == 5:
            mode |= stat.S_ISGID
        if ch in 'tT' and i == 8:
            mode |= stat.S_ISVTX
        if ch in 'ST':
            mode &= ~(0o400 >> i)
    return mode


def wanted_file(path, size):
    lproj = re.search(r'/([^/]+)\.lproj/', path)
    if lproj and not language_kept(lproj.group(1)):
        return False
    if path.startswith((LINGUISTIC, TOKENIZER)):
        return linguistic_wanted(path)
    if path.startswith(AUDIO):
        return not path.startswith(SKIP_AUDIO) and '.espresso.' not in path
    if path.startswith(SKIP_PREFIX):
        return False
    if path in CJK_FONTS:
        return True
    if path.startswith('System/Library/Fonts/'):
        return size <= MAX_FONT or path in TRIMMED_FONTS
    if path.startswith(ALL_PICTURES) and path.lower().endswith('.png'):
        return True
    if path.startswith(('usr/libexec/', 'usr/sbin/')):
        return size <= BIG_PROGRAM
    if path.startswith(('Applications/', HEALTH)):
        return not path.lower().endswith(SKIP_APP_EXT) and '.mlmodelc/' not in path
    if path.startswith(FRAMEWORKS):
        if path.startswith(VISION) and FACE_MODELS.search(path[len(VISION):]):
            return True
        if path.startswith(WHOLE_MODELS):
            return True
        if path.startswith(DETECTORS):
            return True
        if re.search(r'/(XPCServices|Support|Helpers)/', path):
            return size <= 32 << 20 and not path.lower().endswith(('.png', '.car', '.loctable', '.caml'))
        if path.endswith('.car'):
            return size <= MAX_ASSET_CATALOG or path.startswith(BIG_CATALOGS)
        if path.endswith('.loctable'):
            return size <= MAX_STRING_TABLE
        if path.startswith(DATA_FRAMEWORKS) and path.lower().endswith(('.dat', '.bin')):
            return size <= SMALL
        return size <= SMALL and not path.lower().endswith(SKIP_EXT) and '.mlmodelc/' not in path
    return path.startswith(WHOLE)


def main():
    listing, files_out, manifest_out = sys.argv[1:4]
    meta = {}                   # path in our image -> (mode, uid, gid, target, size)
    source = {}                 # ... -> path in Apple's image, where that is another
    for e in entries(listing):
        mode = mode_bits(e['Mode'])
        path = e['Path']
        if mode is None:
            continue
        if path.startswith(STAGED_APPS):
            source['Applications/' + path[len(STAGED_APPS):]] = path
            path = 'Applications/' + path[len(STAGED_APPS):]
        elif path.startswith('private/var/'):
            continue
        meta[path] = (mode, int(e.get('User ID') or 0), int(e.get('Group ID') or 0),
                      e.get('Symbolic Link', ''), int(e.get('Size') or 0))

    chosen = set()
    for path, (mode, uid, gid, target, size) in meta.items():
        if stat.S_ISREG(mode):
            keep = wanted_file(path, size)
        elif stat.S_ISLNK(mode):
            # a symlink costs nothing: keep every one that lives where we take anything at all
            keep = '/' not in path or path.startswith(WHOLE) and not path.startswith(SKIP_PREFIX)
        else:
            # (the sound plug-ins' too: Library/Audio is skipped but for AUDIO, and without its en.lproj the
            # virtual audio device's port names came out NULL -- mediaserverd died naming the microphone)
            lproj = re.search(r'/([^/]+)\.lproj$', path)
            keep = '/' not in path or path in ('private/var', 'private/tmp', 'private/etc', 'private/preboot',
                                               'private/xarts', 'private') or \
                bool(lproj) and language_kept(lproj.group(1)) and \
                (path.startswith(WHOLE) and not path.startswith(SKIP_PREFIX) or
                 path.startswith(AUDIO) and not path.startswith(SKIP_AUDIO))
        if keep:
            chosen.add(path)
    # every directory on the way to something chosen
    for path in list(chosen):
        while '/' in path:
            path = path.rsplit('/', 1)[0]
            chosen.add(path)

    total = count = 0
    with open(files_out, 'w') as files, open(manifest_out, 'w') as manifest:
        for path in sorted(chosen):
            if path not in meta:
                continue
            mode, uid, gid, target, size = meta[path]
            manifest.write(f'{mode:o}\t{uid}\t{gid}\t{path}\t{target if stat.S_ISLNK(mode) else ""}\n')
            if stat.S_ISREG(mode):
                files.write(source.get(path, path) + '\n')
                total += size
                count += 1
    print(f'select-system: {count} files, {total / 1048576:.0f} MB; {len(chosen)} entries in the manifest')


if __name__ == '__main__':
    main()
