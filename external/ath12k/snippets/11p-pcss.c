/* tools/mk-ath12k.sh 11p (2026-11-10): what Android's cnss2 sends right after the firmware's init-done and before the MAC address:
 * "cnss_send_subsys_restart_level_msg: Sending pcss recovery status: 1" (QMI_WLFW_SUBSYS_RESTART_LEVEL_REQ_V01 0x0055, one optional
 * byte in TLV 0x10, a plain response; logs/android-ipc-cnss.txt 14.5689). ath12k never sends it. Our mission firmware dies ~700 ms
 * in, whatever the host does (STATUS.md 11-10). boot-arg nw_pcss (hakios_dada_wifi_pcss, default 1; 0 = not sent). */
int hakios_dada_wifi_pcss(void);
#define NW_QMI_SUBSYS_RESTART_LEVEL_REQ		0x0055
#define NW_QMI_SUBSYS_RESTART_LEVEL_REQ_MAX_LEN	4

struct nw_restart_level_req {
	u8 restart_level_type_valid;
	u8 restart_level_type;
};

static const struct qmi_elem_info nw_restart_level_req_ei[] = {
	{ .data_type = QMI_OPT_FLAG, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY,
	  .tlv_type = 0x10, .offset = offsetof(struct nw_restart_level_req, restart_level_type_valid) },
	{ .data_type = QMI_UNSIGNED_1_BYTE, .elem_len = 1, .elem_size = sizeof(u8), .array_type = NO_ARRAY,
	  .tlv_type = 0x10, .offset = offsetof(struct nw_restart_level_req, restart_level_type) },
	{ .data_type = QMI_EOTI, .array_type = NO_ARRAY, .tlv_type = QMI_COMMON_TLV_TYPE },
};

static void nw_qmi_pcss_send(struct ath12k_base *ab)
{
	struct nw_restart_level_req req = {};
	struct qmi_wlanfw_wlan_ini_resp_msg_v01 resp = {};
	struct qmi_txn txn;
	int ret, level = hakios_dada_wifi_pcss();

	if (level <= 0)
		return;
	req.restart_level_type_valid = 1;
	req.restart_level_type = (u8)level;
	ret = qmi_txn_init(&ab->qmi.handle, &txn, qmi_wlanfw_wlan_ini_resp_msg_v01_ei, &resp);
	if (ret < 0)
		return;
	ret = qmi_send_request(&ab->qmi.handle, NULL, &txn, NW_QMI_SUBSYS_RESTART_LEVEL_REQ,
			       NW_QMI_SUBSYS_RESTART_LEVEL_REQ_MAX_LEN, nw_restart_level_req_ei, &req);
	if (ret < 0) {
		qmi_txn_cancel(&txn);
		ath12k_warn(ab, "qmi pcss: send failed: %d\n", ret);
		return;
	}
	ret = qmi_txn_wait(&txn, msecs_to_jiffies(ATH12K_QMI_WLANFW_TIMEOUT_MS));
	ath12k_info(ab, "qmi pcss: recovery status %d sent: wait %d, result %d err %d\n", level, ret, resp.resp.result,
		    resp.resp.error);
}

