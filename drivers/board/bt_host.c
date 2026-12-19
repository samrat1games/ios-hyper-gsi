/*
 * Bluetooth: the side bluetoothd talks to, for a controller a driver of ours has brought up (include/board/bt.h).
 *
 * What bluetoothd opens, without BT_HCI_TRANSPORT in its environment (Darwin 27's as 16.7's):
 *   - the IORegistry service "bluetooth" (iokit/Kernel/BoardBluetooth.cpp): the address, and transport-encoding 3,
 *     "H4BC";
 *   - for H4BC, the kernel control com.apple.uart.sk.bluetooth (PF_SYSTEM, SOCK_STREAM). On it: getsockopt
 *     0x40105412 gives the UUID of a Skywalk channel, which it opens (os_channel_create) and through which the
 *     packets go, whole H4 packets a slot each; then the UART's settings on the same socket, as if it were one
 *     (TIOCGETA, cfmakeraw, a speed, TIOCSETA: kept and given back);
 *   - /dev/btwake, /dev/btreset and /dev/btpoweroff, which it opens and writes to (nothing is behind them here).
 * A thread of ours carries the packets: what bluetoothd writes, a whole H4 packet at a time, to the controller --
 * or answered here instead (board/bt_hci.h: what a controller that is not Broadcom's or Apple's does not answer as
 * bluetoothd wants) -- and what the controller says, as bluetoothd is to see it, into the channel.
 *
 * After HakiOS's MediaTek port (hakios-mt6768: redwood_btsk.c, redwood_mtkbt_skel.c) and the OnePlus Nord 2 port of
 * iOS built on it (frxncyyy/ios-denniz, piece 0721), both Apple Public Source License 2.0, as is this file.
 *
 * bt_quirks=BITS: what is answered or changed (board/bt_hci.h, default BT_Q_DEFAULT).
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <miscfs/devfs/devfs.h>
#include <pexpert/pexpert.h>
#include <sys/conf.h>
#include <sys/errno.h>
#include <sys/ioctl.h>
#include <sys/kern_control.h>
#include <sys/kpi_mbuf.h>
#include <sys/proc.h>
#include <sys/random.h>
#include <sys/systm.h>
#include <sys/ttycom.h>
#include <sys/uio.h>
#include <sys/board/bt.h>
#include <skywalk/os_skywalk_private.h>

#include "bt_hci.h"
#include "bt_queue.h"
#include "log.h"

HAKIOS_DEFINE_SAY(ml_get_interrupts_enabled())

static const struct board_bt_controller *controller;
static uint32_t quirks = BT_Q_DEFAULT;

/* the first commands bluetoothd sends and how each went, for a log read afterwards: what is answered here, what the controller
 * refuses (a refusal of something bluetoothd cannot do without ends it), what the controller never answers */
static unsigned said_commands, said_answers, said_refusals;

static void
say_command(const uint8_t *p, unsigned n, bool here)
{
	unsigned *said = here ? &said_answers : &said_commands;

	if (n >= 4 && p[0] == BT_H4_COMMAND && *said < (here ? 160 : 80)) {
		(*said)++;
		if ((bt_opcode(p, n) >> 10) == 1) {     /* (link control: the parameters begin with a device's address) */
			say("bt: bluetoothd: command 0x%04x, %u bytes of parameters\n", bt_opcode(p, n), p[3]);
			return;
		}
		say("bt: bluetoothd: command 0x%04x, %u bytes of parameters (%02x %02x %02x ..)%s\n", bt_opcode(p, n), p[3], n > 4 ? p[4] : 0,
		    n > 5 ? p[5] : 0, n > 6 ? p[6] : 0, here ? ": answered here" : "");
	}
}

static void
say_refusal(const uint8_t *p, unsigned n)
{
	if (n < 4 || p[0] != BT_H4_EVENT || said_refusals >= 80) {
		return;
	}
	if (n >= 7 && p[1] == 0x0e && p[6] != 0) {
		said_refusals++;
		say("bt: the controller refuses command 0x%04x: status %#x\n", p[4] | p[5] << 8, p[6]);
	} else if (n >= 7 && p[1] == 0x0f && p[3] != 0) {
		said_refusals++;
		say("bt: the controller refuses command 0x%04x (status event): %#x\n", p[5] | p[6] << 8, p[3]);
	} else if (p[1] == 0x10) {
		said_refusals++;
		say("bt: the controller says Hardware Error %#x\n", p[3]);
	}
}

/* the sound's rate on the line, every 5 s while it flows (the 16.5 port's line: 115200 baud carries about 11000 bytes a second) */
static void
say_rate(const uint8_t *p, unsigned n)
{
	static uint64_t began, bytes;
	static unsigned packets, largest, said;
	uint64_t now, ns;

	if (n < 1 || p[0] != BT_H4_ACL) {
		return;
	}
	now = mach_absolute_time();
	if (began == 0) {
		began = now;
	}
	bytes += n;
	packets++;
	largest = n > largest ? n : largest;
	absolutetime_to_nanoseconds(now - began, &ns);
	if (ns >= 5 * NSEC_PER_SEC) {
		if (bytes > 5000 && said++ < 120) {
			say("bt: data to the controller: %llu bytes/s, %u packets in %llu ms (the largest %u)\n",
			    (unsigned long long)(bytes * NSEC_PER_SEC / ns), packets, (unsigned long long)(ns / NSEC_PER_MSEC), largest);
		}
		began = now;
		bytes = 0;
		packets = largest = 0;
	}
}

static LCK_GRP_DECLARE(bt_host_lck_grp, "board-bt");
static LCK_MTX_DECLARE(bt_host_lock, &bt_host_lck_grp);

/* the carrying thread sleeps between its looks at the controller: something of bluetoothd's wakes it (under bt_host_lock) */
static bool carry_wanted;

static void
carry_wake_locked(void)
{
	carry_wanted = true;
	thread_wakeup((event_t)&carry_wanted);
}

/* what bluetoothd wrote, not sent yet (a line: whole packets, perhaps the start of one more), and the whole packets for
 * bluetoothd not in the channel yet (a ring): board/bt_queue.h, under bt_host_lock */
static uint8_t tx_bytes[16384], rx_bytes[32768];
static struct bt_line tx_line = { tx_bytes, sizeof(tx_bytes), 0 };
static struct bt_ring rx_ring_queue = { rx_bytes, sizeof(rx_bytes), 0, 0 };
static uint32_t tx_dropped, rx_dropped, answered_here, sent, received;

/* ---- the Skywalk pipe -------------------------------------------------------------------------------------- */

static nexus_controller_t pipe_controller;
static uuid_t pipe_domain, pipe_provider, pipe_instance;
static bool pipe_ready;
static uintptr_t pipe_context;
static kern_channel_ring_t tx_ring, rx_ring;
static kern_pbufpool_t tx_pool, rx_pool;
static bool channel_open;                       /* bluetoothd has the channel: what the controller says is queued for it */
static bool check_begin;                        /* ... since a moment ago: the self-check's clock begins */
static bool tx_waiting;                         /* a packet of bluetoothd's is left in the TX ring for want of room */

static errno_t pipe_domain_init(__unused kern_nexus_domain_provider_t d) { return 0; }
static void pipe_domain_fini(__unused kern_nexus_domain_provider_t d) { }

static errno_t
pipe_pre_connect(__unused kern_nexus_provider_t p, proc_t who, kern_nexus_t nexus, __unused nexus_port_t port, kern_channel_t channel,
    void **context)
{
	errno_t error = kern_nexus_get_pbufpool(nexus, &tx_pool, &rx_pool);

	*context = channel;
	say("bt: the channel opened by pid %d (%d)\n", proc_pid(who), error);
	/* (without its pools a TX packet could not be given back, nor an RX one made: the channel is refused) */
	return error != 0 ? error : (tx_pool == NULL || rx_pool == NULL) ? ENOMEM : 0;
}

/* a channel opened: a session of bluetoothd's begins, with nothing of the last one's (what the controller said for it, the
 * start of a packet it did not finish) */
static errno_t
pipe_connected(__unused kern_nexus_provider_t p, __unused kern_nexus_t n, __unused kern_channel_t c)
{
	lck_mtx_lock(&bt_host_lock);
	rx_ring_queue.head = rx_ring_queue.count = 0;
	tx_line.count = 0;
	channel_open = true;
	check_begin = true;
	carry_wake_locked();
	lck_mtx_unlock(&bt_host_lock);
	return 0;
}
static void pipe_pre_disconnect(__unused kern_nexus_provider_t p, __unused kern_nexus_t n, __unused kern_channel_t c) { }

static void
pipe_disconnected(__unused kern_nexus_provider_t p, __unused kern_nexus_t n, __unused kern_channel_t c)
{
	lck_mtx_lock(&bt_host_lock);
	channel_open = false;
	lck_mtx_unlock(&bt_host_lock);
	say("bt: the channel closed\n");
}

static errno_t
pipe_ring_init(__unused kern_nexus_provider_t p, __unused kern_nexus_t n, __unused kern_channel_t c, kern_channel_ring_t ring,
    boolean_t is_tx, void **context)
{
	lck_mtx_lock(&bt_host_lock);
	if (is_tx) {
		tx_ring = ring;
	} else {
		rx_ring = ring;
	}
	lck_mtx_unlock(&bt_host_lock);
	*context = ring;
	return 0;
}

static void
pipe_ring_fini(__unused kern_nexus_provider_t p, __unused kern_nexus_t n, kern_channel_ring_t ring)
{
	lck_mtx_lock(&bt_host_lock);
	if (ring == tx_ring) {
		tx_ring = NULL;
	} else if (ring == rx_ring) {
		rx_ring = NULL;
	}
	lck_mtx_unlock(&bt_host_lock);
}

static errno_t
pipe_slot_init(__unused kern_nexus_provider_t p, __unused kern_nexus_t n, __unused kern_channel_ring_t r, channel_slot_t slot,
    __unused uint32_t index, struct kern_slot_prop **properties, void **context)
{
	*properties = NULL;
	*context = slot;
	return 0;
}

static void pipe_slot_fini(__unused kern_nexus_provider_t p, __unused kern_nexus_t n, __unused kern_channel_ring_t r,
    __unused channel_slot_t s, __unused uint32_t index) { }

/* bytes bluetoothd wrote into the line for the controller; false when there is no room for them (they are dropped) */
static bool
tx_put_locked(const uint8_t *bytes, size_t length)
{
	if (length > tx_line.size || !bt_line_put(&tx_line, bytes, (unsigned)length)) {
		tx_dropped += (uint32_t)length;
		return false;
	}
	carry_wake_locked();
	return true;
}

/*
 * What bluetoothd put into the channel's TX ring: into the line, its slots given back -- as far as the line has room. A
 * packet it has no room for yet is left in its slot, and those after it, in their order: the channel is told once the
 * line has drained (carry), and bluetoothd's next sync takes them. (One longer than the whole line could never go: it is
 * dropped.) A command or an ACL packet thrown away instead would leave bluetoothd waiting for an answer, or for the
 * credit of a packet, that never comes.
 */
static errno_t
pipe_sync_tx(__unused kern_nexus_provider_t p, __unused kern_nexus_t n, kern_channel_ring_t ring, __unused uint32_t flags)
{
	kern_channel_slot_t slot = kern_channel_get_next_slot(ring, NULL, NULL), last = NULL;

	while (slot != NULL) {
		kern_packet_t packet = kern_channel_slot_get_packet(ring, slot);

		if (packet != 0) {
			kern_buflet_t buflet = kern_packet_get_next_buflet(packet, NULL);
			uint8_t *base = buflet != NULL ? kern_buflet_get_data_address(buflet) : NULL;
			uint32_t length = base != NULL ? kern_buflet_get_data_length(buflet) : 0;
			bool room = true;

			if (length > 0) {
				lck_mtx_lock(&bt_host_lock);
				if (length <= tx_line.size && length > tx_line.size - tx_line.count) {
					room = false;
					tx_waiting = true;
					carry_wake_locked();
				} else {
					(void)tx_put_locked(base + kern_buflet_get_data_offset(buflet), length);
				}
				lck_mtx_unlock(&bt_host_lock);
			}
			if (!room) {
				break;
			}
			(void)kern_channel_slot_detach_packet(ring, slot, packet);
			if (tx_pool != NULL) {
				kern_pbufpool_free(tx_pool, packet);
			}
		}
		last = slot;
		slot = kern_channel_get_next_slot(ring, slot, NULL);
	}
	if (last != NULL) {
		kern_channel_advance_slot(ring, last);
	}
	(void)kern_channel_reclaim(ring);
	return 0;
}

/* the packets for bluetoothd into the RX ring's free slots, a packet a slot */
static errno_t
pipe_sync_rx(__unused kern_nexus_provider_t p, __unused kern_nexus_t n, kern_channel_ring_t ring, __unused uint32_t flags)
{
	kern_channel_slot_t slot, last = NULL;

	(void)kern_channel_reclaim(ring);
	slot = kern_channel_get_next_slot(ring, NULL, NULL);
	lck_mtx_lock(&bt_host_lock);
	while (slot != NULL && rx_ring_queue.count > 0 && rx_pool != NULL) {
		kern_packet_t packet = 0;
		kern_buflet_t buflet;
		uint8_t *base;
		unsigned length = bt_ring_next(&rx_ring_queue);

		if (length == 0) {
			(void)bt_ring_take(&rx_ring_queue, NULL);      /* (cannot be: only whole packets are queued) */
			break;
		}
		if (kern_pbufpool_alloc_nosleep(rx_pool, 1, &packet) != 0 || packet == 0) {
			break;
		}
		buflet = kern_packet_get_next_buflet(packet, NULL);
		base = buflet != NULL ? kern_buflet_get_data_address(buflet) : NULL;
		if (base == NULL || kern_buflet_get_data_limit(buflet) < length) {
			kern_pbufpool_free(rx_pool, packet);
			(void)bt_ring_take(&rx_ring_queue, NULL);      /* (one that does not fit a slot: dropped) */
			rx_dropped++;
			continue;
		}
		(void)bt_ring_take(&rx_ring_queue, base);
		(void)kern_buflet_set_data_offset(buflet, 0);
		(void)kern_buflet_set_data_length(buflet, (uint16_t)length);
		(void)kern_packet_finalize(packet);
		if (kern_channel_slot_attach_packet(ring, slot, packet) != 0) {
			kern_pbufpool_free(rx_pool, packet);
			break;
		}
		last = slot;
		slot = kern_channel_get_next_slot(ring, slot, NULL);
	}
	lck_mtx_unlock(&bt_host_lock);
	if (last != NULL) {
		kern_channel_advance_slot(ring, last);
	}
	return 0;
}

/*
 * A whole packet for bluetoothd: queued while it has the channel (else dropped: a session that has not begun is not to
 * get it), and the channel told. Told under the lock: pipe_ring_fini takes it before the ring goes away, so the ring is
 * not one a closing channel has freed; and telling only wakes whoever waits on the channel (na_notify), never coming
 * back into pipe_sync_rx.
 */
static void
deliver(const uint8_t *packet, unsigned length)
{
	lck_mtx_lock(&bt_host_lock);
	if (!channel_open || !bt_ring_put(&rx_ring_queue, packet, length)) {
		rx_dropped++;
	} else if (rx_ring != NULL) {
		(void)kern_channel_notify(rx_ring, 0);
	}
	lck_mtx_unlock(&bt_host_lock);
}

/* what pipe_make made, taken away again, the last first (what it did not get to is null) */
static void
pipe_unmake(void)
{
	lck_mtx_lock(&bt_host_lock);
	pipe_ready = false;
	lck_mtx_unlock(&bt_host_lock);
	if (pipe_controller != NULL) {
		if (!uuid_is_null(pipe_instance)) {
			(void)kern_nexus_controller_free_provider_instance(pipe_controller, pipe_instance);
			uuid_clear(pipe_instance);
		}
		if (!uuid_is_null(pipe_provider)) {
			(void)kern_nexus_controller_deregister_provider(pipe_controller, pipe_provider);
			uuid_clear(pipe_provider);
		}
		kern_nexus_controller_destroy(pipe_controller);
		pipe_controller = NULL;
	}
	if (!uuid_is_null(pipe_domain)) {
		(void)kern_nexus_deregister_domain_provider(pipe_domain);
		uuid_clear(pipe_domain);
	}
}

static int
pipe_make(void)
{
	nexus_attr_t attributes = NULL;
	errno_t error;
	struct kern_nexus_domain_provider_init domain = {
		.nxdpi_version = KERN_NEXUS_DOMAIN_PROVIDER_CURRENT_VERSION, .nxdpi_flags = 0,
		.nxdpi_init = pipe_domain_init, .nxdpi_fini = pipe_domain_fini,
	};
	struct kern_nexus_provider_init provider = {
		.nxpi_version = KERN_NEXUS_DOMAIN_PROVIDER_CURRENT_VERSION, .nxpi_flags = NXPIF_VIRTUAL_DEVICE,
		.nxpi_pre_connect = pipe_pre_connect, .nxpi_connected = pipe_connected, .nxpi_pre_disconnect = pipe_pre_disconnect,
		.nxpi_disconnected = pipe_disconnected, .nxpi_ring_init = pipe_ring_init, .nxpi_ring_fini = pipe_ring_fini,
		.nxpi_slot_init = pipe_slot_init, .nxpi_slot_fini = pipe_slot_fini, .nxpi_sync_tx = pipe_sync_tx,
		.nxpi_sync_rx = pipe_sync_rx, .nxpi_tx_doorbell = NULL,
	};
	struct kern_nexus_init instance = { .nxi_version = KERN_NEXUS_CURRENT_VERSION, .nxi_flags = 0 };

	read_random(&pipe_context, sizeof(pipe_context));
	if ((error = kern_nexus_register_domain_provider(NEXUS_TYPE_KERNEL_PIPE, (const uint8_t *)"board_bt", &domain, sizeof(domain),
	    &pipe_domain)) != 0 || (error = kern_nexus_controller_create(&pipe_controller)) != 0 ||
	    (error = kern_nexus_attr_create(&attributes)) != 0) {
		say("bt: the Skywalk pipe cannot be made (%d)\n", error);
		pipe_unmake();
		return error;
	}
	(void)kern_nexus_attr_set(attributes, NEXUS_ATTR_ANONYMOUS, 1);
	(void)kern_nexus_attr_set(attributes, NEXUS_ATTR_TX_RINGS, 1);
	(void)kern_nexus_attr_set(attributes, NEXUS_ATTR_RX_RINGS, 1);
	(void)kern_nexus_attr_set(attributes, NEXUS_ATTR_TX_SLOTS, 64);
	(void)kern_nexus_attr_set(attributes, NEXUS_ATTR_RX_SLOTS, 128);
	(void)kern_nexus_attr_set(attributes, NEXUS_ATTR_SLOT_BUF_SIZE, 2048);
	error = kern_nexus_controller_register_provider(pipe_controller, pipe_domain, (const uint8_t *)"com.apple.nexus.board_bt",
	    &provider, sizeof(provider), attributes, &pipe_provider);
	kern_nexus_attr_destroy(attributes);
	if (error == 0) {
		error = kern_nexus_controller_alloc_provider_instance(pipe_controller, pipe_provider, (const void *)pipe_context, NULL,
		    &pipe_instance, &instance);
	}
	if (error != 0) {
		say("bt: the Skywalk pipe cannot be made (%d)\n", error);
		pipe_unmake();
		return error;
	}
	lck_mtx_lock(&bt_host_lock);
	pipe_ready = true;
	lck_mtx_unlock(&bt_host_lock);
	return 0;
}

/* ---- the kernel control ------------------------------------------------------------------------------------ */

/* struct termios of an arm64 program: its flags and speeds 64 bits each, 20 control characters */
struct program_termios {
	uint64_t c_iflag, c_oflag, c_cflag, c_lflag;
	uint8_t c_cc[20];
	uint8_t padding[4];
	uint64_t c_ispeed, c_ospeed;
};
_Static_assert(sizeof(struct program_termios) == 72, "an arm64 program's termios");

#define OPTION_CHANNEL_UUID     0x40105412u     /* getsockopt: the Skywalk channel's UUID */
#define OPTION_TIOCGETA         0x40487413u
#define OPTION_TIOCSETA         0x80487414u
#define OPTION_TIOCSETAW        0x80487415u
#define OPTION_TIOCSETAF        0x80487416u

static struct program_termios termios = { .c_cflag = CS8 | CREAD | CLOCAL, .c_ispeed = 3000000, .c_ospeed = 3000000 };
static kern_ctl_ref control;

/*
 * One socket at a time, the unit of the one connected (under bt_host_lock): there is one line, one UART's settings, and a
 * second socket's connect would have emptied the line under the first one's half-written packet, its writes run into
 * the first one's, its settings taken for the UART's. Another is refused while one is connected (EBUSY), and what is
 * not the connected one's is refused too.
 */
static bool client_connected;
static u_int32_t client_unit;

/* (under bt_host_lock) */
static bool
is_client_locked(u_int32_t unit)
{
	return client_connected && client_unit == unit;
}

static errno_t
control_connect(__unused kern_ctl_ref r, struct sockaddr_ctl *address, __unused void **context)
{
	char name[32] = "";
	u_int32_t had = 0;
	bool busy;

	lck_mtx_lock(&bt_host_lock);
	if (!(busy = client_connected)) {
		client_connected = true;
		client_unit = address->sc_unit;
		tx_line.count = 0;              /* (nothing of a socket before this one's) */
	} else {
		had = client_unit;
	}
	lck_mtx_unlock(&bt_host_lock);
	proc_selfname(name, sizeof(name));
	if (busy) {
		say("bt: com.apple.uart.sk.bluetooth: %s (pid %d, unit %u) refused: unit %u has it\n", name, proc_selfpid(),
		    address->sc_unit, had);
		return EBUSY;
	}
	say("bt: com.apple.uart.sk.bluetooth connected by %s (pid %d, unit %u)\n", name, proc_selfpid(), address->sc_unit);
	return 0;
}

/* (also called for a socket whose connect was refused, with its own unit: the connected one is let go only by its own) */
static errno_t
control_disconnect(__unused kern_ctl_ref r, u_int32_t unit, __unused void *context)
{
	bool was;

	lck_mtx_lock(&bt_host_lock);
	if ((was = is_client_locked(unit))) {
		client_connected = false;
	}
	lck_mtx_unlock(&bt_host_lock);
	if (was) {
		say("bt: com.apple.uart.sk.bluetooth unit %u disconnected (%u sent, %u received, %u answered here)\n", unit, sent,
		    received, answered_here);
	}
	return 0;
}

/* (written to the socket itself: the same as into the channel) -- all of a write or none of it: the start of a packet
 * left in the line would have the next one's bytes taken for the rest of it */
static errno_t
control_send(__unused kern_ctl_ref r, u_int32_t unit, __unused void *context, mbuf_t m, __unused int flags)
{
	errno_t error = 0;
	size_t total = 0;

	for (mbuf_t part = m; part != NULL; part = mbuf_next(part)) {
		total += mbuf_len(part);
	}
	lck_mtx_lock(&bt_host_lock);
	if (!is_client_locked(unit)) {
		error = ENOTCONN;
	} else if (total > tx_line.size - tx_line.count) {
		tx_dropped += (uint32_t)total;
		error = ENOBUFS;
	} else {
		for (mbuf_t part = m; part != NULL; part = mbuf_next(part)) {
			(void)bt_line_put(&tx_line, mbuf_data(part), (unsigned)mbuf_len(part));
		}
		carry_wake_locked();
	}
	lck_mtx_unlock(&bt_host_lock);
	mbuf_freem(m);
	return error;
}

static errno_t
control_setopt(__unused kern_ctl_ref r, u_int32_t unit, __unused void *context, int option, void *data, size_t length)
{
	uint32_t o = (uint32_t)option;
	errno_t error = 0;

	lck_mtx_lock(&bt_host_lock);
	if (!is_client_locked(unit)) {
		error = ENOTCONN;
	} else if ((o == OPTION_TIOCSETA || o == OPTION_TIOCSETAW || o == OPTION_TIOCSETAF) && data != NULL &&
	    length == sizeof(termios)) {
		memcpy(&termios, data, sizeof(termios));        /* (kept, and given back by TIOCGETA) */
	}
	lck_mtx_unlock(&bt_host_lock);
	return error;
}

static errno_t
control_getopt(__unused kern_ctl_ref r, u_int32_t unit, __unused void *context, int option, void *data, size_t *length)
{
	uint32_t o = (uint32_t)option;
	errno_t error = 0;

	lck_mtx_lock(&bt_host_lock);
	if (!is_client_locked(unit)) {
		error = ENOTCONN;
		*length = 0;
	} else if (o == OPTION_CHANNEL_UUID && data != NULL && *length >= sizeof(uuid_t) && pipe_ready) {
		memcpy(data, pipe_instance, sizeof(uuid_t));
		*length = sizeof(uuid_t);
	} else if (o == OPTION_TIOCGETA && data != NULL && *length >= sizeof(termios)) {
		memcpy(data, &termios, sizeof(termios));
		*length = sizeof(termios);
	} else {
		*length = 0;
	}
	lck_mtx_unlock(&bt_host_lock);
	return error;
}

static int
control_register(void)
{
	struct kern_ctl_reg reg;
	errno_t error;

	bzero(&reg, sizeof(reg));
	strlcpy(reg.ctl_name, "com.apple.uart.sk.bluetooth", sizeof(reg.ctl_name));
	reg.ctl_flags = CTL_FLAG_REG_SOCK_STREAM;
	reg.ctl_sendsize = 65536;
	reg.ctl_recvsize = 65536;
	reg.ctl_connect = control_connect;
	reg.ctl_disconnect = control_disconnect;
	reg.ctl_send = control_send;
	reg.ctl_setopt = control_setopt;
	reg.ctl_getopt = control_getopt;
	if ((error = ctl_register(&reg, &control)) != 0) {
		say("bt: the kernel control com.apple.uart.sk.bluetooth cannot be registered (%d)\n", error);
		control = NULL;
	}
	return error;
}

/* ---- /dev/btwake, /dev/btreset, /dev/btpoweroff: opened and written to by bluetoothd; nothing behind them --------- */

static int node_open(__unused dev_t d, __unused int f, __unused int t, __unused struct proc *p) { return 0; }
static int node_close(__unused dev_t d, __unused int f, __unused int t, __unused struct proc *p) { return 0; }
static int node_read(__unused dev_t d, __unused struct uio *u, __unused int f) { return 0; }
static const char *const node_names[] = { "btwake", "btreset", "btpoweroff" };

/* what bluetoothd writes is taken, and nothing done with it -- but said, the first times: what it asks of these nodes is
 * for a phone's log to show (a reset, the power, the wake line), before anything is put behind them */
static int
node_write(dev_t dev, struct uio *uio, __unused int f)
{
	static unsigned said;
	uint8_t bytes[8];
	user_ssize_t length = uio_resid(uio);
	int error = 0;

	if (length > 0 && said < 40) {
		size_t n = length < (user_ssize_t)sizeof(bytes) ? (size_t)length : sizeof(bytes);

		if ((error = uiomove((caddr_t)bytes, (int)n, uio)) == 0) {
			said++;
			say("bt: bluetoothd wrote %lld bytes to /dev/%s, the first %02x (nothing is behind it)\n", (long long)length,
			    minor(dev) < 3 ? node_names[minor(dev)] : "?", bytes[0]);
		}
	}
	uio_setresid(uio, 0);
	return error;
}
static int node_select(__unused dev_t d, __unused int w, __unused void *wql, __unused struct proc *p) { return 1; }

static int
node_ioctl(__unused dev_t dev, u_long command, caddr_t data, __unused int flag, __unused struct proc *p)
{
	switch (command) {
	case TIOCGETA: {
		struct termios *t = (struct termios *)(void *)data;

		bzero(t, sizeof(*t));
		t->c_cflag = CS8 | CREAD | CLOCAL | HUPCL;
		t->c_ispeed = t->c_ospeed = 3000000;
		return 0;
	}
	case TIOCSETA: case TIOCSETAW: case TIOCSETAF: case TIOCEXCL: case TIOCNXCL: case TIOCSDTR: case TIOCCDTR:
	case TIOCMBIS: case TIOCMBIC: case TIOCMSET: case TIOCFLUSH: case TIOCSBRK: case TIOCCBRK: case TIOCDRAIN:
	case FIONBIO: case FIOASYNC:
		return 0;
	case TIOCMGET:
		*(int *)(void *)data = TIOCM_CTS | TIOCM_DSR | TIOCM_CAR | TIOCM_RTS | TIOCM_DTR;
		return 0;
	case FIONREAD:
		*(int *)(void *)data = 0;
		return 0;
	default:
		return ENOTTY;
	}
}

static const struct cdevsw node_cdevsw = {
	.d_open = node_open, .d_close = node_close, .d_read = node_read, .d_write = node_write, .d_ioctl = node_ioctl,
	.d_stop = eno_stop, .d_reset = eno_reset, .d_select = node_select, .d_mmap = eno_mmap, .d_strategy = eno_strat, .d_type = 0
};

static int node_major = -1;
static void *node_handles[3];

static void
nodes_remove(void)
{
	for (unsigned i = 0; i < 3; i++) {
		if (node_handles[i] != NULL) {
			devfs_remove(node_handles[i]);
			node_handles[i] = NULL;
		}
	}
	if (node_major >= 0) {
		(void)cdevsw_remove(node_major, &node_cdevsw);
		node_major = -1;
	}
}

static int
nodes_make(void)
{
	if ((node_major = cdevsw_add(-1, &node_cdevsw)) < 0) {
		say("bt: /dev/btwake and its fellows cannot be made\n");
		return ENXIO;
	}
	for (unsigned i = 0; i < 3; i++) {
		node_handles[i] = devfs_make_node(makedev(node_major, i), DEVFS_CHAR, UID_ROOT, GID_WHEEL, 0666, "%s", node_names[i]);
		if (node_handles[i] == NULL) {
			say("bt: /dev/%s cannot be made\n", node_names[i]);
			nodes_remove();
			return ENXIO;
		}
	}
	return 0;
}

/* ---- the self-check: what a log needs to show where Bluetooth got to (no address, no name, no key is said) ------ */

/* commands whose first answer is said, in about the order bluetoothd sends them */
static const struct { uint16_t op; const char *what; } check_steps[] = {
	{ 0x0c03, "HCI_Reset" }, { 0x1001, "its version read" }, { 0x1009, "its address read" }, { 0x0c13, "our name written" },
	{ 0x0c56, "simple pairing on" }, { 0x0c1a, "scan enable (connectable / discoverable)" }, { 0x200c, "LE scan" },
	{ 0x2042, "LE scan (extended)" }, { 0x200a, "LE advertising" }, { 0x2039, "LE advertising (extended)" },
	{ 0x0401, "inquiry" }, { 0x0405, "connecting" }, { 0x0411, "authentication" }, { 0x0413, "encryption" },
};
#define CHECK_STEPS     (sizeof(check_steps) / sizeof(check_steps[0]))
static bool check_said[CHECK_STEPS];
/* events said the first few times each, by number: what they are, and where in the event (H4 byte first) its status or reason is */
static const struct { uint8_t event, status; const char *what; } check_events[] = {
	{ 0x01, 3, "inquiry complete" }, { 0x03, 3, "connection complete" }, { 0x05, 6, "disconnected, reason" },
	{ 0x06, 3, "authentication complete" }, { 0x08, 3, "encryption change" }, { 0x10, 3, "HARDWARE ERROR" },
	{ 0x17, 0, "link key asked for" }, { 0x18, 0, "link key given (a pairing to keep)" }, { 0x31, 0, "IO capability asked for" },
	{ 0x33, 0, "confirmation asked for" }, { 0x36, 3, "simple pairing complete" },
};
#define CHECK_EVENTS    (sizeof(check_events) / sizeof(check_events[0]))
static uint8_t check_event_count[CHECK_EVENTS];
static struct { uint16_t op; uint64_t at; } check_open[8];      /* commands sent, not answered yet */
static unsigned check_unanswered, check_le_reports, check_inquiry_results, check_acl_out, check_acl_in, check_looks;
static uint64_t check_began;
static unsigned check_next;                     /* the next summary's number (check_at) */
static const uint32_t check_at[] = { 5, 30, 120, 600, 3600 };

static uint64_t
seconds_since(uint64_t then)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time() - then, &ns);
	return ns / NSEC_PER_SEC;
}

/* (0x0c35, Host Number Of Completed Packets, has no answer) */
static void
check_out(const uint8_t *p, unsigned n)
{
	uint16_t op = bt_opcode(p, n);

	if (n >= 1 && p[0] == BT_H4_ACL) {
		check_acl_out++;
	}
	for (unsigned i = 0; op != 0 && op != 0x0c35 && i < 8; i++) {
		if (check_open[i].op == 0) {
			check_open[i].op = op;
			check_open[i].at = mach_absolute_time();
			return;
		}
	}
}

static void
check_in(const uint8_t *p, unsigned n)
{
	uint16_t op = 0;
	uint8_t status = 0;

	if (n >= 1 && p[0] == BT_H4_ACL) {
		check_acl_in++;
		return;
	}
	if (n < 4 || p[0] != BT_H4_EVENT) {
		return;
	}
	if (p[1] == 0x0e && n >= 7) {
		op = (uint16_t)(p[4] | p[5] << 8);
		status = p[6];
	} else if (p[1] == 0x0f && n >= 7) {
		op = (uint16_t)(p[5] | p[6] << 8);
		status = p[3];
	} else if (p[1] == 0x02 || p[1] == 0x22 || p[1] == 0x2f) {
		if (check_inquiry_results++ == 0) {
			say("bt: self-check: the first device found by inquiry\n");
		}
	} else if (p[1] == 0x3e && (p[3] == 0x02 || p[3] == 0x0d)) {
		if (check_le_reports++ == 0) {
			say("bt: self-check: the first LE advertising report: THE RADIO HEARS\n");
		}
	} else if (p[1] == 0x3e && (p[3] == 0x01 || p[3] == 0x0a) && n >= 5) {
		say("bt: self-check: LE connection complete, status %#x\n", p[4]);
	}
	for (unsigned i = 0; i < CHECK_EVENTS; i++) {
		if (check_events[i].event == p[1] && check_event_count[i] < 12 && n > check_events[i].status) {
			check_event_count[i]++;
			if (check_events[i].status != 0) {
				say("bt: self-check: %s %#x\n", check_events[i].what, p[check_events[i].status]);
			} else {
				say("bt: self-check: %s\n", check_events[i].what);
			}
		}
	}
	if (op == 0) {
		return;
	}
	for (unsigned i = 0; i < 8; i++) {
		if (check_open[i].op == op) {
			check_open[i].op = 0;
			break;
		}
	}
	for (unsigned i = 0; i < CHECK_STEPS; i++) {
		if (check_steps[i].op == op && !check_said[i]) {
			const char *more = "";

			check_said[i] = true;
			if (op == 0x1009 && status == 0 && n >= 13) {
				uint8_t any = 0, all = 0xff;

				for (unsigned k = 7; k < 13; k++) {
					any |= p[k];
					all &= p[k];
				}
				more = any == 0 || all == 0xff || (p[12] & 1) ? " (NOT A VALID ONE)" : " (a valid one)";
			}
			say("bt: self-check: %s: status %#x%s\n", check_steps[i].what, status, more);
		}
	}
}

/* now and then, from the carrying thread */
static void
check_now(void)
{
	lck_mtx_lock(&bt_host_lock);
	if (check_begin) {
		check_begin = false;
		check_began = mach_absolute_time();
		check_next = 0;
		check_looks = 0;
		bzero(check_open, sizeof(check_open));
		bzero(check_said, sizeof(check_said));
	}
	lck_mtx_unlock(&bt_host_lock);
	if (check_began == 0) {
		return;
	}
	for (unsigned i = 0; i < 8; i++) {
		if (check_open[i].op != 0 && seconds_since(check_open[i].at) >= 4) {
			if (check_unanswered++ < 20) {
				say("bt: self-check: command 0x%04x NOT ANSWERED within 4 s\n", check_open[i].op);
			}
			check_open[i].op = 0;
		}
	}
	if (check_next < sizeof(check_at) / sizeof(check_at[0]) && seconds_since(check_began) >= check_at[check_next]) {
		uint64_t s = seconds_since(check_began);

		check_next++;
		say("bt: self-check after %llu s: %u sent, %u received, %u answered here, %u refused, %u unanswered; dropped %u / %u; LE reports %u, "
		    "found %u; ACL out %u in %u; %llu looks a second\n", (unsigned long long)s, sent, received, answered_here, said_refusals,
		    check_unanswered, tx_dropped, rx_dropped, check_le_reports, check_inquiry_results, check_acl_out, check_acl_in,
		    (unsigned long long)(check_looks / (s != 0 ? s : 1)));
	}
}

/* ---- the thread that carries the packets --------------------------------------------------------------------- */

static uint8_t to_controller[BT_H4_MOST], from_controller[BT_H4_MOST], answer[300];

/* BT_Q_ADV_ADDR (board/bt_hci.h): advertising sets' addresses kept until their sets are there; on with awdl=1 */
static struct bt_adv_addr adv_addr = { .params_set = -1 };
static uint8_t adv_command[4 + 255];
static uint64_t adv_out_at;
static unsigned said_le;

/* LE advertising and scanning, the first 60 commands and refusals however many came before: what AirDrop needs of them */
static void
say_le(const uint8_t *p, unsigned n, const char *how)
{
	uint16_t op = bt_opcode(p, n);

	if (said_le >= 60 || !((op >= 0x2035 && op <= 0x203d) || op == 0x2041 || op == 0x2042 || op == 0x2005 || op == 0x2006 ||
	    op == 0x2008 || op == 0x200a || op == 0x200b || op == 0x200c)) {
		return;
	}
	said_le++;
	say("bt: LE: 0x%04x, set/first %u, %u bytes (%02x %02x %02x %02x): %s\n", op, n > 4 ? p[4] : 0, n > 3 ? p[3] : 0,
	    n > 5 ? p[5] : 0, n > 6 ? p[6] : 0, n > 7 ? p[7] : 0, n > 8 ? p[8] : 0, how);
}

/*
 * Broadcom's and Apple's vendor commands (answered here, never sent: BT_Q_VENDOR), each command and sub-command the
 * first time, 64 of them, with its count so far each 64th time: which of them stand for scanning and advertising
 * (an LE scan has never been switched on here -- 0x2041 over and over, no 0x2042 -- so bluetoothd may be scanning
 * through one of these). Only with awdl=1.
 */
static struct { uint16_t op; uint8_t sub; unsigned count; } vendor_seen[64];
static unsigned vendor_kinds;

static void
say_vendor(const uint8_t *p, unsigned n)
{
	uint16_t op = bt_opcode(p, n);
	uint8_t sub = n > 4 ? p[4] : 0;
	unsigned i;

	if ((op >> 10) != 0x3f || !(quirks & BT_Q_ADV_ADDR)) {
		return;
	}
	for (i = 0; i < vendor_kinds; i++) {
		if (vendor_seen[i].op == op && vendor_seen[i].sub == sub) {
			if (++vendor_seen[i].count % 64 == 0) {
				say("bt: vendor: 0x%04x sub 0x%02x: %u times\n", op, sub, vendor_seen[i].count);
			}
			return;
		}
	}
	if (vendor_kinds >= 64) {
		return;
	}
	vendor_seen[vendor_kinds].op = op;
	vendor_seen[vendor_kinds].sub = sub;
	vendor_seen[vendor_kinds].count = 1;
	vendor_kinds++;
	say("bt: vendor: 0x%04x sub 0x%02x, %u bytes (%02x %02x %02x %02x %02x %02x %02x %02x): first time\n", op, sub,
	    n > 3 ? p[3] : 0, n > 5 ? p[5] : 0, n > 6 ? p[6] : 0, n > 7 ? p[7] : 0, n > 8 ? p[8] : 0, n > 9 ? p[9] : 0,
	    n > 10 ? p[10] : 0, n > 11 ? p[11] : 0, n > 12 ? p[12] : 0);
}

/*
 * The controller does not take what it is sent any more (its driver gave up: a packet went out in part): bluetoothd is told of a
 * hardware error, and the service goes, so that its next start finds no controller (and is the stand-in of
 * components/bluetooth/inject_bt.m) instead of failing over and over on a dead one. The supplies stay as they are.
 */
static void
controller_lost(void)
{
	static const uint8_t hardware_error[] = { BT_H4_EVENT, 0x10, 1, 0 };
	static bool said;

	if (said) {
		return;
	}
	said = true;
	say("bt: THE CONTROLLER IS LOST: the service \"bluetooth\" taken away, bluetoothd told; Bluetooth is off until a restart\n");
	board_bt_unpublish();
	deliver(hardware_error, sizeof(hardware_error));
}

/*
 * How long until the next look at the controller: 3 ms while there is traffic (its receive FIFO holds 16 ms of the line, and its
 * RTS holds the controller back beyond that), 10 ms for half a second after, then 40 ms -- 25 looks a second, where one look a
 * millisecond was a thousand, all day. What bluetoothd writes wakes the thread at once.
 */
static uint32_t
look_again_ms(uint64_t last)
{
	uint64_t ns;

	absolutetime_to_nanoseconds(mach_absolute_time() - last, &ns);
	return ns < 60 * NSEC_PER_MSEC ? 3 : ns < 500 * NSEC_PER_MSEC ? 10 : 40;
}

static void
carry(__unused void *parameter, __unused wait_result_t result)
{
	uint64_t last = mach_absolute_time(), deadline;

	for (;;) {
		bool busy = false;
		int length;

		check_looks++;
		/* (what the channel had no buffer for when it was told: told again) */
		lck_mtx_lock(&bt_host_lock);
		carry_wanted = false;
		if (channel_open && rx_ring_queue.count > 0 && rx_ring != NULL) {
			(void)kern_channel_notify(rx_ring, 0);
		}
		lck_mtx_unlock(&bt_host_lock);
		/* what bluetoothd wrote: whole packets, to the controller or answered here */
		for (;;) {
			unsigned have;
			uint8_t first;
			int n;

			lck_mtx_lock(&bt_host_lock);
			have = tx_line.count;
			first = tx_bytes[0];
			n = bt_line_take(&tx_line, to_controller, sizeof(to_controller), &tx_dropped);
			if (n != 0 && tx_waiting && tx_ring != NULL) {
				tx_waiting = false;             /* room again: bluetoothd is told, and its next sync takes what waits */
				(void)kern_channel_notify(tx_ring, 0);
			}
			lck_mtx_unlock(&bt_host_lock);
			if (n < 0) {
				say("bt: %u bytes from bluetoothd that begin with %#x, no H4 packet a host sends: dropped\n", have, first);
			}
			if (n <= 0) {
				break;
			}
			busy = true;
			if ((quirks & BT_Q_ADV_ADDR) &&
			    (length = (int)bt_adv_addr_command(&adv_addr, to_controller, (unsigned)n, answer, sizeof(answer))) > 0) {
				answered_here++;
				say_le(to_controller, (unsigned)n, "the address kept until its set is made");
				deliver(answer, (unsigned)length);
				continue;
			}
			if (quirks & BT_Q_ADV_ADDR) {
				unsigned command_length;

				if (bt_adv_addr_before(&adv_addr, to_controller, (unsigned)n, adv_command, &command_length)) {
					say_le(to_controller, (unsigned)n, "held: its set made here first (0x2036, then its address)");
					adv_out_at = mach_absolute_time();
					if (controller->send(adv_command, command_length) == 0) {
						sent++;
					} else {
						controller_lost();
					}
					continue;
				}
			}
			say_le(to_controller, (unsigned)n, "to the controller");
			say_vendor(to_controller, (unsigned)n);
			if ((length = (int)bt_answer_here(to_controller, (unsigned)n, quirks, answer, sizeof(answer))) > 0) {
				answered_here++;
				say_command(to_controller, (unsigned)n, true);
				deliver(answer, (unsigned)length);
				continue;
			}
			say_command(to_controller, (unsigned)n, false);
			check_out(to_controller, (unsigned)n);
			if (controller->send(to_controller, (unsigned)n) == 0) {
				sent++;
				say_rate(to_controller, (unsigned)n);
			} else {
				lck_mtx_lock(&bt_host_lock);
				tx_dropped += (unsigned)n;
				lck_mtx_unlock(&bt_host_lock);
				controller_lost();
			}
		}
		/* what the controller says, without a wait for a packet to begin and a few packets at most, so that bluetoothd's
		 * packets are not kept waiting: an LE scan in a busy place has the controller send reports back to back, and a
		 * command to stop it would wait behind them */
		for (unsigned k = 0; k < 8 && (length = controller->receive(from_controller, sizeof(from_controller), 0)) > 0; k++) {
			busy = true;
			received++;
			say_refusal(from_controller, (unsigned)length);
			check_in(from_controller, (unsigned)length);
			if (quirks & BT_Q_ADV_ADDR) {
				unsigned command_length;
				bool was_out = adv_addr.ours_out, was_chain = adv_addr.chain_count != 0;

				length = (int)bt_adv_addr_event(&adv_addr, from_controller, (unsigned)length, sizeof(from_controller),
				    adv_command, &command_length);
				if (was_chain && adv_addr.chain_count == 0 && said_le < 60) {
					said_le++;
					say("bt: LE: set made here: 0x2036 status %#x, address status %#x (%u made here); bluetoothd's 0x%04x goes on\n",
					    adv_addr.chain_status[0], adv_addr.chain_status[1], adv_addr.made_here, bt_opcode(adv_command,
					    command_length));
				}
				if (was_out && !adv_addr.ours_out && said_le < 60) {
					said_le++;
					say("bt: LE: the kept address given to its set: status %#x (%u kept, %u given)\n", adv_addr.ours_status,
					    adv_addr.kept, adv_addr.sent);
				}
				if (command_length != 0) {
					adv_out_at = mach_absolute_time();
					if (controller->send(adv_command, command_length) == 0) {
						sent++;
					} else {
						controller_lost();
					}
				}
				if (length == 0) {
					continue;
				}
			}
			if ((length = (int)bt_rewrite(from_controller, (unsigned)length, quirks)) > 0) {
				deliver(from_controller, (unsigned)length);
			}
		}
		/* ours unanswered for a second while bluetoothd's command is held: it goes on all the same */
		if (adv_addr.chain_count != 0) {
			uint64_t ns;

			absolutetime_to_nanoseconds(mach_absolute_time() - adv_out_at, &ns);
			if (ns > NSEC_PER_SEC) {
				say("bt: LE: the set made here was never answered: bluetoothd's command goes on all the same\n");
				adv_addr.chain_count = 0;
				if (controller->send(adv_addr.host, adv_addr.host_length) == 0) {
					sent++;
				}
				adv_addr.host_length = 0;
			}
		}
		/* our address unanswered for a second: bluetoothd gets its 0x2036 answer all the same, not a stalled controller */
		if (adv_addr.ours_out && adv_addr.held_length != 0) {
			uint64_t ns;

			absolutetime_to_nanoseconds(mach_absolute_time() - adv_out_at, &ns);
			if (ns > NSEC_PER_SEC) {
				adv_addr.ours_out = false;
				say("bt: LE: the kept address was never answered: bluetoothd told its set is made all the same\n");
				deliver(adv_addr.held, adv_addr.held_length);
				adv_addr.held_length = 0;
			}
		}
		check_now();
		if (busy) {
			last = mach_absolute_time();
			continue;
		}
		clock_interval_to_deadline(look_again_ms(last), NSEC_PER_MSEC, &deadline);
		lck_mtx_lock(&bt_host_lock);
		if (!carry_wanted) {
			(void)lck_mtx_sleep_deadline(&bt_host_lock, LCK_SLEEP_DEFAULT, (event_t)&carry_wanted, THREAD_UNINT, deadline);
		}
		lck_mtx_unlock(&bt_host_lock);
	}
}

/*
 * The Darwin side, made in the order bluetoothd comes to it backwards -- the nodes, the pipe, the kernel control, and
 * the service it looks for last -- and, should a step fail, what the steps before it made taken away again: the
 * controller's driver powers the controller down then, and bluetoothd is not to find a service with nothing behind it.
 * (A second start, or one after a failed start, is refused or tried afresh.)
 */
int
board_bt_start(const struct board_bt_controller *given)
{
	thread_t thread;
	int error;

	if (controller != NULL) {
		return EBUSY;
	}
	PE_parse_boot_argn("bt_quirks", &quirks, sizeof(quirks));
	{
		uint32_t awdl = 0;

		if (PE_parse_boot_argn("awdl", &awdl, sizeof(awdl)) && awdl != 0) {
			quirks |= BT_Q_ADV_ADDR;        /* (AirDrop's announcements: board/bt_hci.h) */
		}
	}
	bt_adv_addr_reset(&adv_addr);
	if ((error = nodes_make()) != 0) {
		return error;
	}
	if ((error = pipe_make()) != 0) {
		nodes_remove();
		return error;
	}
	if ((error = control_register()) != 0) {
		pipe_unmake();
		nodes_remove();
		return error;
	}
	if ((error = board_bt_publish()) != 0) {
		(void)ctl_deregister(control);
		control = NULL;
		pipe_unmake();
		nodes_remove();
		return error;
	}
	controller = given;
	if (kernel_thread_start(carry, NULL, &thread) != KERN_SUCCESS) {
		controller = NULL;
		board_bt_unpublish();
		(void)ctl_deregister(control);
		control = NULL;
		pipe_unmake();
		nodes_remove();
		return ENOMEM;
	}
	thread_deallocate(thread);
	say("bt: %s is Darwin's: service \"bluetooth\", /dev/btwake, the Skywalk pipe and com.apple.uart.sk.bluetooth made "
	    "(bt_quirks=%#x)\n", controller->name, quirks);
	return 0;
}
