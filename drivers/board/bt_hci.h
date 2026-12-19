/*
 * Bluetooth between Darwin's bluetoothd and a controller that is not Apple's: H4 packets, and what has to be
 * answered or changed on the way so that bluetoothd, which was written for Broadcom's and Apple's own
 * controllers, takes the controller it finds. Pure: no hardware, no locks; board/bt_host.c does the moving,
 * and a test runs these on a host (workbench/bt_hci_test.c).
 *
 * What bluetoothd asks and what its parsers read was found by HakiOS's MediaTek port (hakios-mt6768,
 * redwood_btsk.c / redwood_mtkbt_skel.c) and by the OnePlus Nord 2 port of iOS built on it
 * (frxncyyy/ios-denniz, piece 0721), both under the Apple Public Source License 2.0, from bluetoothd's own
 * code and the phones' logs. Darwin 27's bluetoothd opens the same things (com.apple.uart.sk.bluetooth,
 * "marconi-bt" or "bluetooth", transport-encoding, local-mac-address).
 */
#ifndef BOARD_BT_HCI_H
#define BOARD_BT_HCI_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

/* H4: a packet's type, then its header; 1 command, 2 ACL data, 3 SCO data, 4 event, 5 ISO data */
#define BT_H4_COMMAND           1
#define BT_H4_ACL               2
#define BT_H4_SCO               3
#define BT_H4_EVENT             4
#define BT_H4_ISO               5
#define BT_H4_MOST              (5 + 0x3fff)    /* the longest packet there is (ISO) */

/* What is answered or changed, a bit each (bt_quirks=, default BT_Q_DEFAULT) */
#define BT_Q_VENDOR             0x01u   /* Broadcom's and Apple's vendor commands (OGF 0x3f) answered done, with the data
                                         * bluetoothd's parsers read after the status; never sent to the controller */
#define BT_Q_ERRDATA            0x02u   /* Read/Write Default Erroneous Data Reporting answered (the controller may not have it:
                                         * bluetoothd's HCI initialisation ends with it, and fails without it) */
#define BT_Q_LE_COMMANDS        0x04u   /* Read Local Supported Commands: the LE commands bluetoothd counts on, and the two above, said */
#define BT_Q_VENDOR_EVENTS      0x08u   /* the controller's own vendor events (0xff) not handed on: bluetoothd takes them for Broadcom's */
#define BT_Q_LEGACY_LE          0x10u   /* LE Read Periodic Advertiser List Size answered: the one extended-advertising command of the
                                         * initialisation, after which a controller may refuse legacy LE scanning (Core 5.x, Vol 4 E 3.1.1) */
#define BT_Q_QCA_LE             0x20u   /* LE commands a Qualcomm controller refuses, answered done and never sent: LE Read
                                         * Advertising Physical Channel Tx Power (0x2007, 0 dBm: bluetoothd restarts when it
                                         * fails), 0x2024, 0x2031, 0x2074, 0x207d (the iOS 16.5 port on popsicle, after dada's list) */
#define BT_Q_DEFAULT            (BT_Q_VENDOR | BT_Q_ERRDATA | BT_Q_LE_COMMANDS | BT_Q_VENDOR_EVENTS | BT_Q_LEGACY_LE | \
                                 BT_Q_QCA_LE)

/* A whole packet's length from its first bytes: 0 while there are too few of them to say, or for a type there is not */
static inline unsigned
bt_h4_length(const uint8_t *b, unsigned have)
{
	if (have < 1) {
		return 0;
	}
	switch (b[0]) {
	case BT_H4_COMMAND:
	case BT_H4_SCO:
		return have >= 4 ? 4u + b[3] : 0;
	case BT_H4_ACL:
		return have >= 5 ? 5u + (b[3] | ((unsigned)b[4] << 8)) : 0;
	case BT_H4_EVENT:
		return have >= 3 ? 3u + b[2] : 0;
	case BT_H4_ISO:
		return have >= 5 ? 5u + ((b[3] | ((unsigned)b[4] << 8)) & 0x3fff) : 0;
	default:
		return 0;
	}
}

/*
 * What a host wrote, a run of bytes in a queue of ROOM: the length of the whole packet at its head; 0 while it is not
 * all there yet; -1 when the run cannot be a host's packets (an event, which only a controller sends; a type there is
 * not; a packet longer than the queue, which would never be whole there) and is to be thrown away.
 */
static inline int
bt_h4_from_host(const uint8_t *q, unsigned have, unsigned room)
{
	unsigned n = bt_h4_length(q, have);

	if (have == 0) {
		return 0;
	}
	if (q[0] == BT_H4_EVENT || (have >= 5 && n == 0) || n > room) {
		return -1;
	}
	return n <= have ? (int)n : 0;           /* (n is 0 while its header is not all there) */
}

/* a command's opcode (H4 type 1), 0 for anything else */
static inline uint16_t
bt_opcode(const uint8_t *c, unsigned n)
{
	return n >= 4 && c[0] == BT_H4_COMMAND ? (uint16_t)(c[1] | (c[2] << 8)) : 0;
}

/* Command Complete for OPCODE with status 0 and DATA zero bytes after it, the first FIRST: into EVENT, its length */
static inline unsigned
bt_command_complete(uint8_t *event, unsigned room, uint16_t opcode, unsigned data, int first)
{
	if (room < 7 + data || data > 255 - 4) {
		return 0;
	}
	event[0] = BT_H4_EVENT;
	event[1] = 0x0e;
	event[2] = (uint8_t)(4 + data);
	event[3] = 1;                           /* (the controller may take one more command) */
	event[4] = (uint8_t)opcode;
	event[5] = (uint8_t)(opcode >> 8);
	event[6] = 0;
	memset(event + 7, 0, data);
	if (data != 0 && first >= 0) {
		event[7] = (uint8_t)first;
	}
	return 7 + data;
}

/*
 * A command bluetoothd wrote: the answer it gets from the kernel instead of the controller, into EVENT, its length;
 * 0: the command goes to the controller.
 */
static inline unsigned
bt_answer_here(const uint8_t *c, unsigned n, uint32_t quirks, uint8_t *event, unsigned room)
{
	uint16_t op = bt_opcode(c, n);

	if (op == 0) {
		return 0;
	}
	if ((op == 0x0c5a || op == 0x0c5b) && (quirks & BT_Q_ERRDATA)) {
		/* Read (0x0c5a): status, then the mode, 0, reporting off -- which is what a controller without it does */
		return bt_command_complete(event, room, op, op == 0x0c5a ? 1 : 0, 0);
	}
	if (op == 0x204a && (quirks & BT_Q_LEGACY_LE)) {
		return bt_command_complete(event, room, op, 1, 0x10);   /* (sixteen, what one such controller said itself) */
	}
	if ((quirks & BT_Q_QCA_LE) && (op == 0x2007 || op == 0x2024 || op == 0x2031 || op == 0x2074 || op == 0x207d)) {
		return bt_command_complete(event, room, op, op == 0x2007 ? 1 : 0, 0);  /* (0x2007: the power level, 0 dBm) */
	}
	if ((op >> 10) != 0x3f || !(quirks & BT_Q_VENDOR)) {
		return 0;
	}
	/*
	 * A vendor command: done. Its answer has what the command's parser in bluetoothd reads after the status, zeros:
	 * 0xfd1b (calibration) 64 bytes, the first 0x51; 0xfce2 (a family) by its sub-command -- 0x15 and 0x36 (antennas) 16,
	 * 0x0d (profiling statistics, parsed as four 16-bit numbers: bluetoothd aborts with fewer) 8, 0x2d 4, 0x05 and 0x0a 1:
	 * nine where that is fewer. Every other nine bytes as well, the first the command's own first parameter and eight zeros:
	 * what the iOS 16.5 port answered on popsicle (after dada's iOS 26 run, where bluetoothd asserted on an answer with
	 * nothing after the status: its parsers assert "ByteStream_NumReadBytesAvail(bs) >= n", more never hurts).
	 * The first byte matters for two: 24A437's _BCM_SubOpcodeChecker (0x100060958) compares the first byte after the status
	 * of 0xfce9's and 0xfd23's answers with the sub-command, when there is one -- zeros there stalled the initialisation.
	 * (Write_BD_ADDR, 0xfc01, is among them: the controller keeps the address it has.)
	 */
	{
		uint8_t sub = n >= 5 ? c[4] : 0;
		unsigned data = 9;
		int first = sub;

		if (op == 0xfd1b) {
			data = 64;
			first = 0x51;
		} else if (op == 0xfce2) {
			data = sub == 0x15 || sub == 0x36 ? 16 : 9;
			first = 0;
		}
		return bt_command_complete(event, room, op, data, first);
	}
}

/*
 * A packet from the controller, changed in place for bluetoothd: its length after, 0 when it is not to be handed on.
 */
static inline unsigned
bt_rewrite(uint8_t *p, unsigned n, uint32_t quirks)
{
	if (n >= 3 && p[0] == BT_H4_EVENT && p[1] == 0xff && (quirks & BT_Q_VENDOR_EVENTS)) {
		return 0;
	}
	/* Read Local Supported Commands (0x1002): 64 bytes of bits after the status */
	if ((quirks & BT_Q_LE_COMMANDS) && n >= 7 + 64 && p[0] == BT_H4_EVENT && p[1] == 0x0e && p[2] >= 4 + 64 && p[4] == 0x02 &&
	    p[5] == 0x10 && p[6] == 0) {
		static const uint8_t le[4] = { 0xf7, 0xff, 0xff, 0x7f };        /* octets 25 to 28: the LE commands of 4.0 to 4.2 */

		for (unsigned i = 0; i < 4; i++) {
			p[7 + 25 + i] |= le[i];
		}
		p[7 + 24] |= 0x60;                      /* LE Read Buffer Size, LE Read Local Supported Features */
		if (quirks & BT_Q_ERRDATA) {
			p[7 + 18] |= 0x0c;              /* Read/Write Default Erroneous Data Reporting: answered by bt_answer_here() */
		}
	}
	return n;
}

/*
 * BT_Q_ADV_ADDR: an advertising set's random address said before the set is there. bluetoothd sends LE Set Advertising
 * Set Random Address (0x2035) for a set it has not made yet with LE Set Extended Advertising Parameters (0x2036); the
 * Qualcomm controller refuses that, as the Core specification says it shall ("Unknown Advertising Identifier", 0x42,
 * Vol 4 E 7.8.52 -- every boot since menu86 has the refusal), and the set then has no address of its own. Here the
 * address is kept and bluetoothd told it is done; when the set's 0x2036 has been answered the address goes to the
 * controller, and the answer to that 0x2036 waits until the controller has taken the address (so that bluetoothd's next
 * command does not come while ours is out). A set the controller already has gets its address straight away.
 */
#define BT_Q_ADV_ADDR           0x40u
#define BT_ADV_SETS             16

struct bt_adv_addr {
	uint16_t made;                          /* the sets the controller has, a bit each */
	uint16_t pending;                       /* the sets an address waits for */
	uint8_t addr[BT_ADV_SETS][6];
	int params_set;                         /* the set of the 0x2036 that is out, -1: none */
	uint8_t held[16];                       /* that 0x2036's answer, while ours is out */
	unsigned held_length;
	bool ours_out;                          /* our 0x2035 sent, its answer not bluetoothd's */
	uint8_t ours_status;                    /* what the controller said to the last one */
	unsigned kept, sent;                    /* addresses kept here, sent afterwards */
	/* the set made here (bt_adv_addr_before): our commands, one at a time, then bluetoothd's held one */
	uint8_t chain[2][32];
	unsigned chain_length[2], chain_count, chain_next;
	uint8_t host[4 + 255];                  /* bluetoothd's command, held while ours are out */
	unsigned host_length;
	uint8_t chain_status[2];
	unsigned made_here;
};

static inline void
bt_adv_addr_reset(struct bt_adv_addr *s)
{
	memset(s, 0, sizeof(*s));
	s->params_set = -1;
}

/*
 * A command bluetoothd wrote: the answer it gets here instead (EVENT, its length) when it is an address kept for a set
 * that is not there yet; 0: the command goes on (and what it says about the sets is noted).
 */
static inline unsigned
bt_adv_addr_command(struct bt_adv_addr *s, const uint8_t *c, unsigned n, uint8_t *event, unsigned room)
{
	uint16_t op = bt_opcode(c, n);
	unsigned set = n >= 5 ? c[4] : BT_ADV_SETS;

	switch (op) {
	case 0x0c03:                            /* HCI_Reset: no sets any more */
	case 0x203d:                            /* LE Clear Advertising Sets */
		s->made = s->pending = 0;
		s->params_set = -1;
		return 0;
	case 0x203c:                            /* LE Remove Advertising Set */
		if (set < BT_ADV_SETS) {
			s->made &= (uint16_t)~(1u << set);
			s->pending &= (uint16_t)~(1u << set);
		}
		return 0;
	case 0x2036:                            /* LE Set Extended Advertising Parameters: makes the set */
		s->params_set = set < BT_ADV_SETS ? (int)set : -1;
		return 0;
	case 0x2035:
		if (set >= BT_ADV_SETS || n < 4 + 7 || c[3] < 7 || (s->made & (1u << set))) {
			return 0;
		}
		memcpy(s->addr[set], c + 5, 6);
		s->pending |= (uint16_t)(1u << set);
		s->kept++;
		return bt_command_complete(event, room, op, 0, 0);
	default:
		return 0;
	}
}

/*
 * A packet from the controller (P, N bytes, in a buffer of ROOM): the length of what bluetoothd is to get, in P (0:
 * nothing now). COMMAND gets a command for the controller when one is due (*COMMAND_LENGTH, else 0).
 */
/*
 * The set bluetoothd never makes. Darwin's bluetoothd sets an advertising set's parameters through Apple's own vendor
 * commands (answered here, never sent), never with 0x2036, then sends the set's data (0x2037) and enables it (0x2039):
 * the controller has no parameters and no address for it and refuses the enable ("Invalid HCI Command Parameters",
 * 0x12, for every AirDrop announcement). So before the first 0x2037 or 0x2039 (enable, one set) for a set not
 * made, that command is held and the set made here: 0x2036 (legacy, non-connectable, 30-40 ms, all three channels,
 * the random address kept for it, else the public one), then 0x2035 with that address; their answers are not
 * bluetoothd's; then its command goes on, and its answer is its own. True: C is held and COMMAND is the first of ours.
 */
static inline bool
bt_adv_addr_before(struct bt_adv_addr *s, const uint8_t *c, unsigned n, uint8_t *command, unsigned *command_length)
{
	uint16_t op = bt_opcode(c, n);
	unsigned set;

	*command_length = 0;
	if (s->chain_count != 0 || n > sizeof(s->host)) {
		return false;
	}
	if (op == 0x2037 && n >= 5) {
		set = c[4];
	} else if (op == 0x2039 && n >= 4 + 2 + 4 && c[4] == 1 && c[5] == 1) {
		set = c[6];
	} else {
		return false;
	}
	if (set >= BT_ADV_SETS || (s->made & (1u << set))) {
		return false;
	}
	bool random = (s->pending & (1u << set)) != 0;
	static const uint8_t parameters[25] = {
		0,                      /* the set (below) */
		0x10, 0x00,             /* properties: legacy, not connectable, not scannable (ADV_NONCONN_IND) */
		0x30, 0x00, 0x00,       /* primary interval min: 48 x 0.625 ms = 30 ms */
		0x40, 0x00, 0x00,       /* max: 40 ms */
		0x07,                   /* all three primary channels */
		0,                      /* own address type (below) */
		0, 0, 0, 0, 0, 0, 0,    /* peer address type and address: none */
		0x00,                   /* no filter */
		0x7f,                   /* no transmit power preferred */
		0x01, 0x00, 0x01,       /* primary PHY 1M, no secondary skip, secondary PHY 1M */
		0,                      /* SID (below) */
		0x00,                   /* no scan request notifications */
	};
	uint8_t *p = s->chain[0];
	p[0] = BT_H4_COMMAND;
	p[1] = 0x36;
	p[2] = 0x20;
	p[3] = sizeof(parameters);
	memcpy(p + 4, parameters, sizeof(parameters));
	p[4] = (uint8_t)set;
	p[4 + 10] = random ? 1 : 0;
	p[4 + 23] = (uint8_t)(set & 0x0f);
	s->chain_length[0] = 4 + sizeof(parameters);
	s->chain_count = 1;
	if (random) {
		p = s->chain[1];
		p[0] = BT_H4_COMMAND;
		p[1] = 0x35;
		p[2] = 0x20;
		p[3] = 7;
		p[4] = (uint8_t)set;
		memcpy(p + 5, s->addr[set], 6);
		s->chain_length[1] = 11;
		s->chain_count = 2;
		s->pending &= (uint16_t)~(1u << set);
	}
	s->made |= (uint16_t)(1u << set);
	s->made_here++;
	memcpy(s->host, c, n);
	s->host_length = n;
	s->chain_next = 1;
	memcpy(command, s->chain[0], s->chain_length[0]);
	*command_length = s->chain_length[0];
	return true;
}

static inline unsigned
bt_adv_addr_event(struct bt_adv_addr *s, uint8_t *p, unsigned n, unsigned room, uint8_t *command, unsigned *command_length)
{
	*command_length = 0;
	if (n < 7 || p[0] != BT_H4_EVENT || p[1] != 0x0e || p[2] < 4) {
		return n;
	}
	if (s->chain_count != 0) {
		const uint8_t *now = s->chain[s->chain_next - 1];

		if (p[4] == now[1] && p[5] == now[2]) {
			/* the answer to one of ours: the next of ours, or bluetoothd's held command */
			s->chain_status[s->chain_next - 1] = p[6];
			if (s->chain_next < s->chain_count) {
				memcpy(command, s->chain[s->chain_next], s->chain_length[s->chain_next]);
				*command_length = s->chain_length[s->chain_next];
				s->chain_next++;
			} else {
				memcpy(command, s->host, s->host_length);
				*command_length = s->host_length;
				s->chain_count = 0;
				s->host_length = 0;
			}
			return 0;
		}
	}
	if (p[4] == 0x35 && p[5] == 0x20 && s->ours_out) {
		/* the answer to our address: not bluetoothd's; its 0x2036 answer now */
		s->ours_out = false;
		s->ours_status = p[6];
		if (s->held_length == 0 || s->held_length > room) {
			return 0;
		}
		memcpy(p, s->held, s->held_length);
		n = s->held_length;
		s->held_length = 0;
		return n;
	}
	if (p[4] == 0x36 && p[5] == 0x20 && s->params_set >= 0) {
		unsigned set = (unsigned)s->params_set;

		s->params_set = -1;
		if (p[6] != 0) {
			return n;
		}
		s->made |= (uint16_t)(1u << set);
		if (!(s->pending & (1u << set)) || s->ours_out || n > sizeof(s->held)) {
			return n;
		}
		s->pending &= (uint16_t)~(1u << set);
		memcpy(s->held, p, n);
		s->held_length = n;
		command[0] = BT_H4_COMMAND;
		command[1] = 0x35;
		command[2] = 0x20;
		command[3] = 7;
		command[4] = (uint8_t)set;
		memcpy(command + 5, s->addr[set], 6);
		*command_length = 11;
		s->ours_out = true;
		s->sent++;
		return 0;
	}
	return n;
}

#endif /* BOARD_BT_HCI_H */
