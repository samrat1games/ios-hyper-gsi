/*
 * tools/mk-ath12k.sh 11i (2026-11-10): Block Ack from the access point, what mac80211's agg-rx.c does and this runtime never
 * did. An ADDBA request (action frame, category 3) gets the driver's ampdu_action(IEEE80211_AMPDU_RX_START) -- ath12k widens
 * that TID's reorder queue to the window -- and an ADDBA response; a DELBA, ampdu_action(RX_STOP). Without it the access
 * point's request went unanswered and every join's data stopped within its first frames (2026-11-09); Android (the same
 * firmware) re-sends each queue with window 64/256 once traffic starts. hakios_dada_wifi_ba() == 0: decline (the old way).
 */
int hakios_dada_wifi_ba(void);
static void send_addba_resp(u8 token, u16 status, u16 capab, u16 timeout) {
  struct sk_buff *skb = new_frame(16); if (!skb) return;
  mgmt_header(skb, IEEE80211_FTYPE_MGMT | IEEE80211_STYPE_ACTION);
  u8 *b = skb_put_zero(skb, 9);
  b[0] = WLAN_CATEGORY_BACK; b[1] = WLAN_ACTION_ADDBA_RESP; b[2] = token;
  b[3] = status & 0xff; b[4] = status >> 8; b[5] = capab & 0xff; b[6] = capab >> 8; b[7] = timeout & 0xff; b[8] = timeout >> 8;
  tx_frame(skb); }
static void on_action(struct ieee80211_mgmt *m, unsigned len) {
  if (len < 24 + 2) return;
  if (m->u.action.category != WLAN_CATEGORY_BACK) { lx_log(6, "wifi: action frame category %u not handled", m->u.action.category); return; }
  if (!C.sta || !g_ops->ampdu_action) { lx_log(4, "wifi: block ack action without a station"); return; }
  u8 code = m->u.action.u.addba_req.action_code;
  if (code == WLAN_ACTION_ADDBA_REQ && len >= 24 + 9) {
    u16 capab = le16_to_cpu(m->u.action.u.addba_req.capab), timeout = le16_to_cpu(m->u.action.u.addba_req.timeout);
    u16 ssn = le16_to_cpu(m->u.action.u.addba_req.start_seq_num) >> 4;
    u16 tid = (capab & IEEE80211_ADDBA_PARAM_TID_MASK) >> 2, buf = (capab & IEEE80211_ADDBA_PARAM_BUF_SIZE_MASK) >> 6;
    if (buf == 0 || buf > 64) buf = 64;   /* (an HT association: 64 at most) */
    struct ieee80211_ampdu_params p = { .action = IEEE80211_AMPDU_RX_START, .sta = C.sta, .tid = tid, .ssn = ssn,
                                        .buf_size = buf, .amsdu = !!(capab & 1), .timeout = timeout };
    int r = hakios_dada_wifi_ba() ? g_ops->ampdu_action(g_hw, g_vif, &p) : -EOPNOTSUPP;
    u16 rcap = (capab & 1) | (1 << 1) | (tid << 2) | (buf << 6);
    send_addba_resp(m->u.action.u.addba_req.dialog_token, r ? WLAN_STATUS_REQUEST_DECLINED : WLAN_STATUS_SUCCESS, rcap, timeout);
    lx_log(6, "wifi: ADDBA request tid %u ssn %u window %u timeout %u: rx ba start %d, %s", tid, ssn, buf, timeout, r,
           r ? "declined" : "accepted");
  } else if (code == WLAN_ACTION_DELBA && len >= 24 + 6) {
    u16 params = le16_to_cpu(m->u.action.u.delba.params), tid = (params & IEEE80211_DELBA_PARAM_TID_MASK) >> 12;
    struct ieee80211_ampdu_params p = { .action = IEEE80211_AMPDU_RX_STOP, .sta = C.sta, .tid = tid };
    int r = g_ops->ampdu_action(g_hw, g_vif, &p);
    lx_log(6, "wifi: DELBA tid %u (reason %u): rx ba stop %d", tid, le16_to_cpu(m->u.action.u.delba.reason_code), r);
  } else {
    lx_log(6, "wifi: block ack action %u not handled", code);
  }
}
