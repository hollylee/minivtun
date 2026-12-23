/*
 * Packet loss measurement for the UDP transport.
 *
 * Each side counts the datagrams it sends to and receives from its peer, and
 * puts a link_report in every keepalive packet. When a report arrives, the
 * receiver takes a snapshot of the pair
 *
 *     { sender's tx_count, my rx_count at this moment }
 *
 * and echoes it in its own next report. The sender then compares two echoed
 * pairs to get the loss of its own sending direction. As both numbers of a pair
 * are taken at the same moment, packets in flight don't count as lost. As the
 * counters are cumulative, a lost keepalive packet only delays the result.
 *
 * TCP hides the packet loss, so the report is all zero (epoch == 0) there.
 */

#ifndef __LINK_STATS_H
#define __LINK_STATS_H

#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <arpa/inet.h>

#include "library.h"

/* Seconds between two reports while there is traffic. */
#define LINK_STATS_INTERVAL  3

/* Datagrams needed for one loss sample. Keep accumulating if there are less. */
#define LINK_STATS_MIN_SAMPLE  200

/* On the wire, inside the keepalive message. All in network byte order. */
struct link_report {
	__be32 epoch;       /* Identifies the sender's counters. 0: no statistics */
	__be32 tx_count;    /* Datagrams the sender has sent, including this one */
	__be32 echo_epoch;  /* The receiver's epoch, 0 if it is unknown yet */
	__be32 echo_tx;     /* The receiver's tx_count in its latest report, */
	__be32 echo_rx;     /* and the sender's received count when that report arrived */
} __attribute__((packed));

struct link_stats {
	uint32_t epoch;     /* Changes each time the counters are reset. Never 0 once initialized */
	uint32_t tx_count;  /* Datagrams handed to the socket. A local send failure counts as a loss */
	uint32_t rx_count;  /* Authenticated datagrams received */

	/* Snapshot taken when the latest report of the peer arrived. To be echoed. */
	uint32_t peer_epoch;
	uint32_t peer_tx;
	uint32_t peer_rx;

	/* The echoed pair that the current loss sample starts from. */
	bool has_base;
	uint32_t base_tx;
	uint32_t base_rx;

	/* Loss of my sending direction, in 1/1000. -1: unknown yet */
	int last_loss;      /* The latest sample */
	int avg_loss;       /* Smoothed */

	bool has_traffic;   /* Data sent or received since my last report */
	time_t last_report;
};

static inline void link_stats_reset(struct link_stats *ls)
{
	static uint32_t resets = 0;
	uint32_t epoch;

	/* It only has to be different from the previous ones, across restarts too. */
	epoch = (uint32_t)time(NULL) * 2654435761U + (uint32_t)getpid() + ++resets;

	memset(ls, 0x0, sizeof(*ls));
	ls->epoch = epoch ? epoch : 1;
	ls->last_loss = ls->avg_loss = -1;
}

/* Call it for each data datagram handed to the socket. */
static inline void link_stats_data_sent(struct link_stats *ls)
{
	ls->tx_count++;
	ls->has_traffic = true;
}

/* Call it for each authenticated datagram, keepalive included. */
static inline void link_stats_received(struct link_stats *ls, bool is_data)
{
	ls->rx_count++;
	if (is_data)
		ls->has_traffic = true;
}

/* An idle link has nothing to report. The normal keepalive is enough. */
static inline bool link_stats_report_due(const struct link_stats *ls, time_t now)
{
	return ls->has_traffic &&
		(now < ls->last_report || now - ls->last_report >= LINK_STATS_INTERVAL);
}

/* Fill the report of a keepalive packet which is about to be sent. */
static inline void link_stats_make_report(struct link_stats *ls, struct link_report *r, time_t now)
{
	ls->tx_count++; /* The keepalive packet itself */
	ls->has_traffic = false;
	ls->last_report = now;

	r->epoch = htonl(ls->epoch);
	r->tx_count = htonl(ls->tx_count);
	r->echo_epoch = htonl(ls->peer_epoch);
	r->echo_tx = htonl(ls->peer_tx);
	r->echo_rx = htonl(ls->peer_rx);
}

/**
 * Handle a report from the peer. link_stats_received() must have been called
 * for the packet carrying it.
 *
 * Return true if there is a new loss sample.
 */
static inline bool link_stats_on_report(struct link_stats *ls, const struct link_report *r)
{
	uint32_t epoch = ntohl(r->epoch), tx = ntohl(r->tx_count);
	uint32_t echo_tx = ntohl(r->echo_tx), echo_rx = ntohl(r->echo_rx);
	uint32_t dtx, drx;

	if (epoch == 0)
		return false;

	if (epoch != ls->peer_epoch) {
		/* The peer's counters were reset, including the one it echoes. */
		ls->peer_epoch = epoch;
		ls->has_base = false;
	} else if ((int32_t)(tx - ls->peer_tx) <= 0) {
		/* Duplicated, or older than the one we already have. */
		return false;
	}

	ls->peer_tx = tx;
	ls->peer_rx = ls->rx_count;

	/* The echo is not for my current counters. */
	if (ntohl(r->echo_epoch) != ls->epoch)
		return false;

	if (!ls->has_base) {
		ls->base_tx = echo_tx;
		ls->base_rx = echo_rx;
		ls->has_base = true;
		return false;
	}

	dtx = echo_tx - ls->base_tx;
	drx = echo_rx - ls->base_rx;
	if (dtx < LINK_STATS_MIN_SAMPLE)
		return false;

	/* Reordering around the snapshots may make drx slightly larger than dtx. */
	ls->last_loss = drx < dtx ? (int)((uint64_t)(dtx - drx) * 1000 / dtx) : 0;
	ls->avg_loss = ls->avg_loss < 0 ? ls->last_loss : (ls->avg_loss + ls->last_loss) / 2;

	ls->base_tx = echo_tx;
	ls->base_rx = echo_rx;
	return true;
}

#endif /* __LINK_STATS_H */
