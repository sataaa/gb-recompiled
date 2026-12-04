#ifndef GBRT_SERIAL_LINK_H
#define GBRT_SERIAL_LINK_H

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

struct GBContext;

/* All public calls belong to the platform main thread. */

/* Open a TCP listener on `port` and accept one peer using BGB link protocol.
 * Spawns a background recv thread. Returns true on success. */
bool gb_serial_link_start_listen(uint16_t port);

/* Connect outbound to `host:port` using BGB link protocol.
 * Spawns a background recv thread. Returns true on success. */
bool gb_serial_link_start_connect(const char* host, uint16_t port);

/* Close peer + listener, join the recv thread. Idempotent. */
void gb_serial_link_shutdown(void);

/* Read GB_LINK_LISTEN / GB_LINK_CONNECT environment variables and start the
 * link in the appropriate mode. No-op if neither is set. */
void gb_serial_link_init_from_env(void);

bool gb_serial_link_is_active(void);
bool gb_serial_link_is_ready(void);

/* Returns the remote peer's IP as a printable string while a link is up,
 * or an empty string when there's no active connection. The pointer is
 * valid until the next start_listen / start_connect / shutdown call. */
const char* gb_serial_link_peer_ip(void);

/* Set as the GBPlatformCallbacks.on_serial_byte handler. Called by the runtime
 * when a master-mode (internal clock) transfer's countdown reaches zero: sends
 * the byte as a BGB sync1 packet and returns when the transfer is complete, so
 * guest code never runs with a byte in flight. Returns without touching the
 * transfer when no peer is there. */
void gb_serial_link_on_serial_byte(struct GBContext* ctx, uint8_t outgoing);

/* Drain inbound BGB packets and apply them to `ctx`. Call once per frame from
 * the platform main loop, and from the on_link_service callback. Safe to call
 * when the link is inactive. */
void gb_serial_link_tick(struct GBContext* ctx);

/* The peer stands still until this game has run far enough to take its byte:
 * do not sleep. */
bool gb_serial_link_peer_waiting(void);

/* Counters since the link was attached; also logged when it is detached. */
typedef struct {
    uint32_t sent;            /* bytes this game clocked out */
    uint32_t replies;         /* replies to them */
    uint32_t received;        /* bytes the peer clocked out */
    uint32_t taken;           /* of those, taken by the game */
    uint32_t not_listening;   /* of those, answered with 0xFF: SC was not armed */
    uint32_t overlaps;        /* a byte arrived before the previous one was answered */
    uint32_t dropped;         /* replies that belonged to nothing */
    uint32_t stale_discarded; /* replies after their wait had ended */
    uint32_t timeouts;        /* waits that ran into the limit */
    uint32_t ignored;         /* packets from an earlier cable */
    uint32_t max_wait_us;     /* longest wait for a reply */
    uint64_t total_wait_us;
} GBSerialLinkStats;
GBSerialLinkStats gb_serial_link_stats(void);

/* Poke Vault pipe transport (GBRT_PV_SPOKE builds only; main thread).
 * attach: the host plugged the cable (role is informational, BGB is symmetric).
 * detach: the host unplugged it; a pending master transfer completes with 0xFF.
 * receive: one BGB packet relayed by the host from the peer instance. */
void gb_serial_link_pipe_attach(struct GBContext *ctx, int role);
void gb_serial_link_pipe_detach(struct GBContext* ctx);
bool gb_serial_link_pipe_attached(void);
void gb_serial_link_pipe_receive(const uint8_t packet[8]);

#ifdef __cplusplus
}
#endif

#endif
