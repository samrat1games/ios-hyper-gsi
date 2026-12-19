/*
 * How AWDL's frames are sent on one channel (drivers/board/pk.c): at which rate, whether a frame can still reach its neighbour
 * before that one leaves the channel, and what becomes of one nobody acknowledged. No calls to the system
 * (workbench/awdl_send_test.c runs it on the host).
 */
#ifndef AWDL_SEND_H
#define AWDL_SEND_H

#include <stdint.h>

#define AWDL_RATES      3u
#define AWDL_SEND_TRIES 3u
#define AWDL_SEND_EDGE  3000u   /* us before the window's end: a loss there says nothing about the rate */

/* 0: the firmware's own choice for a management frame (6 Mb/s); the others in Mb/s, OFDM */
static const unsigned awdl_rate_mbps[AWDL_RATES] = { 0, 24, 54 };

/* what a frame of BYTES takes on the air at RATE, with the wait before it and the acknowledgement, in us */
static inline unsigned
awdl_send_us(unsigned rate, unsigned bytes)
{
	unsigned mbps = rate < AWDL_RATES && awdl_rate_mbps[rate] ? awdl_rate_mbps[rate] : 6;

	return 200 + bytes * 8 / mbps;
}

/*
 * The rate: one step up after 16 frames in a row acknowledged, one down after 3 in a row that were not, and then not up again
 * for 3 s. A rate that fell three times before anything was acknowledged at it is not tried again.
 */
struct awdl_rate {
	unsigned now, most, good, bad;
	unsigned proven;                /* the rates something was acknowledged at, a bit each */
	unsigned falls;                 /* from rates that are not */
	uint64_t up_after;
};

static inline void
awdl_rate_start(struct awdl_rate *r, unsigned most)
{
	*r = (struct awdl_rate){ .most = most < AWDL_RATES ? most : AWDL_RATES - 1, .proven = 1 };
}

/* a frame's TRY (1 the first): the rate, then one lower, then the firmware's */
static inline unsigned
awdl_rate_for(const struct awdl_rate *r, unsigned try)
{
	return try <= 1 ? r->now : try == 2 && r->now > 1 ? r->now - 1 : 0;
}

static inline void
awdl_rate_result(struct awdl_rate *r, unsigned used, int acked, uint64_t now)
{
	if (acked) {
		r->proven |= 1u << used;
	}
	if (used != r->now) {
		return;                 /* (an older rate's, or a second try's) */
	}
	if (acked) {
		r->bad = 0;
		if (++r->good >= 16 && r->now < r->most && now >= r->up_after) {
			r->now++;
			r->good = 0;
		}
		return;
	}
	r->good = 0;
	if (++r->bad < 3 || r->now == 0) {
		return;
	}
	if (!(r->proven & (1u << r->now)) && ++r->falls >= 3) {
		r->most = r->now - 1;
		r->falls = 0;
	}
	r->now--;
	r->bad = 0;
	r->up_after = now + 3000000;
}

/* can a frame that goes out after AHEAD us of others still be acknowledged before UNTIL? */
static inline int
awdl_send_in_time(uint64_t now, unsigned ahead, unsigned takes, uint64_t until)
{
	return now + ahead + takes <= until;
}

enum awdl_verdict { AWDL_SEND_ACKED, AWDL_SEND_AGAIN, AWDL_SEND_NEXT_WINDOW, AWDL_SEND_LOST };

/* a frame not acknowledged on its TRY: again while the window lasts; at its end, in the next one; else it is lost */
static inline enum awdl_verdict
awdl_send_verdict(int acked, unsigned try, uint64_t now, unsigned takes, uint64_t until)
{
	if (acked) {
		return AWDL_SEND_ACKED;
	}
	if (now + AWDL_SEND_EDGE > until || now + takes > until) {
		return AWDL_SEND_NEXT_WINDOW;
	}
	return try < AWDL_SEND_TRIES ? AWDL_SEND_AGAIN : AWDL_SEND_LOST;
}

#endif /* AWDL_SEND_H */
