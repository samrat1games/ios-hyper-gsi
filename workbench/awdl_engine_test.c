/*
 * The AWDL engine (drivers/board/awdl_*.c, taken from OneiOS), compiled as it is, run on the PC as our kernel will run it:
 * one radio on channel 44 alone (the phone's silent access point on 5220 MHz cannot hop), its clock the same for both ends.
 *
 * Two engines, A and B, each with its own address: every frame one sends on 5220 MHz is handed to the other once the call
 * that made it returned (the engine is not re-entered). What has to come out of it:
 *   - every frame sent parses as AWDL (an action frame) or as an AWDL data frame, from its own address, on 5220 MHz only;
 *   - each finds the other: the peer callback says present, and awdl_core_find knows it;
 *   - one follows the other (one root, the other a follower), within a few seconds;
 *   - an Ethernet frame A's awdl0 sends to B comes out of B's deliver as it was sent;
 *   - stopped, A reports B lost.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "awdl.h"
#include "awdl_radio.h"
#pragma GCC diagnostic ignored "-Wunused-function"
#include "awdl_air.h"

/* what the phone's second MAC leaves after a frame: 0 nothing, 1 two bytes of padding and an FCS, 2 the same, cut as pk.c does */
static int trailer;
static int failures;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL: %s (%s:%d)\n", what, __FILE__, __LINE__); failures++; } } while (0)

struct end {
	const char *name;
	uint8_t addr[6];
	struct awdl_core *core;
	struct { uint8_t f[AWDL_MAX_FRAME]; size_t n; uint16_t freq; } q[64];
	unsigned queued;
	unsigned sent, action, data, bad, off_channel;
	int peer_present, peer_lost;
	uint8_t peer[6];
	uint8_t delivered[AWDL_MAX_FRAME];
	size_t delivered_n;
	unsigned deliveries;
};

static int
host_tx(void *ctx, const uint8_t *frame, size_t len, uint16_t freq, uint64_t stay_until, int no_ack)
{
	struct end *e = ctx;
	struct awdl_af af;

	(void)stay_until; (void)no_ack;
	if (e->queued >= 64) {
		return AWDL_TX_BUSY;
	}
	e->sent++;
	if (freq != 5220) {
		e->off_channel++;
	}
	if (len >= 24 && (frame[0] & 0xfc) == 0xd0) {
		if (awdl_af_parse(frame, len, &af) == 0 && memcmp(af.src, e->addr, 6) == 0) {
			e->action++;
		} else {
			e->bad++;
		}
	} else if (len >= 24 && (frame[0] & 0x0c) == 0x08) {
		e->data++;
	} else {
		e->bad++;
	}
	memcpy(e->q[e->queued].f, frame, len);
	e->q[e->queued].n = len;
	e->q[e->queued].freq = freq;
	e->queued++;
	return 0;
}

static void
host_schedule(void *ctx, const struct awdl_chan seq[AWDL_SEQ_SLOTS], uint64_t anchor)
{
	(void)ctx; (void)seq; (void)anchor;
}

static void
host_peer(void *ctx, const uint8_t addr[6], int present, int8_t rssi)
{
	struct end *e = ctx;

	(void)rssi;
	memcpy(e->peer, addr, 6);
	if (present) {
		e->peer_present++;
	} else {
		e->peer_lost++;
	}
}

static void
host_deliver(void *ctx, const uint8_t *eth, size_t len)
{
	struct end *e = ctx;

	if (len <= sizeof(e->delivered)) {
		memcpy(e->delivered, eth, len);
		e->delivered_n = len;
	}
	e->deliveries++;
}

static int verbose;

static void
host_log(void *ctx, const char *line)
{
	if (verbose) {
		printf("  [%s] %s\n", ((struct end *)ctx)->name, line);
	}
}

static void
end_init(struct end *e, const char *name, uint8_t last, uint32_t metric)
{
	static const uint8_t base[6] = { 0x02, 0x10, 0x5e, 0x17, 0x20, 0x00 };
	struct awdl_host host = { .ctx = e, .tx = host_tx, .schedule = host_schedule, .peer = host_peer, .deliver = host_deliver,
		                  .log = host_log };
	struct awdl_config cfg;

	memset(e, 0, sizeof(*e));
	e->name = name;
	memcpy(e->addr, base, 6);
	e->addr[5] = last;
	e->core = calloc(1, awdl_core_size());
	assert(e->core != NULL);
	awdl_config_default(&cfg, e->addr);
	snprintf(cfg.hostname, sizeof(cfg.hostname), "phone-%s", name);
	cfg.self_metric = metric;
	CHECK(awdl_core_init(e->core, &host, &cfg) == 0, "awdl_core_init");
	switch_awdl_core_set_channels(e->core, 0x2, 0);         /* channel 44 alone */
	switch_awdl_core_radio_ready(e->core, 1);
}

/* what one end sent, heard by the other (on the same channel): after the call that sent it returned */
static void
hand_over(struct end *from, struct end *to, uint64_t now)
{
	unsigned n = from->queued;

	from->queued = 0;
	for (unsigned i = 0; i < n; i++) {
		struct awdl_rx_meta m = { .tsf = now, .freq_mhz = from->q[i].freq, .rssi = -50 };

		if (from->q[i].freq == 5220) {
			static uint8_t air[AWDL_MAX_FRAME + 6];
			static uint32_t fcs = 0x12345678;
			size_t n_air = from->q[i].n;

			memcpy(air, from->q[i].f, n_air);
			if (trailer) {
				fcs = fcs * 1664525u + 1013904223u;
				air[n_air++] = 0;
				air[n_air++] = 0;
				for (unsigned k = 0; k < 4; k++) {
					air[n_air++] = (uint8_t)(fcs >> (8 * k));
				}
				if (trailer == 2) {
					n_air = awdl_air_length(air, n_air);
					if ((air[0] & 0xfc) == 0xd0) {
						CHECK(n_air == from->q[i].n, "the trailer, and it alone, is cut");
					}
				}
			}
			(void)awdl_core_rx(to->core, air, n_air, &m);
		}
	}
}

/* 10 s with the phone's trailer on every frame: do both find the other? */
static int
found_with_trailer(int how, uint32_t *unreadable)
{
	static struct end a, b;
	int found;

	trailer = how;
	end_init(&a, "A", 0xa1, 60);
	end_init(&b, "B", 0xb2, 500);
	awdl_core_start(a.core, 1000000);
	awdl_core_start(b.core, 1003000);
	for (uint64_t now = 1000000; now < 11000000; now += 1000) {
		(void)awdl_core_timer(a.core, now);
		(void)awdl_core_timer(b.core, now);
		hand_over(&a, &b, now);
		hand_over(&b, &a, now);
	}
	found = awdl_core_find(a.core, b.addr) != NULL && awdl_core_find(b.core, a.addr) != NULL && a.peer_present && b.peer_present;
	*unreadable = awdl_core_stats(a.core)->af_bad;
	printf("trailer %s: found %d; A read %u action frames, %u unreadable\n", how == 1 ? "left on" : "cut", found,
	    awdl_core_stats(a.core)->af_rx, *unreadable);
	free(a.core);
	free(b.core);
	trailer = 0;
	return found;
}

int
main(int argc, char **argv)
{
	static struct end a, b;
	uint64_t now = 1000000, next_a, next_b, found_at = 0;
	const struct awdl_peer *pa, *pb;

	verbose = argc > 1 && strcmp(argv[1], "-v") == 0;
	end_init(&a, "A", 0xa1, 60);
	end_init(&b, "B", 0xb2, 500);
	awdl_core_start(a.core, now);
	awdl_core_start(b.core, now + 3000);
	next_a = next_b = now;
	/* 20 s, 1 ms at a time (the Wi-Fi thread's beat on the phone) */
	for (; now < 21000000; now += 1000) {
		if (now >= next_a) {
			next_a = awdl_core_timer(a.core, now);
		}
		if (now >= next_b) {
			next_b = awdl_core_timer(b.core, now);
		}
		hand_over(&a, &b, now);
		hand_over(&b, &a, now);
		if (!found_at && awdl_core_find(a.core, b.addr) && awdl_core_find(b.core, a.addr)) {
			found_at = now;
		}
	}
	printf("A: sent %u (action %u, data %u, bad %u, off channel %u), peer present %u; role %d\n", a.sent, a.action, a.data, a.bad,
	    a.off_channel, a.peer_present, awdl_core_role(a.core));
	printf("B: sent %u (action %u, data %u, bad %u, off channel %u), peer present %u; role %d\n", b.sent, b.action, b.data, b.bad,
	    b.off_channel, b.peer_present, awdl_core_role(b.core));
	CHECK(a.sent > 50 && b.sent > 50, "both send");
	CHECK(a.bad == 0 && b.bad == 0, "every frame sent is AWDL from its own address");
	CHECK(a.off_channel == 0 && b.off_channel == 0, "nothing off channel 44");
	CHECK(found_at != 0 && found_at < 6000000, "each finds the other within 5 s");
	pa = awdl_core_find(a.core, b.addr);
	pb = awdl_core_find(b.core, a.addr);
	CHECK(pa != NULL && pb != NULL, "each knows the other");
	CHECK(a.peer_present >= 1 && b.peer_present >= 1, "each is told its peer is present");
	CHECK(memcmp(a.peer, b.addr, 6) == 0 && memcmp(b.peer, a.addr, 6) == 0, "the peer callback names the other");
	CHECK((awdl_core_role(a.core) == AWDL_ROLE_ROOT) != (awdl_core_role(b.core) == AWDL_ROLE_ROOT), "one root, one follower");

	/* data: an IPv6 frame from A's awdl0 to B */
	{
		uint8_t eth[200];
		int r;
		uint64_t until = now + 3000000;

		memset(eth, 0, sizeof(eth));
		memcpy(eth, b.addr, 6);
		memcpy(eth + 6, a.addr, 6);
		eth[12] = 0x86, eth[13] = 0xdd;
		for (unsigned i = 14; i < sizeof(eth); i++) {
			eth[i] = (uint8_t)(i * 7);
		}
		r = awdl_core_output(a.core, eth, sizeof(eth), now);
		CHECK(r == 0, "awdl_core_output takes the frame");
		for (; now < until && b.deliveries == 0; now += 1000) {
			next_a = awdl_core_timer(a.core, now);
			next_b = awdl_core_timer(b.core, now);
			hand_over(&a, &b, now);
			hand_over(&b, &a, now);
		}
		(void)next_a; (void)next_b;
		printf("data: A sent %u data frames, B delivered %u (%zu bytes)\n", a.data, b.deliveries, b.delivered_n);
		CHECK(b.deliveries == 1, "B delivers the frame once");
		CHECK(b.delivered_n == sizeof(eth) && memcmp(b.delivered, eth, sizeof(eth)) == 0, "B delivers it as it was sent");
	}

	awdl_core_stop(a.core);
	CHECK(a.peer_lost >= 1, "stopped, A reports B lost");
	CHECK(!awdl_core_running(a.core), "stopped is stopped");

	free(a.core);
	free(b.core);

	/* the phone's second MAC leaves padding and the FCS on: with them no neighbour was ever taken */
	{
		uint32_t unreadable;
		uint8_t cut[64] = { 0 };

		CHECK(!found_with_trailer(1, &unreadable) && unreadable > 50, "left on, the engine refuses the neighbour's frames");
		CHECK(found_with_trailer(2, &unreadable) && unreadable == 0, "cut, each finds the other");
		CHECK(awdl_air_length(cut, sizeof(cut)) == sizeof(cut), "a frame that is not AWDL's keeps its length");
	}
	if (failures) {
		printf("awdl_engine: %d FAILED\n", failures);
		return 1;
	}
	printf("awdl_engine: ok\n");
	return 0;
}
