/*
 * What the phone's second MAC leaves after an AWDL frame, found by the frame itself. The frame's layout is the published one:
 * Stute et al., "One Billion Apples' Secret Sauce" (MobiCom 2018), and Wireshark's dissector. No calls to the system
 * (workbench/awdl_engine_test.c runs it on the host).
 */
#ifndef AWDL_AIR_H
#define AWDL_AIR_H

/* AWDL's BSS: address 3 of every one of its frames */
static const uint8_t awdl_air_bssid[6] = { 0x00, 0x25, 0x00, 0xff, 0x94, 0x73 };

/*
 * The length of a frame without what the second MAC leaves after it (two bytes of padding and the FCS). AWDL's engine refuses
 * an action frame whose last TLV does not end where the frame does, so with them on it refused every neighbour's. Only an
 * AWDL action frame is cut, and only when at most 8 bytes are left that are no TLV; a frame cut short elsewhere keeps its
 * length, and the engine refuses it.
 */
static inline size_t
awdl_air_length(const uint8_t *f, size_t n)
{
	size_t at = 40;

	if (n < 40 || (f[0] & 0xfc) != 0xd0 || memcmp(f + 16, awdl_air_bssid, 6) != 0 || f[24] != 127 || f[25] != 0 || f[26] != 0x17 ||
	    f[27] != 0xf2 || f[28] != 8) {
		return n;
	}
	while (at < n) {
		size_t left = n - at;

		if (left < 3 || (left == 6 && f[at] == 0 && f[at + 1] == 0)) {
			return at;
		}
		if (3 + (size_t)(f[at + 1] | f[at + 2] << 8) > left) {
			return left <= 8 ? at : n;
		}
		at += 3 + (size_t)(f[at + 1] | f[at + 2] << 8);
	}
	return n;
}

#endif /* AWDL_AIR_H */
