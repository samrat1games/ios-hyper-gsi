/*
 * The keys of HID keyboards (userland/userland/src/hid_keys.h), on the host:
 *   cc -O1 -g -fsanitize=address,undefined -Wall -Wextra -o /tmp/hid_keys_test workbench/hid_keys_test.c && /tmp/hid_keys_test
 */
#include <stdio.h>
#include <stdlib.h>

#include "../userland/userland/src/hid_keys.h"

static char said[512];
static int failed;

static void
tell(void *context, uint16_t page, uint16_t usage, bool down)
{
	size_t n = strlen(said);

	(void)context;
	snprintf(said + n, sizeof(said) - n, "%s%x:%x ", down ? "+" : "-", page, usage);
}

static void
expect(const char *what, const char *want)
{
	if (strcmp(said, want) != 0) {
		printf("FAIL %s: \"%s\", not \"%s\"\n", what, said, want);
		failed++;
	} else {
		printf("ok   %s\n", what);
	}
	said[0] = 0;
}

/* the boot keyboard of the HID specification (appendix B.1), LEDs and all */
static const uint8_t boot[] = {
	0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x08,
	0x81, 0x02, 0x95, 0x01, 0x75, 0x08, 0x81, 0x01, 0x95, 0x05, 0x75, 0x01, 0x05, 0x08, 0x19, 0x01, 0x29, 0x05, 0x91, 0x02,
	0x95, 0x01, 0x75, 0x03, 0x91, 0x01, 0x95, 0x06, 0x75, 0x08, 0x15, 0x00, 0x25, 0x65, 0x05, 0x07, 0x19, 0x00, 0x29, 0x65,
	0x81, 0x00, 0xc0,
};
/* report 1 a keyboard, report 3 three media keys as bits, report 4 one consumer usage of 16 bits */
static const uint8_t media[] = {
	0x05, 0x01, 0x09, 0x06, 0xa1, 0x01, 0x85, 0x01, 0x05, 0x07, 0x19, 0xe0, 0x29, 0xe7, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01,
	0x95, 0x08, 0x81, 0x02, 0x75, 0x08, 0x95, 0x06, 0x26, 0xff, 0x00, 0x19, 0x00, 0x2a, 0xff, 0x00, 0x81, 0x00, 0xc0,
	0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01, 0x85, 0x03, 0x15, 0x00, 0x25, 0x01, 0x75, 0x01, 0x95, 0x03, 0x09, 0xe9, 0x09, 0xea,
	0x09, 0xcd, 0x81, 0x02, 0x95, 0x05, 0x81, 0x01, 0xc0,
	0x05, 0x0c, 0x09, 0x01, 0xa1, 0x01, 0x85, 0x04, 0x15, 0x00, 0x26, 0xff, 0x03, 0x19, 0x00, 0x2a, 0xff, 0x03, 0x75, 0x10,
	0x95, 0x01, 0x81, 0x00, 0xc0,
};
/* a mouse: no keys */
static const uint8_t mouse[] = {
	0x05, 0x01, 0x09, 0x02, 0xa1, 0x01, 0x05, 0x09, 0x19, 0x01, 0x29, 0x03, 0x15, 0x00, 0x25, 0x01, 0x95, 0x03, 0x75, 0x01,
	0x81, 0x02, 0x95, 0x01, 0x75, 0x05, 0x81, 0x01, 0xc0,
};

#define REPORT(k, ...) do { const uint8_t r[] = { __VA_ARGS__ }; uint8_t *c = malloc(sizeof(r)); memcpy(c, r, sizeof(r)); \
	hid_keys_report(k, c, sizeof(r), tell, NULL); free(c); } while (0)

int
main(void)
{
	static struct hid_keys k;

	if (!hid_keys_parse(&k, boot, sizeof(boot)) || k.ids || k.fields != 2) {
		printf("FAIL boot: %u fields\n", k.fields);
		failed++;
	}
	REPORT(&k, 0x02, 0, 0x04, 0, 0, 0, 0, 0);
	expect("shift and a", "+7:e1 +7:4 ");
	REPORT(&k, 0x02, 0, 0x04, 0x05, 0, 0, 0, 0);
	expect("b as well", "+7:5 ");
	REPORT(&k, 0x02, 0, 1, 1, 1, 1, 1, 1);
	expect("roll over says nothing", "");
	REPORT(&k, 0x00, 0, 0x05, 0, 0, 0, 0, 0);
	expect("shift and a up, b stays", "-7:e1 -7:4 ");
	REPORT(&k, 0x00, 0);
	expect("a short report", "-7:5 ");
	REPORT(&k, 0x01, 0, 0x28, 0, 0, 0, 0, 0);
	said[0] = 0;
	hid_keys_release(&k, tell, NULL);
	expect("gone: what was held", "-7:e0 -7:28 ");

	if (!hid_keys_parse(&k, media, sizeof(media)) || !k.ids || k.fields != 4) {
		printf("FAIL media: %u fields\n", k.fields);
		failed++;
	}
	REPORT(&k, 1, 0, 0x2c, 0, 0, 0, 0, 0);
	expect("report 1: space", "+7:2c ");
	REPORT(&k, 3, 0x01);
	expect("report 3: volume up, space stays", "+c:e9 ");
	REPORT(&k, 3, 0x04);
	expect("report 3: play", "-c:e9 +c:cd ");
	REPORT(&k, 4, 0x23, 0x02);
	expect("report 4: home", "+c:223 ");
	REPORT(&k, 4, 0, 0);
	expect("report 4: up", "-c:223 ");
	REPORT(&k, 9, 0xff, 0xff);
	expect("a report of no keys", "");
	hid_keys_report(&k, NULL, 0, tell, NULL);
	expect("an empty report", "");

	if (!hid_keys_parse(&k, mouse, sizeof(mouse)) || k.fields != 0) {
		printf("FAIL mouse\n");
		failed++;
	}
	/* descriptors and reports of chance: nothing read or written outside (the sanitizers say) */
	srand(1);
	for (int i = 0; i < 300000; i++) {
		size_t n = (size_t)rand() % 80, m = (size_t)rand() % 12;
		const uint8_t *from = i % 3 == 0 ? boot : i % 3 == 1 ? media : NULL;
		size_t whole = from == boot ? sizeof(boot) : sizeof(media);
		uint8_t *d, *r = malloc(m + 1);

		if (from != NULL && n > whole) {
			n = whole;
		}
		d = malloc(n + 1);
		for (size_t b = 0; b < n; b++) {
			d[b] = from != NULL ? from[b] : (uint8_t)rand();
		}
		for (int c = 0; c < 3 && n != 0; c++) {
			d[(size_t)rand() % n] = (uint8_t)rand();
		}
		if (hid_keys_parse(&k, d, n)) {
			for (int c = 0; c < 3; c++) {
				for (size_t b = 0; b < m; b++) {
					r[b] = (uint8_t)rand();
				}
				r[0] = k.ids && k.fields != 0 ? k.field[0].report : r[0];
				hid_keys_report(&k, r, m, tell, NULL);
				said[0] = 0;
			}
			hid_keys_release(&k, tell, NULL);
			said[0] = 0;
		}
		free(d);
		free(r);
	}
	printf("%s\n", failed ? "FAILED" : "all good");
	return failed != 0;
}
