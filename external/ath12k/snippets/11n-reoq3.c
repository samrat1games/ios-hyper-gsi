/*
 * tools/mk-ath12k.sh 11n (2026-12-01): the reorder queues in ANDROID'S ORDER (boot-arg nw_reoqv2=3). Android's cld3 (logs/
 * android-wmi3/wmi-join-android-kprobe.txt) sends no queue at the peer's creation and never 0x6013: right after VDEV_START it
 * sends 0x6026 for tid 16 and tid 0 (then one batched 0x6026). ath12k sends 0x6013 for all 17 tids at the peer's creation,
 * before VDEV_START; on 11-10 mode 1 (0x6026 at the peer's creation) hung the join. Mode 3: a queue asked for before the vdev
 * is started is held (vdev, peer, paddr, tid, window) and sent as 0x6026 right after the VDEV_START command went; held ones
 * are dropped when the vdev stops or the peer is deleted first (never a stale queue address). Placed before vdev_stop.
 */
#define HAKIOS_REOQ3_MAX 24
static struct {
	bool used;
	struct ath12k *ar;
	int vdev_id;
	u8 addr[ETH_ALEN];
	dma_addr_t paddr;
	u8 tid, valid;
	u32 win;
} hakios_reoq3[HAKIOS_REOQ3_MAX];
static unsigned long long hakios_reoq3_started_map;

static bool hakios_reoq3_on(void)
{
	extern int hakios_dada_wifi_reoq_v2(void);

	return hakios_dada_wifi_reoq_v2() == 3;
}

static bool hakios_reoq3_started(int vdev_id)
{
	return vdev_id >= 0 && vdev_id < 64 && ((hakios_reoq3_started_map >> vdev_id) & 1);
}

/* held: true (the caller returns 0, as if sent) */
static bool hakios_reoq3_hold(struct ath12k *ar, int vdev_id, const u8 *addr, dma_addr_t paddr, u8 tid, u8 valid, u32 win)
{
	int i;

	if (!hakios_reoq3_on() || hakios_reoq3_started(vdev_id))
		return false;
	for (i = 0; i < HAKIOS_REOQ3_MAX; i++) {
		if (hakios_reoq3[i].used && hakios_reoq3[i].vdev_id == vdev_id && hakios_reoq3[i].tid == tid &&
		    ether_addr_equal(hakios_reoq3[i].addr, addr))
			break;  /* (asked again: the newest wins) */
	}
	if (i == HAKIOS_REOQ3_MAX) {
		for (i = 0; i < HAKIOS_REOQ3_MAX && hakios_reoq3[i].used; i++)
			;
	}
	if (i == HAKIOS_REOQ3_MAX) {
		ath12k_warn(ar->ab, "11n: no room to hold the reorder queue of tid %u: sent now\n", tid);
		return false;
	}
	hakios_reoq3[i].used = true;
	hakios_reoq3[i].ar = ar;
	hakios_reoq3[i].vdev_id = vdev_id;
	ether_addr_copy(hakios_reoq3[i].addr, addr);
	hakios_reoq3[i].paddr = paddr;
	hakios_reoq3[i].tid = tid;
	hakios_reoq3[i].valid = valid;
	hakios_reoq3[i].win = win;
	ath12k_dbg(ar->ab, ATH12K_DBG_WMI, "11n: reorder queue tid %u held until vdev %d starts\n", tid, vdev_id);
	return true;
}

/* the vdev was started: its held queues go now, tid 16 and tid 0 first (as Android), then the others */
static void hakios_reoq3_started_now(struct ath12k *ar, int vdev_id)
{
	static const u8 first[2] = { 16, 0 };
	int i, k, sent = 0;

	if (!hakios_reoq3_on() || vdev_id < 0 || vdev_id >= 64)
		return;
	hakios_reoq3_started_map |= 1ULL << vdev_id;
	for (k = 0; k < 3; k++) {
		for (i = 0; i < HAKIOS_REOQ3_MAX; i++) {
			if (!hakios_reoq3[i].used || hakios_reoq3[i].vdev_id != vdev_id)
				continue;
			if (k < 2 && hakios_reoq3[i].tid != first[k])
				continue;
			hakios_reoq3[i].used = false;
			ath12k_wmi_peer_rx_reorder_queue_setup(hakios_reoq3[i].ar, vdev_id, hakios_reoq3[i].addr,
							      hakios_reoq3[i].paddr, hakios_reoq3[i].tid,
							      hakios_reoq3[i].valid, hakios_reoq3[i].win);
			sent++;
		}
	}
	ath12k_info(ar->ab, "11n: vdev %d started: %d held reorder queue(s) sent as 0x6026\n", vdev_id, sent);
}

static void hakios_reoq3_drop(int vdev_id, const u8 *addr, bool stopped)
{
	int i;

	if (stopped && vdev_id >= 0 && vdev_id < 64)
		hakios_reoq3_started_map &= ~(1ULL << vdev_id);
	for (i = 0; i < HAKIOS_REOQ3_MAX; i++) {
		if (hakios_reoq3[i].used && hakios_reoq3[i].vdev_id == vdev_id &&
		    (addr == NULL || ether_addr_equal(hakios_reoq3[i].addr, addr)))
			hakios_reoq3[i].used = false;
	}
}

