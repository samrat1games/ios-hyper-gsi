/*
 * tools/mk-ath12k.sh 11k (2026-11-10): the access point's WMM parameters (EDCA per access category) handed to the driver at
 * association, as mac80211 does (ieee80211_sta_wmm_params -> drv_conf_tx): ath12k then sends WMI_VDEV_SET_WMM_PARAMS
 * (0x500d), which Android sends at every join and this runtime never did (the WMI comparison of 2026-11-10). From the AP's
 * WMM parameter element (vendor 00:50:f2, type 2, subtype 1) if it has one, else 802.11's defaults.
 */
static void set_wmm(void) {
  /* mac80211's access categories: VO 0, VI 1, BE 2, BK 3; the element's ACI: BE 0, BK 1, VI 2, VO 3 */
  static const u8 ac_of_aci[4] = { IEEE80211_AC_BE, IEEE80211_AC_BK, IEEE80211_AC_VI, IEEE80211_AC_VO };
  struct ieee80211_tx_queue_params p[4];
  int from_ap = 0;
  memset(p, 0, sizeof p);
  p[IEEE80211_AC_VO].aifs = 2; p[IEEE80211_AC_VO].cw_min = 3;  p[IEEE80211_AC_VO].cw_max = 7;    p[IEEE80211_AC_VO].txop = 47;
  p[IEEE80211_AC_VI].aifs = 2; p[IEEE80211_AC_VI].cw_min = 7;  p[IEEE80211_AC_VI].cw_max = 15;   p[IEEE80211_AC_VI].txop = 94;
  p[IEEE80211_AC_BE].aifs = 3; p[IEEE80211_AC_BE].cw_min = 15; p[IEEE80211_AC_BE].cw_max = 1023; p[IEEE80211_AC_BE].txop = 0;
  p[IEEE80211_AC_BK].aifs = 7; p[IEEE80211_AC_BK].cw_min = 15; p[IEEE80211_AC_BK].cw_max = 1023; p[IEEE80211_AC_BK].txop = 0;
  for (unsigned i = 0; i + 2 <= C.ap.ie_len; i += 2 + C.ap.ie[i + 1]) {
    const u8 *e = C.ap.ie + i;
    if (i + 2 + e[1] > C.ap.ie_len) break;
    if (e[0] != WLAN_EID_VENDOR_SPECIFIC || e[1] < 24 || e[2] != 0x00 || e[3] != 0x50 || e[4] != 0xf2 || e[5] != 2 || e[6] != 1) continue;
    for (int k = 0; k < 4; k++) {
      const u8 *r = e + 2 + 8 + 4 * k;           /* OUI(3) type subtype version qos_info reserved, then the AC records */
      int ac = ac_of_aci[(r[0] >> 5) & 3];
      p[ac].aifs = r[0] & 0x0f; p[ac].acm = !!(r[0] & 0x10);
      p[ac].cw_min = (1 << (r[1] & 0x0f)) - 1; p[ac].cw_max = (1 << (r[1] >> 4)) - 1;
      p[ac].txop = r[2] | r[3] << 8;
    }
    from_ap = 1;
    break;
  }
  if (!g_ops->conf_tx) { lx_log(4, "wifi: no conf_tx in the driver"); return; }
  g_vif->bss_conf.qos = true;
  for (int ac = 0; ac < 4; ac++) {
    int r = g_ops->conf_tx(g_hw, g_vif, 0, ac, &p[ac]);
    lx_log(6, "wifi: WMM ac %d (%s): aifs %u cw %u..%u txop %u acm %d -> %d", ac, from_ap ? "from the AP" : "default",
           p[ac].aifs, p[ac].cw_min, p[ac].cw_max, p[ac].txop, p[ac].acm, r);
  }
}
