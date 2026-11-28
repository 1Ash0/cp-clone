#pragma once
/*
 * UDP discovery: how workers and clients find the scheduler without being
 * told its address.
 *
 *   worker/client --[discover_req_t, broadcast]--> scheduler's discovery port
 *   worker/client <--[discover_reply_t, unicast]-- scheduler
 *
 * The reply carries the scheduler's TCP port. Its ip field is 0, meaning
 * "use the address this packet came from", so the scheduler never has to
 * guess which of its network interfaces the caller can reach.
 */

#include <stddef.h>
#include <stdint.h>

#include "protocol_defs.h"

/* ---- scheduler side ---- */

/* Non-blocking UDP socket bound to the discovery port. SO_REUSEADDR and
 * SO_REUSEPORT are set so a restarted scheduler can bind again at once.
 * Port 0 picks a free port (read it back with getsockname). fd or -1. */
int discovery_listen(uint16_t port);

/* Answer every request waiting on fd with `tcp_port`. Packets that are not
 * ours (wrong size or magic) are ignored. Logs each answer under `tag`.
 * Returns how many requests were answered. */
int discovery_serve(int fd, uint16_t tcp_port, const char *tag);

/* ---- worker / client side ---- */

/* Broadcast a request, wait up to timeout_ms for a reply, repeat up to
 * `retries` times. On success fills ip (dotted quad) and tcp_port, returns 0.
 * Returns -1 if nobody answered. */
int discover_scheduler_ex(uint16_t discovery_port, role_t role, int timeout_ms, int retries,
                          char *ip, size_t ip_cap, uint16_t *tcp_port);

/* The same with the project's numbers: DISCOVERY_TIMEOUT_SEC x DISCOVERY_RETRIES. */
int discover_scheduler(uint16_t discovery_port, role_t role,
                       char *ip, size_t ip_cap, uint16_t *tcp_port);

/* Find the scheduler the way both programs must: discovery first, the
 * command-line address (fallback_ip, or NULL if none was given) only after
 * every retry failed. Logs the outcome under `tag`. 0 = ip/port filled in,
 * -1 = nothing found and no fallback (already logged). */
int locate_scheduler(const char *tag, role_t role, uint16_t discovery_port,
                     const char *fallback_ip, uint16_t fallback_port,
                     char *ip, size_t ip_cap, uint16_t *port);
