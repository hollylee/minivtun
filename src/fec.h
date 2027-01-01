/*
 * Reed-Solomon forward error correction (FEC) for the UDP transport.
 *
 * The sender groups its data packets into blocks of up to FEC_MAX_DATA packets.
 * Each data packet is sent at once and unchanged. When the block is full, or
 * FEC_FLUSH_MS after its first packet, m parity packets follow. ANY k packets
 * of a block with k data packets are enough to rebuild all of its data packets,
 * so up to m lost packets are repaired without a retransmission.
 *
 * The receiver never waits: data packets are delivered when they arrive, and
 * only the lost ones come later. It needn't know whether a missing packet is
 * lost or just late. If a late one arrives after it was rebuilt, it is dropped.
 *
 * Each side decides on its own whether to use FEC for its SENDING direction,
 * from the loss measured in link_stats.h. Parity packets are counted there like
 * the others, so the measured loss stays the one of the path, and using FEC
 * doesn't make it look better.
 *
 * This module knows nothing about sockets, encryption or IP. What it protects is
 * a "symbol": the ipdata part of a minivtun_msg, before encryption.
 */

#ifndef __FEC_H
#define __FEC_H

#include <stdint.h>
#include <stddef.h>

#include "library.h"
#include "link_stats.h"

#define FEC_MAX_DATA    10   /* Data packets in a full block */
#define FEC_MAX_PARITY  6

/*
 * Close a block this long after its first packet, even if it isn't full. It only
 * delays the repair of lost packets. A shorter time makes smaller blocks on slow
 * links, which need much more parity: at 21 packets/s and 15% loss, 40 ms costs
 * 100% - 200% extra traffic, and 100 ms costs 70%.
 */
#define FEC_FLUSH_MS    100

/* The receiver gives up rebuilding a block after this time, or this many newer blocks. */
#define FEC_EXPIRE_MS   500
#define FEC_WINDOW      32

/* Largest symbol. Longer packets are sent without FEC. */
#define FEC_MAX_SYMBOL  8160

/* Average loss of the sending direction, in 1/1000. The gap prevents flapping. */
#define FEC_START_LOSS  50
#define FEC_STOP_LOSS   20

/*
 * Safety stop: if the loss of the FEC_TRIAL_SAMPLES samples after starting is
 * clearly higher than before, the parity itself is probably overloading the
 * path. Don't use FEC for FEC_SUSPEND_MS then.
 */
#define FEC_TRIAL_SAMPLES  3
#define FEC_SUSPEND_MS     (300 * 1000)

/* Stored in the reserved bytes of the message header. All zero: FEC isn't used. */
struct fec_hdr {
	__u8 flags;          /* FEC_F_xxx */
	__be32 block_id;     /* With FEC_F_CODED only, like all the fields below */
	__u8 index;          /* Data packet: 0 ... k-1. Parity packet: 0 ... m-1 */
	/* In parity packets only, as k isn't known yet when the data packets are sent */
	__u8 k;              /* Number of data packets in the block */
	__u8 m;              /* Number of parity packets in the block */
	__be16 symbol_len;   /* Length of the longest data packet, which is the length of the parity */
} __attribute__((packed));

#define FEC_F_CODED    0x01  /* The packet belongs to a block */
#define FEC_F_CAPABLE  0x02  /* In keepalive packets: the sender is able to decode FEC */

enum fec_mode {
	FEC_MODE_OFF,   /* Never send parity. Parity from the peer is still used */
	FEC_MODE_AUTO,  /* Depends on the loss */
	FEC_MODE_ON,    /* Always, if the peer is able to decode it */
};

struct fec_encoder;
struct fec_decoder;

/* FEC state of one peer. All zero is a valid initial state. */
struct fec_link {
	bool peer_capable;

	/* Sending direction */
	bool active;
	uint32_t samples;        /* Loss samples already seen */
	int base_loss;           /* The loss before starting, */
	unsigned trial_count;    /* samples since then, */
	int trial_sum;           /* and their sum */
	uint64_t suspended_until; /* 0: not suspended */
	struct fec_encoder *enc;

	/* Receiving direction */
	struct fec_decoder *dec;
	uint32_t rebuilt;        /* Data packets rebuilt */
	uint32_t lost;           /* Data packets known to be lost for good */
};

/* A parity packet to be sent */
struct fec_parity {
	struct fec_hdr hdr;
	const void *symbol;      /* Valid until the next fec_xxx() call on the same link */
	size_t len;
};

uint64_t fec_now_ms(void);

/* Free everything and go back to the initial state. */
void fec_link_reset(struct fec_link *fl);

/**
 * Decide whether to use FEC. Call it when a keepalive packet arrives, after
 * link_stats_on_report().
 *
 * @param flags. The flags of the fec_hdr in the keepalive packet.
 * @return true if FEC has just been switched on or off. See fec_link_str().
 */
bool fec_link_update(struct fec_link *fl, enum fec_mode mode, uint8_t flags,
		const struct link_stats *ls, uint64_t now);

/* Describe the state of the sending direction, for printing. Return buf. */
const char *fec_link_str(const struct fec_link *fl, const struct link_stats *ls, char *buf, size_t size);

/**
 * A data packet is about to be sent. Add it to the current block if FEC is
 * active, and fill its header. The header is all zero if it isn't.
 */
void fec_send_data(struct fec_link *fl, const struct link_stats *ls, const void *symbol, size_t len,
		uint64_t now, struct fec_hdr *hdr);

/**
 * Get the next parity packet to be sent. Return false if there is none for now.
 * Call it repeatedly after fec_send_data(), and when fec_send_timeout() expires.
 */
bool fec_next_parity(struct fec_link *fl, uint64_t now, struct fec_parity *parity);

/* Milliseconds until fec_next_parity() has to be called. -1 if there is nothing to wait for. */
int fec_send_timeout(const struct fec_link *fl, uint64_t now);

/**
 * A data packet has arrived. Return false if it must be dropped because it was
 * already delivered or rebuilt. fec_next_rebuilt() may have packets afterwards.
 */
bool fec_recv_data(struct fec_link *fl, const struct fec_hdr *hdr, const void *symbol, size_t len, uint64_t now);

/* A parity packet has arrived. fec_next_rebuilt() may have packets afterwards. */
void fec_recv_parity(struct fec_link *fl, const struct fec_hdr *hdr, const void *symbol, size_t len, uint64_t now);

/**
 * Get the next rebuilt data packet, or NULL. @param len is the length of the
 * longest packet in the block, so there may be zeros after the real data.
 * The returned memory is valid until the next fec_xxx() call on the same link.
 */
const void *fec_next_rebuilt(struct fec_link *fl, size_t *len);

#endif /* __FEC_H */
