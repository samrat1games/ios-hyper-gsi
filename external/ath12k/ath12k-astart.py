#!/usr/bin/env python3
"""tools/mk-ath12k.sh 13b (2026-11-28, WI-FI REDO agent): Android's start-up where ath12k differs, gated by the kernel's
hakios_dada_wifi_astart() (boot-arg nw_a, hakios27 drivers/board/nw.c; default 0 = ath12k as before), and the QMI messages
handed to the kernel's start-up record (hakios_dada_wifi_qmi_tx, kept only with nw_wmidump=2).

From logs/android-wmi3/wmi-join-android-kprobe.txt (cld3 qca_cld3_peach_v2 on the same firmware) -- at a vdev create cld3 sends
WMI_SET_MULTIPLE_PDEV_VDEV_PARAM (0x1d01f) with 13 vdev params, then TX_ENCAP_TYPE = 1 (native Wi-Fi) and never RX_DECAP_TYPE;
ath12k sends TX_ENCAP 2 + RX_DECAP 2 (Ethernet offload) -- the two commands in flight at the r8 / r9 deaths -- and none of the 13.
  nw_a & 8:  the 13 vdev params, one VDEV_SET_PARAM each, right after the vdev create (cld3's order and values)
  nw_a & 16: RX_DECAP_TYPE not sent when it would be native Wi-Fi (WMI_INIT's rx_decap_mode is native Wi-Fi already)
  nw_a & 32: the pdev params of cld3's capture, before PMF_QOS (where step 27's VC mode goes)
(nw_a 1/2/4 are kernel defaults: nw_nwifi=1, nw_credits=1, nw_vcmode=5.)

usage: ath12k-astart.py gen/ath12k-src/mac.c gen/qmi-src/qmi_interface.c
"""
import re
import sys

mac, qmi = sys.argv[1], sys.argv[2]

s = open(mac).read()
old = '\t{ extern void hakios_dada_wifi_settle(void); hakios_dada_wifi_settle(); }\t/* tools/mk-ath12k.sh 15 */\n'
assert s.count(old) == 1, "13b: vdev create mark"
s = s.replace(old, old +
    '\t{ extern int hakios_dada_wifi_astart(void);\t/* 13b: nw_a & 8, cld3\'s vdev params at a create */\n'
    '\t  static const u32 vp13b[][2] = { { 0xa7, 1 }, { 0x4c, 0x7ff }, { 0x4e, 0 }, { 0x4f, 0 }, { 0x1, 0x100000 },\n'
    '\t\t{ 0x2, 0x1f40 }, { 0x1e, 1 }, { 0x6f, 0 }, { 0x8005, 0x37 }, { 0x8002, 0x37 }, { 0xbf, 0 }, { 0xc0, 0 }, { 0xc8, 0 } };\n'
    '\t  if (hakios_dada_wifi_astart() & 8) {\n'
    '\t\tfor (int k13 = 0; k13 < (int)ARRAY_SIZE(vp13b); k13++)\n'
    '\t\t\tif (ath12k_wmi_vdev_set_param_cmd(ar, arvif->vdev_id, vp13b[k13][0], vp13b[k13][1]))\n'
    '\t\t\t\tath12k_warn(ar->ab, "13b: vdev param %#x refused\\n", vp13b[k13][0]);\n'
    '\t\tath12k_info(ar->ab, "13b: vdev %d: cld3\'s 13 vdev params sent\\n", arvif->vdev_id);\n'
    '\t  } }\n')

pat = re.compile(r'(\tparam_id = WMI_VDEV_PARAM_RX_DECAP_TYPE;\n.*?\n)(\tret = ath12k_wmi_vdev_set_param_cmd\(ar, arvif->vdev_id,\n\s*param_id, param_value\);\n)', re.S)
s, n = pat.subn(lambda m: m.group(1) +
    '\tif ((({ extern int hakios_dada_wifi_astart(void); hakios_dada_wifi_astart(); }) & 16) &&\n'
    '\t    param_value == ATH12K_HW_TXRX_NATIVE_WIFI)\t/* 13b: nw_a & 16, not sent (as cld3) */\n'
    '\t\tret = 0;\n'
    '\telse\n' + m.group(2), s)
assert n == 1, "13b: rx decap mark"

old = '\tret = ath12k_wmi_pdev_set_param(ar, WMI_PDEV_PARAM_PMF_QOS,\n'
assert s.count(old) == 1, "13b: PMF_QOS mark"
s = s.replace(old,
    '\t{ extern int hakios_dada_wifi_astart(void);\t/* 13b: nw_a & 32, cld3\'s pdev params */\n'
    '\t  static const u32 pp13b[][2] = { { 0x34, 1 }, { 0x97, 0 }, { 0x88, 0 }, { 0x98, 1 }, { 0x9d, 5 }, { 0xa0, 0x17 },\n'
    '\t\t{ 0xc3, 0 }, { 0xc4, 0 }, { 0xdb, 0 } };\n'
    '\t  if (hakios_dada_wifi_astart() & 32) {\n'
    '\t\tfor (int k13 = 0; k13 < (int)ARRAY_SIZE(pp13b); k13++)\n'
    '\t\t\tif (ath12k_wmi_pdev_set_param(ar, pp13b[k13][0], pp13b[k13][1], pdev->pdev_id))\n'
    '\t\t\t\tath12k_warn(ab, "13b: pdev param %#x refused\\n", pp13b[k13][0]);\n'
    '\t\tath12k_info(ab, "13b: cld3\'s %d pdev params sent\\n", (int)ARRAY_SIZE(pp13b));\n'
    '\t  } }\n' + old)
open(mac, 'w').write(s)

s = open(qmi).read()
old = '\tif (IS_ERR(msg))\n\t\treturn PTR_ERR(msg);\n\n\tiv.iov_base = msg;\n'
assert s.count(old) == 1, "13b: qmi send mark"
s = s.replace(old,
    '\tif (IS_ERR(msg))\n\t\treturn PTR_ERR(msg);\n\n'
    '\t{ extern void hakios_dada_wifi_qmi_tx(u32 dir, u32 type, u32 msg_id, const void *data, u32 len);\t/* 13b */\n'
    '\t  hakios_dada_wifi_qmi_tx(0, type, msg_id, msg, len); }\n\n'
    '\tiv.iov_base = msg;\n')
old = '\tif (len < sizeof(*hdr)) {\n\t\tpr_err("ignoring short QMI packet\\n");\n\t\treturn;\n\t}\n'
assert s.count(old) == 1, "13b: qmi receive mark"
s = s.replace(old, old +
    '\t{ extern void hakios_dada_wifi_qmi_tx(u32 dir, u32 type, u32 msg_id, const void *data, u32 len);\t/* 13b */\n'
    '\t  const struct qmi_header *h13 = buf;\n'
    '\t  hakios_dada_wifi_qmi_tx(1, h13->type, le16_to_cpu(h13->msg_id), buf, len); }\n')
open(qmi, 'w').write(s)
print("13b: mac.c and qmi_interface.c edited")
