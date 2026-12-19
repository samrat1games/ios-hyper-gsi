/*
 * The QMI NAS parser (drivers/board/nas.c), compiled as it is, given the serving system's answer as the modem sends it.
 * What is tested: the network's name in TLV 0x12 (the Current PLMN; 0x10 is the roaming indicator) is what the network
 * sent, cut to what is kept, and nothing in it that is not printable reaches the state the log and
 * kern.hakios.cellular_operator are made from: an escape, a line's end or a stray byte is a '?', and a zero ends the name.
 * (2026-12-14) A name in UTF-16LE (China Mobile's, on the tester's phone) comes out as UTF-8, its controls a '?' all the
 * same, cut at a whole character; Get PLMN Name's UCS-2 (plmn_text, encoding 1) likewise.
 *
 *   nas_test SCENARIO
 */
#include "fakekernel.h"
#include "board/nas.c"

static int failures;
#define CHECK(cond, ...) do { if (!(cond)) { failures++; fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
	fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

static uint8_t frame[128];

/* An answer to Get Serving System (0x24): the result (success), registered on LTE, and the PLMN 262-02 named `name` */
static size_t
serving_system(const void *name, uint8_t length)
{
	size_t at = 7;

	memset(frame, 0, sizeof(frame));
	frame[0] = 2;                           /* an answer */
	frame[1] = 1;                           /* transaction 1 */
	frame[3] = 0x24;
	frame[at++] = 2, frame[at++] = 4, frame[at++] = 0;              /* the result: 0, 0 */
	at += 4;
	frame[at++] = 1, frame[at++] = 6, frame[at++] = 0;              /* the serving system: registered, CS, PS, 3GPP, 1 radio: LTE */
	frame[at++] = 1, frame[at++] = 1, frame[at++] = 1, frame[at++] = 3, frame[at++] = 1, frame[at++] = 8;
	frame[at++] = 0x12, frame[at++] = (uint8_t)(5 + length), frame[at++] = 0;
	frame[at++] = 262 & 0xff, frame[at++] = 262 >> 8, frame[at++] = 2, frame[at++] = 0, frame[at++] = length;
	memcpy(frame + at, name, length);
	at += length;
	frame[5] = (uint8_t)(at - 7);
	frame[6] = (uint8_t)((at - 7) >> 8);
	return at;
}

static bool
all_printable(const char *name)
{
	for (const char *c = name; *c != 0; c++) {
		if ((uint8_t)*c < 0x20 || (uint8_t)*c > 0x7e) {
			return false;
		}
	}
	return true;
}

static void
plain_name(void)
{
	struct hakios_nas_state state = { 0 };

	CHECK(hakios_nas_apply(&state, frame, serving_system("Telekom.de", 10)) == 1, "a change");
	CHECK(state.registered && state.mcc == 262 && state.mnc == 2, "registered with 262-02 (%u-%u)", state.mcc, state.mnc);
	CHECK(strcmp(state.operator_name, "Telekom.de") == 0, "the name as sent: \"%s\"", state.operator_name);
	CHECK(hakios_nas_apply(&state, frame, serving_system("Telekom.de", 10)) == 0, "the same again: no change");
}

static void
escape_in_name(void)
{
	static const char name[] = "Op\x1b[2J\x1b]0;x\x07\r\nnet";
	struct hakios_nas_state state = { 0 };

	CHECK(hakios_nas_apply(&state, frame, serving_system(name, sizeof(name) - 1)) == 1, "a change");
	CHECK(all_printable(state.operator_name), "nothing but printable ASCII kept");
	CHECK(strcmp(state.operator_name, "Op?[2J?]0;x???net") == 0, "each such byte a '?': \"%s\"", state.operator_name);
}

static void
utf8_and_zero(void)
{
	static const uint8_t name[] = { 'C', 'a', 'f', 0xc3, 0xa9, 0x7f, ' ', 'M', 0, 'X', 'Y' };
	struct hakios_nas_state state = { 0 };

	CHECK(hakios_nas_apply(&state, frame, serving_system(name, sizeof(name))) == 1, "a change");
	CHECK(strcmp(state.operator_name, "Caf??? M") == 0, "bytes of UTF-8 and DEL a '?', a zero the end: \"%s\"", state.operator_name);
}

static void
long_name(void)
{
	char name[60];
	struct hakios_nas_state state = { 0 };

	memset(name, 'n', sizeof(name));
	name[10] = '\n';
	CHECK(hakios_nas_apply(&state, frame, serving_system(name, sizeof(name))) == 1, "a change");
	CHECK(strlen(state.operator_name) == sizeof(state.operator_name) - 1, "cut to what is kept (%zu)", strlen(state.operator_name));
	CHECK(all_printable(state.operator_name), "nothing but printable ASCII kept");
}

/* 中国移动 (China Mobile) as the tester's modem sends it */
static const uint8_t china_mobile[] = { 0x2d, 0x4e, 0xfd, 0x56, 0xfb, 0x79, 0xa8, 0x52 };

static void
utf16_chinese(void)
{
	struct hakios_nas_state state = { 0 };

	CHECK(hakios_nas_apply(&state, frame, serving_system(china_mobile, sizeof(china_mobile))) == 1, "a change");
	CHECK(strcmp(state.operator_name, "\xe4\xb8\xad\xe5\x9b\xbd\xe7\xa7\xbb\xe5\x8a\xa8") == 0, "中国移动 in UTF-8: \"%s\"",
	    state.operator_name);
}

static void
utf16_ascii(void)
{
	static const uint8_t name[] = { 'T', 0, '-', 0, 'M', 0, 'o', 0, 'b', 0, 'i', 0, 'l', 0, 'e', 0 };
	struct hakios_nas_state state = { 0 };

	CHECK(hakios_nas_apply(&state, frame, serving_system(name, sizeof(name))) == 1, "a change");
	CHECK(strcmp(state.operator_name, "T-Mobile") == 0, "UTF-16 ASCII: \"%s\"", state.operator_name);
}

static void
utf16_control(void)
{
	static const uint8_t name[] = { 0x2d, 0x4e, 0x1b, 0x00, 0xfd, 0x56, 0x0a, 0x00 };
	struct hakios_nas_state state = { 0 };

	CHECK(hakios_nas_apply(&state, frame, serving_system(name, sizeof(name))) == 1, "a change");
	CHECK(strcmp(state.operator_name, "\xe4\xb8\xad?\xe5\x9b\xbd?") == 0, "an escape and a line's end a '?': \"%s\"",
	    state.operator_name);
}

static void
latin1_not_utf16(void)
{
	static const char name[] = "Telef\xf3nica";     /* even, one byte outside ASCII: pairs give a private-use character */
	struct hakios_nas_state state = { 0 };

	CHECK(hakios_nas_apply(&state, frame, serving_system(name, sizeof(name) - 1)) == 1, "a change");
	CHECK(strcmp(state.operator_name, "Telef?nica") == 0, "bytes, the stray one a '?': \"%s\"", state.operator_name);
}

static void
utf16_cut_whole(void)
{
	uint8_t name[24];
	struct hakios_nas_state state = { 0 };

	for (unsigned i = 0; i < sizeof(name); i += 8) memcpy(name + i, china_mobile, 8);      /* 12 characters, 36 bytes of UTF-8 */
	CHECK(hakios_nas_apply(&state, frame, serving_system(name, sizeof(name))) == 1, "a change");
	CHECK(strlen(state.operator_name) == 30, "cut at a whole character: 10 of 12 (%zu bytes)", strlen(state.operator_name));
}

static void
plmn_ucs2(void)
{
	char out[32];

	CHECK(plmn_text(out, sizeof(out), 1, china_mobile, sizeof(china_mobile), false, 0) == 12, "12 bytes");
	CHECK(strcmp(out, "\xe4\xb8\xad\xe5\x9b\xbd\xe7\xa7\xbb\xe5\x8a\xa8") == 0, "Get PLMN Name's UCS-2 as UTF-8: \"%s\"", out);
	CHECK(plmn_text(out, sizeof(out), 1, (const uint8_t *)"S\0w\0i\0s\0s\0", 10, false, 0) == 5 && strcmp(out, "Swiss") == 0,
	    "ASCII in UCS-2 as before: \"%s\"", out);
}

/* (2026-12-16, issue #7) an answer (success) to MESSAGE with the COUNT TLVs of one to six bytes given */
struct tlv { uint8_t type, size, bytes[6]; };

static size_t
answer(uint8_t message, const struct tlv *tlvs, unsigned count)
{
	size_t at = 14;

	memset(frame, 0, sizeof(frame));
	frame[0] = 2, frame[1] = 1, frame[3] = message;
	frame[7] = 2, frame[8] = 4;
	for (unsigned i = 0; i < count; i++) {
		frame[at++] = tlvs[i].type, frame[at++] = tlvs[i].size, frame[at++] = 0;
		memcpy(frame + at, tlvs[i].bytes, tlvs[i].size);
		at += tlvs[i].size;
	}
	frame[5] = (uint8_t)(at - 7);
	return at;
}

#define APPLY(state, message, ...) hakios_nas_apply(state, frame, answer(message, (const struct tlv[]){ __VA_ARGS__ }, \
	sizeof((const struct tlv[]){ __VA_ARGS__ }) / sizeof(struct tlv)))
#define LTE_90  { 0x14, 6, { 0xc4, 0xf6, 0xa6, 0xff, 0, 0 } }           /* RSSI -60, RSRQ -10, RSRP -90 */
#define NR_NONE { 0x17, 4, { 0x00, 0x80, 0, 0 } }                       /* the NR leg's strength: none (0x8000) */
#define NR_81   { 0x17, 4, { 0xaf, 0xff, 0, 0 } }                       /* -81 dBm */

static void
registered_on_lte(struct hakios_nas_state *state)
{
	memset(state, 0, sizeof(*state));
	hakios_nas_apply(state, frame, serving_system("Net", 3));
	APPLY(state, 0x4f, LTE_90, NR_NONE);
}

/* the NR strength's TLV is there on plain LTE too: LTE is shown */
static void
lte_stays_lte(void)
{
	struct hakios_nas_state state;

	registered_on_lte(&state);
	CHECK(state.radio_interface == 8 && state.dbm == -90 && state.bars == 4, "LTE, -90 dBm (radio %u, %d)", state.radio_interface, state.dbm);
	APPLY(&state, 0x4d, { 0x4e, 1, { 0 } }, { 0x4f, 1, { 0 } });
	APPLY(&state, 0x4f, LTE_90, NR_NONE);
	CHECK(state.radio_interface == 8, "the cell offers no 5G: LTE (radio %u)", state.radio_interface);
	APPLY(&state, 0x4d, { 0x4e, 1, { 1 } }, { 0x4f, 1, { 1 } });
	APPLY(&state, 0x4f, LTE_90, NR_NONE);
	CHECK(state.radio_interface == 8, "offered, but not to this phone: LTE (radio %u)", state.radio_interface);
}

/* 5G while the cell offers it, the leg measured or not; the strength is the LTE anchor's; LTE again after three answers without */
static void
offered_is_5g(void)
{
	struct hakios_nas_state state;

	registered_on_lte(&state);
	APPLY(&state, 0x4d, { 0x4e, 1, { 1 } }, { 0x4f, 1, { 0 } });
	for (unsigned i = 0; i < 20; i++) {
		APPLY(&state, 0x4f, LTE_90, NR_NONE);
		CHECK(state.radio_interface == 12 && state.dbm == -90, "5G kept, answer %u (radio %u, %d dBm)", i, state.radio_interface, state.dbm);
	}
	for (unsigned i = 0; i < 3; i++) {
		APPLY(&state, 0x4d, { 0x4e, 1, { 0 } }, { 0x4f, 1, { 0 } });
		APPLY(&state, 0x4f, LTE_90, NR_NONE);
		CHECK(state.radio_interface == (i < 2 ? 12 : 8), "no longer offered, answer %u (radio %u)", i, state.radio_interface);
	}
}

/* a modem that does not say: the measured leg, kept over four answers without it, as before */
static void
measured_leg(void)
{
	struct hakios_nas_state state;

	registered_on_lte(&state);
	APPLY(&state, 0x4f, LTE_90, NR_81);
	CHECK(state.radio_interface == 12 && state.dbm == -90, "5G, the anchor's strength (radio %u, %d)", state.radio_interface, state.dbm);
	for (unsigned i = 1; i <= 5; i++) {
		APPLY(&state, 0x4f, LTE_90, NR_NONE);
		CHECK(state.radio_interface == (i < 5 ? 12 : 8), "missing %u times (radio %u)", i, state.radio_interface);
	}
}

/* "radio 0, -128 dBm" before there is a cell is no reading; the old question's real answers still are */
static void
no_radio_no_signal(void)
{
	struct hakios_nas_state state = { 0 };

	hakios_nas_apply(&state, frame, serving_system("Net", 3));
	CHECK(APPLY(&state, 0x20, { 0x01, 2, { 0x80, 0 } }) == 0, "nothing changes");
	CHECK(!state.has_signal && state.bars == 0, "no signal, no bars (%u)", state.bars);
	CHECK(APPLY(&state, 0x20, { 0x01, 2, { 0xa6, 8 } }) == 1 && state.dbm == -90 && state.radio_interface == 8, "LTE -90 taken (%d, %u)",
	    state.dbm, state.radio_interface);
}

int
main(int argc, char **argv)
{
	static const struct { const char *name; void (*run)(void); } scenarios[] = {
		{ "plain_name", plain_name }, { "escape_in_name", escape_in_name }, { "utf8_and_zero", utf8_and_zero },
		{ "long_name", long_name }, { "utf16_chinese", utf16_chinese }, { "utf16_ascii", utf16_ascii },
		{ "utf16_control", utf16_control }, { "latin1_not_utf16", latin1_not_utf16 }, { "utf16_cut_whole", utf16_cut_whole },
		{ "plmn_ucs2", plmn_ucs2 }, { "lte_stays_lte", lte_stays_lte }, { "offered_is_5g", offered_is_5g },
		{ "measured_leg", measured_leg }, { "no_radio_no_signal", no_radio_no_signal },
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
			fprintf(stderr, "%-16s %s\n", argv[1], failures ? "FAILED" : "ok");
			return failures ? 1 : 0;
		}
	}
	fprintf(stderr, "no scenario %s\n", argv[1]);
	return 2;
}
