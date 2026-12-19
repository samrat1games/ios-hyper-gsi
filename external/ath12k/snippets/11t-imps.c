	{	/* tools/mk-ath12k.sh 11t (2026-11-10): boot-arg nw_imps=0: idle power save (IMPS) told OFF before the HTT ring
		 * setup. The firmware's own log shows both MACs going ACTIVE <-> IMPS around every ring-setup message, and a
		 * failed start goes silent at the first rx_suspend of that phase (STATUS.md 0-WIFI A2). */
		extern int hakios_dada_wifi_imps_early(void);

		if (hakios_dada_wifi_imps_early() == 0) {
			for (int i = 0; i < ab->num_radios; i++) {
				struct ath12k *ar = ab->pdevs[i].ar;

				if (ar && ar->pdev) {
					int r = ath12k_wmi_pdev_set_param(ar, WMI_PDEV_PARAM_IDLE_PS_CONFIG, 0, ar->pdev->pdev_id);

					ath12k_info(ab, "11t: idle power save off before the ring setup, pdev %d: %d\n",
						    ar->pdev->pdev_id, r);
				}
			}
		}
	}
