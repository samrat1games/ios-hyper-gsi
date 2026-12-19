	{	/* tools/mk-ath12k.sh 11r (2026-11-10): boot-arg nw_recbc=1: a restart (every firmware boot after the first
		 * mission-mode one) zeroes the firmware's host memory segments and redoes the calibration -- is what makes
		 * every restart of a boot fail the state those segments carry from boot to boot? */
		extern int hakios_dada_wifi_recbc(void);
		extern int nw_recbc_pending;
		static int mission_boots;

		if (ab->qmi.cal_done && hakios_dada_wifi_recbc() && mission_boots++ >= 1) {
			for (int i = 0; i < ab->qmi.mem_seg_count; i++)
				if (ab->qmi.target_mem[i].v.addr && ab->qmi.target_mem[i].size)
					memset(ab->qmi.target_mem[i].v.addr, 0, ab->qmi.target_mem[i].size);
			ab->qmi.cal_done = 0;
			nw_recbc_pending = 1;
			mission_boots = 0;
			ath12k_info(ab, "cbc: 11r: restart: %d memory segments zeroed, the calibration is redone\n",
				    ab->qmi.mem_seg_count);
		}
	}
