/* How AWDL's frames are sent (drivers/board/awdl_send.h): the rate's steps, the window's end, a frame nobody acknowledged. */
#include <stdio.h>

#include "awdl_send.h"

static int failures;
#define CHECK(c, what) do { if (!(c)) { printf("FAIL: %s (%s:%d)\n", what, __FILE__, __LINE__); failures++; } } while (0)

static void
results(struct awdl_rate *r, unsigned used, int acked, unsigned n, uint64_t now)
{
	while (n--) {
		awdl_rate_result(r, used, acked, now);
	}
}

int
main(void)
{
	struct awdl_rate r;

	awdl_rate_start(&r, 2);
	CHECK(r.now == 0 && awdl_rate_for(&r, 1) == 0, "the firmware's own rate first");
	results(&r, 0, 1, 15, 0);
	CHECK(r.now == 0, "not up before 16");
	results(&r, 0, 1, 1, 0);
	CHECK(r.now == 1, "up after 16");
	results(&r, 1, 1, 16, 0);
	CHECK(r.now == 2, "up again");
	results(&r, 2, 1, 100, 0);
	CHECK(r.now == 2, "no higher than the highest");
	CHECK(awdl_rate_for(&r, 1) == 2 && awdl_rate_for(&r, 2) == 1 && awdl_rate_for(&r, 3) == 0, "each try slower");
	results(&r, 2, 0, 2, 1000);
	results(&r, 2, 1, 1, 1000);
	results(&r, 2, 0, 2, 1000);
	CHECK(r.now == 2, "two lost, one not, two lost: stays");
	results(&r, 2, 0, 1, 1000);
	CHECK(r.now == 1 && r.most == 2, "three in a row: down, and it may come back");
	results(&r, 1, 1, 40, 2000);
	CHECK(r.now == 1, "not up within 3 s");
	results(&r, 2, 0, 9, 2000);
	CHECK(r.now == 1, "an older rate's losses do not count");
	results(&r, 1, 1, 1, 3001000);
	CHECK(r.now == 2, "up after 3 s");

	awdl_rate_start(&r, 2);
	for (unsigned k = 1; k <= 3; k++) {
		results(&r, 0, 1, 16, k * 4000000ull);
		CHECK(r.now == 1, "tried");
		results(&r, 1, 0, 3, k * 4000000ull);
		CHECK(r.now == 0 && r.most == (k < 3 ? 2u : 0u), "a rate that never worked is given up the third time");
	}
	results(&r, 0, 1, 500, 99000000);
	CHECK(r.now == 0, "for good");
	results(&r, 0, 0, 50, 99000000);
	CHECK(r.now == 0, "nothing under the lowest");
	awdl_rate_start(&r, 0);
	results(&r, 0, 1, 500, 0);
	CHECK(r.now == 0, "the old way stays the old way");
	awdl_rate_start(&r, 99);
	CHECK(r.most == AWDL_RATES - 1, "never past the table");

	CHECK(awdl_send_us(0, 1540) > 2000 && awdl_send_us(0, 1540) < 2500, "1540 bytes at 6 Mb/s: 2.2 ms");
	CHECK(awdl_send_us(2, 1540) < 500, "at 54 Mb/s under half a ms");
	CHECK(awdl_send_us(77, 1540) == awdl_send_us(0, 1540), "an unknown rate is the slowest");
	CHECK(awdl_send_in_time(1000, 0, 500, 1500) && !awdl_send_in_time(1001, 0, 500, 1500), "the last moment");
	CHECK(!awdl_send_in_time(1000, 300, 500, 1500), "the frames ahead count");
	CHECK(!awdl_send_in_time(5000, 0, 1, 0), "a window long over");

	CHECK(awdl_send_verdict(1, 1, 9000, 500, 1) == AWDL_SEND_ACKED, "acknowledged is acknowledged, late or not");
	CHECK(awdl_send_verdict(0, 1, 0, 500, 60000) == AWDL_SEND_AGAIN, "again while there is time");
	CHECK(awdl_send_verdict(0, AWDL_SEND_TRIES, 0, 500, 60000) == AWDL_SEND_LOST, "not for ever");
	CHECK(awdl_send_verdict(0, 1, 58000, 500, 60000) == AWDL_SEND_NEXT_WINDOW, "at the window's end: the next one");
	CHECK(awdl_send_verdict(0, AWDL_SEND_TRIES, 58000, 500, 60000) == AWDL_SEND_NEXT_WINDOW, "there even after the last try");
	printf(failures ? "awdl_send: %d failed\n" : "awdl_send: ok\n", failures);
	return failures != 0;
}
