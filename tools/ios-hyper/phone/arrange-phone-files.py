#!/usr/bin/env python3
"""arrange-phone-files.py PULLED OUT: what pull-phone.sh copied off the phone (a tree with the phone's own paths) laid out
the way the build reads it. Reads PULLED only; writes only OUT:

  OUT/fw/              the small image's firmware (repository's firmware/popsicle/fw): Wi-Fi + its TME-L patch, the
                       Wi-Fi address, the GPU's, Bluetooth's patch files and its settings made for this port (bt-make-nvm.py)
  OUT/fw-system/       the system image's /fw (darwin/tools/mkimage26.py MODEM_FW): the modem with its file systems,
                       the audio DSP, the IPA, Wi-Fi
  OUT/sensors/         the sensor hub's files (components/sensors/mkpack.py SRC) and OUT/sensors.pack
  OUT/uefi/Binaries/popsicle/  the phone's UEFI drivers (uefi-extract.py) with this port's patches (uefi-port-patches.py,
                       uefi-patch-pmic.py, uefi-patch-tz.py; needs BINARIES=Mu-Silicium's Binaries, for OnePlus' patches)
  OUT/uefi/popsicle.dtb        the phone's device tree (uefi/popsiclePkg/FdtBlob)
  OUT/boot_a-vbmeta.bin        HyperOS boot partition's verification block (tools/ios-hyper/mkavbfooter.py --stock-vbmeta)
  OUT/audio/           the audio DSP's graphs for the kernel (drivers/board/sm8850_adsp_{graph,graph_rec,voice}.h) and
                       the call's voice calibration (voice-cal.bin: root26-darwin.sh VOICE_CAL)

Everything here is Xiaomi's and Qualcomm's, and some of it is this phone's own (calibration, Wi-Fi address, modem file
systems): it stays on this computer and is never part of the repository.
"""
import hashlib
import os
import shutil
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, '../../..'))


def die(msg):
    sys.exit('arrange-phone-files: ' + msg)


class Pulled:
    def __init__(self, root):
        self.root = root

    def path(self, rel):
        return os.path.join(self.root, rel.lstrip('/'))

    def need(self, rel):
        p = self.path(rel)
        if not os.path.isfile(p) or os.path.islink(p):
            die(f'no {rel} in {self.root} (pull-phone.sh copies it)')
        return p

    def find(self, name, under=('vendor', 'odm')):
        """the one file NAME in the pulled trees UNDER (links left out)"""
        hits = []
        for top in under:
            for d, _, files in os.walk(self.path(top)):
                if name in files and not os.path.islink(os.path.join(d, name)):
                    hits.append(os.path.join(d, name))
        if not hits:
            die(f'no {name} under {", ".join(under)} of {self.root}')
        if len({hashlib.sha1(open(h, 'rb').read()).hexdigest() for h in hits}) > 1:
            die(f'{name}: {len(hits)} different files: {hits}')
        return hits[0]

    def peach(self):
        """the Wi-Fi chip's firmware folder: a folder named peach with amss20.bin in it"""
        for d, dirs, files in os.walk(self.path('vendor')):
            if os.path.basename(d) == 'peach' and 'amss20.bin' in files:
                return d
        die('no peach/ firmware folder (with amss20.bin) under vendor/')


def copy(src, dst):
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    shutil.copyfile(src, dst)
    os.chmod(dst, 0o644)


def main():
    if len(sys.argv) != 3:
        die('usage: arrange-phone-files.py PULLED OUT')
    p, out = Pulled(sys.argv[1]), sys.argv[2]
    if os.path.exists(out):
        die(f'{out} exists: give a new folder')
    image = p.path('vendor/firmware_mnt/image')
    modem = p.path('vendor/modem_firmware/image')
    bt = p.path('vendor/bt_firmware/image')
    for d in (image, modem, bt):
        if not os.path.isdir(d):
            die(f'no {os.path.relpath(d, p.root)} in {p.root} (pull-phone.sh copies it)')
    peach = p.peach()
    wifi = ['amss20.bin', 'aux_ucode20.elf', 'bd_p2.elf', 'bdwlan.elf', 'phy_ucode20.elf', 'qdss_trace_config_v2.cfg',
            'regdb_xiaomi.bin']
    wlan_mac = p.find('wlan_mac.bin', under=('mnt/vendor/persist',))

    # --- the small image's firmware
    fw = os.path.join(out, 'fw')
    for n in wifi:
        copy(os.path.join(peach, n), os.path.join(fw, n))
    copy(p.find('tmel_peach_20.elf'), os.path.join(fw, 'tmel_peach_20.elf'))
    copy(wlan_mac, os.path.join(fw, 'wlan_mac.bin'))
    for n in ('gen80200_gmu.bin', 'gen80200_sqe.fw', 'gen80200_aqe.fw'):
        copy(p.need('vendor/firmware/' + n), os.path.join(fw, n))
    # (Xiaomi's signed zap in /odm: /vendor's gen80900_zap.mbn is refused by TrustZone)
    copy(p.need('odm/firmware/gen80200_zap.mbn'), os.path.join(fw, 'gen80200_zap.mbn'))
    for n in ('gngbtfw20.tlv', 'gngperifw20.tlv', 'gngperinv20.bin'):
        copy(os.path.join(bt, n), os.path.join(fw, n))
    nvm = os.path.join(out, 'bt-nvm')
    copy(os.path.join(bt, 'gngbtnv20.b3e'), os.path.join(nvm, 'gngbtnv20.b3e'))
    copy(os.path.join(bt, 'gngbcscal20.bin'), os.path.join(nvm, 'gngbcscal20.bin'))
    copy(p.need('data/vendor/bluetooth/calibration.bin'), os.path.join(nvm, 'bt_calibration.bin'))
    subprocess.run([sys.executable, '-I', os.path.join(HERE, 'bt-make-nvm.py'), nvm, os.path.join(fw, 'gngbtnv20.p3e')],
                   check=True, stdout=subprocess.DEVNULL)
    shutil.rmtree(nvm)

    # --- the system image's /fw
    sfw = os.path.join(out, 'fw-system')
    for n in sorted(os.listdir(image)):
        if n.startswith(('adsp.', 'adsp_dtb.', 'ipa_fws.')):
            copy(os.path.join(image, n), os.path.join(sfw, n))
    copy(p.find('fw_ipa_gsi_5.5_p.elf'), os.path.join(sfw, 'fw_ipa_gsi_5.5_p.elf'))
    for n in sorted(os.listdir(modem)):
        src = os.path.join(modem, n)
        if os.path.islink(src):
            continue
        if n.startswith(('modem.', 'modem_dtb.')):
            copy(src, os.path.join(sfw, n))
        elif os.path.isdir(src):
            for d, _, files in os.walk(src):
                for f in files:
                    if not os.path.islink(os.path.join(d, f)):
                        copy(os.path.join(d, f), os.path.join(sfw, 'image', os.path.relpath(os.path.join(d, f), modem)))
        else:
            copy(src, os.path.join(sfw, 'image', n))
    for n in ('modemst1', 'modemst2', 'fsg', 'fsc'):
        copy(p.need(f'partitions/{n}.img'), os.path.join(sfw, n + '.img'))
    for n in wifi:
        copy(os.path.join(peach, n), os.path.join(sfw, n))
    copy(p.find('tmel_peach_20.elf'), os.path.join(sfw, 'tmel_peach_20.elf'))
    copy(wlan_mac, os.path.join(sfw, 'wlan_mac.bin'))

    # --- the sensor hub's files, and their pack
    sen = os.path.join(out, 'sensors')
    for src, dst in (('odm/etc/sensors/config', 'odm-etc-sensors-config'), ('vendor/etc/sensors', 'vendor-etc-sensors'),
                     ('mnt/vendor/persist/sensors', 'persist/sensors')):
        if not os.path.isdir(p.path(src)):
            die(f'no {src} in {p.root} (pull-phone.sh copies it)')
        shutil.copytree(p.path(src), os.path.join(sen, dst), symlinks=False, ignore_dangling_symlinks=True)
    subprocess.run([sys.executable, '-I', os.path.join(REPO, 'components/sensors/mkpack.py'), sen,
                    os.path.join(out, 'sensors.pack')], check=True, stdout=subprocess.DEVNULL)

    # --- audio: the DSP's graphs for the kernel (speaker, microphone, calls) and the call's voice calibration, out of
    # Xiaomi's calibration database (tools/ios-hyper/audio: acdbopen.py, vcpmpack.py), with the keys HyperOS uses
    p.need('odm/etc/acdbdata/Mi/Mi_acdb_cal.acdb')
    aud, tools = os.path.join(out, 'audio'), os.path.join(REPO, 'tools/ios-hyper/audio')
    os.makedirs(aud)
    graphs = [('spk', None, ['0x45b4']),         # (module 0x45b4 left out: the open failed with it, 2026-10-31)
              ('rec', 'A3000000=A3000004,AB000000=1,AD000000=AD000200,B1000000=B1000001', []),
              ('vrx', 'A1000000=A1000010,A2000000=A2000004,AC000000=AC000005,AF000000=AF000001,B3000000=B3000001', []),
              ('vtx', 'A3000000=A3000004,AD000000=AD000009,B1000000=B1000007,B3000000=B3000001', [])]
    for name, gkv, drop in graphs:
        env = dict(os.environ)
        if gkv:
            env.update(HAKIOS_GRAPH=name, HAKIOS_GKV=gkv)
        r = subprocess.run([sys.executable, '-I', os.path.join(tools, 'acdbopen.py'), p.root, os.path.join(aud, name + '.h')] + drop,
                           env=env, capture_output=True, text=True)
        if r.returncode:
            die(f'the {name} audio graph did not come out of this phone\'s calibration database:\n{r.stdout}{r.stderr}')
    os.rename(os.path.join(aud, 'spk.h'), os.path.join(aud, 'sm8850_adsp_graph.h'))
    os.rename(os.path.join(aud, 'rec.h'), os.path.join(aud, 'sm8850_adsp_graph_rec.h'))
    with open(os.path.join(aud, 'sm8850_adsp_voice.h'), 'w') as f:
        f.write('/* (12-09 ims11) the call graphs, generated by build-ims11-kernel.sh (acdbopen.py) -- do not edit */\n')
        for name in ('vrx', 'vtx'):
            f.write(open(os.path.join(aud, name + '.h')).read())
            os.unlink(os.path.join(aud, name + '.h'))
    subprocess.run([sys.executable, '-I', os.path.join(tools, 'vcpmpack.py'), p.root, os.path.join(aud, 'voice-cal.bin')],
                   check=True, stdout=subprocess.DEVNULL)

    # --- UEFI: the phone's drivers with this port's patches, and its device tree
    binaries = os.environ.get('BINARIES')
    if not binaries or not os.path.isdir(os.path.join(binaries, 'infiniti')):
        die('BINARIES=Mu-Silicium\'s Binaries folder (with infiniti/: the OnePlus 15 drivers whose patches are ported)')
    dev = os.path.join(out, 'uefi/Binaries/popsicle')
    env = dict(os.environ, BINARIES=binaries, DEVICE=dev)
    subprocess.run([sys.executable, '-I', os.path.join(HERE, 'uefi-extract.py'), p.need('partitions/uefi_a.img'), dev],
                   check=True, env=env)
    for cmd in (['uefi-port-patches.py', '--apply', 'SPMIDxe', 'ButtonsDxe', 'UsbConfigDxe', 'UsbMsdDxe'],
                ['uefi-patch-pmic.py'], ['uefi-patch-tz.py']):
        r = subprocess.run([sys.executable, '-I', os.path.join(HERE, cmd[0])] + cmd[1:], env=env, capture_output=True, text=True)
        if r.returncode:
            die(f'{cmd[0]} did not patch this phone\'s drivers:\n{r.stdout}{r.stderr}')
    copy(p.need('sys/firmware/fdt'), os.path.join(out, 'uefi/popsicle.dtb'))

    # --- the boot partition's verification block: at the offset its footer (the last 64 bytes, "AVBf") names
    boot = open(p.need('partitions/boot_a.img'), 'rb').read()
    if boot[-64:-60] != b'AVBf':
        die('boot_a.img has no AVB footer')
    offset = struct.unpack('>Q', boot[-64 + 20:-64 + 28])[0]
    if boot[offset:offset + 4] != b'AVB0':
        die('boot_a.img: no vbmeta where its footer says')
    open(os.path.join(out, 'boot_a-vbmeta.bin'), 'wb').write(boot[offset:offset + 4096])
    print(f'arrange-phone-files: {out}: fw/ ({len(os.listdir(fw))} files), fw-system/, sensors.pack, '
          f'uefi/Binaries/popsicle, uefi/popsicle.dtb, boot_a-vbmeta.bin')


if __name__ == '__main__':
    main()
