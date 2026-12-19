// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * awdl0: the interface AirDrop's Wi-Fi (AWDL, Apple Wireless Direct Link) runs on, for iOS 27's wifip2pd.
 *
 * Ported to ios-hyper's kernel (in C, on the phone's own Peach radio) from OneiOS's
 * kernel/patches/oneios-hosted/net/OneiOSAwdl.cpp and OneiOSAwdlNeighbor.c (github.com/akshaynexus/OneiOS at 8e4f942e,
 * BSD-2-Clause-Patent), themselves ported from brunostjohn/ios-on-switch-lmao (drivers/SwitchWLAN/SwitchWLANAwdl.cpp,
 * BSD-2-Clause-Patent). NOTICE.md and LICENSES/other/BSD-2-Clause-Patent.
 *
 * What wifip2pd finds:
 *   - en0 says card capability bit 32 (apple80211.c asks board_awdl_capable()), and wifip2pd asks en0 for a virtual
 *     interface of role AWDL (VIRTUAL_IF_CREATE): an Ethernet ifnet "awdl0" with IFEF_AWDL is made (XNU then gives it
 *     its IPv6 neighbour handling of AWDL's kind: peers are put in with ifnet_notice_node_presence);
 *   - awdl0's Apple80211 requests come as ioctls on awdl0 itself: drivers/board/awdl_apple80211.c answers them;
 *   - a registry entry with IO80211InterfaceRole "AirLink" (iokit/Kernel/BoardAWDL.cpp) whose user client gives
 *     wifip2pd awdl0's events through a ring of shared memory.
 * The protocol itself (timing, election, peers, frames) is the portable engine drivers/board/awdl_core.c and its kin.
 *
 * The radio (pk.c): a silent access point on the Wi-Fi chip's second MAC, on 5220 MHz (channel 44), up in AWDL's BSS,
 * sends every frame the engine makes (WMI management TX: action frames and data frames both went on the air there,
 * 12-18), and a monitor vdev on the same MAC hears the neighbours. The radio cannot hop: the engine is told that
 * channel 44 is the only one (an Apple device meets us in its channel-44 slots).
 *
 * Locks: g_lock guards the engine, the facade, the event ring and the peer state; g_send (taken before it) serialises
 * awdl0's output. pk.c's calls in (board_awdl_rx, _state, _tx_done) come on the Wi-Fi thread holding none of its own
 * locks; this file's calls out to pk.c (pk_awdl_tx, pk_awdl_enable) only queue, under pk.c's leaf lock.
 */
#include <kern/clock.h>
#include <kern/kalloc.h>
#include <kern/locks.h>
#include <kern/thread_call.h>
#include <libkern/libkern.h>
#include <net/bpf.h>
#include <net/ethernet.h>
#include <net/if.h>
#include <net/if_dl.h>
#include <net/if_ether.h>
#include <net/if_media.h>
#include <net/if_types.h>
#include <net/if_var.h>
#include <net/kpi_interface.h>
#include <net/route.h>
#include <netinet/in.h>
#include <netinet6/in6_var.h>
#include <netinet6/nd6.h>
#include <netinet6/scope6_var.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/kpi_mbuf.h>
#include <sys/param.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <sys/systm.h>

#include "awdl.h"
#include "awdl_apple80211.h"
#include "awdl_radio.h"
#include "awdl_link.h"
#include "log.h"

#define SIOCSA80211 0x802869c8UL
#define SIOCGA80211 0xc02869c9UL

struct apple80211req {
	char req_if_name[16];
	int32_t req_type;
	int32_t req_val;
	uint32_t req_len;
	user_addr_t req_data __attribute__((aligned(8)));
};

#define RING_SIZE       (64 * 1024)
#define MAX_REQUEST     4096
#define AWDL_MTU        1500    /* the radio's frames: management TX of at most ~1600 bytes */

static LCK_GRP_DECLARE(awdl_grp, "hakios-awdl0");
static LCK_MTX_DECLARE(g_lock, &awdl_grp);
static LCK_MTX_DECLARE(g_send, &awdl_grp);

static int g_wanted;            /* awdl=1: AirDrop's interface awdl0 can be asked for, on the Wi-Fi chip's second radio */
static int g_capable;
static bool g_core_ready;
static uint8_t g_station[6];
static char g_country[3] = "CH";      /* (as the radio is set up: pk.c, nw_pk_cc) */
static uint16_t g_infra;

/* the radio (pk.c) */
static bool g_radio_running, g_start_pending;
static bool g_tx_done;          /* the radio said something about a data frame: board_awdl_tx_flush (the Wi-Fi thread) */
static int g_radio_error;

static struct awdl_core *g_core;
static struct a80211_awdl g_facade;
static struct awdl_tsf_clock g_clock;
static struct oneios_awdl_tsf_map g_tsf_map;
static uint64_t g_stats_at;
static struct awdl_stats g_stats_last;

static thread_call_t g_timer, g_deferred, g_create;
static ifnet_t g_if;
static uint8_t g_mac[6];        /* awdl0's address, wifip2pd's (VIRTUAL_IF_CREATE, SIOCSIFLLADDR) */
static uint8_t g_air_mac[6];    /* the silent access point's, on the air (translated to g_mac at awdl0) */
static unsigned g_unit;
static char g_name[16] = "awdl0";
static bool g_creating, g_address_changing;
static void *g_service;

/* the event ring and wifip2pd's clients */
static void *g_ring_buf;
static volatile uint32_t *g_ring_state;
static struct a80211_ring g_ring;
static uint64_t g_async[8];
static bool g_async_armed, g_monitoring;
static void *g_event_client, *g_async_client;

/* ---- peers: what is installed in the IPv6 neighbour table, and told to wifip2pd ---- */
struct peer_id {
	uint32_t generation;
	uint64_t incarnation;
	uint8_t address[6];
	int8_t rssi;
};

enum change { CHANGE_NONE, CHANGE_ADD, CHANGE_REMOVE };

struct presence {
	struct peer_id installed;
	bool route, published;
};

struct peer_slot {
	uint64_t incarnation;
	struct presence presence;
	struct peer_id buffered_for;
	mbuf_t head, tail;
	unsigned count;
};

static struct peer_slot g_peers[AWDL_MAX_PEERS];
static bool g_peer_work;
static uint64_t g_retry_presence_after;
static mbuf_t g_input_head, g_input_tail;

static bool
id_same(const struct peer_id *a, const struct peer_id *b)
{
	return a->generation == b->generation && a->incarnation == b->incarnation && memcmp(a->address, b->address, 6) == 0;
}

static bool
presence_ready(const struct presence *p, const struct peer_id *desired)
{
	return p->route && p->published && id_same(&p->installed, desired);
}

static enum change
presence_change(const struct presence *p, const struct peer_id *desired)
{
	if (p->route) {
		return desired != NULL && id_same(&p->installed, desired) ? (p->published ? CHANGE_NONE : CHANGE_ADD) : CHANGE_REMOVE;
	}
	return desired != NULL ? CHANGE_ADD : CHANGE_NONE;
}

static int
presence_complete(struct presence *p, enum change action, const struct peer_id *request, const struct peer_id *current)
{
	if (action == CHANGE_REMOVE) {
		bool was = p->published;

		bzero(p, sizeof(*p));
		return was ? -1 : 0;
	}
	p->installed = *request;
	p->route = true;
	p->published = current != NULL && id_same(current, request);
	return p->published ? 1 : 0;
}

/* ---- the IPv6 neighbour cache (OneiOSAwdlNeighbor.c) ---- */

/* the cache entry of the peer's link-local address, referenced and unlocked, when it carries the peer's link address */
static int
neighbor_route(struct ifnet *ifp, struct sockaddr_dl *peer, struct rtentry **found, uint32_t *flags)
{
	struct sockaddr_dl link;
	struct sockaddr_in6 ip;
	struct rtentry *route;
	const struct sockaddr_dl *gateway;
	int match;

	bzero(&link, sizeof(link));
	bzero(&ip, sizeof(ip));
	nd6_alt_node_addr_decompose(ifp, (struct sockaddr *)peer, &link, &ip);
	if (in6_setscope(&ip.sin6_addr, ifp, NULL)) {
		return ENXIO;
	}
	route = nd6_lookup(&ip.sin6_addr, 0, ifp, 0);
	if (route == NULL) {
		return ENOENT;
	}
	gateway = (const struct sockaddr_dl *)(const void *)route->rt_gateway;
	*flags = route->rt_flags;
	match = route->rt_ifp == ifp && gateway != NULL && gateway->sdl_family == AF_LINK && gateway->sdl_index == peer->sdl_index &&
	    gateway->sdl_alen == ETHER_ADDR_LEN &&
	    gateway->sdl_len >= offsetof(struct sockaddr_dl, sdl_data) + gateway->sdl_nlen + ETHER_ADDR_LEN &&
	    memcmp(CONST_LLADDR(gateway), LLADDR(peer), ETHER_ADDR_LEN) == 0;
	RT_UNLOCK(route);
	if (!match) {
		rtfree(route);
		return EADDRNOTAVAIL;
	}
	*found = route;
	return 0;
}

static int
neighbor_gone(struct ifnet *ifp, struct sockaddr_dl *peer, uint32_t *flags)
{
	struct rtentry *route = NULL;
	int match = neighbor_route(ifp, peer, &route, flags);

	if (match == ENOENT || match == EADDRNOTAVAIL) {
		return 0;
	}
	if (!match) {
		rtfree(route);
	}
	return match ? match : EBUSY;
}

static int
neighbor_update(ifnet_t ifp, const uint8_t address[6], int present, int8_t rssi, uint32_t *route_flags)
{
	struct sockaddr_dl peer;
	struct rtentry *route = NULL;
	int match, error;

	bzero(&peer, sizeof(peer));
	peer.sdl_len = sizeof(peer);
	peer.sdl_family = AF_LINK;
	peer.sdl_type = IFT_ETHER;
	peer.sdl_index = (uint16_t)ifnet_index(ifp);
	peer.sdl_alen = ETHER_ADDR_LEN;
	memcpy(LLADDR(&peer), address, ETHER_ADDR_LEN);
	*route_flags = 0;
	if (present) {
		uint8_t service[48] = { 0 };

		error = ifnet_notice_node_presence(ifp, (struct sockaddr *)&peer, rssi, 0, 0, service);
		/* (DLIL also says success for an unchanged neighbour, a static one too) */
		if (error && error != EEXIST) {
			return error;
		}
		error = neighbor_route(ifp, &peer, &route, route_flags);
		if (!error) {
			rtfree(route);
		}
		return error;
	}
	match = neighbor_route(ifp, &peer, &route, route_flags);
	if (match == ENOENT || match == EADDRNOTAVAIL) {
		return 0;
	}
	if (match) {
		return match;
	}
	rtfree(route);
	if (*route_flags & RTF_STATIC) {
		return 0;
	}
	error = ifnet_notice_node_absence(ifp, (struct sockaddr *)&peer);
	if (error) {
		return error;
	}
	/* (DLIL drops nd6_alt_node_absent's result, and that deletes only a cloned host route) */
	match = neighbor_route(ifp, &peer, &route, route_flags);
	if (match == ENOENT || match == EADDRNOTAVAIL) {
		return 0;
	}
	if (match) {
		return match;
	}
	if ((*route_flags & (RTF_HOST | RTF_LLINFO | RTF_GATEWAY | RTF_STATIC)) == (RTF_HOST | RTF_LLINFO)) {
		nd6_free(route);
	}
	rtfree(route);
	return neighbor_gone(ifp, &peer, route_flags);
}

/* ---- small things ---- */

static unsigned g_said;

/* the first lines in the loader's log too (the live log), the rest in the kernel's */
#define SAY(...) do { if (g_said++ < 120) hakios_say("awdl0: " __VA_ARGS__); else printf("awdl0: " __VA_ARGS__); } while (0)

static uint64_t
host_ns(void)
{
	uint64_t ns = 0;

	absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
	return ns;
}

static bool
valid_unicast(const uint8_t m[6])
{
	static const uint8_t zero[6] = { 0 };

	return memcmp(m, zero, 6) != 0 && (m[0] & 1u) == 0;
}

static const uint8_t *
air_mac_locked(void)
{
	return g_radio_running && valid_unicast(g_air_mac) ? g_air_mac : g_mac;
}

static uint64_t
now_tsf(void)
{
	uint64_t ns = host_ns();

	if (!g_clock.valid) {
		awdl_tsf_clock_anchor(&g_clock, ns / 1000, ns);
	}
	return awdl_tsf_clock_now(&g_clock, ns);
}

static void
stats_locked(const char *why)
{
	const struct awdl_stats *s = g_core != NULL ? awdl_core_stats(g_core) : NULL;

	if (s == NULL || (!s->af_rx && !s->af_tx && !s->data_rx && !s->data_tx && !s->data_bad && !s->data_drop && !s->tx_refused)) {
		return;
	}
	SAY("stats (%s): action frames in %u (unreadable %u) out %u, data in %u out %u, bad %u, dropped %u, refused %u; peers in the "
	    "neighbour table: see 'peer' lines\n", why, s->af_rx, s->af_bad, s->af_tx, s->data_rx, s->data_tx, s->data_bad, s->data_drop,
	    s->tx_refused);
	g_stats_last = *s;
	g_stats_at = host_ns();
}

static void
stats_maybe_locked(void)
{
	const struct awdl_stats *s;

	if (g_core == NULL || !g_radio_running || (g_stats_at != 0 && host_ns() - g_stats_at < 30000000000ULL)) {
		return;
	}
	s = awdl_core_stats(g_core);
	g_stats_at = host_ns();
	if (s != NULL && memcmp(s, &g_stats_last, sizeof(*s)) != 0) {
		stats_locked("30 s");
	}
}

/* the channels each neighbour listens on, when they change (64 ms a slot): only its 44s are ours, they are what speed there can be */
static void
channels_maybe_locked(void)
{
	static struct { uint8_t address[6], channels[AWDL_SEQ_SLOTS]; } said[AWDL_MAX_PEERS];
	static uint64_t at;
	static unsigned lines;

	if (g_core == NULL || !g_radio_running || lines >= 60 || host_ns() - at < 500000000ULL) {
		return;
	}
	at = host_ns();
	for (unsigned i = 0; i < AWDL_MAX_PEERS && lines < 60; i++) {
		const struct awdl_peer *peer = awdl_core_peer(g_core, i);
		uint8_t channels[AWDL_SEQ_SLOTS];
		char text[AWDL_SEQ_SLOTS * 4 + 1];
		size_t used = 0;
		unsigned ours = 0;

		if (peer == NULL || !peer->used || !peer->reachable || !peer->has_seq || peer->seq.count == 0) {
			continue;
		}
		for (unsigned s = 0; s < AWDL_SEQ_SLOTS; s++) {
			channels[s] = awdl_chan_primary(peer->seq.chan[s % peer->seq.count]);
			ours += channels[s] == 44;
			used += (size_t)scnprintf(text + used, sizeof(text) - used, "%s%u", s ? " " : "", channels[s]);
		}
		if (memcmp(said[i].address, peer->addr, 6) == 0 && memcmp(said[i].channels, channels, sizeof(channels)) == 0) {
			continue;
		}
		memcpy(said[i].address, peer->addr, 6);
		memcpy(said[i].channels, channels, sizeof(channels));
		lines++;
		SAY("peer ..:%02x:%02x listens on %s (%u of 16 ours)\n", peer->addr[4], peer->addr[5], text, ours);
	}
}

static void
arm_timer(uint64_t tsf)
{
	uint64_t host, min_host, deadline = 0, leeway = 0;

	if (g_timer == NULL) {
		return;
	}
	host = tsf == UINT64_MAX ? UINT64_MAX : awdl_tsf_clock_host(&g_clock, tsf);
	if (host == UINT64_MAX) {
		thread_call_cancel(g_timer);
		return;
	}
	min_host = host_ns() + 1000000ULL;
	nanoseconds_to_absolutetime(host < min_host ? min_host : host, &deadline);
	nanoseconds_to_absolutetime(1000000ULL, &leeway);
	thread_call_enter_delayed_with_leeway(g_timer, NULL, deadline, leeway, THREAD_CALL_DELAY_LEEWAY);
}

static void
rearm(void)
{
	if (g_core != NULL && awdl_core_running(g_core)) {
		arm_timer(awdl_core_timer(g_core, now_tsf()));
	} else if (g_timer != NULL) {
		thread_call_cancel(g_timer);
	}
	if (g_facade.core != NULL) {
		switch_a80211_awdl_refresh(&g_facade);
	}
}

/* ---- events to wifip2pd ---- */

static void
post_event(uint32_t event, const void *payload, uint32_t length)
{
	static unsigned said;

	if (!g_monitoring || g_ring_buf == NULL) {
		return;
	}
	if (a80211_ring_post(&g_ring, event, g_name, payload, length)) {
		if (said++ < 2) {
			SAY("event ring full: event %u dropped (%u so far)\n", event, g_ring.dropped);
		}
		return;
	}
	if (g_async_armed && g_async_client == g_event_client) {
		BoardAWDLWake(g_async);
	}
}

/* ---- the engine's host (g_lock held) ---- */

static int
host_tx(void *ctx, const uint8_t *frame, size_t length, uint16_t freq, uint64_t stay_until, int no_ack)
{
	uint16_t token;
	uint64_t now = now_tsf();
	int r, number;

	(void)ctx; (void)freq; (void)no_ack;
	if (!g_radio_running || g_radio_error) {
		return AWDL_TX_BUSY;
	}
	if (length == 0 || length > AWDL_MAX_FRAME) {
		return -1;
	}
	number = switch_awdl_data_token(frame, length, &token) ? (int)token : -1;
	if (number >= 0 && stay_until <= now) {
		return AWDL_TX_LATE;
	}
	r = pk_awdl_tx(frame, length, number, number >= 0 ? stay_until - now : 0);
	return r == 0 ? 0 : AWDL_TX_BUSY;
}

static void
host_schedule(void *ctx, const struct awdl_chan seq[AWDL_SEQ_SLOTS], uint64_t anchor)
{
	(void)ctx; (void)seq; (void)anchor;     /* one channel: nothing to tune */
}

static void
retry_presence(void)
{
	if (g_retry_presence_after && host_ns() >= g_retry_presence_after) {
		g_retry_presence_after = 0;
		thread_call_enter(g_deferred);
	}
}

static void
host_peer(void *ctx, const uint8_t address[6], int present, int8_t rssi)
{
	(void)ctx;
	if (present) {
		for (unsigned i = 0; i < AWDL_MAX_PEERS; i++) {
			const struct awdl_peer *peer = awdl_core_peer(g_core, i);

			if (peer != NULL && memcmp(peer->addr, address, 6) == 0) {
				g_peers[i].incarnation++;
				break;
			}
		}
	}
	SAY("peer ..:%02x:%02x %s (rssi %d)\n", address[4], address[5], present ? "here" : "gone", rssi);
	g_peer_work = true;
	thread_call_enter(g_deferred);
}

static bool
desired_peer(unsigned index, struct peer_id *id)
{
	const struct awdl_peer *peer = awdl_core_peer(g_core, index);

	if (peer == NULL || !peer->reachable || !awdl_core_running(g_core) || g_address_changing) {
		return false;
	}
	memcpy(id->address, peer->addr, 6);
	id->generation = switch_awdl_core_generation(g_core);
	id->incarnation = g_peers[index].incarnation;
	id->rssi = peer->rssi;
	return true;
}

static void
append_input(mbuf_t *head, mbuf_t *tail, mbuf_t first, mbuf_t last)
{
	if (*tail != NULL) {
		mbuf_setnextpkt(*tail, first);
	} else {
		*head = first;
	}
	*tail = last;
}

static void
clear_peer_input(struct peer_slot *slot)
{
	if (slot->head != NULL) {
		mbuf_freem_list(slot->head);
	}
	slot->head = slot->tail = NULL;
	slot->count = 0;
}

/* one buffer for the whole frame: ether_demux reads the header at mbuf_data() of the first mbuf (OneiOSAwdlInput.h) */
static mbuf_t
input_packet(const uint8_t *eth, size_t length)
{
	unsigned int chunks = 1;
	mbuf_t m = NULL;

	if (mbuf_allocpacket(MBUF_DONTWAIT, length, &chunks, &m) || m == NULL) {
		return NULL;
	}
	if (mbuf_copyback(m, 0, length, eth, MBUF_DONTWAIT)) {
		mbuf_freem(m);
		return NULL;
	}
	mbuf_pkthdr_setlen(m, length);
	return m;
}

static void
host_deliver(void *ctx, const uint8_t *eth, size_t length)
{
	static uint8_t rx[AWDL_MAX_FRAME];      /* under g_lock */
	const uint8_t *pkt = eth, *air = air_mac_locked();
	const struct awdl_peer *source;
	mbuf_t m;

	(void)ctx;
	if (g_if == NULL || length < ETHER_HDR_LEN) {
		return;
	}
	if (memcmp(g_mac, air, ETHER_ADDR_LEN) != 0 && length <= sizeof(rx)) {
		memcpy(rx, eth, length);
		(void)oneios_awdl_nat_rx(rx, length, g_mac, air);
		pkt = rx;
	}
	m = input_packet(pkt, length);
	if (m == NULL) {
		ifnet_stat_increment_in(g_if, 0, 0, 1);
		return;
	}
	mbuf_pkthdr_setrcvif(m, g_if);
	source = g_peer_work ? awdl_core_find(g_core, pkt + ETHER_ADDR_LEN) : NULL;
	if (source != NULL && source->reachable) {
		for (unsigned i = 0; i < AWDL_MAX_PEERS; i++) {
			struct peer_id desired;
			struct peer_slot *slot = &g_peers[i];

			if (awdl_core_peer(g_core, i) != source) {
				continue;
			}
			bzero(&desired, sizeof(desired));
			if (!desired_peer(i, &desired) || presence_ready(&slot->presence, &desired)) {
				break;
			}
			/* the peer's route is not in yet: the frame waits for it (8 at most) */
			if (slot->head != NULL && !id_same(&slot->buffered_for, &desired)) {
				clear_peer_input(slot);
			}
			if (slot->count < 8) {
				slot->buffered_for = desired;
				append_input(&slot->head, &slot->tail, m, m);
				slot->count++;
			} else {
				mbuf_freem(m);
				ifnet_stat_increment_in(g_if, 0, 0, 1);
			}
			retry_presence();
			return;
		}
	}
	append_input(&g_input_head, &g_input_tail, m, m);
}

static void
host_log(void *ctx, const char *line)
{
	(void)ctx;
	SAY("%s\n", line);
}

static void
deliver_packets(ifnet_t ifp, mbuf_t input)
{
	for (mbuf_t m = input, next = NULL; m != NULL; m = next) {
		struct ifnet_stat_increment_param inc;
		size_t length;

		next = mbuf_nextpkt(m);
		mbuf_setnextpkt(m, NULL);
		length = mbuf_pkthdr_len(m);
		bpf_tap_in(ifp, DLT_EN10MB, m, NULL, 0);
		mbuf_pkthdr_setheader(m, mbuf_data(m));
		mbuf_adj(m, ETHER_HDR_LEN);
		bzero(&inc, sizeof(inc));
		inc.packets_in = 1;
		inc.bytes_in = (uint32_t)length;
		(void)ifnet_input(ifp, m, &inc);
	}
}

static void
drain(void)
{
	mbuf_t input;
	ifnet_t ifp;
	bool retained;

	lck_mtx_lock(&g_lock);
	input = g_input_head;
	g_input_head = g_input_tail = NULL;
	ifp = g_if;
	retained = input != NULL && ifp != NULL && ifnet_reference(ifp) == 0;
	lck_mtx_unlock(&g_lock);
	if (retained) {
		deliver_packets(ifp, input);
		ifnet_release(ifp);
	} else if (input != NULL) {
		mbuf_freem_list(input);
	}
}

static bool
other_route(unsigned index, const struct peer_id *peer)
{
	for (unsigned i = 0; i < AWDL_MAX_PEERS; i++) {
		const struct presence *p = &g_peers[i].presence;

		if (i != index && p->route && memcmp(p->installed.address, peer->address, 6) == 0) {
			return true;
		}
	}
	return false;
}

/* peers into and out of the neighbour table (it may sleep: never under g_lock) */
static void
deferred_work(thread_call_param_t p0, thread_call_param_t p1)
{
	static const enum change passes[] = { CHANGE_REMOVE, CHANGE_ADD };
	ifnet_t ifp;
	bool failed = false;

	(void)p0; (void)p1;
	lck_mtx_lock(&g_lock);
	ifp = g_if;
	if (ifp == NULL || ifnet_reference(ifp) != 0) {
		lck_mtx_unlock(&g_lock);
		return;
	}
	for (unsigned k = 0; k < 2; k++) {
		for (unsigned i = 0; i < AWDL_MAX_PEERS && g_if == ifp; i++) {
			struct peer_slot *slot = &g_peers[i];
			struct peer_id desired, request;
			const struct peer_id *want;
			enum change change;
			uint32_t flags = 0;
			int error, publish;

			bzero(&desired, sizeof(desired));
			want = desired_peer(i, &desired) ? &desired : NULL;
			if (slot->head != NULL && (want == NULL || !id_same(&slot->buffered_for, &desired))) {
				clear_peer_input(slot);
			}
			change = presence_change(&slot->presence, want);
			if (change != passes[k] || (change == CHANGE_ADD && other_route(i, &desired))) {
				continue;
			}
			request = change == CHANGE_ADD ? desired : slot->presence.installed;
			lck_mtx_unlock(&g_lock);
			error = neighbor_update(ifp, request.address, change == CHANGE_ADD, request.rssi, &flags);
			lck_mtx_lock(&g_lock);
			if (g_if != ifp) {
				break;
			}
			if (error && change == CHANGE_ADD) {
				if (!failed && !g_retry_presence_after) {
					SAY("neighbour add failed (%d)\n", error);
				}
				failed = true;
				continue;
			}
			if (error) {
				SAY("neighbour remove failed (%d): ..:%02x:%02x, flags %#x\n", error, request.address[4], request.address[5], flags);
			}
			want = desired_peer(i, &desired) ? &desired : NULL;
			publish = presence_complete(&slot->presence, change, &request, want);
			if (publish) {
				a80211_awdl_peer(&g_facade, request.address, publish > 0, request.rssi);
			}
			if (want != NULL && presence_ready(&slot->presence, &desired) && slot->head != NULL &&
			    id_same(&slot->buffered_for, &desired)) {
				append_input(&g_input_head, &g_input_tail, slot->head, slot->tail);
				slot->head = slot->tail = NULL;
				slot->count = 0;
			}
		}
	}
	if (ifp == g_if) {
		g_peer_work = false;
		for (unsigned i = 0; i < AWDL_MAX_PEERS; i++) {
			struct peer_id desired;

			bzero(&desired, sizeof(desired));
			if (presence_change(&g_peers[i].presence, desired_peer(i, &desired) ? &desired : NULL) != CHANGE_NONE) {
				g_peer_work = true;
				break;
			}
		}
		if (failed) {
			g_retry_presence_after = host_ns() + 1000000000ULL;
		} else if (g_peer_work) {
			thread_call_enter(g_deferred);
		} else {
			g_retry_presence_after = 0;
		}
	}
	lck_mtx_unlock(&g_lock);
	ifnet_release(ifp);
	drain();
}

static void
timer_fired(thread_call_param_t p0, thread_call_param_t p1)
{
	(void)p0; (void)p1;
	lck_mtx_lock(&g_lock);
	rearm();
	stats_maybe_locked();
	channels_maybe_locked();
	retry_presence();
	lck_mtx_unlock(&g_lock);
	drain();
}

/* ---- the facade's operations (g_lock held) ---- */

static int
op_start(void *ctx)
{
	(void)ctx;
	if (g_address_changing) {
		return EINPROGRESS;
	}
	if (g_radio_running) {
		switch_awdl_core_radio_ready(g_core, 1);
		awdl_core_set_infra(g_core, 0, now_tsf());      /* (the station is on the other MAC: no slots kept for it) */
		return 0;
	}
	if (!g_start_pending) {
		g_radio_error = 0;
		if (pk_awdl_enable(1, g_mac) != 0) {
			return EAGAIN;
		}
		g_start_pending = true;
		SAY("AWDL asked for: the radio is being brought up\n");
	}
	switch_awdl_core_radio_ready(g_core, 0);
	return EINPROGRESS;
}

static int
op_active(void *ctx)
{
	(void)ctx;
	return g_radio_running && !g_radio_error && g_core != NULL && awdl_core_running(g_core) && switch_awdl_core_ready(g_core);
}

static void
op_stop(void *ctx)
{
	(void)ctx;
	if (g_timer != NULL) {
		thread_call_cancel(g_timer);
	}
	if (g_core != NULL) {
		stats_locked("stop");
		switch_awdl_core_radio_ready(g_core, 0);
	}
	if (g_radio_running || g_start_pending) {
		(void)pk_awdl_enable(0, g_mac);
		SAY("AWDL stopped\n");
	}
	g_radio_running = false;
	g_start_pending = false;
	g_radio_error = 0;
	memcpy(g_air_mac, g_mac, ETHER_ADDR_LEN);
	if (g_core != NULL) {
		awdl_core_set_addr(g_core, g_mac);
	}
	oneios_awdl_tsf_map_reset(&g_tsf_map);
	g_peer_work = true;
	if (g_deferred != NULL) {
		thread_call_enter(g_deferred);
	}
}

static void
op_post(void *ctx, uint32_t event, const void *payload, uint32_t length)
{
	(void)ctx;
	post_event(event, payload, length);
}

static void
op_log(void *ctx, const char *line)
{
	(void)ctx;
	SAY("%s\n", line);
}

/* ---- awdl0 ---- */

static errno_t
if_output(ifnet_t ifp, mbuf_t m)
{
	static uint8_t frame[AWDL_MAX_FRAME];   /* under g_send + g_lock */
	size_t length = mbuf_pkthdr_len(m);
	int r = -1;

	bpf_tap_out(ifp, DLT_EN10MB, m, NULL, 0);
	lck_mtx_lock(&g_send);
	lck_mtx_lock(&g_lock);
	if (ifp == g_if && !g_address_changing && length >= ETHER_HDR_LEN && length <= sizeof(frame) - 64 && g_core != NULL &&
	    mbuf_copydata(m, 0, length, frame) == 0) {
		(void)oneios_awdl_nat_tx(frame, length, g_mac, air_mac_locked());
		r = awdl_core_output(g_core, frame, length, now_tsf());
		rearm();
	}
	lck_mtx_unlock(&g_lock);
	lck_mtx_unlock(&g_send);
	if (r) {
		ifnet_stat_increment_out(ifp, 0, 0, 1);
	} else {
		ifnet_stat_increment_out(ifp, 1, (uint32_t)length, 0);
	}
	mbuf_freem(m);
	return 0;
}

static int
awdl_request(ifnet_t ifp, bool set, struct apple80211req *rq)
{
	uint32_t capacity = rq->req_len, length;
	uint8_t small[512];
	uint8_t *heap = NULL, *data = NULL;
	int e = 0;

	if (rq->req_len > MAX_REQUEST || (set && rq->req_len && rq->req_data == USER_ADDR_NULL)) {
		return EINVAL;
	}
	if (capacity > 0) {
		if (capacity <= sizeof(small)) {
			bzero(small, capacity);
			data = small;
		} else {
			heap = kalloc_data(capacity, Z_WAITOK | Z_ZERO);
			if (heap == NULL) {
				return ENOMEM;
			}
			data = heap;
		}
	}
	if (set && capacity && rq->req_data != USER_ADDR_NULL) {
		e = copyin(rq->req_data, data, capacity);
	}
	length = set ? capacity : 0;
	if (!e) {
		lck_mtx_lock(&g_lock);
		if (ifp != g_if) {
			e = ENXIO;
		} else if (set && rq->req_type == A80211_IOC_COMPANION_SKYWALK_IF_CREATE) {
			e = EOPNOTSUPP;
		} else {
			e = a80211_awdl_request(&g_facade, set, rq->req_type, &rq->req_val, data, &length, capacity, now_tsf());
			if (!e && set && !g_facade.enabled) {
				g_radio_error = 0;
				g_start_pending = false;
			}
			rearm();
		}
		lck_mtx_unlock(&g_lock);
	}
	if (!e && !set && length && rq->req_data != USER_ADDR_NULL) {
		e = copyout(data, rq->req_data, length);
	}
	if (!e && !set) {
		rq->req_len = length;
	}
	if (heap != NULL) {
		kfree_data(heap, capacity);
	}
	drain();
	return e;
}

static errno_t
answer_media(u_long command, void *arg, int status)
{
	/* (wifip2pd: (ifm_active & 0xe0) == IFM_IEEE80211) */
	static const int media[] = { IFM_IEEE80211 | IFM_AUTO };
	struct ifmediareq *m = arg;
	user_addr_t list = command == SIOCGIFMEDIA64 ? ((struct ifmediareq64 *)arg)->ifmu_ulist :
	    CAST_USER_ADDR_T(((struct ifmediareq32 *)arg)->ifmu_ulist);

	m->ifm_current = m->ifm_active = media[0];
	m->ifm_mask = 0;
	m->ifm_status = status;
	if (list != USER_ADDR_NULL && m->ifm_count > 0 && copyout(media, list, sizeof(media))) {
		return EFAULT;
	}
	m->ifm_count = 1;
	return 0;
}

static errno_t
change_address(ifnet_t ifp, const uint8_t *mac)
{
	errno_t error = 0;
	bool changed;
	mbuf_t old = NULL;
	void *service = NULL;

	lck_mtx_lock(&g_send);
	lck_mtx_lock(&g_lock);
	changed = memcmp(mac, g_mac, ETHER_ADDR_LEN) != 0;
	if (ifp != g_if) {
		error = ENXIO;
	} else if (g_address_changing) {
		error = EBUSY;
	} else if (changed) {
		g_address_changing = true;
		/* (the engine stays on the radio's address while it runs; awdl0's is translated) */
		if (g_core != NULL && !g_radio_running) {
			awdl_core_set_addr(g_core, mac);
		}
		old = g_input_head;
		g_input_head = g_input_tail = NULL;
		if (g_facade.core != NULL) {
			switch_a80211_awdl_refresh(&g_facade);
		}
	}
	lck_mtx_unlock(&g_lock);
	lck_mtx_unlock(&g_send);
	if (error || !changed) {
		return error;
	}
	if (old != NULL) {
		mbuf_freem_list(old);
	}
	error = ifnet_set_lladdr(ifp, mac, ETHER_ADDR_LEN);
	lck_mtx_lock(&g_lock);
	g_address_changing = false;
	if (ifp == g_if) {
		if (!error) {
			memcpy(g_mac, mac, ETHER_ADDR_LEN);
			if (!g_radio_running) {
				memcpy(g_air_mac, g_mac, ETHER_ADDR_LEN);
			}
			service = g_service;
		} else if (g_core != NULL && !g_radio_running) {
			awdl_core_set_addr(g_core, g_mac);
		}
		rearm();
	}
	lck_mtx_unlock(&g_lock);
	if (service != NULL) {
		BoardAWDLSetMAC(service, mac);
	}
	drain();
	return error;
}

static errno_t
if_ioctl(ifnet_t ifp, u_long command, void *arg)
{
	static unsigned said;

	switch (command) {
	case SIOCGA80211:
	case SIOCSA80211:
		return awdl_request(ifp, command == SIOCSA80211, arg);
	case SIOCGIFMEDIA32:
	case SIOCGIFMEDIA64: {
		bool ready;

		lck_mtx_lock(&g_lock);
		ready = ifp == g_if && switch_a80211_awdl_active(&g_facade);
		lck_mtx_unlock(&g_lock);
		return answer_media(command, arg, IFM_AVALID | (ready ? IFM_ACTIVE : 0));
	}
	case SIOCSIFLLADDR: {
		const struct ifreq *ifr = arg;
		const uint8_t *mac = (const uint8_t *)ifr->ifr_addr.sa_data;

		if (ifr->ifr_addr.sa_len != ETHER_ADDR_LEN || !valid_unicast(mac)) {
			return EINVAL;
		}
		return change_address(ifp, mac);
	}
	case SIOCSIFMTU: {
		int mtu = ((const struct ifreq *)arg)->ifr_mtu;

		return mtu <= 0 || mtu > AWDL_MTU ? EINVAL : ifnet_set_mtu(ifp, (uint32_t)mtu);
	}
	case SIOCGIFDEVMTU: {
		struct ifreq *request = arg;

		request->ifr_devmtu.ifdm_current = ifnet_mtu(ifp);
		request->ifr_devmtu.ifdm_max = AWDL_MTU;
		request->ifr_devmtu.ifdm_min = IF_MINMTU;
		return 0;
	}
	case SIOCSIFFLAGS:
		ifnet_set_flags(ifp, (ifnet_flags(ifp) & IFF_UP) ? IFF_RUNNING : 0, IFF_RUNNING);
		return 0;
	case SIOCADDMULTI:
	case SIOCDELMULTI:
	case SIOCSIFADDR:
	case SIOCSIFMEDIA:
		return 0;
	default:
		if (said++ < 8) {
			SAY("%s: ioctl %#lx not handled\n", g_name, command);
		}
		return EOPNOTSUPP;
	}
}

static void
if_detached(ifnet_t ifp)
{
	ifnet_release(ifp);
}

static void
create_interface(thread_call_param_t p0, thread_call_param_t p1)
{
	struct ifnet_init_eparams init = {
		.ver = IFNET_INIT_CURRENT_VERSION,
		.len = sizeof(init),
		.flags = IFNET_INIT_LEGACY | IFNET_INIT_NX_NOAUTO,
		.name = "awdl",
		.unit = g_unit,
		.family = IFNET_FAMILY_ETHERNET,
		.subfamily = IFNET_SUBFAMILY_WIFI,
		.type = IFT_ETHER,
		.output = if_output,
		.demux = ether_demux,
		.add_proto = ether_add_proto,
		.del_proto = ether_del_proto,
		.check_multi = ether_check_multi,
		.framer_extended = ether_frameout_extended,
		.ioctl = if_ioctl,
		.detach = if_detached,
		.broadcast_addr = etherbroadcastaddr,
		.broadcast_len = ETHER_ADDR_LEN,
	};
	ifnet_t ifp = NULL;
	void *service;
	errno_t e;

	(void)p0; (void)p1;
	e = ifnet_allocate_extended(&init, &ifp);
	if (e || ifp == NULL) {
		SAY("%s cannot be made (%d)\n", g_name, e);
		g_creating = false;
		return;
	}
	ifnet_set_mtu(ifp, AWDL_MTU);
	ifnet_set_flags(ifp, IFF_BROADCAST | IFF_SIMPLEX | IFF_MULTICAST, 0xffff);
	ifnet_set_baudrate(ifp, 24000000ULL);
	ifnet_set_hdrlen(ifp, ETHER_HDR_LEN);
	ifnet_set_addrlen(ifp, ETHER_ADDR_LEN);
	ifnet_set_offload(ifp, 0);
	ifnet_set_eflags(ifp, IFEF_AWDL, IFEF_AWDL);    /* XNU adds LOCALNET_PRIVATE, IPV6_ND6ALT, RESTRICTED_RECV */
	e = ifnet_attach(ifp, NULL);
	if (e) {
		SAY("%s cannot be attached (%d)\n", g_name, e);
		ifnet_release(ifp);
		g_creating = false;
		return;
	}
	ifnet_set_lladdr(ifp, g_mac, ETHER_ADDR_LEN);
	bpfattach(ifp, DLT_EN10MB, ETHER_HDR_LEN);
	ifnet_set_flags(ifp, IFF_RUNNING, IFF_RUNNING);
	service = BoardAWDLPublish(g_name, g_unit, g_mac);
	lck_mtx_lock(&g_lock);
	g_if = ifp;
	g_service = service;
	g_creating = false;
	lck_mtx_unlock(&g_lock);
	/* (awdl0's address is made by wifip2pd, at random: not the phone's, but not for the log either) */
	SAY("%s made (MTU %u), its registry entry %s\n", g_name, AWDL_MTU, service != NULL ? "published" : "MISSING");
}

/* ---- en0's side ---- */

void
board_awdl_init(const uint8_t station_mac[6])
{
	struct awdl_config cfg;
	struct awdl_host host = {
		.tx = host_tx, .schedule = host_schedule, .peer = host_peer, .deliver = host_deliver, .log = host_log,
	};

	if (g_core_ready) {
		return;
	}
	if (!PE_parse_boot_argn("awdl", &g_wanted, sizeof(g_wanted)) || g_wanted == 0) {
		g_wanted = 0;
		return;
	}
	memcpy(g_station, station_mac, 6);
	memcpy(g_mac, station_mac, 6);
	g_mac[0] = (uint8_t)((g_mac[0] | 0x02u) & ~0x01u);     /* until wifip2pd gives one: the station's, locally administered */
	memcpy(g_air_mac, g_mac, 6);
	g_core = kalloc_data(awdl_core_size(), Z_WAITOK | Z_ZERO);
	g_timer = g_core != NULL ? thread_call_allocate_with_priority(timer_fired, NULL, THREAD_CALL_PRIORITY_HIGH) : NULL;
	g_deferred = g_timer != NULL ? thread_call_allocate_with_options(deferred_work, NULL, THREAD_CALL_PRIORITY_HIGH,
	    THREAD_CALL_OPTIONS_ONCE) : NULL;
	g_create = g_deferred != NULL ? thread_call_allocate(create_interface, NULL) : NULL;
	if (g_create == NULL || BoardAWDLRingMemory(&g_ring_buf, RING_SIZE, &g_ring_state) != 0) {
		SAY("not available: no memory for it\n");
		return;
	}
	lck_mtx_lock(&g_lock);
	awdl_config_default(&cfg, g_mac);
	strlcpy(cfg.hostname, "iPhone", sizeof(cfg.hostname));        /* (the engine's own default is its project's name) */
	cfg.backend = AWDL_BACKEND_SOFT;
	cfg.country[0] = g_country[0];
	cfg.country[1] = g_country[1];
	awdl_core_init(g_core, &host, &cfg);
	switch_awdl_core_set_channels(g_core, 0x2, now_tsf());  /* channel 44 alone */
	switch_awdl_core_radio_ready(g_core, 0);
	a80211_ring_init(&g_ring, g_ring_buf, RING_SIZE, g_ring_state);
	g_core_ready = true;
	g_capable = 1;
	lck_mtx_unlock(&g_lock);
	SAY("available (awdl=%d): channel 44 on the radio's second MAC, once wifip2pd asks\n", g_wanted);
}

int
board_awdl_capable(void)
{
	return g_capable;
}

void
board_awdl_set_infra(uint16_t freq_mhz)
{
	if (!g_core_ready) {
		return;
	}
	lck_mtx_lock(&g_lock);
	g_infra = freq_mhz;
	lck_mtx_unlock(&g_lock);
}

int
board_awdl_vif_create(void *payload, size_t length)
{
	struct a80211_virt_if_create *r = payload;
	static const uint8_t zero[6] = { 0 };

	if (payload == NULL || length < sizeof(*r)) {
		return EINVAL;
	}
	if (r->role != A80211_VIF_ROLE_AWDL || !g_capable) {
		SAY("a virtual interface of role %u is asked for: refused\n", r->role);
		return EOPNOTSUPP;
	}
	if (r->mac[0] & 1u) {
		return EINVAL;
	}
	lck_mtx_lock(&g_lock);
	if (g_if == NULL && !g_creating) {
		/* en0's card capabilities (apple80211.c) plus bit 32 */
		uint8_t caps[12] = { 0x4c, 0x46, 0x0a, 0, 0x01 };
		const struct a80211_awdl_ops ops = { NULL, op_start, op_stop, op_post, op_log, op_active };

		g_unit = r->unit < 8 ? r->unit : 0;
		snprintf(g_name, sizeof(g_name), "awdl%u", g_unit);
		if (memcmp(r->mac, zero, 6) != 0) {
			memcpy(g_mac, r->mac, 6);
		}
		memcpy(g_air_mac, g_mac, 6);
		awdl_core_set_addr(g_core, g_mac);
		a80211_awdl_init(&g_facade, g_core, &ops, g_name, "en0", caps);
		g_creating = true;
		thread_call_enter(g_create);
		SAY("VIRTUAL_IF_CREATE: %s being made\n", g_name);
	}
	bzero(r->bsd_name, sizeof(r->bsd_name));
	strlcpy(r->bsd_name, g_name, sizeof(r->bsd_name));
	lck_mtx_unlock(&g_lock);
	return 0;
}

int
board_awdl_vif_delete(const void *payload, size_t length)
{
	const struct a80211_virt_if_delete *d = payload;
	ifnet_t ifp;
	mbuf_t old;
	void *service;

	if (payload == NULL || length < sizeof(*d) || !g_capable) {
		return EOPNOTSUPP;
	}
	lck_mtx_lock(&g_lock);
	if (g_if == NULL || strncmp(d->name, g_name, sizeof(d->name)) != 0) {
		lck_mtx_unlock(&g_lock);
		return ENXIO;
	}
	awdl_core_stop(g_core);
	op_stop(NULL);
	g_facade.enabled = 0;
	rearm();
	ifp = g_if;
	g_if = NULL;
	for (unsigned i = 0; i < AWDL_MAX_PEERS; i++) {
		clear_peer_input(&g_peers[i]);
		bzero(&g_peers[i].presence, sizeof(g_peers[i].presence));
	}
	old = g_input_head;
	g_input_head = g_input_tail = NULL;
	g_peer_work = false;
	g_retry_presence_after = 0;
	service = g_service;
	g_service = NULL;
	lck_mtx_unlock(&g_lock);
	if (old != NULL) {
		mbuf_freem_list(old);
	}
	if (service != NULL) {
		BoardAWDLUnpublish(service);
	}
	ifnet_detach(ifp);
	SAY("%s deleted\n", g_name);
	return 0;
}

int
board_awdl_vif_state(const void *payload, size_t length)
{
	int status;

	if (!g_core_ready) {
		return ENXIO;
	}
	lck_mtx_lock(&g_lock);
	status = g_if != NULL ? switch_a80211_awdl_parent_state(&g_facade, payload, length) : ENXIO;
	lck_mtx_unlock(&g_lock);
	return status;
}

/* ---- the radio's side (pk.c, the Wi-Fi thread) ---- */

void
board_awdl_state(int running, int error, const uint8_t mac[6], uint64_t tsf_us)
{
	bool was;
	mbuf_t old = NULL;

	if (!g_core_ready) {
		return;
	}
	lck_mtx_lock(&g_lock);
	g_start_pending = false;
	g_radio_error = error;
	was = g_radio_running;
	g_radio_running = running && error == 0;
	if (!g_radio_running || !was) {
		oneios_awdl_tsf_map_reset(&g_tsf_map);
	}
	if (g_radio_running && tsf_us != 0) {
		(void)oneios_awdl_tsf_map_sample(&g_tsf_map, &g_clock, tsf_us, host_ns());
	}
	if (g_radio_running) {
		const uint8_t *want = mac != NULL && valid_unicast(mac) ? mac : g_mac;

		if (memcmp(want, g_air_mac, ETHER_ADDR_LEN) != 0) {
			memcpy(g_air_mac, want, ETHER_ADDR_LEN);
			old = g_input_head;
			g_input_head = g_input_tail = NULL;
		}
		awdl_core_set_addr(g_core, g_air_mac);
		switch_awdl_core_radio_ready(g_core, 1);
		awdl_core_set_infra(g_core, 0, now_tsf());
		if (g_facade.core != NULL && g_facade.enabled) {
			(void)switch_a80211_awdl_resume(&g_facade, now_tsf());
		}
		rearm();
		g_stats_at = host_ns();
		SAY("the radio runs AWDL on 5220 MHz%s\n", memcmp(g_air_mac, g_mac, ETHER_ADDR_LEN) ? " (awdl0's address translated)" : "");
	} else {
		if (was) {
			stats_locked("radio stopped");
		}
		switch_awdl_core_radio_ready(g_core, 0);
		memcpy(g_air_mac, g_mac, ETHER_ADDR_LEN);
		awdl_core_set_addr(g_core, g_mac);
		if (g_facade.core != NULL) {
			switch_a80211_awdl_suspend(&g_facade);
		}
		if (error) {
			SAY("the radio cannot run AWDL (error %d)\n", error);
		}
	}
	lck_mtx_unlock(&g_lock);
	if (old != NULL) {
		mbuf_freem_list(old);
	}
	drain();
}

void
board_awdl_tx_done(uint16_t token, unsigned outcome)
{
	if (!g_core_ready) {
		return;
	}
	lck_mtx_lock(&g_lock);
	if (g_radio_running && awdl_core_running(g_core)) {
		uint64_t now = now_tsf();

		switch_awdl_core_tx_done(g_core, token, outcome == BOARD_AWDL_TX_ACKED ? SWITCH_AWDL_TX_ACKED :
		    outcome == BOARD_AWDL_TX_UNACKED ? SWITCH_AWDL_TX_UNACKED : outcome == BOARD_AWDL_TX_EXPIRED ? SWITCH_AWDL_TX_EXPIRED :
		    outcome == BOARD_AWDL_TX_CANCELLED ? SWITCH_AWDL_TX_CANCELLED : SWITCH_AWDL_TX_FAILED, now, now);
		g_tx_done = true;
	}
	lck_mtx_unlock(&g_lock);
}

void
board_awdl_tx_flush(void)
{
	if (!g_core_ready || !g_tx_done) {
		return;
	}
	lck_mtx_lock(&g_lock);
	g_tx_done = false;
	if (g_radio_running && awdl_core_running(g_core)) {
		switch_awdl_core_tx_ready(g_core, now_tsf());
		rearm();
	}
	lck_mtx_unlock(&g_lock);
	drain();
}

void
board_awdl_rx(const uint8_t *frame, size_t length, uint64_t tsf_us, int has_tsf, int8_t rssi, int has_rssi)
{
	static uint8_t event[A80211_RING_MAX_PAYLOAD];  /* under g_lock */

	if (!g_core_ready || frame == NULL || length < 24) {
		return;
	}
	lck_mtx_lock(&g_lock);
	if (g_radio_running && awdl_core_running(g_core)) {
		struct awdl_rx_meta meta = {
			.tsf = has_tsf && tsf_us ? oneios_awdl_tsf_map_sample(&g_tsf_map, &g_clock, tsf_us, host_ns()) : now_tsf(),
			.freq_mhz = BOARD_AWDL_FREQ,
			.rssi = has_rssi ? rssi : (int8_t)-60,
		};

		if (awdl_core_rx(g_core, frame, length, &meta) && g_monitoring) {
			size_t size = switch_a80211_awdl_action_rx(event, sizeof(event), frame, length, &meta);

			if (size) {
				post_event(A80211_M_AWDL_ACTION_FRAME_RX, event, (uint32_t)size);
			}
		}
		retry_presence();
		rearm();
	}
	lck_mtx_unlock(&g_lock);
	drain();
}

/* ---- wifip2pd's user client (BoardAWDL.cpp) ---- */

int
board_awdl_uc_get(int32_t type, int32_t *val, void *out, uint32_t *length, uint32_t capacity)
{
	int e;

	if (!g_core_ready) {
		return ENXIO;
	}
	lck_mtx_lock(&g_lock);
	e = a80211_awdl_request(&g_facade, 0, type, val, out, length, capacity, now_tsf());
	lck_mtx_unlock(&g_lock);
	return e;
}

void
board_awdl_uc_monitor(void *client, int start)
{
	if (!g_core_ready) {
		return;
	}
	lck_mtx_lock(&g_lock);
	if (start) {
		if (g_event_client != NULL && g_event_client != client) {
			SAY("a second event monitor on %s takes the ring over\n", g_name);
			if (g_async_armed && g_async_client != client) {
				BoardAWDLForget(g_async);
				g_async_armed = false;
				g_async_client = NULL;
			}
		}
		g_event_client = client;
		a80211_ring_init(&g_ring, g_ring_buf, RING_SIZE, g_ring_state);
		g_monitoring = true;
		SAY("wifip2pd watches %s's events\n", g_name);
		post_event(A80211_M_AWDL_SYNC_STATE_CHANGED, NULL, 0);
		if (switch_a80211_awdl_active(&g_facade)) {
			for (unsigned i = 0; i < AWDL_MAX_PEERS; i++) {
				struct peer_id current;

				bzero(&current, sizeof(current));
				if (desired_peer(i, &current) && presence_ready(&g_peers[i].presence, &current)) {
					a80211_awdl_peer(&g_facade, current.address, 1, current.rssi);
				}
			}
		}
	} else {
		if (g_event_client == client) {
			g_monitoring = false;
			g_event_client = NULL;
		}
		if (g_async_client == client) {
			if (g_async_armed) {
				BoardAWDLForget(g_async);
			}
			g_async_armed = false;
			g_async_client = NULL;
		}
	}
	lck_mtx_unlock(&g_lock);
}

void
board_awdl_uc_arm(void *client, const uint64_t reference[8])
{
	if (!g_core_ready) {
		return;
	}
	lck_mtx_lock(&g_lock);
	if (g_async_armed) {
		BoardAWDLForget(g_async);
	}
	memcpy(g_async, reference, sizeof(g_async));
	g_async_armed = true;
	g_async_client = client;
	if (g_event_client == client && g_monitoring && g_ring.state != NULL &&
	    __atomic_load_n(&g_ring.state[0], __ATOMIC_ACQUIRE) != __atomic_load_n(&g_ring.state[1], __ATOMIC_ACQUIRE)) {
		BoardAWDLWake(g_async);
	}
	lck_mtx_unlock(&g_lock);
}

void
board_awdl_uc_closed(void *client)
{
	board_awdl_uc_monitor(client, 0);
}
