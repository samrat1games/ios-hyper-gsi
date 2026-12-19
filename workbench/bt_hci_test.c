/*
 * Bluetooth's H4 packets and what is answered or changed between bluetoothd and the controller
 * (drivers/board/bt_hci.h), as it is: a packet's length from its first bytes, the answers given in the
 * kernel with the data bluetoothd's parsers read, what goes to the controller untouched, and the
 * controller's packets as bluetoothd is to see them.
 *
 *   bt_hci_test SCENARIO
 */
#include "fakekernel.h"
#include "board/bt_hci.h"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static uint8_t event[300];

/* a command: its opcode, then its parameters */
static unsigned
command(uint8_t *c, uint16_t op, const uint8_t *parameters, uint8_t length)
{
	c[0] = BT_H4_COMMAND;
	c[1] = (uint8_t)op;
	c[2] = (uint8_t)(op >> 8);
	c[3] = length;
	if (length != 0) {
		memcpy(c + 4, parameters, length);
	}
	return 4u + length;
}

/* the event is a Command Complete for OP, status 0, with DATA bytes after it */
static bool
completes(unsigned length, uint16_t op, unsigned data)
{
	return length == 7 + data && event[0] == BT_H4_EVENT && event[1] == 0x0e && event[2] == 4 + data && event[3] == 1 &&
	       event[4] == (uint8_t)op && event[5] == (uint8_t)(op >> 8) && event[6] == 0;
}

/* ---- scenarios ---------------------------------------------------------------------------------- */

/* each type's length from its header, and nothing until there is enough of the header to say */
static void
lengths(void)
{
	static const struct { uint8_t b[5]; unsigned have, length; } cases[] = {
		{ { 1, 0x03, 0x0c, 0 }, 4, 4 }, { { 1, 0x01, 0xfc, 6 }, 4, 10 }, { { 1, 0x01, 0xfc }, 3, 0 },
		{ { 2, 0x01, 0x20, 0x10, 0x01 }, 5, 5 + 0x110 }, { { 2, 0x01, 0x20, 0x10 }, 4, 0 },
		{ { 3, 0x01, 0x00, 60 }, 4, 64 },
		{ { 4, 0x0e, 4 }, 3, 7 }, { { 4, 0x0e }, 2, 0 }, { { 4, 0x3e, 255 }, 3, 258 },
		{ { 5, 0x01, 0x00, 0xff, 0xff }, 5, 5 + 0x3fff }, { { 5, 0, 0, 0x10, 0x40 }, 5, 5 + 0x10 },
		{ { 6, 0, 0, 0, 0 }, 5, 0 }, { { 0, 0, 0, 0, 0 }, 5, 0 }, { { 1 }, 0, 0 },
	};

	for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		CHECK(bt_h4_length(cases[i].b, cases[i].have) == cases[i].length, "case %u: %u, not %u", i, bt_h4_length(cases[i].b,
		    cases[i].have), cases[i].length);
	}
	CHECK(bt_h4_length((const uint8_t[]){ 5, 0, 0, 0xff, 0xff }, 5) <= BT_H4_MOST, "nothing is longer than the longest");
}

/* what a host wrote, as a run of bytes: the whole packet at its head, nothing until it is all there, and a run that is
 * no host's thrown away */
static void
from_host(void)
{
	static const uint8_t reset[] = { 1, 0x03, 0x0c, 0, 2, 0x01, 0x20, 3, 0, 7, 8, 9 };
	uint8_t big[] = { 2, 0x01, 0x20, 0xff, 0x3f };

	CHECK(bt_h4_from_host(reset, 0, 100) == 0, "nothing: nothing yet");
	CHECK(bt_h4_from_host((const uint8_t[]){ 4 }, 0, 100) == 0, "nothing, whatever is in the queue past it");
	CHECK(bt_h4_from_host(reset, 3, 100) == 0, "a header not all there: nothing yet");
	CHECK(bt_h4_from_host(reset, 4, 100) == 4 && bt_h4_from_host(reset, 12, 100) == 4, "HCI_Reset, whatever comes after it");
	CHECK(bt_h4_from_host(reset + 4, 7, 100) == 0 && bt_h4_from_host(reset + 4, 8, 100) == 8, "an ACL packet once it is whole");
	CHECK(bt_h4_from_host((const uint8_t[]){ 4, 0x0e, 0 }, 3, 100) == -1, "an event: no host's");
	CHECK(bt_h4_from_host((const uint8_t[]){ 4 }, 1, 100) == -1, "the start of one, already");
	CHECK(bt_h4_from_host((const uint8_t[]){ 9, 0, 0, 0 }, 4, 100) == 0, "a type there is not, too few bytes to say");
	CHECK(bt_h4_from_host((const uint8_t[]){ 9, 0, 0, 0, 0 }, 5, 100) == -1, "a type there is not");
	CHECK(bt_h4_from_host(big, 5, 0x3fff + 5) == 0, "longest ACL, room for it: waited for");
	CHECK(bt_h4_from_host(big, 5, 0x3fff + 4) == -1, "no room for it: never whole");
}

/* the commands that go to the controller as they are */
static void
to_the_controller(void)
{
	uint8_t c[64];
	static const uint16_t ops[] = { 0x0c03, 0x1001, 0x1002, 0x0c13, 0x200b, 0x200c, 0x0405, 0x0c5c, 0x2049, 0x204b };

	for (unsigned i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
		CHECK(bt_answer_here(c, command(c, ops[i], NULL, 0), BT_Q_DEFAULT, event, sizeof(event)) == 0, "0x%04x: sent", ops[i]);
	}
	CHECK(bt_answer_here((const uint8_t[]){ 2, 1, 0, 0, 0 }, 5, BT_Q_DEFAULT, event, sizeof(event)) == 0, "data: sent");
	CHECK(bt_answer_here((const uint8_t[]){ 1, 0x01, 0xfc }, 3, BT_Q_DEFAULT, event, sizeof(event)) == 0, "a command cut short: not ours");
}

/* Default Erroneous Data Reporting: Write done, Read done with the mode 0 -- and sent on, without the quirk */
static void
erroneous_data_reporting(void)
{
	uint8_t c[16];

	CHECK(completes(bt_answer_here(c, command(c, 0x0c5b, (const uint8_t[]){ 1 }, 1), BT_Q_DEFAULT, event, sizeof(event)), 0x0c5b, 0),
	    "write");
	CHECK(completes(bt_answer_here(c, command(c, 0x0c5a, NULL, 0), BT_Q_DEFAULT, event, sizeof(event)), 0x0c5a, 1) && event[7] == 0,
	    "read: off");
	CHECK(bt_answer_here(c, command(c, 0x0c5a, NULL, 0), BT_Q_DEFAULT & ~BT_Q_ERRDATA, event, sizeof(event)) == 0, "without it: sent");
}

/* LE Read Periodic Advertiser List Size: sixteen, said here */
static void
legacy_le(void)
{
	uint8_t c[16];

	CHECK(completes(bt_answer_here(c, command(c, 0x204a, NULL, 0), BT_Q_DEFAULT, event, sizeof(event)), 0x204a, 1) && event[7] == 0x10,
	    "sixteen");
	CHECK(bt_answer_here(c, command(c, 0x204a, NULL, 0), BT_Q_DEFAULT & ~BT_Q_LEGACY_LE, event, sizeof(event)) == 0, "without it: sent");
}

/* the LE commands a Qualcomm controller refuses: done here (0x2007 with its power level, 0 dBm) -- sent on, without it */
static void
qualcomm_le(void)
{
	static const uint16_t ops[] = { 0x2007, 0x2024, 0x2031, 0x2074, 0x207d };
	uint8_t c[16];

	for (unsigned i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
		unsigned data = ops[i] == 0x2007 ? 1 : 0;

		CHECK(completes(bt_answer_here(c, command(c, ops[i], (const uint8_t[]){ 0, 0, 0, 0 }, ops[i] == 0x2007 ? 0 : 4), BT_Q_DEFAULT,
		    event, sizeof(event)), ops[i], data) && (data == 0 || event[7] == 0), "0x%04x: done here", ops[i]);
		CHECK(bt_answer_here(c, command(c, ops[i], NULL, 0), BT_Q_DEFAULT & ~BT_Q_QCA_LE, event, sizeof(event)) == 0,
		    "0x%04x: without it, sent", ops[i]);
	}
	CHECK(bt_answer_here(c, command(c, 0x2008, NULL, 0), BT_Q_DEFAULT, event, sizeof(event)) == 0, "another LE command: sent");
}

/* vendor commands: done, with what each parser reads after the status and no more */
static void
vendor_commands(void)
{
	static const struct { uint16_t op; uint8_t sub; unsigned data; int first; } cases[] = {
		{ 0xfd1b, 0, 64, 0x51 }, { 0xfce2, 0x15, 16, 0 }, { 0xfce2, 0x36, 16, 0 }, { 0xfce2, 0x0d, 8, 0 }, { 0xfce2, 0x2d, 4, 0 },
		{ 0xfce2, 0x05, 1, 0 }, { 0xfce2, 0x0a, 1, 0 }, { 0xfce2, 0x01, 0, 0 }, { 0xfd48, 0, 1, 0 }, { 0xfce9, 0, 0, 0 },
		{ 0xfc01, 0, 0, 0 }, { 0xfc6f, 0, 0, 0 },
	};
	uint8_t c[16];

	for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		unsigned n = bt_answer_here(c, command(c, cases[i].op, &cases[i].sub, 1), BT_Q_DEFAULT, event, sizeof(event));
		bool zeros = true;

		for (unsigned k = 0; k < cases[i].data; k++) {
			zeros &= event[7 + k] == (k == 0 ? (uint8_t)cases[i].first : 0);
		}
		CHECK(completes(n, cases[i].op, cases[i].data) && zeros, "0x%04x sub 0x%02x: %u bytes", cases[i].op, cases[i].sub, n);
	}
	CHECK(bt_answer_here(c, command(c, 0xfce2, NULL, 0), BT_Q_DEFAULT, event, sizeof(event)) == 7, "no sub-command: none");
	CHECK(bt_answer_here(c, command(c, 0xfd1b, NULL, 0), BT_Q_DEFAULT & ~BT_Q_VENDOR, event, sizeof(event)) == 0, "without it: sent");
	CHECK(bt_answer_here(c, command(c, 0xfd1b, NULL, 0), BT_Q_DEFAULT, event, 70) == 0, "no room for the answer: none");
	CHECK(bt_answer_here(c, command(c, 0xfd1b, NULL, 0), BT_Q_DEFAULT, event, 71) == 71, "room for it to the byte: made");
}

/* the controller's own vendor events are not handed on; other events are, untouched */
static void
vendor_events(void)
{
	uint8_t p[] = { 4, 0xff, 2, 0x12, 0x34 }, q[] = { 4, 0x0e, 4, 1, 0x03, 0x0c, 0 }, r[] = { 4, 0x0e, 4, 1, 0x03, 0x0c, 0 };

	CHECK(bt_rewrite(p, sizeof(p), BT_Q_DEFAULT) == 0, "a vendor event: dropped");
	CHECK(bt_rewrite((uint8_t[]){ 4, 0xff, 0 }, 3, BT_Q_DEFAULT) == 0, "an empty one too");
	CHECK(bt_rewrite(p, sizeof(p), BT_Q_DEFAULT & ~BT_Q_VENDOR_EVENTS) == sizeof(p), "without it: handed on");
	CHECK(bt_rewrite(q, sizeof(q), BT_Q_DEFAULT) == sizeof(q) && memcmp(q, r, sizeof(q)) == 0, "HCI_Reset's answer: as it is");
}

/* Read Local Supported Commands: the LE commands and the reporting said, the rest as the controller has it */
static void
supported_commands(void)
{
	uint8_t p[7 + 64], before[7 + 64];

	memset(p, 0, sizeof(p));
	p[0] = 4;
	p[1] = 0x0e;
	p[2] = 4 + 64;
	p[3] = 1;
	p[4] = 0x02;
	p[5] = 0x10;
	p[7 + 5] = 0x80;                        /* (a bit of the controller's own) */
	memcpy(before, p, sizeof(p));
	CHECK(bt_rewrite(p, sizeof(p), BT_Q_DEFAULT) == sizeof(p), "handed on");
	CHECK(p[7 + 25] == 0xf7 && p[7 + 26] == 0xff && p[7 + 27] == 0xff && p[7 + 28] == 0x7f && p[7 + 24] == 0x60 && p[7 + 18] == 0x0c,
	    "the LE commands and the reporting: %02x %02x %02x %02x %02x %02x", p[32], p[33], p[34], p[35], p[31], p[25]);
	CHECK(p[7 + 5] == 0x80 && p[7 + 63] == 0, "the controller's own bits kept");
	memcpy(p, before, sizeof(p));
	p[6] = 1;                               /* (an error: no bits to speak of) */
	CHECK(bt_rewrite(p, sizeof(p), BT_Q_DEFAULT) == sizeof(p) && p[7 + 25] == 0, "a failed read: as it is");
	memcpy(p, before, sizeof(p));
	CHECK(bt_rewrite(p, sizeof(p) - 1, BT_Q_DEFAULT) == sizeof(p) - 1 && p[7 + 25] == 0, "a short one: as it is");
	CHECK(bt_rewrite(p, sizeof(p), BT_Q_DEFAULT & ~BT_Q_ERRDATA) == sizeof(p) && p[7 + 18] == 0 && p[7 + 25] == 0xf7,
	    "the reporting said only when it is answered");
}

/* a Command Complete from the controller for OP with STATUS (and DATA bytes after it), into P: its length */
static unsigned
controller_completes(uint8_t *p, uint16_t op, uint8_t status, unsigned data)
{
	memset(p, 0, 7 + data);
	p[0] = BT_H4_EVENT;
	p[1] = 0x0e;
	p[2] = (uint8_t)(4 + data);
	p[3] = 1;
	p[4] = (uint8_t)op;
	p[5] = (uint8_t)(op >> 8);
	p[6] = status;
	return 7 + data;
}

/*
 * BT_Q_ADV_ADDR: a set's random address before the set is made is kept and answered here, and goes to the controller
 * once the set's parameters are answered, that answer held back until the controller has taken the address; a set
 * that is there gets its address at once; a reset, a removed set and a refused 0x2036 leave nothing behind.
 */
static void
advertising_set_address(void)
{
	static const uint8_t address[7] = { 2, 0x11, 0x22, 0x33, 0x44, 0x55, 0xc6 };
	static const uint8_t params[25] = { 2 };
	struct bt_adv_addr s;
	uint8_t c[64], p[64], out[16];
	unsigned n, length, out_length;

	bt_adv_addr_reset(&s);
	/* set 2's address before its parameters: kept, answered done here */
	n = command(c, 0x2035, address, sizeof(address));
	length = bt_adv_addr_command(&s, c, n, event, sizeof(event));
	CHECK(completes(length, 0x2035, 0), "the early address answered here (%u)", length);
	CHECK(s.pending == 1u << 2 && memcmp(s.addr[2], address + 1, 6) == 0 && s.kept == 1, "kept for set 2");
	/* its parameters go on; their answer is held and our address sent */
	n = command(c, 0x2036, params, sizeof(params));
	CHECK(bt_adv_addr_command(&s, c, n, event, sizeof(event)) == 0, "0x2036 goes to the controller");
	n = controller_completes(p, 0x2036, 0, 1);
	p[7] = 0xf9;                            /* (the power it chose) */
	length = bt_adv_addr_event(&s, p, n, sizeof(p), out, &out_length);
	CHECK(length == 0, "the 0x2036 answer held back (%u)", length);
	CHECK(out_length == 11 && out[0] == BT_H4_COMMAND && out[1] == 0x35 && out[2] == 0x20 && out[3] == 7 && out[4] == 2 &&
	    memcmp(out + 5, address + 1, 6) == 0, "our 0x2035 for set 2 (%u bytes)", out_length);
	CHECK(s.made == 1u << 2 && s.pending == 0 && s.ours_out && s.sent == 1, "set 2 made, the address out");
	/* the controller takes it: bluetoothd gets the held 0x2036 answer, not ours */
	n = controller_completes(p, 0x2035, 0, 0);
	length = bt_adv_addr_event(&s, p, n, sizeof(p), out, &out_length);
	CHECK(length == 8 && p[4] == 0x36 && p[5] == 0x20 && p[6] == 0 && p[7] == 0xf9 && out_length == 0 && !s.ours_out &&
	    s.ours_status == 0, "the held answer handed on in place of ours (%u)", length);
	/* the set is there now: its next address goes straight to the controller, and its answer to bluetoothd */
	n = command(c, 0x2035, address, sizeof(address));
	CHECK(bt_adv_addr_command(&s, c, n, event, sizeof(event)) == 0, "an address for a made set goes on");
	n = controller_completes(p, 0x2035, 0, 0);
	CHECK(bt_adv_addr_event(&s, p, n, sizeof(p), out, &out_length) == n && out_length == 0, "and its answer is bluetoothd's");
	/* removed: an address for it is kept again */
	n = command(c, 0x203c, address, 1);
	(void)bt_adv_addr_command(&s, c, n, event, sizeof(event));
	CHECK(s.made == 0, "set 2 removed");
	n = command(c, 0x2035, address, sizeof(address));
	CHECK(completes(bt_adv_addr_command(&s, c, n, event, sizeof(event)), 0x2035, 0), "kept again after the removal");
	/* a refused 0x2036: handed on as it is, the address still waits */
	n = command(c, 0x2036, params, sizeof(params));
	(void)bt_adv_addr_command(&s, c, n, event, sizeof(event));
	n = controller_completes(p, 0x2036, 0x12, 1);
	CHECK(bt_adv_addr_event(&s, p, n, sizeof(p), out, &out_length) == n && out_length == 0 && s.pending == 1u << 2 && s.made == 0,
	    "a refused 0x2036 handed on, nothing sent");
	/* a reset forgets it all */
	n = command(c, 0x0c03, NULL, 0);
	(void)bt_adv_addr_command(&s, c, n, event, sizeof(event));
	CHECK(s.pending == 0 && s.made == 0 && s.params_set == -1, "the reset forgets the sets");
	/* other events and short ones untouched; an out-of-range set goes on */
	n = controller_completes(p, 0x0c03, 0, 0);
	CHECK(bt_adv_addr_event(&s, p, n, sizeof(p), out, &out_length) == n && out_length == 0, "another answer untouched");
	CHECK(bt_adv_addr_event(&s, p, 3, sizeof(p), out, &out_length) == 3, "a short packet untouched");
	{
		uint8_t far[7] = { 16, 1, 2, 3, 4, 5, 6 };

		n = command(c, 0x2035, far, sizeof(far));
		CHECK(bt_adv_addr_command(&s, c, n, event, sizeof(event)) == 0, "set 16 is not one kept here");
		n = command(c, 0x2035, address, 3);
		CHECK(bt_adv_addr_command(&s, c, n, event, sizeof(event)) == 0, "a short 0x2035 goes on");
	}
}

/*
 * A set bluetoothd never makes with 0x2036: its first 0x2037 is held, the set made here (0x2036, then the kept address),
 * their answers swallowed, then bluetoothd's 0x2037 goes on; a made set's commands and other sets' enables go straight
 * on; an enable of an unmade set is held the same way, with no address kept: public, no 0x2035.
 */
static void
advertising_set_made_here(void)
{
	static const uint8_t address[7] = { 1, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xcf };
	uint8_t data[4 + 27] = { 1, 3, 1, 27, 2, 1, 6 };
	struct bt_adv_addr s;
	uint8_t c[300], p[64], out[300];
	unsigned n, out_length;

	bt_adv_addr_reset(&s);
	n = command(c, 0x2035, address, sizeof(address));
	CHECK(completes(bt_adv_addr_command(&s, c, n, event, sizeof(event)), 0x2035, 0), "address kept for set 1");
	n = command(c, 0x2037, data, sizeof(data));
	CHECK(bt_adv_addr_command(&s, c, n, event, sizeof(event)) == 0, "0x2037 not answered here");
	CHECK(bt_adv_addr_before(&s, c, n, out, &out_length), "0x2037 for unmade set 1 held");
	CHECK(out_length == 29 && out[1] == 0x36 && out[2] == 0x20 && out[3] == 25 && out[4] == 1 && out[5] == 0x10 &&
	    out[4 + 10] == 1 && out[4 + 9] == 0x07, "our 0x2036: set 1, legacy, random address, 3 channels (%u)", out_length);
	CHECK(s.made == 1u << 1 && s.pending == 0, "set 1 counted as made, its address in the chain");
	/* a second command while the chain is out is not held again */
	CHECK(!bt_adv_addr_before(&s, c, n, out, &out_length), "one chain at a time");
	/* 0x2036 answered: our 0x2035 next, nothing for bluetoothd */
	n = controller_completes(p, 0x2036, 0, 1);
	CHECK(bt_adv_addr_event(&s, p, n, sizeof(p), out, &out_length) == 0, "0x2036 answer swallowed");
	CHECK(out_length == 11 && out[1] == 0x35 && out[4] == 1 && memcmp(out + 5, address + 1, 6) == 0, "then our 0x2035");
	/* an unrelated answer in between goes to bluetoothd */
	n = controller_completes(p, 0x0c14, 0, 0);
	CHECK(bt_adv_addr_event(&s, p, n, sizeof(p), out, &out_length) == n && out_length == 0, "another answer handed on");
	/* 0x2035 answered: bluetoothd's held 0x2037 goes on, whole */
	n = controller_completes(p, 0x2035, 0, 0);
	CHECK(bt_adv_addr_event(&s, p, n, sizeof(p), out, &out_length) == 0, "0x2035 answer swallowed");
	CHECK(out_length == 4 + sizeof(data) && out[1] == 0x37 && out[2] == 0x20 && memcmp(out + 4, data, sizeof(data)) == 0,
	    "bluetoothd's 0x2037 sent (%u)", out_length);
	CHECK(s.chain_count == 0 && s.chain_status[0] == 0 && s.chain_status[1] == 0 && s.made_here == 1, "chain done");
	/* its answer is bluetoothd's */
	n = controller_completes(p, 0x2037, 0, 0);
	CHECK(bt_adv_addr_event(&s, p, n, sizeof(p), out, &out_length) == n && out_length == 0, "0x2037 answer handed on");
	/* set 1 is made now: its enable goes straight on */
	{
		uint8_t enable[6] = { 1, 1, 1, 0, 0, 0 };

		n = command(c, 0x2039, enable, sizeof(enable));
		CHECK(!bt_adv_addr_before(&s, c, n, out, &out_length), "enable of a made set goes on");
		/* set 3, unmade, no address: held, public address, one command of ours */
		enable[2] = 3;
		n = command(c, 0x2039, enable, sizeof(enable));
		CHECK(bt_adv_addr_before(&s, c, n, out, &out_length) && out[4] == 3 && out[4 + 10] == 0 && s.chain_count == 1,
		    "enable of unmade set 3 held, public address");
		n = controller_completes(p, 0x2036, 0x12, 1);
		CHECK(bt_adv_addr_event(&s, p, n, sizeof(p), out, &out_length) == 0 && out_length == 4 + 6 && out[1] == 0x39 &&
		    s.chain_status[0] == 0x12, "a refused 0x2036: bluetoothd's enable goes on anyway (%u)", out_length);
		/* a disable is never held */
		enable[0] = 0;
		enable[2] = 4;
		n = command(c, 0x2039, enable, sizeof(enable));
		CHECK(!bt_adv_addr_before(&s, c, n, out, &out_length), "a disable goes on");
	}
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "lengths", lengths }, { "from_host", from_host }, { "to_the_controller", to_the_controller }, { "erroneous_data_reporting", erroneous_data_reporting },
		{ "legacy_le", legacy_le }, { "vendor_commands", vendor_commands }, { "vendor_events", vendor_events },
		{ "supported_commands", supported_commands }, { "qualcomm_le", qualcomm_le },
		{ "advertising_set_address", advertising_set_address }, { "advertising_set_made_here", advertising_set_made_here },
	};

	if (argc < 2) {
		for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
			printf("%s\n", scenarios[i].name);
		}
		return 0;
	}
	for (unsigned i = 0; i < sizeof(scenarios) / sizeof(scenarios[0]); i++) {
		if (strcmp(argv[1], scenarios[i].name) == 0) {
			scenarios[i].run();
			fprintf(stderr, "%-24s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
