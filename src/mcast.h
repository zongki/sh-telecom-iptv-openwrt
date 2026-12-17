#ifndef IPTV_MCAST_H
#define IPTV_MCAST_H

#include <stdint.h>
#include <stddef.h>
#include <netinet/in.h>

/* Multicast relay core: per (group,port) listener with refcounted
 * IGMP join/leave and fan-out to HTTP clients. */

struct mcast_client;

int  mcast_init(const char *device, const char *bind_addr, int rtp_mode,
		int reorder);
int  mcast_ready(void);

/* Open a streaming slot on a group (creates+joins the listener on the
 * first reference).  fcc_en=0 skips the accelerated push for this
 * group (the ?nofcc=1 degrade path: the carrier's push stream
 * occasionally drops frames, plain multicast does not).
 * NULL on failure (limits reached, join error...). */
struct mcast_client *mcast_relay_open(in_addr_t group, int port,
			      const char *fcc_srv, int fcc_en);

/* Same, with a per-client ring cap.  The xcode path needs a deep ring:
 * while ffmpeg's probe pauses stdin to parse the first 4K HEVC IDR
 * (~1 s at 37 Mbps), a CLBUF_SIZE ring overflows and group_push kicks
 * the "slow" client mid-probe - session ends after ~5 MB every time. */
struct mcast_client *mcast_relay_open_buf(in_addr_t group, int port,
			      const char *fcc_srv, int fcc_en, size_t cap);

/* Blocking read for the HTTP layer, but bounded: >0 bytes copied, 0
 * nothing yet (the group is silent - call again, never end of stream),
 * -1 ended (kicked, peer gone, or no data from the group for 15 s).  A
 * call never blocks for more than about a second. */
int  mcast_relay_read(struct mcast_client *c, void *buf, size_t max);

/* Attach the client socket so mcast_relay_read notices a peer that hung
 * up while the group was silent.  While the reader callback blocks,
 * libmicrohttpd does not poll the connection, so without this a
 * departed client holds its slot until the group delivers a packet. */
void mcast_relay_set_fd(struct mcast_client *c, int fd);

/* The client table is full: mark every client whose peer is gone and
 * give their owners a moment to release the slots.  Returns 1 once
 * fewer than limit slots are taken, 0 if the table is still full (the
 * callers refuse with 503). */
int  mcast_reap_dead(int limit);

/* Detach; leaves the IGMP group when the last client is gone. */
void mcast_relay_close(struct mcast_client *c);

/* 1.1: mark dead without freeing, so a concurrently blocked
 * mcast_relay_read (the xcode pump) returns promptly;
 * mcast_relay_close still owns the free. */
void mcast_relay_halt(struct mcast_client *c);

/* /status counters */
int  mcast_group_count(void);
int  mcast_client_count(void);

/* dotted source address ("" when the device is down), for /status */
void mcast_source_addr(char *out, size_t n);

/* re-resolve the source address now (also done per join) */
void mcast_refresh_src(void);

#endif
