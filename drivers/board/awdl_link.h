/*
 * awdl0 (AirDrop's Wi-Fi interface, drivers/board/awdl0.c) and the parts it talks to.
 *
 *   en0's Apple80211 side (apple80211.c)  -> awdl0.c: whether AWDL is there (card capability bit 32), and the three
 *                                            requests wifip2pd sends en0 for awdl0 (VIRTUAL_IF_CREATE 94, DELETE 95,
 *                                            STATE 503);
 *   the radio (pk.c, the Wi-Fi thread)    <-> awdl0.c: the silent access point that sends AWDL's frames and the monitor
 *                                            that hears them (both on the second MAC, 5220 MHz);
 *   the registry (iokit/Kernel/BoardAWDL.cpp) <-> awdl0.c: the "AirLink" service and its user client, which wifip2pd
 *                                            opens for awdl0's events.
 *
 * Boot argument awdl=1 turns it on; without it nothing here is made and en0 does not say it can do AWDL.
 */
#ifndef BOARD_AWDL_LINK_H
#define BOARD_AWDL_LINK_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- en0 (apple80211.c, net.c) -> awdl0.c ---- */
void board_awdl_init(const uint8_t station_mac[6]);     /* once en0 exists */
int board_awdl_capable(void);                           /* 1: en0 says bit 32 */
int board_awdl_vif_create(void *payload, size_t length); /* 32 bytes in, the BSD name written back */
int board_awdl_vif_delete(const void *payload, size_t length);
int board_awdl_vif_state(const void *payload, size_t length);
void board_awdl_set_infra(uint16_t freq_mhz);           /* en0's access point's frequency, 0 when not joined */

/* ---- awdl0.c -> the radio (pk.c). Called with awdl0's lock held: they only queue, never wait ---- */
#define BOARD_AWDL_FREQ 5220u                           /* channel 44: the one channel the radio is on */
int pk_awdl_enable(int on, const uint8_t mac[6]);       /* 0: asked (the outcome comes as board_awdl_state) */
/* one 802.11 frame (no FCS); token: a data frame's sequence number for board_awdl_tx_done, and it is sent only within FOR_US (then
 * its neighbour leaves the channel); -1: no word about it, and no end. 0 or EAGAIN (full) */
int pk_awdl_tx(const uint8_t *frame, size_t length, int token, uint64_t for_us);

/* ---- the radio (pk.c, on the Wi-Fi thread, holding none of its locks) -> awdl0.c ---- */
enum { BOARD_AWDL_TX_ACKED, BOARD_AWDL_TX_UNACKED, BOARD_AWDL_TX_EXPIRED, BOARD_AWDL_TX_CANCELLED, BOARD_AWDL_TX_FAILED };
void board_awdl_state(int running, int error, const uint8_t mac[6], uint64_t tsf_us);
void board_awdl_rx(const uint8_t *frame, size_t length, uint64_t tsf_us, int has_tsf, int8_t rssi, int has_rssi);
void board_awdl_tx_done(uint16_t token, unsigned outcome);
void board_awdl_tx_flush(void);                         /* after those of a beat: the engine may send more */

/* ---- awdl0.c -> the registry (BoardAWDL.cpp) ---- */
void *BoardAWDLPublish(const char *name, unsigned unit, const uint8_t mac[6]);  /* the service, or NULL */
void BoardAWDLSetMAC(void *service, const uint8_t mac[6]);
void BoardAWDLUnpublish(void *service);
/* the event ring's memory (64 KiB, mapped read-only as type 1) and its state page (4 KiB, type 2): made once */
int BoardAWDLRingMemory(void **ring, uint32_t ring_size, volatile uint32_t **state);
void BoardAWDLWake(uint64_t reference[8]);              /* sendAsyncResult64 */
void BoardAWDLForget(uint64_t reference[8]);            /* releaseAsyncReference64 */

/* ---- the registry's user client (BoardAWDL.cpp) -> awdl0.c ---- */
int board_awdl_uc_get(int32_t type, int32_t *val, void *out, uint32_t *length, uint32_t capacity);
void board_awdl_uc_monitor(void *client, int start);
void board_awdl_uc_arm(void *client, const uint64_t reference[8]);
void board_awdl_uc_closed(void *client);

#ifdef __cplusplus
}
#endif

#endif
