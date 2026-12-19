/*
 * Small QMI NAS parser. Wire IDs and TLVs follow libqmi's qmi-service-nas.json:
 * Serving System (0x24), Get Signal Info (0x4f), Signal Info indication (0x51).
 * It only consumes reports. It never changes modem registration or radio power.
 */
#include <sys/board/nas.h>

uint8_t hakios_nas_nr_available = 255, hakios_nas_nr_restricted = 255;
#include <sys/systm.h>
#include <sys/board/qrtr.h>
#include "log.h"

static uint16_t
le16(const uint8_t *p)
{
	return (uint16_t)(p[0] | p[1] << 8);
}

/*
 * (2026-12-14) Names in UCS-2 / UTF-16 little-endian, as a modem gives them in Chinese, Korean, Russian ... (the tester's
 * phone on China Mobile: "2d 4e fd 56 fb 79 a8 52" = 中国移动, which came out "-N?V?y?R"; his pull request #1 found it).
 * Out as UTF-8 -- what kern.hakios.cellular_operator is read as (cellular.m, sb_cellular.c) -- cut at a whole character.
 */

/* a character fit to show: not a control (C0, DEL, C1), a surrogate, a noncharacter, private use or a direction mark */
static bool
name_shown(uint32_t cp)
{
	return cp >= 0x20 && !(cp >= 0x7f && cp <= 0x9f) && !(cp >= 0xd800 && cp <= 0xdfff) && !(cp >= 0xe000 && cp <= 0xf8ff) &&
	    !(cp >= 0x200b && cp <= 0x200f) && !(cp >= 0x2028 && cp <= 0x202e) && !(cp >= 0x2060 && cp <= 0x206f) &&
	    !(cp >= 0xfdd0 && cp <= 0xfdef) && (cp & 0xfffe) != 0xfffe && cp <= 0x10ffff;
}

/* a character a network's name is made of: the scripts networks name themselves in (to tell UTF-16 from bytes, below) */
static bool
name_script(uint32_t cp)
{
	return (cp >= 0x20 && cp <= 0x7e) || (cp >= 0xa0 && cp <= 0x24f) || (cp >= 0x370 && cp <= 0x52f) ||
	    (cp >= 0x590 && cp <= 0x6ff) || (cp >= 0xe00 && cp <= 0xe7f) || (cp >= 0x1100 && cp <= 0x11ff) ||
	    (cp >= 0x2010 && cp <= 0x2027) || (cp >= 0x3000 && cp <= 0x30ff) || (cp >= 0x3400 && cp <= 0x4dbf) ||
	    (cp >= 0x4e00 && cp <= 0x9fff) || (cp >= 0xac00 && cp <= 0xd7a3) || (cp >= 0xff01 && cp <= 0xff5e) ||
	    (cp >= 0xff61 && cp <= 0xff9f) || (cp >= 0x20000 && cp <= 0x2fa1f);
}

/* the next character of UTF-16LE `s` (n bytes) at *i, which it moves on; 0 at the end or at a zero; 0xfffd a bad surrogate */
static uint32_t
utf16_next(const uint8_t *s, unsigned n, unsigned *i)
{
	uint32_t c;

	if (*i + 1 >= n) return 0;
	c = (uint32_t)(s[*i] | s[*i + 1] << 8);
	*i += 2;
	if (c >= 0xd800 && c <= 0xdbff && *i + 1 < n) {
		uint32_t d = (uint32_t)(s[*i] | s[*i + 1] << 8);

		if (d >= 0xdc00 && d <= 0xdfff) {
			*i += 2;
			return 0x10000 + ((c - 0xd800) << 10) + (d - 0xdc00);
		}
	}
	return c >= 0xd800 && c <= 0xdfff ? 0xfffd : c;
}

/* UTF-16LE to UTF-8 in `out`; a character not fit to show a '?'. Returns the length written. */
static unsigned
utf16_name(char *out, size_t room, const uint8_t *s, unsigned n)
{
	unsigned w = 0, i = 0;
	uint32_t cp;

	if (room == 0) return 0;
	while ((cp = utf16_next(s, n, &i)) != 0) {
		unsigned len;

		if (cp == 0xfffd || !name_shown(cp)) cp = '?';
		len = cp < 0x80 ? 1 : cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
		if (w + len >= room) break;
		if (len == 1) {
			out[w++] = (char)cp;
		} else if (len == 2) {
			out[w++] = (char)(0xc0 | cp >> 6);
			out[w++] = (char)(0x80 | (cp & 0x3f));
		} else if (len == 3) {
			out[w++] = (char)(0xe0 | cp >> 12);
			out[w++] = (char)(0x80 | (cp >> 6 & 0x3f));
			out[w++] = (char)(0x80 | (cp & 0x3f));
		} else {
			out[w++] = (char)(0xf0 | cp >> 18);
			out[w++] = (char)(0x80 | (cp >> 12 & 0x3f));
			out[w++] = (char)(0x80 | (cp >> 6 & 0x3f));
			out[w++] = (char)(0x80 | (cp & 0x3f));
		}
	}
	out[w] = 0;
	return w;
}

/*
 * The Current PLMN's description says nothing of its encoding: bytes ("Telekom.de"), or UTF-16LE (中国移动). Taken for
 * UTF-16 only when it cannot well be bytes: an even length, not all printable ASCII (that is taken as it is, as before),
 * not nearly all of it either (ASCII with a stray byte: the '?' rule below), and every character one of a name's scripts
 * -- bytes read in pairs rarely are: "Telef\xf3nica" gives a private-use character. A control among them is let by (it
 * is a '?' in the name), but at least one character must be a script's.
 */
static bool
looks_utf16(const uint8_t *s, unsigned n)
{
	unsigned printable = 0, i = 0, chars = 0;
	uint32_t cp;

	if (n < 2 || n % 2 != 0) return false;
	for (unsigned k = 0; k < n; k++) printable += s[k] >= 0x20 && s[k] <= 0x7e;
	if (printable == n || printable * 10 >= n * 9) return false;
	while ((cp = utf16_next(s, n, &i)) != 0) {
		if (cp < 0x20) continue;
		if (!name_script(cp)) return false;
		chars++;
	}
	return chars > 0;
}

/*
 * (2026-11-24) a name from Get PLMN Name: encoding 1 = UCS-2 little-endian, 0 = the GSM 7-bit alphabet -- one character a
 * byte (`packed` false: the SIM's service provider name) or packed septets (`packed`: the network's names, `spare` unused bits
 * in the last byte). Characters outside printable ASCII become '?' -- in UCS-2 (2026-12-14) those not fit to show
 * (name_shown): Chinese and the rest come out as UTF-8. Returns the length written.
 */
static unsigned
plmn_text(char *out, size_t room, uint8_t encoding, const uint8_t *s, unsigned n, bool packed, uint8_t spare)
{
	unsigned w = 0;

	if (room == 0) return 0;
	if (encoding == 1) {
		w = utf16_name(out, room, s, n);
	} else if (!packed || ({ bool text = n > 0; for (unsigned i = 0; i < n; i++) text = text && s[i] >= 0x20 && s[i] <= 0x7e; text; })) {
		/* (11-24: this modem gives the network's names one character a byte, "spare bits" or not -- read as packed septets
		 * "Swisscom" came out "Sn%?7nX7m": all-printable bytes are taken as they are) */
		for (unsigned i = 0; i < n && w + 1 < room && s[i] != 0xff; i++) {
			uint8_t c = s[i] & 0x7f;

			out[w++] = c >= 0x20 && c <= 0x7e && c != 0x24 && c != 0x40 ? (char)c : c == 0x00 ? '@' : c == 0x02 ? '$' : '?';
		}
	} else {
		unsigned septets = (n * 8 - (spare & 7)) / 7;

		for (unsigned k = 0; k < septets && w + 1 < room; k++) {
			unsigned bit = k * 7, byte = bit / 8, shift = bit % 8;
			unsigned v = s[byte] >> shift;

			if (shift > 1 && byte + 1 < n) v |= (unsigned)s[byte + 1] << (8 - shift);
			v &= 0x7f;
			out[w++] = v >= 0x20 && v <= 0x7e && v != 0x24 && v != 0x40 ? (char)v : v == 0x00 ? '@' : v == 0x02 ? '$' : '?';
		}
	}
	while (w > 0 && (out[w - 1] == ' ' || out[w - 1] == '@')) w--;     /* (padding) */
	out[w] = 0;
	return w;
}

static uint8_t
bars_for(int16_t dbm)
{
	if (dbm < -120) return 1;
	if (dbm < -110) return 2;
	if (dbm < -100) return 3;
	return 4;
}

int
hakios_nas_apply(struct hakios_nas_state *state, const void *frame, size_t length)
{
	const uint8_t *data = frame;
	struct hakios_nas_state next;
	uint16_t message, payload_size;
	size_t at;
	bool serving = false, signal = false, success = false, result_seen = false, nr_seen = false, named = false;
	static bool info_reads, legacy_reads, nr_up, nr_offered;
	static unsigned nr_missing, nr_not_offered;
	uint8_t nr_available = 0xff, nr_restricted = 0;
	int16_t level = 0, nr_level = 0;
	uint8_t radio = 0;

	if (state == NULL || data == NULL || length < 7) return -1;
	if (data[0] != 2 && data[0] != 4) return 0;
	message = le16(data + 3);
	if (message != 0x24 && message != 0x4f && message != 0x51 && message != 0x20 && message != 0x44 &&
	    message != 0x4d) return 0;
	if (((message == 0x4f || message == 0x20 || message == 0x44 || message == 0x4d) && data[0] != 2) || (message == 0x51 && data[0] != 4)) return 0;
	payload_size = le16(data + 5);
	if ((size_t)payload_size != length - 7) return -1;
	if (message == 0x4f || message == 0x20) {
		/* (11-23) the first answers' TLVs, for when no reading comes out of them (popsicle: 87 asked, none read) */
		static unsigned dumped;

		if (dumped++ < 4) {
			char line[160];
			unsigned n = 0;

			for (size_t t = 7; t + 3 <= length && n < sizeof(line) - 16;) {
				uint16_t s = le16(data + t + 1);

				n += (unsigned)snprintf(line + n, sizeof(line) - n, " %02x/%u", data[t], s);
				t += 3 + (size_t)s;
			}
			line[n] = 0;
			printf("nas: signal answer 0x%02x: TLVs (type/size)%s\n", message, line);
		}
	}
	next = *state;
	for (at = 7; at < length;) {
		uint8_t type;
		uint16_t size;
		const uint8_t *value;
		if (length - at < 3) return -1;
		type = data[at];
		size = le16(data + at + 1);
		at += 3;
		if (size > length - at) return -1;
		value = data + at;
		at += size;
		if (type == 2 && data[0] == 2) {
			if (size != 4) return -1;
			result_seen = true;
			success = le16(value) == 0;
		} else if (message == 0x24 && type == 1) {
			static unsigned shown;

			if (size < 5 || size < (size_t)5 + value[4]) return -1;
			/* (2026-11-24: to the loader's log too -- texts sent on 27 come back "delivery failure"; CS attach
			 * (1 attached, 2 detached) is what SMS over LTE (SGs) needs). Shown again when CS/PS change. */
			static uint8_t last_cs = 0xff, last_ps = 0xff;

			if (shown++ < 4 || value[1] != last_cs || value[2] != last_ps) {
				hakios_say("nas: serving system: registration %u (0 none, 1 registered, 2 searching, 3 denied, 4 unknown), "
				    "CS %u, PS %u (1 attached, 2 detached), network %u, %u radios%s%u\n", value[0], value[1], value[2],
				    value[3], value[4], value[4] ? ", the first " : "", value[4] ? value[5] : 0);
			}
			last_cs = value[1];
			last_ps = value[2];
			/*
			 * The modem answers the serving system and the signal strength in separate messages, and
			 * on this phone the two alternate ("registered, no reading" / "not registered, -86 dBm",
			 * cycles 39 to 41). The last reading is kept across a "not registered" sample, so that
			 * the bars come back with the registration instead of waiting for the next reading:
			 * bars only while registered, from the last reading there is.
			 */
			next.registered = value[0] == 1;
			if (!next.registered) {
				nr_up = nr_offered = false;     /* (5G was the lost cell's) */
			}
			next.bars = next.registered && next.has_signal ? bars_for(next.dbm) : 0;
			serving = true;
		} else if (message == 0x24 && type == 0x12 && size >= 5 && size >= (size_t)5 + value[4]) {
			/*
			 * (11-23: TLV 0x12, libqmi's "Current PLMN"; it read 0x10, the one-byte roaming indicator, so never matched)
			 * the current PLMN: MCC, MNC (16 bits each), the description's length and bytes. The name is the
			 * network's, and goes to the log and to a sysctl: up to a zero, and every byte that is not printable
			 * ASCII a '?' (an escape would act on the console that shows it). (2026-12-14) A description in UTF-16
			 * (looks_utf16: China Mobile's 中国移动 on the tester's phone) as UTF-8, its controls a '?' all the same.
			 */
			unsigned n = value[4] < sizeof(next.operator_name) - 1 ? value[4] : sizeof(next.operator_name) - 1, i;

			next.mcc = le16(value);
			next.mnc = le16(value + 2);
			if (looks_utf16(value + 5, value[4])) {
				utf16_name(next.operator_name, sizeof(next.operator_name), value + 5, value[4]);
			} else {
				for (i = 0; i < n && value[5 + i] != 0; i++) {
					next.operator_name[i] = value[5 + i] >= 0x20 && value[5 + i] <= 0x7e ? (char)value[5 + i] : '?';
				}
				next.operator_name[i] = 0;
			}
		} else if ((message == 0x4f || message == 0x51) && type == 0x17 && size >= 4) {
			/* (11-23) 5G NSA: the LTE anchor's strength gives the bars, the NR leg the 5G type (as an iPhone shows it);
			 * NR alone (SA) gives both */
			nr_level = (int16_t)le16(value); nr_seen = true;
		} else if ((message == 0x4f || message == 0x51) && type == 0x14 && size >= 6) {
			level = (int16_t)le16(value + 2); radio = 8; signal = true;
		} else if ((message == 0x4f || message == 0x51) && type == 0x13 && size >= 3 && !signal) {
			level = (int8_t)value[0]; radio = 5; signal = true;
		} else if ((message == 0x4f || message == 0x51) && type == 0x12 && size >= 1 && !signal) {
			level = (int8_t)value[0]; radio = 4; signal = true;
		} else if (message == 0x44 && type == 0x10 && size >= 2) {
			/*
			 * (2026-11-24) Get PLMN Name, "3GPP EONS PLMN Name" (libqmi): the service provider name (encoding, length,
			 * bytes: the SIM's EF-SPN), then the network's short and long names (encoding, country initials, spare bits,
			 * length, bytes). The SIM's name first, else the long, else the short.
			 */
			const uint8_t *p = value, *end = value + size;
			char spn[32] = "", shortn[32] = "", longn[32] = "";

			if (p + 2 <= end && p + 2 + p[1] <= end) {
				plmn_text(spn, sizeof(spn), p[0], p + 2, p[1], false, 0);
				p += 2 + p[1];
				if (p + 4 <= end && p + 4 + p[3] <= end) {
					plmn_text(shortn, sizeof(shortn), p[0], p + 4, p[3], p[0] != 1, p[2]);
					p += 4 + p[3];
					if (p + 4 <= end && p + 4 + p[3] <= end) {
						plmn_text(longn, sizeof(longn), p[0], p + 4, p[3], p[0] != 1, p[2]);
					}
				}
			}
			hakios_say("nas: the modem names network %u-%02u: SIM \"%s\", long \"%s\", short \"%s\"\n", state->mcc, state->mnc,
			    spn, longn, shortn);
			snprintf(next.plmn_name, sizeof(next.plmn_name), "%s", spn[0] ? spn : longn[0] ? longn : shortn);
			next.plmn_mcc = state->mcc;
			next.plmn_mnc = state->mnc;
			named = true;
		} else if (message == 0x20 && type == 0x01 && size >= 2 && !signal && !info_reads) {
			/* (11-23) Get Signal Strength, the old question: dBm (signed byte) and the radio interface (4 GSM, 5 UMTS,
			 * 8 LTE, 12 NR) -- asked as well, for a modem whose Get Signal Info answers nothing we read */
			/* (2026-12-16, issue #7) before the modem has a cell it answers "radio 0, -128 dBm": no reading, but the
			 * status bar showed it as one bar of LTE at every boot */
			if (value[1] == 4 || value[1] == 5 || value[1] == 8 || value[1] == 12) {
				level = (int8_t)value[0]; radio = value[1]; signal = true;
			}
		} else if (message == 0x4d && type == 0x4e && size >= 1) {
			nr_available = value[0];
		} else if (message == 0x4d && type == 0x4f && size >= 1) {
			nr_restricted = value[0];
		}
	}
	if (data[0] == 2 && (!result_seen || !success)) return 0;
	/*
	 * (2026-12-16, issue #7) Get System Info says whether the LTE cell offers 5G beside it (0x4e, EN-DC) and whether this
	 * phone is kept from it (0x4f, DCNR restricted). That, not a measured NR leg, is when a phone shows 5G: the leg is let
	 * go while there is little to send (its strength then reads 0x8000, none), and the type fell back to LTE each time.
	 * The strength's TLV being there says nothing: on plain LTE this modem sends it too. Taken at once, given up after
	 * three answers in a row without it. A modem that does not say (no 0x4e) goes by the measured leg alone, as before.
	 */
	if (message == 0x4d && nr_available != 0xff) {
		bool offered = nr_available == 1 && nr_restricted != 1;

		hakios_nas_nr_available = nr_available;
		hakios_nas_nr_restricted = nr_restricted;
		nr_not_offered = offered ? 0 : nr_not_offered + 1;
		if (offered != nr_offered && (offered || nr_not_offered >= 3)) {
			nr_offered = offered;
			hakios_say("nas: 5G is %s on this cell (available %u, restricted %u)\n", offered ? "offered" : "not offered",
			    nr_available, nr_restricted);
		}
	}
	/*
	 * (11-23) one reading, not two that alternate (popsicle on 5G NSA: Get Signal Info said NR -119, Get Signal Strength
	 * LTE -66, every two seconds in turn): the strength from the anchor (LTE / UMTS / GSM) -- Get Signal Info's if it
	 * gives one, else the old question's -- and the type 5G while Get Signal Info sees an NR leg. NR's own strength only
	 * when there is no other reading at all (5G SA).
	 */
	if (message == 0x4f || message == 0x51) {
		/* (the NR leg comes and goes in the answers: 5G kept until it has been missing from five in a row) */
		if (nr_seen && nr_level >= -150 && nr_level <= -30) {
			nr_up = true;
			nr_missing = 0;
		} else if (++nr_missing >= 5) {
			nr_up = false;
		}
		if (signal) {
			info_reads = true;      /* the anchor from here: the old question is not listened to from now on */
		} else if (nr_up && !legacy_reads) {
			level = nr_level;
			signal = true;
		}
	} else if (message == 0x20 && signal) {
		legacy_reads = true;
	}
	if (signal && (nr_up || (nr_offered && radio == 8))) {
		radio = 12;
	}
	if (signal && level >= -150 && level <= -30) {
		next.has_signal = true;
		next.dbm = level;
		next.radio_interface = radio;
		next.bars = next.registered ? bars_for(level) : 0;
	}
	if (!serving && !signal && !named) return 0;
	if (next.registered == state->registered && next.has_signal == state->has_signal && next.mcc == state->mcc && next.mnc == state->mnc &&
	    strcmp(next.operator_name, state->operator_name) == 0 && strcmp(next.plmn_name, state->plmn_name) == 0 &&
	    next.plmn_mcc == state->plmn_mcc && next.plmn_mnc == state->plmn_mnc &&
	    next.radio_interface == state->radio_interface && next.dbm == state->dbm && next.bars == state->bars) return 0;
	*state = next;
	return 1;
}

static void
nas_receive(void *context, uint32_t node, uint32_t port, const void *data, size_t length)
{
	struct hakios_nas_client *client = context;

	if (!client->connected || node != client->peer_node || port != client->peer_port) return;
	client->answers++;
	if (hakios_nas_apply(&client->state, data, length) == 1 && client->changed != NULL)
		client->changed(client->context, &client->state);
}

static void
nas_server(void *context, bool arrived, uint32_t service, uint32_t version, uint32_t instance,
    uint32_t node, uint32_t port)
{
	struct hakios_nas_client *client = context;
	(void)version;
	(void)instance;
	if (service != 3) return; /* QMI NAS */
	if (arrived && !client->connected) {
		client->connected = true;
		client->peer_node = node;
		client->peer_port = port;
		if (client->port != NULL) (void)hakios_nas_client_poll(client);
	} else if (!arrived && client->connected && node == client->peer_node && port == client->peer_port) {
		client->connected = false;
		client->state = (struct hakios_nas_state){0};
		if (client->changed != NULL) client->changed(client->context, &client->state);
	}
}

int
hakios_nas_client_open(struct hakios_nas_client *client, const struct hakios_qrtr_ops *transport,
    void (*changed)(void *, const struct hakios_nas_state *), void *context)
{
	int error;
	if (client == NULL || transport == NULL || transport->open == NULL || transport->lookup == NULL ||
	    transport->send == NULL || transport->close == NULL) return -1;
	*client = (struct hakios_nas_client){0};
	client->transport = transport;
	client->changed = changed;
	client->context = context;
	client->port = transport->open(nas_receive, nas_server, client);
	if (client->port == NULL) return -1;
	error = transport->lookup(client->port, 3, 0, 0);
	if (error != 0) {
		hakios_nas_client_close(client);
		return error;
	}
	return 0;
}

int
hakios_nas_client_poll(struct hakios_nas_client *client)
{
	uint8_t request[7] = {0};
	const uint16_t messages[4] = {0x24, 0x4f, 0x20, 0x4d};
	int error;
	if (client == NULL || client->port == NULL || !client->connected) return -1;
	for (unsigned i = 0; i < 4; i++) {
		client->transaction++;
		if (client->transaction == 0) client->transaction++;
		request[1] = (uint8_t)client->transaction;
		request[2] = (uint8_t)(client->transaction >> 8);
		request[3] = (uint8_t)messages[i];
		request[4] = (uint8_t)(messages[i] >> 8);
		error = client->transport->send(client->port, client->peer_node, client->peer_port, request, sizeof(request));
		if (error != 0) return error;
	}
	/*
	 * (2026-11-24) Get PLMN Name 0x44 {01: MCC u16, MNC u16} for the network we are on, until the modem has named it
	 * (5 tries a network): the operator's name for Settings, from the SIM / the modem's own tables, not ours
	 */
	const struct hakios_nas_state *s = &client->state;

	if (s->registered && s->mcc != 0 && (s->plmn_mcc != s->mcc || s->plmn_mnc != s->mnc)) {
		uint8_t name[7 + 7] = { 0, 0, 0, 0x44, 0, 7, 0, 0x01, 4, 0, (uint8_t)s->mcc, (uint8_t)(s->mcc >> 8), (uint8_t)s->mnc,
			(uint8_t)(s->mnc >> 8) };

		if (client->name_asked_mcc != s->mcc || client->name_asked_mnc != s->mnc) {
			client->name_asked_mcc = s->mcc;
			client->name_asked_mnc = s->mnc;
			client->name_tries = 0;
		}
		if (client->name_tries < 5) {
			client->name_tries++;
			client->transaction++;
			if (client->transaction == 0) client->transaction++;
			name[1] = (uint8_t)client->transaction;
			name[2] = (uint8_t)(client->transaction >> 8);
			(void)client->transport->send(client->port, client->peer_node, client->peer_port, name, sizeof(name));
		}
	}
	return 0;
}

void
hakios_nas_client_close(struct hakios_nas_client *client)
{
	if (client != NULL && client->port != NULL) {
		client->transport->close(client->port);
		client->port = NULL;
		client->connected = false;
	}
}
