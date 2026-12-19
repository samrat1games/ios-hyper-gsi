#!/usr/bin/env python3
"""mkpack.py SRC OUT -- the sensor hub's files from HyperOS (logs/android-sensors-1202 layout) into one pack for the
kernel's FastRPC file service (drivers/board/fastrpc_sm8850.h). Paths are the DSP's:

  SRC/odm-etc-sensors-config/*      -> /odm/etc/sensors/config/*       (no .png: calibration pictures)
  SRC/vendor-etc-sensors/*          -> /vendor/etc/sensors/*           (no javalibs/: an Android library)
  SRC/persist/sensors/**            -> /persist/sensors/**             (the DSP's /mnt/vendor/persist; no file > 100 KB)

Format: "HAKIOS-SENSORS-PACK 1\\n", then one line per directory "d PATH" and per file "f SIZE OFFSET PATH", then
".\\n"; the files' bytes follow, OFFSET counted from the byte after ".\\n". Directories come before what is in them."""
import os
import sys

src, out = sys.argv[1], sys.argv[2]
files = []  # (dsp path, host path)


def add_tree(host_root, dsp_root, skip):
    for dirpath, dirnames, filenames in os.walk(host_root):
        dirnames.sort()
        rel = os.path.relpath(dirpath, host_root)
        for name in sorted(filenames):
            host = os.path.join(dirpath, name)
            dsp = dsp_root + ("" if rel == "." else "/" + rel.replace(os.sep, "/")) + "/" + name
            if skip(dsp, host):
                continue
            files.append((dsp, host))


add_tree(os.path.join(src, "odm-etc-sensors-config"), "/odm/etc/sensors/config", lambda d, h: d.endswith(".png"))
add_tree(os.path.join(src, "vendor-etc-sensors"), "/vendor/etc/sensors", lambda d, h: "/javalibs" in d)
add_tree(os.path.join(src, "persist", "sensors"), "/persist/sensors", lambda d, h: os.path.getsize(h) > 100 * 1024)

dirs = set()
for dsp, _ in files:
    parts = dsp.split("/")[1:-1]
    for i in range(1, len(parts) + 1):
        dirs.add("/" + "/".join(parts[:i]))

index = ["HAKIOS-SENSORS-PACK 1"]
for d in sorted(dirs, key=lambda p: (p.count("/"), p)):
    index.append("d " + d)
blob = bytearray()
for dsp, host in files:
    data = open(host, "rb").read()
    index.append("f %d %d %s" % (len(data), len(blob), dsp))
    blob += data
index.append(".")
with open(out, "wb") as f:
    f.write(("\n".join(index) + "\n").encode())
    f.write(blob)
print("pack: %d directories, %d files, %d bytes of data, %d bytes in all -> %s" % (
    len(dirs), len(files), len(blob), os.path.getsize(out), out))
