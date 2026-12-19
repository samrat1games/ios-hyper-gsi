	{	/* tools/mk-ath12k.sh 40 (2026-12-05): boot-arg nw_dbglog: the firmware's own debug log levels (WMI_DBGLOG_CFG, param 1 =
		 * LOG_LEVEL, value = module << 16 | level; levels 0 verbose, 1 info, 2/3 info lvl 1/2, 4 warn, 5 err). Ours never set
		 * them. 1 = Android's (cld3 ini: gFwDebugLogLevel 3, gFwDebugModuleLoglevel = these modules at 1); 2 = that + the
		 * transmit / PHY modules at verbose (WHAL, COEX, DATA_TXRX, WAL, WAL_PDEV, WPM, HALPHY, SCHED_ALGO, TX, PHYLIB
		 * PHYRESET / COMMON / PHYDBG); 3 = every module verbose. Sent before the HTT ring setup, as 11t. */
		extern int hakios_dada_wifi_dbglog(void);
		extern int ath12k_wmi_dbglog_cfg40(struct ath12k *ar, u32 param, u32 value);
		int lv40 = hakios_dada_wifi_dbglog();
		struct ath12k *ar40 = ab->pdevs[0].ar;

		if (lv40 > 0 && ar40) {
			static const u16 andr40[] = { 1, 2, 3, 4, 5, 11, 9, 13, 14, 17, 18, 19, 22, 26, 28, 29, 31, 36, 38, 46, 47, 50, 52,
						      53, 56, 60, 61, 113 };
			static const u16 txphy40[] = { 3, 4, 14, 19, 32, 56, 66, 69, 70, 129, 134, 145 };
			int sent40 = 0, bad40 = 0;

			bad40 += ath12k_wmi_dbglog_cfg40(ar40, 1, (0xffffu << 16) | (lv40 >= 3 ? 0u : 3u)) != 0;
			sent40++;
			if (lv40 <= 2) {
				for (unsigned i = 0; i < ARRAY_SIZE(andr40); i++, sent40++)
					bad40 += ath12k_wmi_dbglog_cfg40(ar40, 1, ((u32)andr40[i] << 16) | 1u) != 0;
				if (lv40 == 2)
					for (unsigned i = 0; i < ARRAY_SIZE(txphy40); i++, sent40++)
						bad40 += ath12k_wmi_dbglog_cfg40(ar40, 1, ((u32)txphy40[i] << 16) | 0u) != 0;
			}
			ath12k_info(ab, "40: firmware log levels (nw_dbglog=%d): %d commands, %d refused\n", lv40, sent40, bad40);
		}
	}
