/**
 * @file pv_spoke.h
 * @brief Poke Vault spoke adapter (GBRT_PV_SPOKE builds only).
 *
 * In a spoke build the game runs windowless under a Poke Vault host:
 *   - frames go to the instance's shared-memory frame buffer,
 *   - control, link and heartbeat go over the instance's named pipe,
 *   - no sockets are opened.
 * The wire contract lives in pvproto.h (vendored, pinned copy of the
 * poke-vault repo's protocol/pvproto.h).
 *
 * Threading: gb_pv_spoke_start/pump/publish_frame/stop belong to the
 * platform main thread. A reader thread queues inbound messages and a
 * heartbeat thread beats every second; sends are serialised internally.
 */
#ifndef GBRT_PV_SPOKE_H
#define GBRT_PV_SPOKE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "pvproto.h"

#ifdef __cplusplus
extern "C" {
#endif

struct GBContext;

/* Exit codes: PV_EXIT_* in pvproto.h (the contract). */

/* Redirect stdout/stderr to %LOCALAPPDATA%\PokeVault\logs\<instance>.log
 * (directories created as needed). Call before anything else logs. */
bool gb_pv_spoke_redirect_log(const char* instance_id);

/* Connect to the host's pipe, open the frame mapping + event, run the
 * PV_MSG_HELLO handshake and start the reader and heartbeat threads.
 * Returns false (after logging, and sending PV_MSG_ERROR when the pipe is
 * up) on any failure; the caller then exits with PV_EXIT_ERROR. */
bool gb_pv_spoke_start(const char* instance_id, const char* game_id);

bool gb_pv_spoke_active(void);

/* Send a PV_MSG_ERROR. With fatal=true the caller must exit afterwards. */
void gb_pv_spoke_send_error(uint32_t code, bool fatal, const char* fmt, ...);

/* Publish one completed frame. `bgra` holds width*height pixels as
 * 0xAARRGGBB words (BGRA bytes on little-endian). `sequence` must grow by
 * one per call, starting at 1. */
void gb_pv_spoke_publish_frame(const uint32_t* bgra, int width, int height, uint64_t sequence);

/* Apply queued host messages to the game. Returns false when the game must
 * stop (PV_MSG_EXIT, pipe closed, fatal protocol error); gb_pv_spoke_exit_code
 * then says why. */
bool gb_pv_spoke_pump(struct GBContext* ctx);

/* Link cable: apply queued LINK_* messages only, in order, and leave the rest
 * for gb_pv_spoke_pump. Blocks up to wait_us for one to arrive when none is
 * queued. Safe at any point where guest code stands still. Returns false when
 * the game has to stop (EXIT queued, pipe closed). */
bool gb_pv_spoke_link_poll(struct GBContext* ctx, uint32_t wait_us);

int gb_pv_spoke_exit_code(void);

/* Link transport (used by serial_link.cpp). Returns false if the pipe is down. */
bool gb_pv_spoke_send_link_packet(const uint8_t packet[8]);

/* Close the pipe, unmap the frame buffer and join the threads. Idempotent. */
void gb_pv_spoke_stop(void);

#ifdef __cplusplus
}
#endif

#endif /* GBRT_PV_SPOKE_H */
