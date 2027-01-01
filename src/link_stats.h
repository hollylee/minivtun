/*
 * Packet loss measurement for the UDP transport.
 *
 * Each side counts the datagrams it sends to and receives from its peer, and
 * puts a link_report in every keepalive packet. When a report arrives, the
 * receiver takes a snapshot of the pair
 *
 *     { sender's tx_count, my rx_count at this moment }
 *
 * and echoes it in its own next report. Two such pairs give the loss between
 * them, so each side knows both directions: the snapshots it takes are for its
 * receiving direction, the echoed ones are for its sending direction. As both
 * numbers of a pair are taken at the same moment, packets in flight don't count
 * as lost. As the counters are cumulative, a lost keepalive packet only delays
 * the result.
 *
 * TCP hides the packet loss, so the report is all zero (epoch == 0) there.
 */

#ifndef __LINK_STATS_H
#define __LINK_STATS_H

#include <stdint.h>
#include <stdio.h>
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

/* Loss of one direction */
struct loss_meter {
	/* The { sent, received } pair that the current sample starts from. */
	bool has_base;
	uint32_t base_tx;
	uint32_t base_rx;

	/* In 1/1000. -1: unknown yet */
	int last;           /* The latest sample */
	int prev;           /* The one before it */
	int avg;            /* Smoothed */

	uint32_t samples;   /* Number of samples so far */
};

struct link_stats {
	uint32_t epoch;     /* Changes each time the counters are reset. Never 0 once initialized */
	uint32_t tx_count;  /* Datagrams handed to the socket. A local send failure counts as a loss */
	uint32_t rx_count;  /* Authenticated datagrams received */

	/* Snapshot taken when the latest report of the peer arrived. To be echoed. */
	uint32_t peer_epoch;
	uint32_t peer_tx;
	uint32_t peer_rx;

	struct loss_meter out;  /* From me to the peer */
	struct loss_meter in;   /* From the peer to me */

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
	ls->out.last = ls->out.prev = ls->out.avg = -1;
	ls->in.last = ls->in.prev = ls->in.avg = -1;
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

/* Feed a new { sent, received } pair. Return true if it completes a sample. */
static inline bool loss_meter_update(struct loss_meter *m, uint32_t tx, uint32_t rx)
{
	uint32_t dtx, drx;

	if (!m->has_base) {
		m->base_tx = tx;
		m->base_rx = rx;
		m->has_base = true;
		return false;
	}

	dtx = tx - m->base_tx;
	drx = rx - m->base_rx;
	if (dtx < LINK_STATS_MIN_SAMPLE)
		return false;

	/* Reordering around the snapshots may make drx slightly larger than dtx. */
	m->prev = m->last;
	m->last = drx < dtx ? (int)((uint64_t)(dtx - drx) * 1000 / dtx) : 0;
	m->avg = m->avg < 0 ? m->last : (m->avg + m->last) / 2;
	m->samples++;

	m->base_tx = tx;
	m->base_rx = rx;
	return true;
}

/**
 * Handle a report from the peer. link_stats_received() must have been called
 * for the packet carrying it.
 *
 * Return true if there is a new loss sample in either direction.
 */
static inline bool link_stats_on_report(struct link_stats *ls, const struct link_report *r)
{
	uint32_t epoch = ntohl(r->epoch), tx = ntohl(r->tx_count);
	bool updated;

	if (epoch == 0)
		return false;

	if (epoch != ls->peer_epoch) {
		/* The peer's counters were reset, including the one it echoes. */
		ls->peer_epoch = epoch;
		ls->out.has_base = false;
		ls->in.has_base = false;
	} else if ((int32_t)(tx - ls->peer_tx) <= 0) {
		/* Duplicated, or older than the one we already have. */
		return false;
	}

	ls->peer_tx = tx;
	ls->peer_rx = ls->rx_count;
	updated = loss_meter_update(&ls->in, ls->peer_tx, ls->peer_rx);

	/* Otherwise the echo is not for my current counters. */
	if (ntohl(r->echo_epoch) == ls->epoch)
		updated |= loss_meter_update(&ls->out, ntohl(r->echo_tx), ntohl(r->echo_rx));

	return updated;
}

/**
 * The larger average loss of the two directions, in 1/1000. A direction which
 * is still unknown is ignored. Return -1 if both are.
 */
static inline int link_stats_max_loss(const struct link_stats *ls)
{
	return ls->out.avg > ls->in.avg ? ls->out.avg : ls->in.avg;
}

/* For printing, for example "15.2% (average 14.7%)". Return buf. */
static inline const char *loss_meter_str(const struct loss_meter *m, char *buf, size_t size)
{
	if (m->avg < 0)
		snprintf(buf, size, "unknown");
	else
		snprintf(buf, size, "%d.%d%% (average %d.%d%%)",
			 m->last / 10, m->last % 10, m->avg / 10, m->avg % 10);
	return buf;
}

#endif /* __LINK_STATS_H */
