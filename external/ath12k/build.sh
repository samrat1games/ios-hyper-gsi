#!/bin/bash
# Build the driver of dada's (Xiaomi 15) Wi-Fi chip for our arm64e kernel: Linux's ath12k with the MHI host, QMI and
# QRTR it needs, on UniXNU's Ath12kWifi runtime (a single dispatcher that runs the driver's work, timers and polled
# interrupts, a mac80211 subset and a WPA2 station). Nothing of either is kept in this repository; both are fetched at
# pinned revisions into xnu-deps/build/ath12k:
#
#   Linux v7.0.14            drivers/net/wireless/ath/ath12k (BSD-3-Clause-Clear), drivers/bus/mhi/host, the QMI
#                            library (drivers/soc/qcom/qmi_*.c) and the public headers they include
#   UniXNU/Ath12kWifi        its shim headers and runtime (shim/), the station, QRTR and PCI glue (src/), the board
#                            boundary (include/nw_abi.h), at commit ATH12KWIFI below
#
# The chip is Qualcomm's "peach" (WCN7880, FastConnect 7900, PCI 17cb:110e), which Linux does not know. What it is
# made of, from Qualcomm's own sources (wlan/platform cnss2, qca-wifi-host-cmn hal/wifi3.0, fw-api hw/peach):
#   - its UMAC (REO, TCL, WBM ring registers) is QCC2072's register for register, as is its RX descriptor, and its
#     register window is at 0x3278 as QCC2072's: it is driven as a QCC2072 (ATH12K_HW_QCC2072_HW10);
#   - its SoC map (GCC at 0x1e40000, PCIe wrapper) is WCN7850's: the PCIe hot reset is GCC + 0x304, 0x1e40304;
#   - Android runs it on an external 32 kHz sleep clock (no qcom,sleep-clk-support in dada's device tree);
#   - its files: amss.bin / amss20.bin by chip revision, phy_ucode.elf for "m3.bin", aux_ucode.elf, board data
#     bdwlan.e<board id> (ELF), regdb.bin. The kernel's lx_platform.fw_get does the renaming
#     (bsd/dev/hakios_dada_ath12k.c); the board file name is made here, in core.c.
# Ath12kWifi's own changes for WCN7850 boards (smaller RX rings, the WMI wait, MLO fields in the host capability
# message, on-demand host memory, the address of a radio without one, the scan link, the reorder queue descriptors in
# DMA memory, the RX refill, unknown events shown, HTT stats logged, the MHI pre-load hook) are made again below.
#
# Everything is compiled as arm64e kernel code (-mkernel) and tied into one object that shows only nw_wifi_*; the
# kernel links it when it is there (xnu-build.sh, REDWOOD_LX).
#
# usage: tools/mk-ath12k.sh [fetch]
set -e
LINUX=v7.0.14
ATH12KWIFI=f6bf561f92cc42761bdd417fce1d53fe1db9477c
HERE=$(cd "$(dirname "$(readlink -f "$0")")" && pwd)       # (ios-hyper: external/ath12k, its helpers beside it)
REPO=$(cd "$HERE/../.." && pwd)
# EXT: the outside projects' build folders (external/lib.sh): $XNUDEPS/external, kernel/env.sh's place
if [ -z "${EXT:-}" ]; then EXT=$(bash -c "source '$REPO/kernel/env.sh' > /dev/null 2>&1; echo \"\$XNUDEPS/external\""); fi
B=$EXT/ath12k
THEOS=${THEOS:-$HOME/theos}
LLVM=${LLVM:-/usr/lib/llvm-21/bin}
mkdir -p "$B"
cd "$B"

# --- the sources
if [ ! -f deps/linux/drivers/net/wireless/ath/ath12k/core.c ]; then
	rm -rf deps/linux
	mkdir -p deps
	git clone -q --depth 1 --branch $LINUX --filter=blob:none --sparse \
		https://git.kernel.org/pub/scm/linux/kernel/git/stable/linux.git deps/linux
	git -C deps/linux sparse-checkout set --no-cone /drivers/net/wireless/ath/ /drivers/bus/mhi/ /include/ \
		/drivers/soc/qcom/qmi_interface.c /drivers/soc/qcom/qmi_encdec.c
fi
if [ "$(git -C ath12kwifi rev-parse HEAD 2>/dev/null)" != "$ATH12KWIFI" ]; then
	rm -rf ath12kwifi
	git clone -q https://github.com/UniXNU/Ath12kWifi.git ath12kwifi
	git -C ath12kwifi checkout -q $ATH12KWIFI
fi
# (ios-hyper) our change to Ath12kWifi itself (12-04, nw_band: the station joins on the band asked, else any), once
if ! git -C ath12kwifi apply --check -R "$HERE/ath12kwifi-f6bf561.patch" 2> /dev/null; then
	git -C ath12kwifi apply "$HERE/ath12kwifi-f6bf561.patch" || { echo "mk-ath12k.sh: ath12kwifi-f6bf561.patch does not apply" >&2; exit 1; }
fi
[ "$1" = fetch ] && { echo "mk-ath12k.sh: sources in $B"; exit 0; }
L=$B/deps/linux
A=$L/drivers/net/wireless/ath/ath12k
W=$B/ath12kwifi

# --- the trees the sources are compiled from: public headers as they are (pinned/), the driver's and MHI's files as
# links, those that are changed as copies
rm -rf gen
mkdir -p gen/pinned/linux/soc/qcom gen/pinned/net gen/pinned/uapi/linux gen/ath12k-src/wifi7 gen/mhi-src
for h in linux/mhi.h linux/ieee80211.h linux/soc/qcom/qmi.h net/cfg80211.h net/regulatory.h net/codel.h \
	net/ieee80211_radiotap.h; do
	ln -s $L/include/$h gen/pinned/$h
done
for f in $L/include/linux/ieee80211-*.h; do ln -s $f gen/pinned/linux/; done
ln -s $L/include/uapi/linux/nl80211.h gen/pinned/linux/nl80211.h
ln -s $L/include/uapi/linux/rfkill.h gen/pinned/linux/rfkill.h
ln -s $L/include/uapi/linux/rfkill.h gen/pinned/uapi/linux/rfkill.h
ln -s $L/include/net/mac80211.h gen/pinned/net/mac80211.real.h
for f in $A/*.c $A/*.h; do ln -s $f gen/ath12k-src/; done
for f in $A/wifi7/*.c $A/wifi7/*.h; do ln -s $f gen/ath12k-src/wifi7/; done
rm gen/ath12k-src/trace.h
{
	echo '#ifndef LX_ATH12K_TRACE_H'
	echo '#define LX_ATH12K_TRACE_H'
	grep -ohE "trace_ath12k_[a-z_0-9]+" $A/*.c $A/*.h $A/wifi7/*.c | sort -u | sed 's/.*/#define &(...) ((void)0)/'
	echo '#endif'
} > gen/ath12k-src/trace.h
H=$L/drivers/bus/mhi/host
for f in $H/*.c $H/internal.h; do ln -s $f gen/mhi-src/; done
cp $W/shim/mhi/trace.h gen/mhi-src/trace.h
ln -s $L/drivers/bus/mhi/common.h gen/common.h

# change FILE (relative to gen/) with the python below: every edit must find its mark exactly once
edit() {
	local f=gen/$1
	local src
	src=$(readlink "$f" || true)
	[ -n "$src" ] && { rm "$f"; cp "$src" "$f"; }
	python3 -I -c "$2" "$f"
}
PY_HEAD='import sys
p = sys.argv[1]; s = open(p).read()
def sub(old, new, n=1):
    global s
    assert s.count(old) == n, "%s: mark not found %d times: %r" % (p, n, old[:60])
    s = s.replace(old, new)
'
PY_TAIL='
open(p, "w").write(s)'

# 1. the RX refill ring and the MAC rings: 512 and 128 buffers (the DMA window is small; a MAC that receives nothing
#    must not hoard the buffers)
edit ath12k-src/dp.h "$PY_HEAD
sub('#define DP_RXDMA_BUF_RING_SIZE\t\t4096', '#define DP_RXDMA_BUF_RING_SIZE\t\t512')
sub('#define DP_RX_MAC_BUF_RING_SIZE\t\t2048', '#define DP_RX_MAC_BUF_RING_SIZE\t\t128')$PY_TAIL"

# 2. ath12k_wmi_cmd_send's wait has the sending as its condition: evaluated once per round, never after it succeeded;
#    an event the driver does not know is shown whole
edit ath12k-src/wmi.c "$PY_HEAD
i = s.index('int ath12k_wmi_cmd_send('); j = s.index('\n}\n', i)
assert s[i:j].count('wait_event_timeout(') == 1
s = s[:i] + s[i:j].replace('wait_event_timeout(', 'wait_event_timeout_once(') + s[j:]
sub('\t\tath12k_dbg(ab, ATH12K_DBG_WMI, \"Unknown eventid: 0x%x\\\\n\", id);\n',
    '\t\tath12k_dbg(ab, ATH12K_DBG_WMI, \"Unknown eventid: 0x%x\\\\n\", id);\n'
    '\t\tath12k_dbg_dump(ab, ATH12K_DBG_WMI, NULL, \"\", skb->data, skb->len);\n')$PY_TAIL"

# 3. hw.c: no radio switch on WCN7850 boards; peach (driven as QCC2072) on the board's sleep clock
edit ath12k-src/wifi7/hw.c "$PY_HEAD
sub('\t\t.rfkill_pin = 48,', '\t\t.rfkill_pin = 0,')
# (the chip's own sleep clock instead changed nothing: run wifi39, 28 October; Android's DT has no qcom,sleep-clk-support)
i = s.index('.name = \"qcc2072 hw1.0\"')
j = s.index('.internal_sleep_clock = true,', i)
s = s[:j] + '.internal_sleep_clock = false,\t/* peach: dada runs it on the PMIC sleep clock */' + s[j + len('.internal_sleep_clock = true,'):]$PY_TAIL"

# 4. qmi.c / qmi.h: the MLO fields always in the host capability message (the firmware sizes its MLO peers by them);
#    host memory on demand offered (TLV 0x33) and the firmware's answer to it read (TLV 0x17)
edit ath12k-src/qmi.c "$PY_HEAD
sub('\tif (!ag->mlo_capable) {\n\t\tath12k_dbg(ab, ATH12K_DBG_QMI,\n\t\t\t   \"MLO is disabled hence skip QMI MLO cap\");\n\t\treturn 0;\n\t}\n\n', '')
def elem(tlv, struct, field, flag):
    return ('\t{\n\t\t.data_type\t= %s,\n\t\t.elem_len\t= 1,\n\t\t.elem_size\t= sizeof(u8),\n\t\t.array_type\t= NO_ARRAY,\n'
            '\t\t.tlv_type\t= %s,\n\t\t.offset\t\t= offsetof(%s, %s),\n\t},\n'
            % ('QMI_OPT_FLAG' if flag else 'QMI_UNSIGNED_1_BYTE', tlv, struct, field + ('_valid' if flag else '')))
for mark, tlv, struct, field in (('\t\t\t\t\t   feature_list),\n\t},\n', '0x33', 'struct qmi_wlanfw_host_cap_req_msg_v01', 'nw_on_demand_mem'),
                                 ('\t\t\t\t\t   single_chip_mlo_support),\n\t},\n', '0x17', 'struct qmi_wlanfw_phy_cap_resp_msg_v01', 'nw_on_demand_ddr')):
    sub(mark, mark + elem(tlv, struct, field, True) + elem(tlv, struct, field, False))
old = '\tif (resp.single_chip_mlo_support_valid && resp.single_chip_mlo_support)\n\t\tab->single_chip_mlo_support = true;\n'
sub(old, old + '\tnw_on_demand_ddr = resp.nw_on_demand_ddr_valid && resp.nw_on_demand_ddr;\n')
old = '\tret = ath12k_host_cap_parse_mlo(ab, &req);\n'
sub(old, '\treq.nw_on_demand_mem_valid = 1;\n\treq.nw_on_demand_mem = 1;\n\n' + old)
sub('#include \"qmi.h\"\n', '#include \"qmi.h\"\n\nstatic u8 nw_on_demand_ddr;\t/* the firmware takes host memory on demand */\n')$PY_TAIL"
edit ath12k-src/qmi.h "$PY_HEAD
sub('\tu64 feature_list;\n\n};', '\tu64 feature_list;\n\tu8 nw_on_demand_mem_valid;\n\tu8 nw_on_demand_mem;\n};')
sub('\tu8 single_chip_mlo_support;\n};', '\tu8 single_chip_mlo_support;\n\tu8 nw_on_demand_ddr_valid;\n\tu8 nw_on_demand_ddr;\n};')
sub('QMI_WLANFW_HOST_CAP_REQ_MSG_V01_MAX_LEN\t\t261', 'QMI_WLANFW_HOST_CAP_REQ_MSG_V01_MAX_LEN\t\t265')
sub('QMI_WLANFW_PHY_CAP_RESP_MSG_V01_MAX_LEN\t\t18', 'QMI_WLANFW_PHY_CAP_RESP_MSG_V01_MAX_LEN\t\t22')$PY_TAIL"

# 5. mac.c: a radio whose address is not valid, or the chip maker's random default (00:03:7f:..), takes the board's
#    (nw_board_mac: wlan_mac.bin); a station without links scans on its own link
edit ath12k-src/mac.c "$PY_HEAD
old = '\t\t\tar->mac_addr[4] += ar->pdev_idx;\n\t\t}\n'
sub(old, old + '\t\tif (!is_valid_ether_addr(ar->mac_addr) ||\n\t\t    (!ar->mac_addr[0] && ar->mac_addr[1] == 0x03 && ar->mac_addr[2] == 0x7f)) {\n'
    '\t\t\tnw_board_mac(ar->mac_addr);\n\t\t\tar->mac_addr[4] += ar->pdev_idx;\n\t\t}\n')
sub('#include \"mac.h\"\n', '#include \"mac.h\"\nvoid nw_board_mac(u8 *a);\n')
old = '\tscan_links_map = ~ahvif->links_map & ATH12K_SCAN_LINKS_MASK;\n'
sub(old, '\tif (!ahvif->links_map)\n\t\treturn 0;\n' + old)$PY_TAIL"

# 6. the RX reorder queue descriptors, which the chip reads, in DMA memory; buffers taken from a destination ring go
#    back to the refill ring even when none completed a frame
edit ath12k-src/wifi7/dp_rx.c "$PY_HEAD
sub('vaddr = kzalloc(hw_desc_sz + HAL_LINK_DESC_ALIGN - 1, GFP_ATOMIC);', 'vaddr = lx_dma_zalloc(hw_desc_sz + HAL_LINK_DESC_ALIGN - 1);')
old = ('\tif (!total_msdu_reaped)\n\t\tgoto exit;\n\n\tfor (device_id = 0; device_id < ATH12K_MAX_DEVICES; device_id++) {\n'
       '\t\tif (!num_buffs_reaped[device_id])\n\t\t\tcontinue;\n\n\t\tpartner_dp = ath12k_dp_hw_grp_to_dp(dp_hw_grp, device_id);\n'
       '\t\trx_ring = &partner_dp->rx_refill_buf_ring;\n\n\t\tath12k_dp_rx_bufs_replenish(partner_dp,')
sub(old, old.replace('\tif (!total_msdu_reaped)\n\t\tgoto exit;\n\n', ''))
sub('exit:\n\treturn total_msdu_reaped;', '\treturn total_msdu_reaped;')$PY_TAIL"
edit ath12k-src/dp_rx.c "$PY_HEAD
sub('\t\tkfree(tid_qbuf->vaddr);', '\t\tlx_dma_kfree(tid_qbuf->vaddr);')$PY_TAIL"

# 7. the firmware's extended statistics to the log (no debugfs)
edit ath12k-src/dp_htt.c "$PY_HEAD
sub('\t\tath12k_debugfs_htt_ext_stats_handler(ab, skb);',
    '\t\t{ extern void nw_htt_ext_stats(struct ath12k_base *, struct sk_buff *); nw_htt_ext_stats(ab, skb); }')$PY_TAIL"

# 8. MHI: the boot loader gets its contexts (and time after the reset) before the image is offered
edit mhi-src/boot.c "$PY_HEAD
old = '\tret = request_firmware(&firmware, fw_name, dev);'
sub(old, '\t{ extern void nw_mhi_pre_load(struct mhi_controller *); nw_mhi_pre_load(mhi_cntrl); }\n' + old)$PY_TAIL"

# 8b. qmi.c: the AUX step non-fatal, in cnss2's order (after M3). Calibration is NOT reported done (cal_done stays
#     ath12k's 0): Android's cnss2 says done only on its second boot, after a cold-boot calibration boot ("Calibration
#     took 5540 ms") whose results stay in the firmware's memory segments. Saying done without one left the firmware
#     with no calibration, and it hung hard at the first use of the radio (vdev create / first scan) in 4 runs of 5
#     (wifi23..wifi27, 28 October). (The M3/AUX refusals of wifi12..wifi17 were the feature list, step 8c.)
edit ath12k-src/qmi.c "$PY_HEAD
sub('\t\t\tath12k_warn(ab, \"qmi failed to send aux_uc info req: %d\\\\n\", ret);\n\t\t\treturn ret;\n',
    '\t\t\tath12k_warn(ab, \"qmi failed to send aux_uc info req: %d (going on without it)\\\\n\", ret);\n\t\t\tret = 0;\n')$PY_TAIL"

# 8c. hw.c: the host capability's feature list as Android's cnss2 sends it for peach: the AUX microcode bit and
#     nothing else (cnss2 main.c: CNSS_AUX_UC_SUPPORT_V01 for PEACH/COLOGNE/FIG; dada's DT has no rc-ep-short-channel).
#     With QDSS_CFG_MISS and PCIE_PERST_NO_PULL as well the firmware said "ready" after the first of M3/AUX
edit ath12k-src/wifi7/hw.c "$PY_HEAD
i = s.index('.name = \"qcc2072 hw1.0\"')
old = ('.qmi_cnss_feature_bitmap = BIT(CNSS_QDSS_CFG_MISS_V01) |\n\t\t\t\t\t   BIT(CNSS_PCIE_PERST_NO_PULL_V01) |\n'
       '\t\t\t\t\t   BIT(CNSS_AUX_UC_SUPPORT_V01),')
j = s.index(old, i)
s = s[:j] + '.qmi_cnss_feature_bitmap = BIT(CNSS_AUX_UC_SUPPORT_V01),\t/* as cnss2 for peach */' + s[j + len(old):]$PY_TAIL"

# 8e. qmi.c: host memory on demand NOT offered: Android's cnss2 sends no TLV 0x33 in its host capability (its IDL ends at
#     0x31, gpio_config), and with it offered peach's firmware stopped answering WMI -- no more credits -- a few commands
#     after the first vdev (runs wifi24/wifi25, "htc insufficient credits" until "wmi command 20488 timeout")
edit ath12k-src/qmi.c "$PY_HEAD
sub('\treq.nw_on_demand_mem_valid = 1;\n\treq.nw_on_demand_mem = 1;\n', '\t/* host memory on demand: not offered, as cnss2 does not (tools/mk-ath12k.sh 8e) */\n')$PY_TAIL"

# 8d. qmi.c: the QDSS trace configuration after AUX, as cnss2 sends it (tools/ath12k-qdss.py says why)
python3 -I "$HERE/ath12k-qdss.py" gen/ath12k-src/qmi.c

# 8f. qmi.h/qmi.c: the firmware's OL CPR table (target capabilities, TLV 0x22) said as "ol cpr: PIN wake MV sleep MV"
#     lines, which hakios_dada_wifi.c turns into its RPMh votes (what cnss2 hands AOP)
for f in qmi.h qmi.c; do src=$(readlink gen/ath12k-src/$f || true); [ -n "$src" ] && { rm gen/ath12k-src/$f; cp "$src" gen/ath12k-src/$f; }; done
python3 -I "$HERE/ath12k-olcpr.py" gen/ath12k-src/qmi.h gen/ath12k-src/qmi.c

# 8g. qmi.c: the cold-boot calibration before the boot that is used, as cnss2 does it (tools/ath12k-cbc.py says why)
python3 -I "$HERE/ath12k-cbc.py" gen/ath12k-src/qmi.c
# 8h. qmi.c: the WLAN MAC address sent before mission mode, as cnss2 does (tools/ath12k-mac.py says why)
python3 -I "$HERE/ath12k-mac.py" gen/ath12k-src/qmi.c

# 8h. MHI pm.c: mhi_power_down waits for its disable transition with flush_work, which this port defines as a cancel; the
#     transition stayed queued and was the first thing the state worker did at the next power up ("Processing disable
#     transition" right after "Power on setup success", run wifi36). Run it here, as Linux's flush_work would.
edit mhi-src/pm.c "$PY_HEAD
sub('\t/* Wait for shutdown to complete */\n\tflush_work(&mhi_cntrl->st_worker);\n',
    '\t/* Wait for shutdown to complete (this port: flush_work cancels; the transition is run here) */\n'
    '\tif (cancel_work_sync(&mhi_cntrl->st_worker))\n\t\tmhi_cntrl->st_worker.func(&mhi_cntrl->st_worker);\n')$PY_TAIL"

# 9. peach (17cb:110e): probed as a QCC2072
edit ath12k-src/wifi7/pci.c "$PY_HEAD
sub('#define QCC2072_DEVICE_ID\t\t0x1112\n', '#define QCC2072_DEVICE_ID\t\t0x1112\n#define PEACH_DEVICE_ID\t\t\t0x110e\t/* WCN7880: QCC2072 inside */\n')
sub('\t{ PCI_VDEVICE(QCOM, QCC2072_DEVICE_ID) },\n', '\t{ PCI_VDEVICE(QCOM, QCC2072_DEVICE_ID) },\n\t{ PCI_VDEVICE(QCOM, PEACH_DEVICE_ID) },\n')
sub('\tcase QCC2072_DEVICE_ID:\n\t\tab->id.bdf_search', '\tcase QCC2072_DEVICE_ID:\n\tcase PEACH_DEVICE_ID:\n\t\tab->id.bdf_search')$PY_TAIL"

# 10. ... with WCN7850's GCC: the PCIe hot reset at 0x1e40304
edit ath12k-src/wifi7/hal_qcc2072.c "$PY_HEAD
sub('.gcc_gcc_pcie_hot_rst = 0x1e65304,', '.gcc_gcc_pcie_hot_rst = 0x1e40304,\t/* peach: GCC at 0x1e40000 (fw-api hw/peach msmhwiobase.h) */')$PY_TAIL"

# 11. ... and its board data by Android's names before board.bin: bdwlan.e<id> (an ELF), bdwlan<hi>.e<lo> for ids
#     above 0xff, bdwlan.elf (cnss2 qmi.c cnss_get_bdf_file_name)
edit ath12k-src/core.c "$PY_HEAD
old = '\tbd_api = 1;\n\tret = ath12k_core_fetch_board_data_api_1(ab, bd, ATH12K_DEFAULT_BOARD_FILE);\n'
sub(old, '\tbd_api = 1;\n\t{\n\t\tchar peach[24];\n\t\tu32 id = ab->qmi.target.board_id;\n\n'
    '\t\tif (id < 0xff)\n\t\t\tsnprintf(peach, sizeof(peach), \"bdwlan.e%02x\", id);\n'
    '\t\telse if (id == 0xff)\n\t\t\tsnprintf(peach, sizeof(peach), \"bdwlan.elf\");\n'
    '\t\telse\n\t\t\tsnprintf(peach, sizeof(peach), \"bdwlan%02x.e%02x\", (id >> 8) & 0xff, id & 0xff);\n'
    '\t\tath12k_info(ab, \"board data: board id 0x%x, %s\\\\n\", id, peach);\n'
    '\t\tif (!ath12k_core_fetch_board_data_api_1(ab, bd, peach) ||\n'
    '\t\t    !ath12k_core_fetch_board_data_api_1(ab, bd, \"bdwlan.elf\"))\n\t\t\tgoto success;\n\t}\n'
    + old.replace('\tbd_api = 1;\n', ''))$PY_TAIL"

# 11b. the driver's own debug output on by default (2026-11-04): boot, QMI, WMI, HTC, MAC, HAL, PCI, regulatory -- to see the last
#      message it sent and what it waits for when the firmware goes quiet (not the data path: that is a flood)
edit ath12k-src/core.c "$PY_HEAD
sub('unsigned int ath12k_debug_mask;', 'unsigned int ath12k_debug_mask = 0x0277;')$PY_TAIL"

# 12. A firmware that stops answering is restarted, not given up on. On dada the firmware dies at its first radio work in
#     most boots (the WMI credits stop after the first vdev; nothing the host sends differs from the boots that work, see
#     memory dada-wifi-bt), so a run lives or dies by one throw. The driver has its own recovery for a crashed firmware
#     (ath12k_core_reset: power down, power up, the firmware's boot and QMI again, then ieee80211_restart_hw); the runtime
#     never started it (a hang is no crash: no SYS_ERR), and its ieee80211_restart_hw was empty. Now: the stuck detector
#     (nw_wifi.c, a WMI command timeout) queues the reset, at most NW_RESTARTS_MOST times, and asks for the RAM dump only
#     after the last; the wireless stack's half of a restart is done as mac80211 does it (start, the interface added
#     again -- the driver clears its own part of it -- reconfig_complete), then a scan from scratch (nw_sta_restart).
#     These three files of the runtime are compiled from copies in gen/src.
mkdir -p gen/src
cp $W/src/nw_wifi.c $W/src/nw_mac80211.c $W/src/nw_sta.c gen/src/
# 11d. (2026-11-09) the firmware's HTT extended statistics only when the kernel allows them (hakios.nw.c
#      hakios_dada_wifi_htt_stats, boot-arg nw_httstats, default 0): the runtime asked for them at the key install and on every
#      quiet second; after the first join from iOS's Settings, the data side never answered again (debug requests Android
#      never sends).
edit src/nw_wifi.c "$PY_HEAD
sub('void nw_wifi_htt_stats(int type) {\n  if (!g_hw) return;\n',
    'int hakios_dada_wifi_htt_stats(void);\n'
    'void nw_wifi_htt_stats(int type) {\n  if (!g_hw) return;\n'
    '  if (!hakios_dada_wifi_htt_stats()) return;   /* tools/mk-ath12k.sh 11d */\n')$PY_TAIL"
# 11e. (2026-11-09) native-Wi-Fi data instead of the Ethernet offload (hakios.nw.c hakios_dada_wifi_nwifi, boot-arg nw_nwifi,
#      default 1; 0 = as before). With the offload on, only EAPOL took the firmware's raw path (ath12k: is_diff_encap) and worked;
#      the first data frames after the join went out as Ethernet frames for the hardware to wrap, and within 10-25 frames the
#      data side stopped both ways, every time. Now the interface has no offload (TX_ENCAP / RX_DECAP native Wi-Fi) and tx_eth
#      makes the 802.11 QoS data frame itself, as send_eapol does, the key attached for the hardware to encrypt with.
edit src/nw_sta.c "$PY_HEAD
sub('static void tx_eth(const u8 *e, unsigned len) {\n',
    'int hakios_dada_wifi_nwifi(void);\n'
    'static void tx_eth(const u8 *e, unsigned len) {\n'
    '  if (hakios_dada_wifi_nwifi()) {   /* tools/mk-ath12k.sh 11e */\n'
    '    struct sk_buff *skb = new_frame(len + 26 + 8); if (!skb) return;\n'
    '    struct ieee80211_hdr *h = skb_put_zero(skb, 26);\n'
    '    h->frame_control = cpu_to_le16(IEEE80211_FTYPE_DATA | IEEE80211_STYPE_QOS_DATA | IEEE80211_FCTL_TODS | (C.ptk_key ? IEEE80211_FCTL_PROTECTED : 0));\n'
    '    memcpy(h->addr1, C.ap.bssid, 6); memcpy(h->addr2, g_vif->addr, 6); memcpy(h->addr3, e, 6); h->seq_ctrl = cpu_to_le16(C.seq++ << 4);\n'
    '    ((u8 *)h)[24] = 0; skb->priority = 0;\n'
    '    u8 *snap = skb_put(skb, 8); snap[0] = 0xaa; snap[1] = 0xaa; snap[2] = 3; snap[3] = 0; snap[4] = 0; snap[5] = 0; snap[6] = e[12]; snap[7] = e[13];\n'
    '    skb_put_data(skb, e + 14, len - 14); skb->protocol = cpu_to_be16(e[12] << 8 | e[13]);\n'
    '    struct ieee80211_tx_info *info = IEEE80211_SKB_CB(skb); memset(info, 0, sizeof *info);\n'
    '    info->control.vif = g_vif; info->control.hw_key = C.ptk_key;\n'
    '    struct ieee80211_tx_control ctl = { .sta = C.sta };\n'
    '    C.last_tx = lx_now_ms(); g_ops->tx(g_hw, &ctl, skb); return; }\n')
sub('g_vif->offload_flags = IEEE80211_OFFLOAD_ENCAP_ENABLED | IEEE80211_OFFLOAD_DECAP_ENABLED;',
    'g_vif->offload_flags = hakios_dada_wifi_nwifi() ? 0 : (IEEE80211_OFFLOAD_ENCAP_ENABLED | IEEE80211_OFFLOAD_DECAP_ENABLED);   /* 11e */')$PY_TAIL"
# 11f. (2026-11-09) Linux mainline 9eb29fd47595 (2026-07-14, "wifi: ath12k: fix rx_mpdu_start layout for QCC2072", after our
#      v7.0.14): QCC2072's rx_mpdu_start TLV is not QCN9274's; with the QCN9274 struct the RX path read info2, info4, pn[] and
#      phy_ppdu_id at the wrong offsets (sequence number, PN, ppdu id, and the flags encrypted/fragment/addr valid). Our chip is
#      driven as a QCC2072: data died within 10-25 frames of every join, with RX decrypt errors (dma3), 2026-11-09.
edit ath12k-src/wifi7/hal_rx_desc.h "$PY_HEAD
sub('\t__le32 res1;\n} __packed;\n\n#define QCN9274_MPDU_START_SELECT_MPDU_START_TAG',
    '\t__le32 res1;\n} __packed;\n\nstruct rx_mpdu_start_qcc2072 {\n\t__le32 info0;\n\t__le32 info2;\n\t__le32 reo_queue_desc_lo;\n\t__le32 info1;\n\t__le32 pn[4];\n\t__le32 info4;\n\t__le32 peer_meta_data;\n\t__le16 ast_index;\n\t__le16 sw_peer_id;\n\t__le16 info3;\n\t__le16 phy_ppdu_id;\n\t__le32 info5;\n\t__le32 info6;\n\t__le16 frame_ctrl;\n\t__le16 duration;\n\tu8 addr1[ETH_ALEN];\n\tu8 addr2[ETH_ALEN];\n\tu8 addr3[ETH_ALEN];\n\t__le16 seq_ctrl;\n\tu8 addr4[ETH_ALEN];\n\t__le16 qos_ctrl;\n\t__le32 ht_ctrl;\n\t__le32 info7;\n\t__le32 res0;\n\t__le32 res1;\n\t__le32 res2;\n\t__le32 info8;\n\t__le32 res3;\n\t__le32 res4;\n} __packed;\n\n#define QCN9274_MPDU_START_SELECT_MPDU_START_TAG')
sub('\t__le32 mpdu_start_tag;\n\tstruct rx_mpdu_start_qcn9274 mpdu_start;\n\tstruct rx_pkt_hdr_tlv_qcc2072 pkt_hdr_tlv;',
    '\t__le32 mpdu_start_tag;\n\tstruct rx_mpdu_start_qcc2072 mpdu_start;\n\tstruct rx_pkt_hdr_tlv_qcc2072 pkt_hdr_tlv;')$PY_TAIL"
# 11g. (2026-11-09) Linux mainline 51d510589f5c ("wifi: ath12k: allow peer_id 0 in dp peer lookup", 2026-06-01, tested on
#      QCC2072): firmware may map a peer as peer_id 0; the lookup refused 0, so its RX (DHCP offers) and TX completions were lost.
edit ath12k-src/dp_peer.c "$PY_HEAD
sub('if (!peer_id || peer_id >= ATH12K_DP_PEER_ID_INVALID)', 'if (peer_id >= ATH12K_DP_PEER_ID_INVALID)')$PY_TAIL"
edit ath12k-src/dp_rx.c "$PY_HEAD
sub('\tif (rxcb->peer_id)\n\t\tpeer = ath12k_dp_link_peer_find_by_peerid(dp_pdev, rxcb->peer_id);',
    '\tpeer = ath12k_dp_link_peer_find_by_peerid(dp_pdev, rxcb->peer_id);')$PY_TAIL"
edit ath12k-src/wifi7/dp_mon.c "$PY_HEAD
sub('\t\tif (peer_id)\n\t\t\tppdu_info->peer_id = peer_id;', '\t\tppdu_info->peer_id = peer_id;')$PY_TAIL"
# 11h. (2026-11-09) every WMI command's payload to the kernel (hakios.nw.c hakios_dada_wifi_wmi_tx: kept from a join on and
#      written out with the radio's history), for a field-by-field comparison with Android's (a kprobe on cld3's
#      wmi_unified_cmd_send_fl, same firmware).
edit ath12k-src/wmi.c "$PY_HEAD
sub('int ath12k_wmi_cmd_send(struct ath12k_wmi_pdev *wmi, struct sk_buff *skb,\n\t\t\tu32 cmd_id)\n{\n',
    'int ath12k_wmi_cmd_send(struct ath12k_wmi_pdev *wmi, struct sk_buff *skb,\n\t\t\tu32 cmd_id)\n{\n'
    '\t{ extern void hakios_dada_wifi_wmi_tx(u32 id, const void *data, u32 len); hakios_dada_wifi_wmi_tx(cmd_id, skb->data, skb->len); }   /* 11h */\n')$PY_TAIL"
# 11i. (2026-11-10) Block Ack from the access point (ADDBA request -> ampdu_action RX_START + ADDBA response; DELBA -> RX_STOP),
#      as mac80211's agg-rx.c: the runtime had none, and every join's data died within its first frames. tools/snippets/11i-block-ack.c.
edit src/nw_sta.c "$PY_HEAD
sub('static void on_mgmt(struct sk_buff *skb) {\n', open('$HERE/snippets/11i-block-ack.c').read() + 'static void on_mgmt(struct sk_buff *skb) {\n')
sub('  if (memcmp(m->sa, C.ap.bssid, 6)) return;\n  if (C.state == NW_STA_AUTH',
    '  if (memcmp(m->sa, C.ap.bssid, 6)) return;\n  if (ieee80211_is_action(m->frame_control)) { on_action(m, skb->len); return; }   /* 11i */\n  if (C.state == NW_STA_AUTH')$PY_TAIL"
# 11j. (2026-11-10) the reorder queue setup as Android's driver sends it to this firmware (0x6026, TLVs 0x4c5 + 0x4c6), not ath12k's
#      0x6013: tools/snippets/11j-reoq-v2.c, switch hakios_dada_wifi_reoq_v2() (boot-arg nw_reoqv2, default 1).
edit ath12k-src/wmi.c "$PY_HEAD
sub('\tstruct wmi_peer_reorder_queue_setup_cmd *cmd;\n\tstruct sk_buff *skb;\n\tint ret;\n\n',
    '\tstruct wmi_peer_reorder_queue_setup_cmd *cmd;\n\tstruct sk_buff *skb;\n\tint ret;\n\n' + open('$HERE/snippets/11j-reoq-v2.c').read())$PY_TAIL"
# 11n. (2026-12-01) the reorder queues in Android's ORDER (boot-arg nw_reoqv2=3): held at the peer's creation, sent as 0x6026
#      right after VDEV_START (tid 16, tid 0, then the rest), dropped at VDEV_STOP / peer delete. tools/snippets/11n-reoq3.c
#      (helpers, before vdev_stop); the hold itself is in 11j-reoq-v2.c. Other nw_reoqv2 values: as before.
edit ath12k-src/wmi.c "$PY_HEAD
sub('int ath12k_wmi_vdev_stop(struct ath12k *ar, u8 vdev_id)\n{\n',
    open('$HERE/snippets/11n-reoq3.c').read() + 'int ath12k_wmi_vdev_stop(struct ath12k *ar, u8 vdev_id)\n{\n\thakios_reoq3_drop(vdev_id, NULL, true);   /* 11n */\n')
sub('\t\tret = ath12k_wmi_cmd_send(wmi, skb,\n\t\t\t\t\t  WMI_VDEV_START_REQUEST_CMDID);\n',
    '\t\tret = ath12k_wmi_cmd_send(wmi, skb,\n\t\t\t\t\t  WMI_VDEV_START_REQUEST_CMDID);\n\tif (!ret && !restart)\n\t\thakios_reoq3_started_now(ar, arg->vdev_id);   /* 11n */\n')
sub('int ath12k_wmi_send_peer_delete_cmd(struct ath12k *ar,\n\t\t\t\t    const u8 *peer_addr, u8 vdev_id)\n{\n',
    'int ath12k_wmi_send_peer_delete_cmd(struct ath12k *ar,\n\t\t\t\t    const u8 *peer_addr, u8 vdev_id)\n{\n\thakios_reoq3_drop(vdev_id, peer_addr, false);   /* 11n */\n')$PY_TAIL"
# 11k. (2026-11-10) the AP's WMM (EDCA) parameters to the driver at association (conf_tx -> WMI_VDEV_SET_WMM_PARAMS 0x500d),
#      which Android sends at every join and the runtime never did: tools/snippets/11k-wmm.c.
edit src/nw_sta.c "$PY_HEAD
sub('static void on_mgmt(struct sk_buff *skb) {\n', open('$HERE/snippets/11k-wmm.c').read() + 'static void on_mgmt(struct sk_buff *skb) {\n')
sub('    if (set_sta_state(IEEE80211_STA_ASSOC)) { connect_done(NW_RES_FAILED); return; }\n',
    '    set_wmm();   /* 11k */\n    if (set_sta_state(IEEE80211_STA_ASSOC)) { connect_done(NW_RES_FAILED); return; }\n')$PY_TAIL"
# 11l. (2026-11-10) the transmit rings' free entries in the ring state (tclfree, from the pointer the hardware writes): at the
#      stall after a join, does the hardware still take our frames (all free) or not (entries left = our doorbell not seen)?
edit src/nw_wifi.c "$PY_HEAD
sub('txc %d/%d/%d; free mon', 'txc %d/%d/%d tclfree %d/%d/%d; free mon')
sub('ring_count(ab, &dp->tx_ring[2].tcl_comp_ring, 1),\n',
    'ring_count(ab, &dp->tx_ring[2].tcl_comp_ring, 1),\n           ring_count(ab, &dp->tx_ring[0].tcl_data_ring, 0), ring_count(ab, &dp->tx_ring[1].tcl_data_ring, 0), ring_count(ab, &dp->tx_ring[2].tcl_data_ring, 0),\n')$PY_TAIL"
# 11m. (2026-11-10) the chip kept awake for good (one MHI device-wake vote, never released; hakios_dada_wifi_keep_awake, boot-arg
#      nw_keepawake, default 1): after a join the transmit ring's free count fell 511 -> 478 while the hardware took nothing
#      (11l) = its doorbell writes no longer seen, as when the chip dozes and a wake does not happen.
edit src/nw_wifi.c "$PY_HEAD
sub('void nw_wifi_ring_state(char *b, int n) {\n',
    'int hakios_dada_wifi_keep_awake(void);\n'
    'void nw_wifi_keep_awake(void) {   /* tools/mk-ath12k.sh 11m */\n'
    '  static int held;\n'
    '  if (held || !g_hw || !hakios_dada_wifi_keep_awake()) return;\n'
    '  struct ath12k *ar = ath12k_ah_to_ar(g_hw->priv, 0); struct ath12k_base *ab = ar->ab;\n'
    '  int r = mhi_device_get_sync(ath12k_pci_priv(ab)->mhi_ctrl->mhi_dev);\n'
    '  held = r == 0;\n'
    '  lx_log(6, \\\"wifi: MHI device wake held for good: %d\\\", r); }\n'
    'void nw_wifi_ring_state(char *b, int n) {\n')$PY_TAIL"
edit src/nw_sta.c "$PY_HEAD
sub('  nw_wifi_vif_add(g_vif); nw_wifi_stats.stage = 4; C.state = NW_STA_IDLE;\n',
    '  nw_wifi_vif_add(g_vif); nw_wifi_stats.stage = 4; C.state = NW_STA_IDLE;\n'
    '  { extern void nw_wifi_keep_awake(void); nw_wifi_keep_awake(); }   /* 11m */\n')$PY_TAIL"
# 11n. (2026-11-10) at the first wedge: the chip's error registers, the text the firmware wrote into its memory in our RAM, and
#      the RAM dump (RDDM, boot-arg nw_rddm) searched for an error report: tools/snippets/11n-crashlook.c, lines "dump: ...".
edit src/nw_wifi.c "$PY_HEAD
sub('static int g_wmi_stuck;\n', 'static int g_wmi_stuck;\n' + open('$HERE/snippets/11n-crashlook.c').read())
$PY_TAIL"
# 11c. (2026-11-04) the runtime sets the driver's debug mask itself at start (everything but HTC/data), which made 11b a no-op and
#      filled the 166 KB log with "ext irq:N" (PCI) every ms: only the tail of a run was left. PCI, HAL and CE off too.
edit src/nw_wifi.c "$PY_HEAD
sub('~(ATH12K_DBG_HTC | ATH12K_DBG_DATA | ATH12K_DBG_DP_TX | ATH12K_DBG_DP_RX)', '~(ATH12K_DBG_HTC | ATH12K_DBG_DATA | ATH12K_DBG_DP_TX | ATH12K_DBG_DP_RX | ATH12K_DBG_PCI | ATH12K_DBG_HAL | ATH12K_DBG_CE)')$PY_TAIL"
edit src/nw_wifi.c "$PY_HEAD
sub('static void wmi_stuck(void) {\n',
    '/* the driver restarts a firmware that stopped answering (tools/mk-ath12k.sh 12), this many times at most */\n'
    '#define NW_RESTARTS_MOST 500\nstatic int g_restarts;\n'
    '/* the chip power-cycled before the driver\\'s reset touches it (tools/mk-ath12k.sh 14) */\n'
    'void hakios_dada_wifi_cycle(void);\n'
    'void nw_wifi_restarted(void) { g_wmi_stuck = 0; }\n'
    '/* a restart whose firmware stopped answering again (about 4 boots in 5, 2026-11-06): the detector armed again at once, so that the\n'
    ' * next restart (a power cycle and the firmware from scratch) follows -- before, the flag stayed at 3 and the loop ended after one */\n'
    'void nw_wifi_restart_failed(void) { g_wmi_stuck = 1; }\n'
    'static void wmi_stuck(void) {\n')
sub('  lx_log(3, \"stuck: asking for the RAM dump: %d\", mhi_force_rddm_mode(ath12k_pci_priv(ab)->mhi_ctrl));\n',
    '  if (g_restarts < NW_RESTARTS_MOST) {\n'
    '    g_restarts++; g_wmi_stuck = 3;\n'
    '    hakios_dada_wifi_cycle();\n'
    '    lx_log(3, \"stuck: the firmware is restarted (%d of %d)\", g_restarts, NW_RESTARTS_MOST);\n'
    '    /* ath12k counts a reset done only when it succeeds: after a failed one, the next waited 20 s and after 5 in a row it gave up\n'
    '     * silently (ATH12K_RESET_MAX_FAIL_COUNT_FINAL, 2026-11-06 log 133008); the cap here is NW_RESTARTS_MOST */\n'
    '    atomic_set(&ab->reset_count, 0); atomic_set(&ab->fail_cont_count, 0);\n'
    '    queue_work(ab->workqueue_aux, &ab->reset_work);\n'
    '    return;\n'
    '  }\n'
    '  lx_log(3, \"stuck: asking for the RAM dump: %d\", mhi_force_rddm_mode(ath12k_pci_priv(ab)->mhi_ctrl));\n')$PY_TAIL"
edit src/nw_mac80211.c "$PY_HEAD
sub('void ieee80211_restart_hw(struct ieee80211_hw *hw) { (void)hw; lx_log(4, \"wifi: firmware restart requested\"); }',
    '/* the wireless stack restarts the interface after the driver restarted the firmware: later, from the dispatcher, as mac80211 does (the\\n'
    ' * driver calls this with its group lock held) */\\n'
    'static struct work_struct g_restart_work;\\n'
    'static void restart_run(struct work_struct *w) { extern void nw_sta_restart(struct ieee80211_hw *); (void)w; if (g_hw) nw_sta_restart(g_hw); }\\n'
    'void ieee80211_restart_hw(struct ieee80211_hw *hw) {\\n'
    '  (void)hw; lx_log(4, \"wifi: firmware restarted: the interface is set up again\");\\n'
    '  INIT_WORK(&g_restart_work, restart_run); lx_queue_work(&g_restart_work); }')$PY_TAIL"
edit src/nw_sta.c "$PY_HEAD
s += ('\n/* After the driver restarted its firmware (tools/mk-ath12k.sh 12): what mac80211 does for a restart -- the device started, the station\n'
      ' * interface added again, the restart said complete -- and the station from scratch, a scan first. A connection that was up went with the\n'
      ' * firmware: it is told lost. */\n'
      'void nw_wifi_restarted(void);\n'
      'void nw_wifi_restart_failed(void);\n'
      'void nw_sta_restart(struct ieee80211_hw *hw) {\n'
      '  int r, was = C.state;\n'
      '  lx_cancel_delayed(&g_timer);\n'
      '  g_scan_running = 0; g_connect_waits = 0; memset(&C, 0, sizeof C); C.state = NW_STA_OFF;\n'
      '  nw_wifi_bss_set(0, 0, 0, 0); nw_wifi_sta_set(0); nw_wifi_chanctx_set(0);\n'
      '  if (!g_vif || !g_ops) return;\n'
      '  r = g_ops->start(hw); if (r) { lx_log(3, \"wifi: restart: start failed: %d\", r); nw_wifi_stats.last_err = r; nw_wifi_restart_failed(); return; }\n'
      '  r = g_ops->add_interface(hw, g_vif); if (r) { lx_log(3, \"wifi: restart: add interface failed: %d\", r); nw_wifi_stats.last_err = r; nw_wifi_restart_failed(); return; }\n'
      '  if (g_ops->reconfig_complete) g_ops->reconfig_complete(hw, IEEE80211_RECONFIG_TYPE_RESTART);\n'
      '  C.state = NW_STA_IDLE; nw_wifi_stats.stage = 4; nw_wifi_stats.last_err = 0;\n'
      '  g_req.kind = REQ_SCAN; g_scan_directed = 0;\n'
      '  lx_log(6, \"wifi: firmware restarted: the interface is up again, scanning\");\n'
      '  if (was >= NW_STA_AUTH && g_ev.link_lost) g_ev.link_lost(0);\n'
      '  nw_wifi_restarted(); }\n')$PY_TAIL"

# 13. The radio takes the board's address always, not only when its own is missing: en0 is made at kernel start, long
#     before the firmware says what it has, and iOS knows the interface by that address (hakios_dada_wlan.c: wifi_mac=,
#     else the phone's wlan_mac.bin, else a local one); a radio with another address would get no frames for en0.
edit ath12k-src/mac.c "$PY_HEAD
sub('\t\tif (!is_valid_ether_addr(ar->mac_addr) ||\n\t\t    (!ar->mac_addr[0] && ar->mac_addr[1] == 0x03 && ar->mac_addr[2] == 0x7f)) {\n',
    '\t\t{\t/* the board\\'s address, always (tools/mk-ath12k.sh 13) */\n')$PY_TAIL"

# 14. ... and the chip power-cycled for it, first. A hung firmware leaves the chip's boot ROM in SYS_ERR, which the
#     driver's soft reset and MHI's reset do not clear ("Failed to reset MHI due to syserr state", run rec1), and the
#     driver's power-down writing MHI reset into the hung chip stopped the whole SoC (run rec2). So, as Android's cnss
#     recovers it, the stuck detector has the kernel take the chip down and up and train the link again
#     (hakios_dada_wifi_cycle(), hakios_dada_wifi.c: PERST# and WLAN_EN down, up, the link) before it queues the
#     reset: the driver's power-down and power-up then meet a chip fresh in its boot ROM, as at the first boot.

# 15. A settle after the scan vdev is created, before its first WMI set_param (NSS/chainmask) -- the command that times
#     out and stops the WMI credits in most boots (runs rec1/rec2: "failed to set vdev 0 chainmask ... -11", the
#     firmware alive in mission mode but not answering). The guess: this peach firmware (cld3's, not ath12k's) is not
#     done with vdev_create's own async work when the set_param arrives and wedges. Off by default (boot-arg
#     dadawifi_settle=MS turns it on), so the shared tree is unchanged for anyone not trying it.
edit ath12k-src/mac.c "$PY_HEAD
old = '\tath12k_dbg(ab, ATH12K_DBG_MAC, \"vdev %pM created, vdev_id %d\\\\n\",\n\t\t   vif->addr, arvif->vdev_id);\n'
sub(old, old + '\t{ extern void hakios_dada_wifi_settle(void); hakios_dada_wifi_settle(); }\t/* tools/mk-ath12k.sh 15 */\n')$PY_TAIL"

# 16. Skip the per-vdev WMI_VDEV_PARAM_NSS set_param that ath12k sends right after vdev_create. Qualcomm's cld3 host
#     puts nss in vdev_create itself (the per-band wmi_vdev_txrx_streams, which ath12k also sends) and does NOT send a
#     separate NSS param; on peach the firmware stops replenishing HTC credits a few params into this first burst
#     ("failed to set vdev 0 chainmask ... -11", runs bt1/bt2). Off by default (boot-arg dadawifi_nonss=1).
edit ath12k-src/mac.c "$PY_HEAD
old = '\tnss = hweight32(ar->cfg_tx_chainmask) ? : 1;\n\tret = ath12k_wmi_vdev_set_param_cmd(ar, arvif->vdev_id,\n\t\t\t\t\t    WMI_VDEV_PARAM_NSS, nss);\n'
sub(old, '\tnss = hweight32(ar->cfg_tx_chainmask) ? : 1;\n\t{ extern int hakios_dada_wifi_skip_nss(void); if (hakios_dada_wifi_skip_nss()) goto nss_done_16; }\t/* tools/mk-ath12k.sh 16 */\n\tret = ath12k_wmi_vdev_set_param_cmd(ar, arvif->vdev_id,\n\t\t\t\t\t    WMI_VDEV_PARAM_NSS, nss);\n')
sub('\t\t\t    arvif->vdev_id, ar->cfg_tx_chainmask, nss, ret);\n\t\tgoto err_vdev_del;\n\t}\n', '\t\t\t    arvif->vdev_id, ar->cfg_tx_chainmask, nss, ret);\n\t\tgoto err_vdev_del;\n\t}\nnss_done_16:\t;\n')$PY_TAIL"

# 17. Idle power save (WMI_PDEV_PARAM_IDLE_PS_CONFIG=1, pdev param 44) is what ath12k sends right before the first vdev
#     create (hw_params.idle_ps=true for the qcc2072/wcn7850 profile). With it the firmware power-collapses its MAC/PHY
#     and has to bring the RF rails back through SW_CTRL -> PDC at the first radio work; CBC (no idle PS) never hangs.
#     boot-arg dadawifi_noidleps=1 skips it.
edit ath12k-src/mac.c "$PY_HEAD
sub('\t/* allow device to enter IMPS */\n\tif (ab->hw_params->idle_ps) {\n',
    '\t/* allow device to enter IMPS */\n\tif (ab->hw_params->idle_ps && ({ extern int hakios_dada_wifi_idle_ps(void); hakios_dada_wifi_idle_ps(); })) {\t/* tools/mk-ath12k.sh 17 */\n')$PY_TAIL"

# 18. The hw mode ath12k puts the chip in (WMI_PDEV_SET_HW_MODE DBS=1). peach lists only SINGLE(0) and DBS_OR_SBS(5);
#     cld3 (MCL) sends none (preferred_hw_mode MAX, firmware stays in SMM). boot-arg dadawifi_hwmode=N: 255 none, 0 SINGLE,
#     5 DBS_OR_SBS, default 1 (as before).
edit ath12k-src/core.c "$PY_HEAD
sub('\t\tret = ath12k_wmi_set_hw_mode(ab, WMI_HOST_HW_MODE_DBS);\n',
    '\t\t{ extern int hakios_dada_wifi_hw_mode(void); int m = hakios_dada_wifi_hw_mode();\t/* tools/mk-ath12k.sh 18 */\n'
    '\t\tret = m < 0 ? 0 : ath12k_wmi_set_hw_mode(ab, (enum wmi_host_hw_mode_config_type)m); }\n')$PY_TAIL"

# 19. qcacld's platform TX power limit (hdd_features_init -> wma_process_tx_power_limits): WMI_PDEV_PARAM_TXPOWER_LIMIT2G/5G
#     with WMI_PDEV_PARAM_TXPOWER_REASON_SAR (1) in bits 15:8 and the value (TxPower2g/5g default 30) in bits 7:0, once at
#     start; ath12k never sends it. On the Xiaomi Pad 8 Pro (same WCN7860 = peach, same WLAN.GNG.1.0.c2-00047) the link
#     stalled above ~20 dBm without it (yzddmr6/linux-sm8750-piano d9d029f0c). boot-arg dadawifi_sar=N (0 = not sent).
edit ath12k-src/mac.c "$PY_HEAD
sub('\trcu_assign_pointer(ab->pdevs_active[ar->pdev_idx],\n\t\t\t   &ab->pdevs[ar->pdev_idx]);\n',
    '\t{ extern int hakios_dada_wifi_sar(void); int sar = hakios_dada_wifi_sar();\t/* tools/mk-ath12k.sh 19 */\n'
    '\t  if (sar > 0) {\n'
    '\t\tret = ath12k_wmi_pdev_set_param(ar, WMI_PDEV_PARAM_TXPOWER_LIMIT2G, (1u << 8) | (u32)sar, pdev->pdev_id);\n'
    '\t\tif (!ret) ret = ath12k_wmi_pdev_set_param(ar, WMI_PDEV_PARAM_TXPOWER_LIMIT5G, (1u << 8) | (u32)sar, pdev->pdev_id);\n'
    '\t\tif (ret) ath12k_warn(ab, \"sar txpower limit: %d\\\\n\", ret);\n'
    '\t\tar->txpower_limit_2g = ar->txpower_limit_5g = (1u << 8) | (u32)sar;\n'
    '\t  } }\n'
    '\trcu_assign_pointer(ab->pdevs_active[ar->pdev_idx],\n\t\t\t   &ab->pdevs[ar->pdev_idx]);\n')$PY_TAIL"

# 20. Passive scans only (no probe requests: the radio never transmits while scanning). boot-arg dadawifi_passive=1. A test of
#     whether the firmware's death at its first radio work is a transmit (PA supply) problem.
edit ath12k-src/mac.c "$PY_HEAD
sub('\tif (req->n_ssids) {\n\t\targ->num_ssids = req->n_ssids;\n',
    '\tif (req->n_ssids && !({ extern int hakios_dada_wifi_passive(void); hakios_dada_wifi_passive(); })) {\t/* tools/mk-ath12k.sh 20 */\n\t\targ->num_ssids = req->n_ssids;\n')$PY_TAIL"

# 20b. (2026-11-07) Keep the scan vdev: after every scan ath12k deletes the vdev it made for it and makes a new one for the next
#      scan. The firmware's hangs are at a vdev's first commands (create, then set param: "the first vdev set param", since 11-04),
#      and iOS asks for a scan every few tens of seconds: each one another throw (an iOS boot: 26 restarts in 5 min; a test boot with
#      one scan stayed up 4 min). Kept, the next scan finds it (ath12k's own "create = false" path). boot-arg nw_keepvdev=0: as before.
edit ath12k-src/mac.c "$PY_HEAD
sub('\tif (!arvif || arvif->is_started)\n\t\tgoto work_complete;\n',
    '\tif (!arvif || arvif->is_started || ({ extern int hakios_dada_wifi_keep_scan_vdev(void); hakios_dada_wifi_keep_scan_vdev(); }))\t/* tools/mk-ath12k.sh 20b */\n\t\tgoto work_complete;\n')$PY_TAIL"

# 20c. (2026-11-07) ath12k_mac_peer_cleanup_all() writes through peer->dp_peer without checking it (two lines after testing it for the
#      Rx TID clean-up): a firmware restart while a join had made the access point's link peer but not its dp peer panicked the
#      kernel ("Kernel data abort", far 0x1b0, ath12k_core_reset -> ath12k_core_halt -> ath12k_mac_peer_cleanup_all; iOS boot 08:5x).
edit ath12k-src/mac.c "$PY_HEAD
sub('\t\trcu_assign_pointer(dp_peer->link_peers[peer->link_id], NULL);\n',
    '\t\tif (dp_peer)\t/* tools/mk-ath12k.sh 20c */\n\t\t\trcu_assign_pointer(dp_peer->link_peers[peer->link_id], NULL);\n')$PY_TAIL"

# 21. The host-capability nm_modem bits ath12k sends with internal_sleep_clock: HOST_CSTATE_BIT ("not a Qualcomm platform":
#     the firmware does not count on the SoC's PDC/AOP for its power states) and the internal sleep clock. The Xiaomi Pad 8
#     Pro (mainline wcn7860 entry, same chip and firmware) runs with both and its Wi-Fi works; our one earlier try (wifi39)
#     proves nothing at a ~25% random pass rate. boot-arg dadawifi_nmmodem=1.
edit ath12k-src/qmi.c "$PY_HEAD
sub('\tif (ab->hw_params->internal_sleep_clock) {\n\t\treq.nm_modem_valid = 1;\n',
    '\tif ((ab->hw_params->internal_sleep_clock && ({ extern int hakios_dada_wifi_nm_modem(void); hakios_dada_wifi_nm_modem(); }) != 2) || ({ extern int hakios_dada_wifi_nm_modem(void); hakios_dada_wifi_nm_modem(); }) == 1) {\t/* tools/mk-ath12k.sh 21; nw_nmmodem=2: never (as Android on this Qualcomm phone, 2026-11-07) */\n\t\treq.nm_modem_valid = 1;\n')$PY_TAIL"

# 22. After the stuck detector has power-cycled the chip (hakios_dada_wifi_cycle: WLAN_EN down/up, link trained again),
#     the driver's reset path writes MHI RESET into the fresh chip and waits for it to clear for the controller's whole
#     timeout_ms (run w71r1: "Triggering MHI Reset in device", then nothing for 170 s). A chip just powered on cannot be
#     touching host memory: that reset is skipped once after a cycle.
edit mhi-src/pm.c "$PY_HEAD
sub('\t/* Trigger MHI RESET so that the device will not access host memory */\n\tif (!MHI_PM_IN_FATAL_STATE(mhi_cntrl->pm_state)) {\n\t\t/* Skip MHI RESET if in RDDM state */\n',
    '\t/* Trigger MHI RESET so that the device will not access host memory */\n\tif (!MHI_PM_IN_FATAL_STATE(mhi_cntrl->pm_state) && !({ extern int hakios_dada_wifi_just_cycled(void); hakios_dada_wifi_just_cycled(); })) {\t/* tools/mk-ath12k.sh 22 */\n\t\t/* Skip MHI RESET if in RDDM state */\n')$PY_TAIL"

# 23. The host capability's feature list, boot-arg dadawifi_features=MASK (default: hw_params, AUX_UC only = 0x40). The Xiaomi
#     Pad 8 Pro (same chip/fw, Wi-Fi works) sends PERST_NO_PULL | AUX_UC = 0x50 with QDSS sent (QDSS_CFG_MISS not set).
edit ath12k-src/qmi.c "$PY_HEAD
sub('\t\treq.feature_list = ab->hw_params->qmi_cnss_feature_bitmap;\n',
    '\t\treq.feature_list = ({ extern uint64_t hakios_dada_wifi_features(uint64_t); hakios_dada_wifi_features(ab->hw_params->qmi_cnss_feature_bitmap); });\t/* tools/mk-ath12k.sh 23 */\n')$PY_TAIL"

# 24. No cold-boot calibration (boot-arg dadawifi_nocbc=1), as mainline / the Pad 8 Pro.
edit ath12k-src/qmi.c "$PY_HEAD
sub('if (!nw_cbc_tried && !ab->qmi.cal_done && nw_cbc(ab))',
    'if (!nw_cbc_tried && !ab->qmi.cal_done && !({ extern int hakios_dada_wifi_no_cbc(void); hakios_dada_wifi_no_cbc(); }) && nw_cbc(ab))')$PY_TAIL"

# 25. What the WLAN firmware asks the name service for (QRTR NEW_LOOKUP) and which servers appear: does it look for a modem
#     service (LTE coex / DMS) we never have? Logged, nothing answered differently.
cp $W/src/nw_qrtr.c gen/src/
edit src/nw_qrtr.c "$PY_HEAD
sub('  switch (le32_to_cpu(p->cmd)) {\n  case QRTR_TYPE_HELLO:',
    '  if (le32_to_cpu(p->cmd) == QRTR_TYPE_NEW_LOOKUP || le32_to_cpu(p->cmd) == QRTR_TYPE_NEW_SERVER)\n'
    '    pr_info(\"qrtr: node %u port %u: %s service %u instance %u\\\\n\", src_node, src_port,\n'
    '            le32_to_cpu(p->cmd) == QRTR_TYPE_NEW_LOOKUP ? \"LOOKUP\" : \"SERVER\", le32_to_cpu(p->server.service), le32_to_cpu(p->server.instance));\t/* tools/mk-ath12k.sh 25 */\n'
    '  switch (le32_to_cpu(p->cmd)) {\n  case QRTR_TYPE_HELLO:')$PY_TAIL"

# 26. One WMI command in the firmware at a time, as Android: cld3's WCNSS_qcom_cfg.ini gWmiCreditCount=1 caps HTC's
#     TotalTransmitCredits (htc_wait_target) so the next command waits for the previous one's credit. peach offers 2; with
#     2 a VDEV_SET_PARAM reaches the firmware while it is still doing VDEV_CREATE's first PHY bring-up -- where it hangs.
#     Boot-arg dadawifi_credits=N (default 0: the firmware's count).
edit ath12k-src/htc.c "$PY_HEAD
sub('\thtc->total_transmit_credits = credit_count;\n',
    '\thtc->total_transmit_credits = ({ extern uint32_t hakios_dada_wifi_credits(uint32_t); hakios_dada_wifi_credits(credit_count); });\t/* tools/mk-ath12k.sh 26 */\n')$PY_TAIL"

# 27. The firmware's voltage-corner mode, as cld3 on peach-v2 (CONFIG_WLAN_DYNAMIC_CVM: hdd_set_vc_mode_config sends gConfigVCmode,
#     default 0x5 = static LOW SVS for 11a/b/g, static SVS for the rest) as pdev param WMI_PDEV_UPDATE_WDCVS_ALGO (0x9a), after
#     ready, before any vdev. Boot-arg dadawifi_vcmode=N (0: not sent).
edit ath12k-src/mac.c "$PY_HEAD
sub('\tret = ath12k_wmi_pdev_set_param(ar, WMI_PDEV_PARAM_PMF_QOS,\n',
    '\t{ extern uint32_t hakios_dada_wifi_vcmode(void); uint32_t vc = hakios_dada_wifi_vcmode();\t/* tools/mk-ath12k.sh 27 */\n'
    '\t  if (vc != 0 && ath12k_wmi_pdev_set_param(ar, 0x9a, vc, pdev->pdev_id) != 0) ath12k_warn(ab, \"vc mode %u refused\\\\n\", vc); }\n'
    '\tret = ath12k_wmi_pdev_set_param(ar, WMI_PDEV_PARAM_PMF_QOS,\n')$PY_TAIL"

# 28. The coex configuration cld3 sends after a STA vdev is created (hdd_send_coex_config_params, its ini defaults):
#     WMI_COEX_CONFIG_CMDID {vdev, type, arg1..6} for TX_POWER(12)=0x0a0a, HANDOVER_RSSI(19)=-80, BTC_MODE(24)=0,
#     ANTENNA_ISOLATION(25)=25, BT_LOW_RSSI(26)=-65, BT_INTERFERENCE(27)=-25,-21,-20,-16,-15,-11, SCO_ALLOW_2G_SCAN(42)=1.
#     Here right after VDEV_CREATE, before the parameter burst the firmware dies in. Boot-arg dadawifi_coex=1.
edit ath12k-src/wmi.c "$PY_HEAD
sub('int ath12k_wmi_pdev_set_ps_mode(struct ath12k *ar, int vdev_id, u32 enable)\n',
    'int ath12k_wmi_coex_config(struct ath12k *ar, u32 vdev_id, u32 type, const u32 *args)\t/* tools/mk-ath12k.sh 28 */\n'
    '{\n'
    '\tstruct ath12k_wmi_pdev *wmi = ar->wmi;\n'
    '\tstruct sk_buff *skb = ath12k_wmi_alloc_skb(wmi->wmi_ab, 9 * sizeof(__le32));\n'
    '\t__le32 *cmd;\n'
    '\tint ret;\n'
    '\n'
    '\tif (!skb)\n'
    '\t\treturn -ENOMEM;\n'
    '\tcmd = (__le32 *)skb->data;\n'
    '\tcmd[0] = ath12k_wmi_tlv_cmd_hdr(WMI_TAG_COEX_CONFIG_CMD, 9 * sizeof(__le32));\n'
    '\tcmd[1] = cpu_to_le32(vdev_id);\n'
    '\tcmd[2] = cpu_to_le32(type);\n'
    '\tfor (int i = 0; i < 6; i++)\n'
    '\t\tcmd[3 + i] = cpu_to_le32(args[i]);\n'
    '\tret = ath12k_wmi_cmd_send(wmi, skb, WMI_COEX_CONFIG_CMDID);\n'
    '\tif (ret)\n'
    '\t\tdev_kfree_skb(skb);\n'
    '\treturn ret;\n'
    '}\n'
    '\n'
    'int ath12k_wmi_pdev_set_ps_mode(struct ath12k *ar, int vdev_id, u32 enable)\n')$PY_TAIL"
edit ath12k-src/mac.c "$PY_HEAD
sub('\t{ extern void hakios_dada_wifi_settle(void); hakios_dada_wifi_settle(); }\t/* tools/mk-ath12k.sh 15 */\n',
    '\t{ extern void hakios_dada_wifi_settle(void); hakios_dada_wifi_settle(); }\t/* tools/mk-ath12k.sh 15 */\n'
    '\t{ extern int hakios_dada_wifi_coex(void); extern int ath12k_wmi_coex_config(struct ath12k *, u32, u32, const u32 *);\t/* 28 */\n'
    '\t  static const u32 coex[7][7] = { { 12, 0x0a0a }, { 19, (u32)-80 }, { 24, 0 }, { 25, 25 }, { 26, (u32)-65 },\n'
    '\t\t{ 27, (u32)-25, (u32)-21, (u32)-20, (u32)-16, (u32)-15, (u32)-11 }, { 42, 1 } };\n'
    '\t  if (hakios_dada_wifi_coex())\n'
    '\t\tfor (int i = 0; i < 7; i++)\n'
    '\t\t\tif (ath12k_wmi_coex_config(ar, arvif->vdev_id, coex[i][0], &coex[i][1]))\n'
    '\t\t\t\tath12k_warn(ab, \"coex config %u not sent\\\\n\", coex[i][0]); }\n')$PY_TAIL"

# 29. At the hang, the firmware made to crash and dump through host SOL (gpio202): cnss2 asserts it "to retry RDDM" when the
#     MHI way fails (cnss_pci_assert_host_sol) -- and ours (mhi_force_rddm_mode) did fail at the hang. Its dump then says
#     where the firmware was stuck (rddm_scan). Boot-arg dadawifi_solrddm=1 (no restart then).
edit src/nw_wifi.c "$PY_HEAD
sub('  for (int p = 1; p <= 4; p++) ring_state(ab, p);\n',
    '  for (int p = 1; p <= 4; p++) ring_state(ab, p);\n'
    '  { extern int hakios_dada_wifi_sol_crash(void); if (hakios_dada_wifi_sol_crash()) { g_wmi_stuck = 3; return; } }\t/* tools/mk-ath12k.sh 29 */\n')$PY_TAIL"

# 11o. (2026-11-10) boot-arg nw_scan_wait_ms (hakios_dada_wifi_scan_wait, default 0): the first scan after a start or a restart
#      held that long. Every firmware death so far (the chip's SOL line falling) came ~700 ms after the firmware started, within ms
#      of the first scan's vdev create: the radio work, or the time (something of the chip's own)?
edit src/nw_sta.c "$PY_HEAD
sub('void nw_sta_run(void) {\n  int kind; lock(); kind = g_req.kind; g_req.kind = REQ_NONE; unlock();\n',
    'int hakios_dada_wifi_scan_wait(void);\n'
    'static u64 g_scan_hold;   /* 11o */\n'
    'void nw_sta_run(void) {\n  int kind; lock(); kind = g_req.kind; g_req.kind = REQ_NONE; unlock();\n'
    '  if (kind == REQ_SCAN && g_scan_hold && lx_now_ms() < g_scan_hold) { lock(); if (g_req.kind == REQ_NONE) g_req.kind = REQ_SCAN; unlock(); kind = REQ_NONE; }\n'
    '  else if (kind == REQ_SCAN && g_scan_hold) { g_scan_hold = 0; lx_log(6, \\\"wifi: the held scan starts (11o)\\\"); }\n')
sub('  g_req.kind = REQ_SCAN; g_scan_directed = 0; }   /* the first scan starts by itself */\n',
    '  g_req.kind = REQ_SCAN; g_scan_directed = 0;   /* the first scan starts by itself */\n'
    '  if (hakios_dada_wifi_scan_wait() > 0) { g_scan_hold = lx_now_ms() + hakios_dada_wifi_scan_wait(); lx_log(6, \\\"wifi: the first scan held %d ms (11o)\\\", hakios_dada_wifi_scan_wait()); } }\n')
sub('  g_req.kind = REQ_SCAN; g_scan_directed = 0;\n  lx_log(6, \\\"wifi: firmware restarted',
    '  g_req.kind = REQ_SCAN; g_scan_directed = 0;\n  if (hakios_dada_wifi_scan_wait() > 0) g_scan_hold = lx_now_ms() + hakios_dada_wifi_scan_wait();   /* 11o */\n  lx_log(6, \\\"wifi: firmware restarted')$PY_TAIL"
# 11p. (2026-11-10) the PCSS recovery status Android sends after the firmware's init-done (QMI 0x0055, boot-arg nw_pcss):
#      tools/snippets/11p-pcss.c, sent in mission mode before the MAC address.
edit ath12k-src/qmi.c "$PY_HEAD
sub('void ath12k_qmi_firmware_stop(struct ath12k_base *ab)\n', open('$HERE/snippets/11p-pcss.c').read() + 'void ath12k_qmi_firmware_stop(struct ath12k_base *ab)\n')
sub('\tif (mode == 0)\t/* MISSION */\n\t\tnw_qmi_mac_send(ab);', '\tif (mode == 0)\t/* MISSION */\n\t\tnw_qmi_pcss_send(ab);\t/* 11p */\n\tif (mode == 0)\t/* MISSION */\n\t\tnw_qmi_mac_send(ab);')$PY_TAIL"
# 11q. (2026-11-10) boot-arg nw_pinres=1: the indication register asks for the "pin connect result" indication, as Android's cnss2.
# 11r. (2026-11-10) boot-arg nw_recbc=1: a restart zeroes the firmware's host memory segments and redoes the calibration
#      (tools/snippets/11r-recbc.c).
edit ath12k-src/qmi.c "$PY_HEAD
sub('\treq->pin_connect_result_enable_valid = 0;\n\treq->pin_connect_result_enable = 0;',
    '\t{ extern int hakios_dada_wifi_pinres(void); req->pin_connect_result_enable_valid = req->pin_connect_result_enable = hakios_dada_wifi_pinres() ? 1 : 0; }\t/* 11q */')
old = 'int ath12k_qmi_host_cap_send(struct ath12k_base *ab)\n{\n\tstruct qmi_wlanfw_host_cap_req_msg_v01 req = {};\n\tstruct qmi_wlanfw_host_cap_resp_msg_v01 resp = {};\n\tstruct qmi_txn txn;\n\tint ret = 0;\n'
sub(old, old + open('$HERE/snippets/11r-recbc.c').read())
sub('static bool nw_cbc_tried;\n', 'static bool nw_cbc_tried;\nint nw_recbc_pending;\t/* 11r */\n')
old = '\t\t\tif (test_bit(ATH12K_FLAG_QMI_FW_READY_COMPLETE, &ab->dev_flags)) {'
sub(old, '\t\t\tif (nw_recbc_pending) { nw_recbc_pending = 0; if (nw_cbc(ab)) break; }\t/* 11r */\n' + old)$PY_TAIL"
# 11n (call). crash_look() at the first wedge, once the stuck handler of steps 12/29 exists.
edit src/nw_wifi.c "$PY_HEAD
sub('  ddr_check(ab);\n', '  ddr_check(ab);\n  if (g_restarts == 0) crash_look(ab);   /* 11n */\n')$PY_TAIL"

# 11s. (2026-11-10) the firmware's own log: the WMI diag events (ath12k only traces them) go to hakios.nw.c's ring
#      (hakios_dada_wifi_diag), dumped as hex at a SOL fall and at the stuck detector; decoded offline with Android's
#      peach/Data20.msc (work/wifi-scripts/diag-decode.py).
edit ath12k-src/wmi.c "$PY_HEAD
sub('\ttrace_ath12k_wmi_diag(ab, skb->data, skb->len);\n',
    '\t{ extern void hakios_dada_wifi_diag(const void *, u32); hakios_dada_wifi_diag(skb->data, skb->len); }\t/* 11s */\n')$PY_TAIL"
edit src/nw_wifi.c "$PY_HEAD
old = 'static void wmi_stuck(void) {\n  if (g_wmi_stuck != 1 || !g_hw) return;\n  g_wmi_stuck = 2;\n'
sub(old, old + '  { extern void hakios_dada_wifi_diag_dump(void); hakios_dada_wifi_diag_dump(); }   /* 11s */\n')$PY_TAIL"

# 11t. (2026-11-10) boot-arg nw_imps=0: WMI pdev param IDLE_PS_CONFIG = 0 sent before the HTT ring setup
#      (tools/snippets/11t-imps.c, in ath12k_core_pdev_create before ath12k_dp_pdev_alloc). Use with nw_noidleps=1.
edit ath12k-src/core.c "$PY_HEAD
old = '\tret = ath12k_dp_pdev_alloc(ab);\n'
sub(old, open('$HERE/snippets/11t-imps.c').read() + old)$PY_TAIL"

# 11u. (2026-11-10) boot-arg nw_nmmodem=3: the host capability's nm_modem = "internal sleep clock" ONLY (no "not a
#      Qualcomm platform", no PCIe global reset): the firmware's sleep timers on its own clock instead of the PMIC's.
edit ath12k-src/qmi.c "$PY_HEAD
old = '\tret = ath12k_host_cap_parse_mlo(ab, &req);\n'
sub(old, '\t{ extern int hakios_dada_wifi_nm_modem(void); if (hakios_dada_wifi_nm_modem() == 3) { req.nm_modem_valid = 1; req.nm_modem = SLEEP_CLOCK_SELECT_INTERNAL_BIT; } }\t/* 11u */\n' + old)$PY_TAIL"

# 11v. (2026-11-11) boot-arg nw_ps=1: station power save set up after the keys as Android's cld3 does (STA PS params
#      4=0, 6=1, 3=200 ms, 12=0, then WMI_STA_PS_MODE enabled), through mac80211's BSS_CHANGED_PS.
edit src/nw_sta.c "$PY_HEAD
sub('  lx_log(6, \\\"wifi: connected\\\"); connect_done(NW_RES_OK); }\n',
    '  { extern int hakios_dada_wifi_ps(void);   /* 11v */\n'
    '    if (hakios_dada_wifi_ps() > 0) { g_vif->cfg.ps = true; g_hw->conf.dynamic_ps_timeout = 200;\n'
    '      g_ops->link_info_changed(g_hw, g_vif, &g_vif->bss_conf, BSS_CHANGED_PS); lx_log(6, \\\"wifi: station power save on (11v)\\\"); } }\n'
    '  lx_log(6, \\\"wifi: connected\\\"); connect_done(NW_RES_OK); }\n')$PY_TAIL"
edit ath12k-src/mac.c "$PY_HEAD
old = '\t\tpsmode = WMI_STA_PS_MODE_ENABLED;\n\t\tparam = WMI_STA_PS_PARAM_INACTIVITY_TIME;\n'
sub(old, '\t\tath12k_wmi_set_sta_ps_param(ar, arvif->vdev_id, 4, 0);\t/* 11v: as cld3 */\n'
    '\t\tath12k_wmi_set_sta_ps_param(ar, arvif->vdev_id, 6, 1);\n'
    '\t\tath12k_wmi_set_sta_ps_param(ar, arvif->vdev_id, 12, 0);\n' + old)$PY_TAIL"

# 11w. (2026-11-11) boot-args nw_txpwr=N (dBm cap on the pdev TX power limits, from the vdev's creation on) and nw_dpd=0
#      (WMI_PDEV_PARAM_DPD_ENABLE 0): does the firmware live when the radio never transmits at power?
edit ath12k-src/mac.c "$PY_HEAD
old = '\tif (txpower == -1)\n\t\treturn 0;\n\n\t/* txpwr is set as 2 units per dBm in FW*/\n'
sub(old, '\t{\t/* 11w */\n'
    '\t\textern int hakios_dada_wifi_txpwr(void); extern int hakios_dada_wifi_dpd(void);\n'
    '\t\tint cap = hakios_dada_wifi_txpwr();\n'
    '\n'
    '\t\tif (!hakios_dada_wifi_dpd()) {\n'
    '\t\t\tret = ath12k_wmi_pdev_set_param(ar, WMI_PDEV_PARAM_DPD_ENABLE, 0, ar->pdev->pdev_id);\n'
    '\t\t\tath12k_info(ar->ab, \\\"11w: DPD off sent: %d\\\\n\\\", ret);\n'
    '\t\t}\n'
    '\t\tif (cap > 0 && (txpower == -1 || txpower > cap)) {\n'
    '\t\t\tath12k_info(ar->ab, \\\"11w: tx power %d capped at %d dBm\\\\n\\\", txpower, cap);\n'
    '\t\t\ttxpower = cap;\n'
    '\t\t}\n'
    '\t}\n' + old)$PY_TAIL"

# 11x. (2026-11-11) boot-arg nw_m2_hold=N ms: handshake message 1 left unanswered for N ms (the AP repeats it), so that
#      the host's first data-path transmission (message 2) comes N ms after the association.
edit src/nw_sta.c "$PY_HEAD
old = '    memcpy(C.anonce, k->nonce, 32); make_nonce(C.snonce); derive_ptk();'
sub(old, '    { extern int hakios_dada_wifi_m2_hold(void); static u64 m1_at; int hold = hakios_dada_wifi_m2_hold(); u64 now = lx_now_ms();   /* 11x */\n'
    '      if (hold > 0) { if (!m1_at || now - m1_at > 15000) m1_at = now;\n'
    '        if (now - m1_at < (u64)hold) { lx_log(6, \\\"wifi: handshake message 1 left unanswered (11x, %d ms hold)\\\", hold); return; }\n'
    '        lx_log(6, \\\"wifi: handshake message 1 answered %u ms after the first (11x)\\\", (unsigned)(now - m1_at)); m1_at = 0; } }\n' + old)$PY_TAIL"

# 11y. (2026-11-11) boot-arg nw_eapol_eth=1: the handshake's frames as Ethernet frames (as cld3), not through ath12k's
#      RAW/TO_FW path for 802.11 frames on an Ethernet-offload interface.
edit src/nw_sta.c "$PY_HEAD
old = 'static void send_eapol(const struct eapol_key *k, unsigned total) {\n  struct sk_buff *skb = new_frame(total + 64); if (!skb) return;\n'
sub(old, 'int hakios_dada_wifi_eapol_eth(void);\n'
    'static void send_eapol(const struct eapol_key *k, unsigned total) {\n'
    '  if (hakios_dada_wifi_eapol_eth() && !hakios_dada_wifi_nwifi()) {   /* 11y */\n'
    '    struct sk_buff *e = new_frame(total + 14); if (!e) return;\n'
    '    u8 *eh = skb_put(e, 14); memcpy(eh, C.ap.bssid, 6); memcpy(eh + 6, g_vif->addr, 6); eh[12] = 0x88; eh[13] = 0x8e;\n'
    '    skb_put_data(e, k, total); e->protocol = cpu_to_be16(ETH_P_PAE); e->priority = 6;\n'
    '    struct ieee80211_tx_info *ei = IEEE80211_SKB_CB(e); memset(ei, 0, sizeof *ei);\n'
    '    ei->control.vif = g_vif; ei->flags = IEEE80211_TX_CTL_HW_80211_ENCAP; ei->control.hw_key = C.ptk_key;\n'
    '    struct ieee80211_tx_control ectl = { .sta = C.sta };\n'
    '    C.last_tx = lx_now_ms(); g_ops->tx(g_hw, &ectl, e); lx_log(6, \\\"wifi: handshake frame sent as Ethernet (11y), %u bytes\\\", total + 14); return; }\n'
    '  struct sk_buff *skb = new_frame(total + 64); if (!skb) return;\n')$PY_TAIL"

# 11z. (2026-11-11) boot-args nw_key_hold=N ms (keys installed no sooner than N ms after message 4) and nw_key_stats=0
#      (no HTT stats request before the key install).
edit src/nw_sta.c "$PY_HEAD
sub('    if (C.hs_stage == 3 && (C.m4_done || now - C.m4_at >= 300)) {\n',
    '    extern int hakios_dada_wifi_key_hold(void); extern int hakios_dada_wifi_key_stats(void);   /* 11z */\n'
    '    if (C.hs_stage == 3 && (C.m4_done || now - C.m4_at >= 300) && now - C.m4_at >= (u64)hakios_dada_wifi_key_hold()) {\n')
sub('      nw_wifi_htt_stats(8); install_keys(); break; }\n',
    '      if (hakios_dada_wifi_key_hold() > 0) lx_log(6, \\\"wifi: keys held %u ms after message 4 (11z)\\\", (unsigned)(now - C.m4_at));\n'
    '      if (hakios_dada_wifi_key_stats()) nw_wifi_htt_stats(8);\n'
    '      install_keys(); break; }\n')$PY_TAIL"

# 12a. (2026-11-11) boot-arg nw_fixrate=N: WMI_VDEV_PARAM_FIXED_RATE N on every vdev (3 = OFDM 6 Mbit/s).
edit ath12k-src/mac.c "$PY_HEAD
old = '\tif (txpower == -1)\n\t\treturn 0;\n\n\t/* txpwr is set as 2 units per dBm in FW*/\n'
sub(old, '\t{\t/* 12a */\n'
    '\t\textern int hakios_dada_wifi_fixrate(void);\n'
    '\t\tint fr = hakios_dada_wifi_fixrate();\n'
    '\n'
    '\t\tif (fr >= 0) {\n'
    '\t\t\tlist_for_each_entry(arvif, &ar->arvifs, list) {\n'
    '\t\t\t\tret = ath12k_wmi_vdev_set_param_cmd(ar, arvif->vdev_id, WMI_VDEV_PARAM_FIXED_RATE, fr);\n'
    '\t\t\t\tath12k_info(ar->ab, \\\"12a: vdev %d fixed rate 0x%x: %d\\\\n\\\", arvif->vdev_id, fr, ret);\n'
    '\t\t\t}\n'
    '\t\t}\n'
    '\t}\n' + old)$PY_TAIL"

# 12b. (2026-11-12) boot-arg nw_iova=N (127): TX payloads aligned to N + 1 bytes as for the WCN7850 (iova_mask).
edit src/nw_sta.c "$PY_HEAD
sub('alloc_skb(64 + body + 32, 0)', 'alloc_skb(64 + body + 32 + 128, 0)')
sub('skb_reserve(skb, 32); return skb; }', 'skb_reserve(skb, 32 + 128); return skb; }   /* 12b: room for the 128-byte alignment */')$PY_TAIL"
edit ath12k-src/wifi7/dp_tx.c "$PY_HEAD
sub('\tu32 iova_mask = dp->hw_params->iova_mask;\n',
    '\tu32 iova_mask = dp->hw_params->iova_mask | ({ extern int hakios_dada_wifi_iova(void); (u32)hakios_dada_wifi_iova(); });\t/* 12b */\n')$PY_TAIL"
edit ath12k-src/dp_tx.c "$PY_HEAD
sub('\tu32 iova_mask = dp->hw_params->iova_mask;\n',
    '\tu32 iova_mask = dp->hw_params->iova_mask | ({ extern int hakios_dada_wifi_iova(void); (u32)hakios_dada_wifi_iova(); });\t/* 12b */\n')$PY_TAIL"

# 12c. (2026-11-12) boot-arg nw_m80211=N: iOS's frames as mac80211 gives them (bit 0: the AP's sta always; bit 1: queue 2).
edit src/nw_sta.c "$PY_HEAD
sub('  struct ieee80211_tx_control ctl = { .sta = is_multicast_ether_addr(e) ? 0 : C.sta };\n',
    '  extern int hakios_dada_wifi_m80211(void); int m8 = hakios_dada_wifi_m80211();   /* 12c */\n'
    '  struct ieee80211_tx_control ctl = { .sta = (m8 & 1) || !is_multicast_ether_addr(e) ? C.sta : 0 };\n'
    '  if (m8 & 2) skb_set_queue_mapping(skb, 2);\n')$PY_TAIL"

# 12d. (2026-11-12) boot-arg nw_noreoq=1: no receive reorder queues for the peer (all frames take the exception path).
edit ath12k-src/dp_rx.c "$PY_HEAD
sub('\tdma_addr_t paddr_aligned;\n\tint ret;\n\n\tspin_lock_bh(&dp->dp_lock);\n',
    '\tdma_addr_t paddr_aligned;\n\tint ret;\n\n\t{ extern int hakios_dada_wifi_noreoq(void);   /* 12d */\n\t  if (hakios_dada_wifi_noreoq()) { if (tid == 0) ath12k_info(ab, \"12d: no rx reorder queues (nw_noreoq)\\\\n\"); return 0; } }\n\n\tspin_lock_bh(&dp->dp_lock);\n')$PY_TAIL"

# 12e. (2026-11-12) boot-arg nw_caps=N: the association request's capabilities (1 no VHT, 2 legacy only, 4 one stream, 8 no beamforming bits).
edit src/nw_sta.c "$PY_HEAD
sub('  struct ieee80211_supported_band *sb = g_hw ? g_hw->wiphy->bands[band] : 0; if (!sb) return;\n',
    '  struct ieee80211_supported_band *sb = g_hw ? g_hw->wiphy->bands[band] : 0; if (!sb) return;\n'
    '  extern int hakios_dada_wifi_caps(void); const int nwcaps = hakios_dada_wifi_caps();   /* 12e */\n'
    '  if (nwcaps) lx_log(6, \'wifi: 12e: capabilities limited (nw_caps=%d)\', nwcaps);\n'.replace(chr(39), chr(34)))
sub('  if (sb->ht_cap.ht_supported) {\n    struct ieee80211_ht_cap cap; memset(&cap, 0, sizeof cap);\n',
    '  if (sb->ht_cap.ht_supported && !(nwcaps & 2)) {\n    struct ieee80211_ht_cap cap; memset(&cap, 0, sizeof cap);\n')
sub('    memcpy(&cap.mcs, &sb->ht_cap.mcs, sizeof cap.mcs);\n',
    '    memcpy(&cap.mcs, &sb->ht_cap.mcs, sizeof cap.mcs);\n'
    '    if (nwcaps & 4) { cap.mcs.rx_mask[1] = 0; cap.mcs.rx_mask[2] = 0; cap.mcs.rx_mask[3] = 0; }\n')
sub('  if (sb->vht_cap.vht_supported && band != NL80211_BAND_2GHZ) {\n',
    '  if (sb->vht_cap.vht_supported && band != NL80211_BAND_2GHZ && !(nwcaps & 3)) {\n')
sub('    memcpy(&cap.supp_mcs, &sb->vht_cap.vht_mcs, sizeof cap.supp_mcs);\n',
    '    memcpy(&cap.supp_mcs, &sb->vht_cap.vht_mcs, sizeof cap.supp_mcs);\n'
    '    if (nwcaps & 4) { cap.supp_mcs.rx_mcs_map |= cpu_to_le16(0xfffc); cap.supp_mcs.tx_mcs_map |= cpu_to_le16(0xfffc); }\n'
    '    if (nwcaps & 8) cap.vht_cap_info &= ~cpu_to_le32(IEEE80211_VHT_CAP_SU_BEAMFORMER_CAPABLE | IEEE80211_VHT_CAP_SU_BEAMFORMEE_CAPABLE |\n'
    '        IEEE80211_VHT_CAP_MU_BEAMFORMER_CAPABLE | IEEE80211_VHT_CAP_MU_BEAMFORMEE_CAPABLE | IEEE80211_VHT_CAP_BEAMFORMEE_STS_MASK |\n'
    '        IEEE80211_VHT_CAP_SOUNDING_DIMENSIONS_MASK);\n')
sub('  sta->deflink.rx_nss = nss ? nss : 1;\n',
    '  { extern int hakios_dada_wifi_caps(void); if ((hakios_dada_wifi_caps() & 4) && nss > 1) nss = 1; }   /* 12e */\n'
    '  sta->deflink.rx_nss = nss ? nss : 1;\n')$PY_TAIL"

# 12f. (2026-11-12) boot-arg nw_chain=N: the TX and RX chain masks set to N at start (1 = chain 0 only).
edit ath12k-src/mac.c "$PY_HEAD
sub('__ath12k_set_antenna(ar, ar->cfg_tx_chainmask, ar->cfg_rx_chainmask);',
    '{ extern int hakios_dada_wifi_chain(void); int nwc = hakios_dada_wifi_chain();   /* 12f */\n'
    '\t  if (nwc > 0) { ath12k_info(ar->ab, \"12f: chain masks %d (nw_chain), were tx %u rx %u\\\\n\", nwc, ar->cfg_tx_chainmask, ar->cfg_rx_chainmask);\n'
    '\t                 ar->cfg_tx_chainmask = nwc; ar->cfg_rx_chainmask = nwc; } }\n'
    '\t__ath12k_set_antenna(ar, ar->cfg_tx_chainmask, ar->cfg_rx_chainmask);')$PY_TAIL"

# 13a. (2026-11-25) boot-arg nw_mac=N: the values cfg80211 / mac80211 give ath12k and the stand-ins left at zero (work/agents-1125/
#      r3-wifi/add-step-13a.py): 1 regulatory power, 2 RTS threshold, 4 listen interval, 8 WMM element, 16 no TXBF, 32 big RX rings.
edit src/nw_mac80211.c "$PY_HEAD
sub('static struct ieee80211_hw *g_hw;\n',
    'static struct ieee80211_hw *g_hw;\n'
    'int hakios_dada_wifi_mac(void); int hakios_dada_wifi_regpw(void);   /* 13a */\n')
sub('  g_hw = hw; g_ops = ops; return hw; }\n',
    '  if (hakios_dada_wifi_mac() & 2) { w->rts_threshold = (u32)-1; w->frag_threshold = (u32)-1; w->retry_short = 7; w->retry_long = 4;\n'
    '    hw->conf.short_frame_max_tx_count = 7; hw->conf.long_frame_max_tx_count = 4; }   /* 13a */\n'
    '  g_hw = hw; g_ops = ops; return hw; }\n'
    '/* 13a: a channel nobody gave a regulatory power: the cap, 14 dBm above 5735 MHz; 5260-5720 listened to only (radar) */\n'
    'void nw_wifi_chan_defaults(struct wiphy *w) {\n'
    '  int cap = hakios_dada_wifi_regpw(); if (!(hakios_dada_wifi_mac() & 1) || !w) return;\n'
    '  for (int b = 0; b < NUM_NL80211_BANDS; b++) { struct ieee80211_supported_band *sb = w->bands[b]; if (!sb) continue;\n'
    '    for (int i = 0; i < sb->n_channels; i++) { struct ieee80211_channel *c = &sb->channels[i]; if (c->max_reg_power) continue;\n'
    '      c->max_reg_power = c->center_freq >= 5735 && c->center_freq < 5925 && cap > 14 ? 14 : cap;\n'
    '      if (c->center_freq >= 5260 && c->center_freq <= 5720) c->flags |= IEEE80211_CHAN_RADAR | IEEE80211_CHAN_NO_IR; } } }\n')
sub('  lx_log(6, \"wifi: hardware registered, %d channels\", nch);\n',
    '  lx_log(6, \"wifi: hardware registered, %d channels\", nch);\n'
    '  if (hakios_dada_wifi_mac() & 4) hw->conf.listen_interval = hw->max_listen_interval ? hw->max_listen_interval : 1;   /* 13a */\n')
sub('int regulatory_set_wiphy_regd(struct wiphy *w, struct ieee80211_regdomain *rd) { (void)w; (void)rd; return 0; }\n',
    'int regulatory_set_wiphy_regd(struct wiphy *w, struct ieee80211_regdomain *rd) {   /* 13a: the rules applied, as reg.c handle_channel */\n'
    '  int cap = hakios_dada_wifi_regpw(), set = 0; if (!(hakios_dada_wifi_mac() & 1) || !w || !rd) return 0;\n'
    '  for (int b = 0; b < NUM_NL80211_BANDS; b++) { struct ieee80211_supported_band *sb = w->bands[b]; if (!sb) continue;\n'
    '    for (int i = 0; i < sb->n_channels; i++) { struct ieee80211_channel *c = &sb->channels[i]; u32 khz = c->center_freq * 1000;\n'
    '      for (u32 r = 0; r < rd->n_reg_rules; r++) { const struct ieee80211_reg_rule *q = &rd->reg_rules[r];\n'
    '        if (khz < q->freq_range.start_freq_khz + 10000 || khz + 10000 > q->freq_range.end_freq_khz) continue;\n'
    '        int dbm = (int)(q->power_rule.max_eirp / 100); if (dbm > cap) dbm = cap; if (dbm < 1) break;\n'
    '        c->max_reg_power = dbm; set++;\n'
    '        if (q->flags & NL80211_RRF_NO_IR) c->flags |= IEEE80211_CHAN_NO_IR;\n'
    '        if (q->flags & NL80211_RRF_DFS) c->flags |= IEEE80211_CHAN_RADAR | IEEE80211_CHAN_NO_IR;\n'
    '        break; } } }\n'
    '  lx_log(6, \"wifi: 13a: regulatory %c%c, %u rules: %d channels given a power (at most %d dBm)\", rd->alpha2[0] ? rd->alpha2[0] : 0x3f,\n'
    '         rd->alpha2[1] ? rd->alpha2[1] : 0x3f, rd->n_reg_rules, set, cap);\n'
    '  nw_wifi_chan_defaults(w); return 0; }\n')$PY_TAIL"
edit src/nw_sta.c "$PY_HEAD
sub('b[2] = 10; b[3] = 0;                   /* listen interval 10 */\n',
    'b[2] = 10; b[3] = 0;                   /* listen interval 10 */\n'
    '  if (hakios_dada_wifi_mac() & 4) b[2] = g_hw->conf.listen_interval ? g_hw->conf.listen_interval : 1;   /* 13a */\n')
sub('  if (g_vht_ie_len) skb_put_data(skb, g_vht_ie, g_vht_ie_len);\n  tx_frame(skb); }\n',
    '  if (g_vht_ie_len) skb_put_data(skb, g_vht_ie, g_vht_ie_len);\n'
    '  if ((hakios_dada_wifi_mac() & 8) && g_ht_ie_len) {   /* 13a: WMM information (mac80211 puts it in for every QoS access point) */\n'
    '    static const u8 wmm[] = { WLAN_EID_VENDOR_SPECIFIC, 7, 0x00, 0x50, 0xf2, 2, 0, 1, 0 };\n'
    '    skb_put_data(skb, wmm, sizeof wmm); }\n'
    '  tx_frame(skb); }\n')
sub('static void tx_frame(struct sk_buff *skb);\n',
    'static void tx_frame(struct sk_buff *skb);\n'
    'int hakios_dada_wifi_mac(void); int hakios_dada_wifi_regpw(void); void nw_wifi_chan_defaults(struct wiphy *w);   /* 13a */\n')
sub('  struct ieee80211_channel *ch = chan_for(C.ap.freq); if (!ch) return -ENODEV;\n',
    '  struct ieee80211_channel *ch = chan_for(C.ap.freq); if (!ch) return -ENODEV;\n'
    '  nw_wifi_chan_defaults(g_hw->wiphy);\n'
    '  lx_log(4, \"wifi: 13a: nw_mac %d: channel %u MHz: regulatory power %d dBm, flags %#x; RTS threshold %d; listen interval %d; WMM element %s\",\n'
    '         hakios_dada_wifi_mac(), ch->center_freq, ch->max_reg_power, ch->flags, (int)g_hw->wiphy->rts_threshold, g_hw->conf.listen_interval,\n'
    '         (hakios_dada_wifi_mac() & 8) && g_ht_ie_len ? \"yes\" : \"no\");\n')
sub('static void do_scan(const u8 *ssid, u8 len) {\n',
    'static void do_scan(const u8 *ssid, u8 len) {\n  if (g_hw) nw_wifi_chan_defaults(g_hw->wiphy);   /* 13a */\n')$PY_TAIL"
edit ath12k-src/dp.h "$PY_HEAD
sub('#define DP_RXDMA_BUF_RING_SIZE\t\t512',
    'int hakios_dada_wifi_mac(void);\n#define DP_RXDMA_BUF_RING_SIZE\t\t((hakios_dada_wifi_mac() & 32) ? 4096 : 512)\t/* 13a */')
sub('#define DP_RX_MAC_BUF_RING_SIZE\t\t128', '#define DP_RX_MAC_BUF_RING_SIZE\t\t((hakios_dada_wifi_mac() & 32) ? 2048 : 128)')$PY_TAIL"
edit ath12k-src/wmi.c "$PY_HEAD
i = s.index('int ath12k_wmi_vdev_set_param_cmd('); j = s.index('{', i) + 1
s = s[:j] + '\n\t{ extern int hakios_dada_wifi_mac(void); if ((hakios_dada_wifi_mac() & 16) && param_id == WMI_VDEV_PARAM_TXBF) param_value = 0; }\t/* 13a */\n' + s[j:]$PY_TAIL"

# 12g. (2026-11-24 wifi-2, 2026-11-27 Wi-Fi agent: nw_bw=4) boot-args nw_hostcap=N (host capability extras as Android) and
#      nw_bw=2|3|4 (MHI bandwidth scaling enabled; requests answered done / refused / the link changed by the kernel, then done)
src12g=$(readlink gen/ath12k-src/qmi.c || true); [ -n "$src12g" ] && { rm gen/ath12k-src/qmi.c; cp "$src12g" gen/ath12k-src/qmi.c; }
cat > gen/12G_ath12k_src_qmi_c.py <<'12G_ath12k_src_qmi_c'
import sys
p = sys.argv[1]; s = open(p).read()
o = '\t\t.data_type\t= QMI_STRUCT,\n\t\t.elem_len\t= QMI_WLANFW_MAX_HOST_DDR_RANGE_SIZE_V01,\n\t\t.elem_size\t= sizeof(struct qmi_wlanfw_host_ddr_range),\n\t\t.array_type\t= STATIC_ARRAY,\n\t\t.tlv_type\t= 0x1F,\n'
assert s.count(o) == 1, "%s: 12g mark" % p
s = s.replace(o, '\t\t.data_type\t= QMI_UNSIGNED_8_BYTE,\t/* 12g */\n\t\t.elem_len\t= 2 * QMI_WLANFW_MAX_HOST_DDR_RANGE_SIZE_V01,\n\t\t.elem_size\t= sizeof(u64),\n\t\t.array_type\t= STATIC_ARRAY,\n\t\t.tlv_type\t= 0x1F,\n')
o = '\tret = ath12k_host_cap_parse_mlo(ab, &req);\n'
assert s.count(o) == 1, "%s: 12g mark" % p
s = s.replace(o, '\t{ extern int hakios_dada_wifi_hostcap(void); int hc = hakios_dada_wifi_hostcap();\t/* 12g */\n\t  if (hc & 1) { req.ddr_range_valid = 1; req.ddr_range[0].start = 0x18000000ULL; req.ddr_range[0].size = 0x98010000ULL; }\n\t  if (hc & 2) { req.wake_msi_valid = 1; req.wake_msi = 13; }\n\t  if (hc & 4) { static const char pn[] = "Qualcomm Technologies, Inc. Popsicle based on SM8850"; req.platform_name_valid = 1; memcpy(req.platform_name, pn, sizeof(pn)); }\n\t  if (hc) ath12k_info(ab, "12g: host cap extras %d", hc); }\n\tret = ath12k_host_cap_parse_mlo(ab, &req);\n')
open(p, "w").write(s)
12G_ath12k_src_qmi_c
python3 -I gen/12G_ath12k_src_qmi_c.py gen/ath12k-src/qmi.c
src12g=$(readlink gen/mhi-src/init.c || true); [ -n "$src12g" ] && { rm gen/mhi-src/init.c; cp "$src12g" gen/mhi-src/init.c; }
cat > gen/12G_mhi_src_init_c.py <<'12G_mhi_src_init_c'
import sys
p = sys.argv[1]; s = open(p).read()
o = '\tret = mhi_write_reg_field(mhi_cntrl, base, MHICFG, MHICFG_NER_MASK,\n\t\t\t\t  mhi_cntrl->total_ev_rings);\n'
assert s.count(o) == 1, "%s: 12g mark" % p
s = s.replace(o, '\t{ extern int hakios_dada_wifi_bw(void);\t/* 12g: capability 3 (bandwidth scaling): doorbell 126, enabled, event ring 0 */\n\t  if (hakios_dada_wifi_bw() >= 2) {\n\t\tu32 off = 0, w = 0; int k;\n\t\tmhi_read_reg(mhi_cntrl, base, 0x24, &off);\n\t\tfor (k = 0; k < 16 && off && off != 0xffffffff && off + 8 <= mhi_cntrl->reg_len; k++) {\n\t\t\tif (mhi_read_reg(mhi_cntrl, base, off, &w) || w == 0xffffffff) break;\n\t\t\tif ((w >> 24) == 3) {\n\t\t\t\tmhi_write_reg(mhi_cntrl, base, off + 4, (126u << 25) | (1u << 24));\n\t\t\t\tdev_err(dev, "12g: bandwidth scaling at 0x%x enabled", off); break; }\n\t\t\toff = (w >> 12) & 0xfff; }\n\t\tif (!off || (w >> 24) != 3) dev_err(dev, "12g: no bandwidth-scaling capability"); } }\n\tret = mhi_write_reg_field(mhi_cntrl, base, MHICFG, MHICFG_NER_MASK,\n\t\t\t\t  mhi_cntrl->total_ev_rings);\n')
open(p, "w").write(s)
12G_mhi_src_init_c
python3 -I gen/12G_mhi_src_init_c.py gen/mhi-src/init.c
src12g=$(readlink gen/mhi-src/main.c || true); [ -n "$src12g" ] && { rm gen/mhi-src/main.c; cp "$src12g" gen/mhi-src/main.c; }
cat > gen/12G_mhi_src_main_c.py <<'12G_mhi_src_main_c'
import sys
p = sys.argv[1]; s = open(p).read()
o = '\t\t\tmhi_cntrl->status_cb(mhi_cntrl, MHI_CB_BW_REQ);\n'
assert s.count(o) == 1, "%s: 12g mark" % p
s = s.replace(o, '\t\t\t{ extern int hakios_dada_wifi_bw(void); int nb = hakios_dada_wifi_bw();\t/* 12g: answered */\n\t\t\t  extern void hakios_dada_wifi_bw_req(u32 speed, u32 width, u32 seq, volatile void *doorbell);\t/* 12g, nw_bw=4 */\n\t\t\t  if (nb >= 2) { u32 db = 0, seq = (MHI_TRE_GET_DWORD(local_rp, 0) >> 8) & 0xff;\n\t\t\t\tif (!mhi_read_reg(mhi_cntrl, mhi_cntrl->regs, CHDBOFF, &db) && db + 126 * 8 + 4 <= mhi_cntrl->reg_len) {\n\t\t\t\t\tif (nb >= 4)\n\t\t\t\t\t\thakios_dada_wifi_bw_req(link_info->target_link_speed, link_info->target_link_width, seq,\n\t\t\t\t\t\t    (volatile void *)((u8 __iomem *)mhi_cntrl->regs + db + 126 * 8));\n\t\t\t\t\telse\n\t\t\t\t\t\tmhi_write_reg(mhi_cntrl, mhi_cntrl->regs, db + 126 * 8, ((nb == 3 ? 0xfu : 0u) << 8) | seq);\n\t\t\t\t}\n\t\t\t\tdev_err(dev, "12g: BW_REQ speed %u width %u seq %u %s", link_info->target_link_speed, link_info->target_link_width, seq,\n\t\t\t\t    nb >= 4 ? "to the board (link changed, then answered)" : nb == 3 ? "answered no" : "answered done"); } }\n\t\t\tmhi_cntrl->status_cb(mhi_cntrl, MHI_CB_BW_REQ);\n')
open(p, "w").write(s)
12G_mhi_src_main_c
python3 -I gen/12G_mhi_src_main_c.py gen/mhi-src/main.c

# 13b. (2026-11-28, WI-FI REDO) boot-arg nw_a=MASK: Android's (cld3's) start-up where ath12k differs -- 8 its vdev params at a
#      create, 16 no RX_DECAP_TYPE, 32 its pdev params (tools/ath12k-astart.py says what and why; 1/2/4 are kernel-side) -- and
#      every QMI message both ways to the kernel's start-up record (hakios_dada_wifi_qmi_tx, kept only with nw_wmidump=2 / nw=2)
src13b=$(readlink gen/ath12k-src/mac.c || true); [ -n "$src13b" ] && { rm gen/ath12k-src/mac.c; cp "$src13b" gen/ath12k-src/mac.c; }
mkdir -p gen/qmi-src
cp $L/drivers/soc/qcom/qmi_interface.c gen/qmi-src/qmi_interface.c
python3 -I "$HERE/ath12k-astart.py" gen/ath12k-src/mac.c gen/qmi-src/qmi_interface.c

# 30. A trace of the dispatcher while nw_trace is set (tools/ath12k-cbc.py: from the calibration's OFF on): every timer and
#     queued work it runs, with the time and the function (as an offset from lx_now_ms), to see what runs last before the
#     cold path dies at its random places.
mkdir -p gen/shim/src
cp $W/shim/src/lx_rt.c gen/shim/src/lx_rt.c
edit shim/src/lx_rt.c "$PY_HEAD
sub('volatile uint64_t nw_wifi_where[4];\n',
    'volatile uint64_t nw_wifi_where[4];\nvolatile int nw_trace;\t/* tools/mk-ath12k.sh 30 */\nvolatile int nw_quiet;\t/* 30: no handler is offered a look while set */\n')
sub('  { static u64 last_raise; u64 t = lx_now_ms(); if (t != last_raise) { last_raise = t; lx_irq_raise_all(); } }\n',
    '  { static u64 last_raise; u64 t = lx_now_ms(); if (t != last_raise && !nw_quiet) { last_raise = t; lx_irq_raise_all(); } }\n')
sub('  nw_wifi_where[2] = g_depth; nw_wifi_where[3] = lx_now_ms(); }\n',
    '  nw_wifi_where[2] = g_depth; nw_wifi_where[3] = lx_now_ms();\n'
    '  if (nw_trace && (kind == 2 || kind == 3)) lx_log(6, \"trace %llu ms: %s +%#llx depth %d\", (unsigned long long)lx_now_ms(), kind == 2 ? \"timer\" : \"work\", (unsigned long long)nw_wifi_where[1], g_depth); }\n')$PY_TAIL"

# 31. (2026-12-05) boot-arg nw_radios=N (hakios_dada_wifi_radios, default 1): HTC connects N WMI endpoints (2 = WMI_CONTROL +
#     WMI_CONTROL_MAC1, as the Xiaomi Pad 8 Pro's ath12k with .max_radios = 2 for this chip). The entry's max_radios is raised to 2
#     so that ath12k_wmi_connect allows it; the count itself comes from the boot-arg. HTC splits the credits: use nw_credits >= N.
edit ath12k-src/wifi7/hw.c "$PY_HEAD
sub('\t\t.max_radios = 1,\n\t\t.single_pdev_only = true,\n\t\t.qmi_service_ins_id = ATH12K_QMI_WLFW_SERVICE_INS_ID_V01_WCN7850,\n\t\t.internal_sleep_clock = false,',
    '\t\t.max_radios = 2,\t/* tools/mk-ath12k.sh 31 */\n\t\t.single_pdev_only = true,\n\t\t.qmi_service_ins_id = ATH12K_QMI_WLFW_SERVICE_INS_ID_V01_WCN7850,\n\t\t.internal_sleep_clock = false,')$PY_TAIL"
edit ath12k-src/htc.c "$PY_HEAD
sub('\t\thtc->wmi_ep_count = ab->hw_params->max_radios;\n',
    '\t\t{ extern int hakios_dada_wifi_radios(void); int r31 = hakios_dada_wifi_radios();\t/* tools/mk-ath12k.sh 31 */\n'
    '\t\t  htc->wmi_ep_count = r31 >= 1 && r31 <= ab->hw_params->max_radios ? r31 : 1;\n'
    '\t\t  ath12k_info(ab, \"31: %d WMI endpoint(s)\\\\n\", htc->wmi_ep_count); }\n')$PY_TAIL"

# 32. (2026-12-05) boot-arg nw_dpd=0 (hakios_dada_wifi_dpd, step 11w): WMI_PDEV_PARAM_DPD_ENABLE 0 also at the pdev's start,
#     before any vdev / channel (11w sent it only from the TX-power update, after the channel was up, and PAPRD went on).
edit ath12k-src/mac.c "$PY_HEAD
sub('\tret = ath12k_wmi_pdev_set_param(ar, WMI_PDEV_PARAM_PMF_QOS,\n',
    '\t{ extern int hakios_dada_wifi_dpd(void);\t/* tools/mk-ath12k.sh 32 */\n'
    '\t  if (!hakios_dada_wifi_dpd()) ath12k_info(ab, \"32: DPD (PAPRD) off at the pdev start: %d\\\\n\",\n'
    '\t      ath12k_wmi_pdev_set_param(ar, WMI_PDEV_PARAM_DPD_ENABLE, 0, pdev->pdev_id)); }\n'
    '\tret = ath12k_wmi_pdev_set_param(ar, WMI_PDEV_PARAM_PMF_QOS,\n')$PY_TAIL"

# 33. (2026-12-05) HTT messages into the WMI record (id 0xee000000 | HTT type; hakios.nw.c hakios_dada_wifi_wmi_tx), to compare
#     our data-ring set-up with Android's (logs/android-wmi3/httcap-join.txt). Recorded with nw_wmidump=2 from the start.
edit ath12k-src/htc.c "$PY_HEAD
sub('\tif (eid >= ATH12K_HTC_EP_COUNT) {\n\t\tath12k_warn(ab, \"Invalid endpoint id: %d\\\\n\", eid);\n',
    '\tif (eid < ATH12K_HTC_EP_COUNT && ep->service_id == ATH12K_HTC_SVC_ID_HTT_DATA_MSG && skb->len >= 4) {\t/* tools/mk-ath12k.sh 33 */\n'
    '\t\textern void hakios_dada_wifi_wmi_tx(u32 id, const void *data, u32 len);\n'
    '\t\thakios_dada_wifi_wmi_tx(0xee000000u | skb->data[0], skb->data, skb->len);\n\t}\n'
    '\tif (eid >= ATH12K_HTC_EP_COUNT) {\n\t\tath12k_warn(ab, \"Invalid endpoint id: %d\\\\n\", eid);\n')$PY_TAIL"

# 34. (2026-12-05) Android's pdev params we never sent (boot-arg nw_ilp, hakios.nw.c): 1 = PCIE_HW_ILP (0xca) 1,
#     2 = DISABLE_HW_ASSIST (0xcf) 0, 4 = DATA_STALL_DETECT_ENABLE (0x9b) 1. Sent at the pdev start, before PMF_QOS (after step 32).
edit ath12k-src/mac.c "$PY_HEAD
sub('\tret = ath12k_wmi_pdev_set_param(ar, WMI_PDEV_PARAM_PMF_QOS,',
    '\t{ extern int hakios_dada_wifi_ilp(void); int il = hakios_dada_wifi_ilp();\t/* tools/mk-ath12k.sh 34 */\n'
    '\t  if (il & 1) ath12k_info(ab, \"34: pdev param 0xca (PCIE_HW_ILP) 1: %d\\\\n\", ath12k_wmi_pdev_set_param(ar, 0xca, 1, pdev->pdev_id));\n'
    '\t  if (il & 2) ath12k_info(ab, \"34: pdev param 0xcf (DISABLE_HW_ASSIST) 0: %d\\\\n\", ath12k_wmi_pdev_set_param(ar, 0xcf, 0, pdev->pdev_id));\n'
    '\t  if (il & 4) ath12k_info(ab, \"34: pdev param 0x9b (DATA_STALL_DETECT) 1: %d\\\\n\", ath12k_wmi_pdev_set_param(ar, 0x9b, 1, pdev->pdev_id)); }\n'
    '\tret = ath12k_wmi_pdev_set_param(ar, WMI_PDEV_PARAM_PMF_QOS,')$PY_TAIL"

# 35. (2026-12-05) WMI_INIT resource config: boot-args nw_flag1 / nw_flags2 OR'ed into flag1 / flags2 (hakios.nw.c); Android's
#     flag1 has bit 31 PCIE_GEN_SWITCH_CAPABLITY (+ 9, 10, 19), ours not.
edit ath12k-src/wmi.c "$PY_HEAD
sub('\twmi_cfg->flags2 |= cpu_to_le32(WMI_RSRC_CFG_FLAGS2_CALC_NEXT_DTIM_COUNT_SET);\n',
    '\twmi_cfg->flags2 |= cpu_to_le32(WMI_RSRC_CFG_FLAGS2_CALC_NEXT_DTIM_COUNT_SET);\n'
    '\t{ extern u32 hakios_dada_wifi_flag1(int which);\t/* tools/mk-ath12k.sh 35 */\n'
    '\t  wmi_cfg->flag1 |= cpu_to_le32(hakios_dada_wifi_flag1(0));\n'
    '\t  wmi_cfg->flags2 |= cpu_to_le32(hakios_dada_wifi_flag1(1)); }\n')$PY_TAIL"

# 36. (2026-12-05) our TCL bank registers and first 12 TCL data descriptors in the log, to compare with Android's
#     (logs/android-wmi3/txcap-join.txt).
edit ath12k-src/wifi7/dp_tx.c "$PY_HEAD
sub('\tath12k_wifi7_hal_tx_cmd_desc_setup(ab, hal_tcl_desc, &ti);\n',
    '\tath12k_wifi7_hal_tx_cmd_desc_setup(ab, hal_tcl_desc, &ti);\n'
    '\t{ static int n36; if (n36 < 12) { const u32 *w36 = (const u32 *)hal_tcl_desc; n36++;\t/* tools/mk-ath12k.sh 36 */\n'
    '\t    extern void lx_log(int lvl, const char *fmt, ...);\n'
    '\t    lx_log(6, \"wifi: tcld %d ring %d: w0=%#x w1=%#x w2=%#x w3=%#x w4=%#x w5=%#x w6=%#x w7=%#x\", n36, ti.ring_id,\n'
    '\t           w36[0], w36[1], w36[2], w36[3], w36[4], w36[5], w36[6], w36[7]); } }\n')$PY_TAIL"
edit ath12k-src/hal.c "$PY_HEAD
sub('\tab->hal.ops->tx_configure_bank_register(ab, bank_config, bank_id);\n',
    '\tab->hal.ops->tx_configure_bank_register(ab, bank_config, bank_id);\n'
    '\t{ extern void lx_log(int lvl, const char *fmt, ...);\t/* tools/mk-ath12k.sh 36 */\n'
    '\t  lx_log(6, \"wifi: tcl bank %u config %#x\", bank_id, bank_config); }\n')$PY_TAIL"

# 37. (2026-12-05) raw HTT peer map messages in the log + nw_astidx / nw_asthash overrides (hakios.nw.c), for the TCL
#     search index (ours 0x3f / hash 15, Android 0x10 / 0).
edit ath12k-src/dp_htt.c "$PY_HEAD
sub('\ttype = le32_get_bits(resp->version_msg.version, HTT_T2H_MSG_TYPE);\n',
    '\ttype = le32_get_bits(resp->version_msg.version, HTT_T2H_MSG_TYPE);\n'
    '\tif (type == HTT_T2H_MSG_TYPE_PEER_MAP || type == HTT_T2H_MSG_TYPE_PEER_MAP2 || type == HTT_T2H_MSG_TYPE_PEER_MAP3) {\t/* tools/mk-ath12k.sh 37 */\n'
    '\t\textern void lx_log(int lvl, const char *fmt, ...); const u32 *w37 = (const u32 *)skb->data;\n'
    '\t\t{ extern void hakios_dada_wifi_pmap(u32, u32, u32, u32, u32, u32, u32);\t/* 37b */\n'
    '\t\t  hakios_dada_wifi_pmap(0, type, skb->len, w37[0], w37[1], w37[2], w37[3]);\n'
    '\t\t  if (skb->len >= 24) hakios_dada_wifi_pmap(0, 0xffff, skb->len, w37[4], w37[5], 0, 0); }\n'
    '\t\tlx_log(6, \"wifi: peer map raw type %#x len %u: %#x %#x %#x %#x %#x %#x\", type, skb->len, w37[0], w37[1], w37[2], w37[3],\n'
    '\t\t       skb->len >= 20 ? w37[4] : 0, skb->len >= 24 ? w37[5] : 0);\n\t}\n')$PY_TAIL"
edit ath12k-src/dp_peer.c "$PY_HEAD
sub('\t\tpeer->ast_hash = ast_hash;\n\t\tpeer->hw_peer_id = hw_peer_id;\n',
    '\t\tpeer->ast_hash = ast_hash;\n\t\tpeer->hw_peer_id = hw_peer_id;\n'
    '\t\t{ extern u32 hakios_dada_wifi_ast(int which); u32 ai = hakios_dada_wifi_ast(0), ah = hakios_dada_wifi_ast(1);\t/* mk-ath12k.sh 37 */\n'
    '\t\t  extern void lx_log(int lvl, const char *fmt, ...);\n'
    '\t\t  if (ai) peer->hw_peer_id = ai & 0xffff;\n'
    '\t\t  if (ah) peer->ast_hash = ah & 0xffff;\n'
    '\t\t  { extern void hakios_dada_wifi_pmap(u32, u32, u32, u32, u32, u32, u32);\t/* 37b */\n'
    '\t\t    hakios_dada_wifi_pmap(1, vdev_id, peer_id, peer->hw_peer_id, peer->ast_hash, hw_peer_id, ast_hash); }\n'
    '\t\t  lx_log(6, \"wifi: peer map vdev %u peer id %u: hw_peer_id %u ast_hash %u (map gave %u / %u)\", vdev_id, peer_id,\n'
    '\t\t         peer->hw_peer_id, peer->ast_hash, hw_peer_id, ast_hash); }\n')$PY_TAIL"

# 38. (2026-12-05) boot-args nw_tclmeta / nw_tclbank (hakios.nw.c): non-zero replaces the TCL data descriptors' metadata /
#     the TCL bank register value (Android: 0x401 / 0x40204; ours 0x1 / 0x4a02).
edit ath12k-src/wifi7/dp_tx.c "$PY_HEAD
sub('\tti.meta_data_flags = dp_link_vif->tcl_metadata;\n',
    '\tti.meta_data_flags = dp_link_vif->tcl_metadata;\n'
    '\t{ extern u32 hakios_dada_wifi_tcl(int which); u32 m38 = hakios_dada_wifi_tcl(0);\t/* tools/mk-ath12k.sh 38 */\n'
    '\t  if (m38) ti.meta_data_flags = m38; }\n')$PY_TAIL"
edit ath12k-src/hal.c "$PY_HEAD
sub('void ath12k_hal_tx_configure_bank_register(struct ath12k_base *ab,\n\t\t\t\t\t   u32 bank_config, u8 bank_id)\n{\n',
    'void ath12k_hal_tx_configure_bank_register(struct ath12k_base *ab,\n\t\t\t\t\t   u32 bank_config, u8 bank_id)\n{\n'
    '\t{ extern u32 hakios_dada_wifi_tcl(int which); u32 b38 = hakios_dada_wifi_tcl(1);\t/* tools/mk-ath12k.sh 38 */\n'
    '\t  if (b38) bank_config = b38; }\n')$PY_TAIL"

# 39. (2026-12-05) nw_wifi_reg_read(off): a chip register by its BAR offset (ath12k_pci_read32, window handled), for hakios.nw.c's
#     nw_regwatch (the UMAC registers of fw-api hw/peach; work/wifi-1204/build-regwatch.sh).
edit src/nw_wifi.c "$PY_HEAD
sub('void nw_wifi_ring_state(char *b, int n) {\n',
    'uint32_t nw_wifi_reg_read(uint32_t off) {   /* tools/mk-ath12k.sh 39 */\n'
    '  if (!g_hw) return 0xdead0000u;\n'
    '  struct ath12k *ar = ath12k_ah_to_ar(g_hw->priv, 0);\n'
    '  return ath12k_pci_read32(ar->ab, off); }\n'
    'void nw_wifi_ring_state(char *b, int n) {\n')$PY_TAIL"

# 40. (2026-12-05) boot-arg nw_dbglog=1/2/3: the firmware's debug log levels (WMI_DBGLOG_CFG_CMDID; Android's cld3 ini levels,
#     + transmit/PHY modules verbose, or all verbose). Sender in wmi.c, call before the HTT ring setup (as 11t). work/wifi-1204/build-dbglog.sh
edit ath12k-src/wmi.c "$PY_HEAD
sub('int ath12k_wmi_pdev_set_ps_mode(struct ath12k *ar, int vdev_id, u32 enable)\n',
    'int ath12k_wmi_dbglog_cfg40(struct ath12k *ar, u32 param, u32 value)\t/* tools/mk-ath12k.sh 40 */\n'
    '{\n'
    '\tstruct ath12k_wmi_pdev *wmi = ar->wmi;\n'
    '\tstruct sk_buff *skb = ath12k_wmi_alloc_skb(wmi->wmi_ab, 4 * sizeof(__le32) + 16 * sizeof(__le32));\n'
    '\t__le32 *cmd;\n'
    '\tint ret;\n'
    '\n'
    '\tif (!skb)\n'
    '\t\treturn -ENOMEM;\n'
    '\tcmd = (__le32 *)skb->data;\n'
    '\tcmd[0] = ath12k_wmi_tlv_cmd_hdr(WMI_TAG_DEBUG_LOG_CONFIG_CMD, 3 * sizeof(__le32));\n'
    '\tcmd[1] = cpu_to_le32(param);\n'
    '\tcmd[2] = cpu_to_le32(value);\n'
    '\tcmd[3] = ath12k_wmi_tlv_hdr(WMI_TAG_ARRAY_UINT32, 16 * sizeof(__le32));\n'
    '\tfor (int i = 0; i < 16; i++)\n'
    '\t\tcmd[4 + i] = 0;\n'
    '\tret = ath12k_wmi_cmd_send(wmi, skb, WMI_DBGLOG_CFG_CMDID);\n'
    '\tif (ret)\n'
    '\t\tdev_kfree_skb(skb);\n'
    '\treturn ret;\n'
    '}\n'
    '\n'
    'int ath12k_wmi_pdev_set_ps_mode(struct ath12k *ar, int vdev_id, u32 enable)\n')$PY_TAIL"
edit ath12k-src/core.c "$PY_HEAD
old = '\tret = ath12k_dp_pdev_alloc(ab);\n'
sub(old, open('$HERE/snippets/40-dbglog.c').read() + old)$PY_TAIL"

# 41. (2026-12-05) nw_wifi_crash_look(): crash_look() (11n) on demand, for hakios nw.c's WEDGE detector (boot-arg nw_wrddm).
#     work/wifi-1204/build-wrddm.sh
edit src/nw_wifi.c "$PY_HEAD
sub('void nw_wifi_ring_state(char *b, int n) {\n',
    'void nw_wifi_crash_look(void) {   /* tools/mk-ath12k.sh 41 */\n'
    '  if (!g_hw) return;\n'
    '  struct ath12k *ar = ath12k_ah_to_ar(g_hw->priv, 0);\n'
    '  crash_look(ar->ab); }\n'
    'void nw_wifi_ring_state(char *b, int n) {\n')$PY_TAIL"

# 42. (2026-12-06) WMI_PDEV_SET_MAC_CONFIG_CMDID 0x401f as Android's cld3 sends it at start (scan cfg 0xf8000000, fw mode cfg
#     0xb8000000): boot-arg nw_hwmode bit 8; low byte = hw mode for step 18 (0xff = none). work/wifi-1204/build-maccfg.sh
edit ath12k-src/wmi.c "$PY_HEAD
sub('int ath12k_wmi_set_hw_mode(struct ath12k_base *ab,\n',
    'int ath12k_wmi_mac_config42(struct ath12k_base *ab, u32 scan_cfg, u32 fw_cfg)\t/* tools/mk-ath12k.sh 42 */\n'
    '{\n'
    '\tstruct ath12k_wmi_base *wmi_ab = &ab->wmi_ab;\n'
    '\tstruct sk_buff *skb = ath12k_wmi_alloc_skb(wmi_ab, 4 * sizeof(__le32));\n'
    '\t__le32 *cmd;\n'
    '\tint ret;\n'
    '\n'
    '\tif (!skb)\n'
    '\t\treturn -ENOMEM;\n'
    '\tcmd = (__le32 *)skb->data;\n'
    '\tcmd[0] = ath12k_wmi_tlv_cmd_hdr(0x204, 4 * sizeof(__le32));\n'
    '\tcmd[1] = 0;\n'
    '\tcmd[2] = cpu_to_le32(scan_cfg);\n'
    '\tcmd[3] = cpu_to_le32(fw_cfg);\n'
    '\tret = ath12k_wmi_cmd_send(&wmi_ab->wmi[0], skb, 0x401f);\n'
    '\tif (ret)\n'
    '\t\tdev_kfree_skb(skb);\n'
    '\treturn ret;\n'
    '}\n'
    '\n'
    'int ath12k_wmi_set_hw_mode(struct ath12k_base *ab,\n')$PY_TAIL"
edit ath12k-src/core.c "$PY_HEAD
sub('\t\tret = m < 0 ? 0 : ath12k_wmi_set_hw_mode(ab, (enum wmi_host_hw_mode_config_type)m); }\n',
    '\t\tret = 0;\t/* tools/mk-ath12k.sh 42: bit 8 = Android mac config first; low byte 0xff = no hw mode */\n'
    '\t\tif (m >= 0 && (m & 0x100)) { extern int ath12k_wmi_mac_config42(struct ath12k_base *, u32, u32);\n'
    '\t\t\tret = ath12k_wmi_mac_config42(ab, 0xf8000000u, 0xb8000000u);\n'
    '\t\t\tath12k_info(ab, \"42: SET_MAC_CONFIG scan 0xf8000000 fw 0xb8000000 sent: %d\\\\n\", ret); }\n'
    '\t\tif (!ret && m >= 0 && (m & 0xff) != 0xff) ret = ath12k_wmi_set_hw_mode(ab, (enum wmi_host_hw_mode_config_type)(m & 0xff)); }\n')$PY_TAIL"

# 43. (2026-12-06) nw_hwmode bit 9 (0x200): no MSI for the data-path rings (unixnu polls with MSI masked).
#     work/wifi-1204/build-dpmsi.sh
edit ath12k-src/dp.c "$PY_HEAD
sub('\tret = ath12k_hif_get_user_msi_vector(ab, \"DP\",\n',
    '\t{ extern int hakios_dada_wifi_hw_mode(void); int m43 = hakios_dada_wifi_hw_mode();\t/* tools/mk-ath12k.sh 43 */\n'
    '\t  if (m43 >= 0 && (m43 & 0x200)) { ring_params->msi_addr = 0; ring_params->msi_data = 0; return; } }\n'
    '\tret = ath12k_hif_get_user_msi_vector(ab, \"DP\",\n')$PY_TAIL"

# --- compile
SOURCES="src/nw_crypto src/nw_debug src/nw_mac80211 src/nw_mhi src/nw_net src/nw_pci src/nw_qrtr src/nw_qrtr_mhi src/nw_sta
	src/nw_wifi shim/src/lx_rt shim/src/mhi_hook"
MHI="init main pm boot"
QMI="qmi_interface qmi_encdec"
DRIVER="ce core dbring dp dp_htt dp_mon dp_peer dp_rx dp_tx fw hal htc mac mhi p2p pci peer qmi reg wmi
	wifi7/ce wifi7/core wifi7/dp wifi7/dp_mon wifi7/dp_rx wifi7/dp_tx wifi7/hal wifi7/hal_qcc2072 wifi7/hal_qcn9274
	wifi7/hal_rx wifi7/hal_tx wifi7/hal_wcn7850 wifi7/hw wifi7/mhi wifi7/pci wifi7/wmi"
CC="clang -target arm64-apple-ios16.5"
CINC=$(clang -print-resource-dir)/include
CFLAGS="-mkernel -mgeneral-regs-only -fno-builtin -fno-common -ffreestanding -fno-strict-aliasing -nostdinc
	-isystem $W/shim/libc -isystem $CINC -std=gnu11 -O2 -g0 -w -DCONFIG_ATH12K_DEBUG -include lx_pci.h
	-I$W/shim/include -I$W/include -I$B/gen/pinned -I$W/src -I$B/gen/ath12k-src -I$B/gen/ath12k-src/wifi7"
rm -rf obj out
mkdir -p obj out
compile() {	# compile SOURCE OBJECT [FLAGS]
	local src=$1 obj=$2
	shift 2
	$CC $CFLAGS "$@" -c "$src" -o "$obj" 2> "$obj.err" || rm -f "$obj"
}
for f in $SOURCES; do
	src=$W/$f.c
	[ -f gen/$f.c ] && src=gen/$f.c         # a file of the runtime this script changes (12)
	compile $src "obj/$(basename $f).o" -I$B/gen/mhi-src &
done
for f in $MHI; do compile gen/mhi-src/$f.c obj/mhi_$f.o -I$B/gen/mhi-src & done
for f in $QMI; do s13=$L/drivers/soc/qcom/$f.c; [ -f gen/qmi-src/$f.c ] && s13=gen/qmi-src/$f.c; compile $s13 obj/$f.o & done	# (13b)
wait
for f in $DRIVER; do compile gen/ath12k-src/$f.c "obj/ath12k_$(echo $f | tr / _).o" & done
wait
bad=
for f in obj/*.err; do
	[ -s "$f" ] && [ ! -f "${f%.err}" ] && { echo "--- $(basename "$f" .o.err)"; grep -m6 -A3 "error:" "$f"; bad=1; }
done
[ -z "$bad" ] || exit 1

# --- one object; what it still asks for must be the kernel's (the C library XNU has under the same names)
LD=${DARWIN_LD:-$THEOS/toolchain/linux/iphone/bin/ld}     # (theos' ld64)
$LD -r -arch arm64 obj/*.o -o out/all.o 2> out/ld.err || { cat out/ld.err; exit 1; }
KERNEL="hakios_dada_wifi_astart hakios_dada_wifi_radios hakios_dada_wifi_qmi_tx hakios_dada_wifi_hostcap hakios_dada_wifi_bw hakios_dada_wifi_bw_req hakios_dada_wifi_mac hakios_dada_wifi_regpw hakios_dada_wifi_chain hakios_dada_wifi_caps hakios_dada_wifi_noreoq hakios_dada_wifi_m80211 hakios_dada_wifi_iova hakios_dada_wifi_fixrate hakios_dada_wifi_key_hold hakios_dada_wifi_key_stats hakios_dada_wifi_eapol_eth hakios_dada_wifi_m2_hold hakios_dada_wifi_txpwr hakios_dada_wifi_dpd hakios_dada_wifi_ps hakios_dada_wifi_imps_early hakios_dada_wifi_diag hakios_dada_wifi_diag_dump hakios_dada_wifi_pinres hakios_dada_wifi_recbc hakios_dada_wifi_pcss hakios_dada_wifi_scan_wait hakios_dada_wifi_note hakios_dada_wifi_rddm_seen hakios_dada_wifi_cbc_cold hakios_dada_wifi_sol_crash hakios_dada_wifi_coex hakios_dada_wifi_vcmode hakios_dada_wifi_credits hakios_dada_wifi_cycle hakios_dada_wifi_settle hakios_dada_wifi_skip_nss hakios_dada_wifi_idle_ps hakios_dada_wifi_hw_mode hakios_dada_wifi_sar hakios_dada_wifi_passive hakios_dada_wifi_nm_modem hakios_dada_wifi_just_cycled hakios_dada_wifi_features hakios_dada_wifi_no_cbc hakios_dada_wifi_sol_now hakios_dada_wifi_tcl hakios_dada_wifi_wmi_tx memcmp memcpy memmove memset strcmp strncmp strlen strnlen strchr strrchr strncpy strlcpy strlcat strtoul bzero
	snprintf vsnprintf __stack_chk_fail __stack_chk_guard"
"$LLVM/llvm-nm" -u out/all.o | sed 's/^_//' | sort -u > out/undefined.txt
missing=
for s in $(cat out/undefined.txt); do
	case " $(echo $KERNEL) " in *" $s "*) continue ;; esac
	# (ios-hyper) the board interface, all of it defined by the kernel's drivers/board/nw.c (the list above fell behind
	# it while this check, with a GNU nm that cannot read Mach-O, never ran)
	case $s in hakios_dada_wifi_*) continue ;; esac
	echo "mk-ath12k.sh: nothing defines $s" >&2
	missing=1
done
[ -z "$missing" ] || exit 1
printf '_nw_wifi_*\n_lx_stack_peak\n_lx_depth_peak\n' > out/exported.txt
$LD -r -arch arm64 -exported_symbols_list out/exported.txt out/all.o -o out/ath12k.o 2> out/ld.err || { cat out/ld.err; exit 1; }
rm -f out/all.o
echo "mk-ath12k.sh: out/ath12k.o: $(size out/ath12k.o 2>/dev/null | awk 'NR == 2 { print $1 + $2 + $3 }') bytes;" \
	"asks the kernel for $(wc -l < out/undefined.txt | tr -d ' ') names"
