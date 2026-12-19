"""ath12k's qmi.c (generated copy, gen/ath12k-src/qmi.c): the WLAN MAC address told to the firmware over QMI before
mission mode, as Android's cnss2 does (cnss_wlfw_wlan_mac_req_send_sync, QMI_WLFW_MAC_ADDR_REQ_V01 0x33, TLV 0x10:
valid + 6 bytes).

Why (2026-11-04): this phone's radio has no address of its own ("the firmware and the board give no address"); Android gets
it from the modem (DMS) and sends it: "Sending WLAN mac req [20:25:cc:ac:d0:c9]", after FW_READY and before the ini, the
WLAN config and mode MISSION. ath12k never sends it. Ours went silent at the first vdev commands after vdev create.
The address is read from wlan_mac.bin (Android's /mnt/vendor/persist/wlan/wlan_mac.bin, "wlan0=XXXXXXXXXXXX").
Called by tools/mk-ath12k.sh; every mark must be found exactly once.

usage: ath12k-mac.py gen/ath12k-src/qmi.c
"""
import sys

p = sys.argv[1]
s = open(p).read()


def sub(old, new):
    global s
    assert s.count(old) == 1, old[:80]
    s = s.replace(old, new)


code = r'''
#define NW_QMI_MAC_ADDR_REQ		0x0033
#define NW_QMI_MAC_ADDR_REQ_MAX_LEN	9

struct nw_mac_addr_req {
	u8 mac_addr_valid;
	u8 mac_addr[ETH_ALEN];
};

static const struct qmi_elem_info nw_mac_addr_req_ei[] = {
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY,
	  .tlv_type = 0x10, .offset = offsetof(struct nw_mac_addr_req, mac_addr_valid) },
	{ .data_type = QMI_UNSIGNED_1_BYTE, .elem_len = ETH_ALEN, .elem_size = sizeof(u8), .array_type = STATIC_ARRAY,
	  .tlv_type = 0x10, .offset = offsetof(struct nw_mac_addr_req, mac_addr) },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY, .tlv_type = QMI_COMMON_TLV_TYPE },
};

static int nw_hexval(u8 c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

/* wlan_mac.bin ("wlan0=2025ccacd0c9"): the 12 hex digits after the last '=' */
static bool nw_mac_from_file(struct ath12k_base *ab, u8 *mac)
{
	const struct firmware *fw = ath12k_core_firmware_request(ab, "wlan_mac.bin");
	size_t start = 0, i, k = 0;
	bool ok;

	if (IS_ERR_OR_NULL(fw))
		return false;
	for (i = 0; i < fw->size; i++)
		if (fw->data[i] == '=')
			start = i + 1;
	for (i = start; i < fw->size && k < 12; i++) {
		int v = nw_hexval(fw->data[i]);

		if (v < 0) {
			if (k)
				break;
			continue;
		}
		mac[k / 2] = (k & 1) ? (u8)(mac[k / 2] << 4 | v) : (u8)v;
		k++;
	}
	release_firmware(fw);
	ok = k == 12 && is_valid_ether_addr(mac);
	return ok;
}

static void nw_qmi_mac_send(struct ath12k_base *ab)
{
	struct nw_mac_addr_req req = {};
	struct qmi_wlanfw_wlan_ini_resp_msg_v01 resp = {};
	struct qmi_txn txn;
	int ret;

	if (!nw_mac_from_file(ab, req.mac_addr)) {
		ath12k_info(ab, "qmi mac: no wlan_mac.bin, none sent\n");
		return;
	}
	req.mac_addr_valid = 1;
	ret = qmi_txn_init(&ab->qmi.handle, &txn, qmi_wlanfw_wlan_ini_resp_msg_v01_ei, &resp);
	if (ret < 0)
		return;
	ret = qmi_send_request(&ab->qmi.handle, NULL, &txn, NW_QMI_MAC_ADDR_REQ, NW_QMI_MAC_ADDR_REQ_MAX_LEN,
			       nw_mac_addr_req_ei, &req);
	if (ret < 0) {
		qmi_txn_cancel(&txn);
		ath12k_warn(ab, "qmi mac: send failed: %d\n", ret);
		return;
	}
	ret = qmi_txn_wait(&txn, msecs_to_jiffies(ATH12K_QMI_WLANFW_TIMEOUT_MS));
	ath12k_info(ab, "qmi mac: sent %02x:%02x:%02x:%02x:%02x:%02x: wait %d, result %d err %d\n", req.mac_addr[0],
		    req.mac_addr[1], req.mac_addr[2], req.mac_addr[3], req.mac_addr[4], req.mac_addr[5], ret,
		    resp.resp.result, resp.resp.error);
}
'''

# the request, before ath12k_qmi_firmware_stop (after the ini sender it borrows the response type of)
sub('\nvoid ath12k_qmi_firmware_stop(struct ath12k_base *ab)\n',
    code + '\nvoid ath12k_qmi_firmware_stop(struct ath12k_base *ab)\n')

# the call: in mission mode only, first of all (Android: MAC, then ini, WLAN config, mode MISSION)
sub('\tint ret;\n\n\tret = ath12k_qmi_wlanfw_wlan_ini_send(ab);\n',
    '\tint ret;\n\n\tif (mode == 0)	/* MISSION */\n\t\tnw_qmi_mac_send(ab);\t/* tools/ath12k-mac.py */\n\n'
    '\tret = ath12k_qmi_wlanfw_wlan_ini_send(ab);\n')

open(p, 'w').write(s)
