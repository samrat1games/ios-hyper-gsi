/* the host's test of drivers/board/apn.h (2026-12-16, issue #7) */
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#define strlcpy(to, from, size) ((void)snprintf(to, size, "%s", from))
#include "../drivers/board/apn.h"

static int failed;
#define CHECK(x, ...) do { if (!(x)) { failed = 1; printf("line %d: ", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void
expect(const char *what, const struct apn_list *list, const char *iccid, int mcc, int mnc, const char *want)
{
	char got[400] = "";
	struct apn_choice c;

	for (unsigned turn = 0; turn < 40 && apn_choose(list, iccid, mcc, mnc, turn, &c); turn++) {
		snprintf(got + strlen(got), sizeof(got) - strlen(got), "%s%u:%s", turn ? " " : "", c.profile, c.apn);
	}
	CHECK(strcmp(got, want) == 0, "%s: \"%s\", not \"%s\"", what, got, want);
}

int
main(void)
{
	/* the tester's lists: what the China Unicom SIM left, and that SIM's only profile */
	static const struct apn_list unicom = { 6, { { 1, "3GNET" }, { 2, "3GWAP" }, { 3, "WONET" }, { 4, "IMS" }, { 5, "SOS" }, { 6, "SOS" } } };
	static const struct apn_list one = { 1, { { 1, "3GNET" } } }, none = { 0 };
	static const struct apn_list mobile = { 3, { { 1, "CMWAP" }, { 2, "IMS" }, { 3, "CMNET" } } };
	static const struct apn_list swiss = { 3, { { 1, "gprs.swisscom.ch" }, { 2, "event.swisscom.ch" }, { 3, "IMS" } } };

	expect("China Mobile's SIM, Unicom's list", &unicom, "898600", 460, 0, "0:CMNET 0:cmnet 1:3GNET 3:WONET");
	expect("China Unicom's SIM", &one, "898601", 460, 1, "1:3GNET 0:3GNET 0:3gnet");
	expect("China Unicom's SIM, Mobile's list", &mobile, "898601", 460, 1, "0:3GNET 0:3gnet 3:CMNET");
	expect("China Mobile's own list, another order", &mobile, "898600", 460, 0, "3:CMNET 0:CMNET 0:cmnet");
	expect("no ICCID read: by the network", &none, "", 460, 11, "0:CTNET 0:ctnet");
	expect("roaming: the SIM's carrier, not the network's", &none, "898601", 454, 0, "0:3GNET 0:3gnet");
	expect("a Swiss SIM at home", &swiss, "894101", 228, 1, "1:gprs.swisscom.ch 2:event.swisscom.ch");
	expect("a Swiss SIM in China: not China's APNs", &swiss, "894101", 460, 0, "1:gprs.swisscom.ch 2:event.swisscom.ch");
	expect("nothing known", &none, "", 0, 0, "");
	CHECK(apn_refused(3, 1042) && apn_refused(6, 27) && apn_refused(6, 33), "the APN's fault");
	CHECK(!apn_refused(3, 2001) && !apn_refused(6, 38) && !apn_refused(0, 0) && !apn_refused(2, 33), "not the APN's fault");
	CHECK(apn_same("3GNET", "3gnet") && !apn_same("3GNET", "3gnetx") && !apn_same("3gnetx", "3GNET"), "same");
	printf(failed ? "apn: FAILED\n" : "apn: ok\n");
	return failed;
}
