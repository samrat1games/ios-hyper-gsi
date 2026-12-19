	/*
	 * tools/mk-ath12k.sh 11j (2026-11-10): the reorder queue set up as Android's cld3 does it for this firmware (its WMI
	 * capture: logs/android-wmi3, never 0x6013 but 0x6026): fixed TLV 0x4c5 {vdev_id, peer mac}, then an array (tag 0x12)
	 * of one TLV 0x4c6 {tid, queue_ptr_lo, queue_ptr_hi, queue_no, ba_window_size_valid, ba_window_size}, 48 bytes in all.
	 * hakios_dada_wifi_reoq_v2() == 0: ath12k's own WMI_PEER_REORDER_QUEUE_SETUP (0x6013) as before.
	 */
	/* (2026-11-10 07:10) mode 1 = always 0x6026: the join HUNG the firmware (Android sends it only after VDEV_START, ath12k at
	 * peer creation); mode 2 = 0x6026 only for a Block Ack window update (window > 1, after the join, as Android's re-sends) */
	/* (2026-12-01) mode 3 = Android's order (11n-reoq3.c): held until the vdev starts, then always 0x6026 */
	if (hakios_reoq3_hold(ar, vdev_id, addr, paddr, tid, ba_window_size_valid, ba_window_size))
		return 0;
	if (({ extern int hakios_dada_wifi_reoq_v2(void); int v2 = hakios_dada_wifi_reoq_v2();
	       v2 == 1 || v2 == 3 || (v2 == 2 && ba_window_size_valid && ba_window_size > 1); })) {
		__le32 *w;

		skb = ath12k_wmi_alloc_skb(ar->wmi->wmi_ab, 48);
		if (!skb)
			return -ENOMEM;
		w = (__le32 *)skb->data;
		memset(w, 0, 48);
		w[0] = cpu_to_le32(0x04c5000c);
		w[1] = cpu_to_le32(vdev_id);
		ether_addr_copy((u8 *)&w[2], addr);
		w[4] = cpu_to_le32(0x0012001c);
		w[5] = cpu_to_le32(0x04c60018);
		w[6] = cpu_to_le32(tid);
		w[7] = cpu_to_le32(lower_32_bits(paddr));
		w[8] = cpu_to_le32(upper_32_bits(paddr));
		w[9] = cpu_to_le32(tid);
		w[10] = cpu_to_le32(ba_window_size_valid);
		w[11] = cpu_to_le32(ba_window_size);
		ath12k_dbg(ar->ab, ATH12K_DBG_WMI, "wmi rx reorder queue setup (0x6026) vdev_id %d tid %d window %u\n",
			   vdev_id, tid, ba_window_size);
		ret = ath12k_wmi_cmd_send(ar->wmi, skb, 0x6026);
		if (ret) {
			ath12k_warn(ar->ab, "failed to send the reorder queue setup (0x6026)\n");
			dev_kfree_skb(skb);
		}
		return ret;
	}
