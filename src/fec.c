/*
 * Reed-Solomon forward error correction. See fec.h
 *
 * Arithmetic is in GF(256): addition is XOR, multiplication is modulo the
 * polynomial x^8 + x^4 + x^3 + x^2 + 1. Parity packet r of a block is
 *
 *     P[r] = sum of C[r][i] * D[i],   C[r][i] = 1 / ((FEC_MAX_DATA + r) ^ i)
 *
 * for each byte position. C is a Cauchy matrix, and every square submatrix of a
 * Cauchy matrix can be inverted. This is why any k packets are enough. C doesn't
 * depend on k or m, so the encoder can add each packet to the parity when it is
 * sent, without knowing how large the block is going to be.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "fec.h"

/* =-=-=-=-=-=-=-=-=-=-=-= GF(256) =-=-=-=-=-=-=-=-=-=-=-= */

static uint8_t gf_mul_table[256][256];
static uint8_t gf_inv_table[256];
static bool gf_ready = false;

static void gf_init(void)
{
	uint8_t exp[255], log[256] = { 0 };
	unsigned x = 1, a, b;

	if (gf_ready)
		return;

	for (a = 0; a < 255; a++) {
		exp[a] = (uint8_t)x;
		log[x] = (uint8_t)a;
		x <<= 1;
		if (x & 0x100)
			x ^= 0x11d;
	}
	for (a = 1; a < 256; a++) {
		for (b = 1; b < 256; b++)
			gf_mul_table[a][b] = exp[(log[a] + log[b]) % 255];
		gf_inv_table[a] = exp[(255 - log[a]) % 255];
	}
	gf_ready = true;
}

/* dst += c * src */
static void gf_mul_add(uint8_t *dst, const uint8_t *src, uint8_t c, size_t len)
{
	const uint8_t *row = gf_mul_table[c];
	size_t i;

	if (c == 0)
		return;
	for (i = 0; i < len; i++)
		dst[i] ^= row[src[i]];
}

static uint8_t coefficient(unsigned parity, unsigned data)
{
	return gf_inv_table[(FEC_MAX_DATA + parity) ^ data];
}

/* Invert the n x n matrix a into inv, using Gauss-Jordan elimination. a is destroyed. */
static bool gf_invert(uint8_t a[FEC_MAX_PARITY][FEC_MAX_PARITY],
		uint8_t inv[FEC_MAX_PARITY][FEC_MAX_PARITY], unsigned n)
{
	unsigned col, row, i;

	memset(inv, 0x0, FEC_MAX_PARITY * FEC_MAX_PARITY);
	for (i = 0; i < n; i++)
		inv[i][i] = 1;

	for (col = 0; col < n; col++) {
		uint8_t scale;

		for (row = col; row < n && a[row][col] == 0; row++)
			;
		if (row == n)
			return false;
		if (row != col) {
			for (i = 0; i < n; i++) {
				uint8_t t = a[row][i]; a[row][i] = a[col][i]; a[col][i] = t;
				t = inv[row][i]; inv[row][i] = inv[col][i]; inv[col][i] = t;
			}
		}

		scale = gf_inv_table[a[col][col]];
		for (i = 0; i < n; i++) {
			a[col][i] = gf_mul_table[scale][a[col][i]];
			inv[col][i] = gf_mul_table[scale][inv[col][i]];
		}

		for (row = 0; row < n; row++) {
			uint8_t c = a[row][col];
			if (row == col || c == 0)
				continue;
			gf_mul_add(a[row], a[col], c, n);
			gf_mul_add(inv[row], inv[col], c, n);
		}
	}
	return true;
}

uint64_t fec_now_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

/* =-=-=-=-=-=-=-=-=-=-=-= Decision =-=-=-=-=-=-=-=-=-=-=-= */

/*
 * Number of parity packets for a block with k data packets. At the loss given in
 * the comments, full blocks leave 0.3% - 1.2% of the packets lost, and shorter
 * ones up to about 2.5%, as they need more parity in proportion.
 */
static const struct {
	int below;      /* Average loss, in 1/1000 */
	uint8_t parity[FEC_MAX_DATA];
} fec_levels[] = {
	/* k =       1  2  3  4  5  6  7  8  9  10 */
	{   80,    { 1, 1, 1, 1, 1, 2, 2, 2, 2, 3 } },  /*  6.5% */
	{  120,    { 1, 1, 2, 2, 2, 2, 2, 3, 3, 4 } },  /* 10%   */
	{  180,    { 1, 2, 2, 2, 3, 3, 3, 4, 4, 5 } },  /* 15%   */
	{ 1001,    { 2, 2, 3, 3, 4, 4, 4, 5, 5, 6 } },  /* 20%   */
};

static const uint8_t *parity_counts(const struct link_stats *ls)
{
	unsigned i = 0;

	while (i < countof(fec_levels) - 1 && ls->out.avg >= fec_levels[i].below)
		i++;
	return fec_levels[i].parity;
}

static void fec_start(struct fec_link *fl, int base_loss)
{
	fl->active = true;
	fl->base_loss = base_loss;
	fl->trial_count = 0;
	fl->trial_sum = 0;
}

/* Handle a new loss sample in the auto mode, while FEC is active. Return false to stop. */
static bool fec_keep_going(struct fec_link *fl, const struct loss_meter *out, uint64_t now)
{
	if (out->avg < FEC_STOP_LOSS)
		return false;

	/* The first sample is partly from the time before starting. */
	if (fl->trial_count <= FEC_TRIAL_SAMPLES && fl->trial_count++ > 0) {
		fl->trial_sum += out->last;
		if (fl->trial_count > FEC_TRIAL_SAMPLES) {
			int loss = fl->trial_sum / FEC_TRIAL_SAMPLES;
			if (loss > fl->base_loss + 50 && loss * 2 > fl->base_loss * 3) {
				fl->suspended_until = now + FEC_SUSPEND_MS;
				return false;
			}
		}
	}
	return true;
}

bool fec_link_update(struct fec_link *fl, enum fec_mode mode, uint8_t flags,
		const struct link_stats *ls, uint64_t now)
{
	const struct loss_meter *out = &ls->out;
	bool was_active = fl->active;
	bool new_sample = fl->samples != out->samples;

	fl->samples = out->samples;
	fl->peer_capable = (flags & FEC_F_CAPABLE) != 0;

	if (fl->suspended_until && now >= fl->suspended_until)
		fl->suspended_until = 0;

	if (!fl->peer_capable || mode == FEC_MODE_OFF) {
		fl->active = false;
	} else if (mode == FEC_MODE_ON) {
		fl->active = true;
	} else if (new_sample) {
		if (fl->active) {
			fl->active = fec_keep_going(fl, out, now);
		} else if (!fl->suspended_until && out->avg >= FEC_START_LOSS &&
				out->last >= FEC_START_LOSS && out->prev >= FEC_START_LOSS) {
			/* Both of the last two samples, so a single burst which is already over doesn't count. */
			fec_start(fl, max_of(out->last, out->prev));
		}
	}

	return fl->active != was_active;
}

const char *fec_link_str(const struct fec_link *fl, const struct link_stats *ls, char *buf, size_t size)
{
	if (fl->active)
		snprintf(buf, size, "on, %u parity for %u packets", 
			 parity_counts(ls)[FEC_MAX_DATA - 1], FEC_MAX_DATA);
	else if (fl->suspended_until)
		snprintf(buf, size, "off for %d s, the loss rose after it was switched on", FEC_SUSPEND_MS / 1000);
	else
		snprintf(buf, size, "off");
	return buf;
}

/* =-=-=-=-=-=-=-=-=-=-=-= Sending =-=-=-=-=-=-=-=-=-=-=-= */

struct fec_encoder {
	uint32_t block_id;
	unsigned count;          /* Data packets in the current block. 0: no open block */
	size_t max_len;
	uint64_t opened;
	const uint8_t *counts;   /* From parity_counts(), fixed when the block is opened */

	/* A closed block whose parity is being sent. */
	unsigned parity_total;   /* 0: the block isn't closed */
	unsigned parity_sent;

	uint8_t parity[FEC_MAX_PARITY][FEC_MAX_SYMBOL]; /* The first max_len bytes are valid */
};

static struct fec_encoder *encoder_create(uint64_t now)
{
	static uint32_t created = 0;
	struct fec_encoder *enc = malloc(sizeof(*enc));

	if (enc == NULL)
		return NULL;

	gf_init();
	enc->count = 0;
	enc->parity_total = 0;
	/* It only has to be unlikely that the peer still has blocks with these ids. */
	enc->block_id = ((uint32_t)time(NULL) ^ (uint32_t)now) * 2654435761U + (uint32_t)getpid() + (++created << 20);
	return enc;
}

static void encoder_open(struct fec_encoder *enc, const struct link_stats *ls, uint64_t now)
{
	enc->block_id++;
	enc->count = 0;
	enc->max_len = 0;
	enc->opened = now;
	enc->counts = parity_counts(ls);
	enc->parity_total = 0;
	enc->parity_sent = 0;
}

void fec_send_data(struct fec_link *fl, const struct link_stats *ls, const void *symbol, size_t len,
		uint64_t now, struct fec_hdr *hdr)
{
	struct fec_encoder *enc;
	unsigned r;

	memset(hdr, 0x0, sizeof(*hdr));

	if (!fl->active || len == 0 || len > FEC_MAX_SYMBOL)
		return;
	if (fl->enc == NULL && (fl->enc = encoder_create(now)) == NULL)
		return;
	enc = fl->enc;

	/* A closed block shouldn't be here. The caller has forgotten its parity. */
	if (enc->count == 0 || enc->parity_total > 0)
		encoder_open(enc, ls, now);

	hdr->flags = FEC_F_CODED;
	hdr->block_id = htonl(enc->block_id);
	hdr->index = (__u8)enc->count;

	/* Shorter packets are regarded as padded with zeros. */
	for (r = 0; r < enc->counts[FEC_MAX_DATA - 1]; r++) {
		if (len > enc->max_len)
			memset(enc->parity[r] + enc->max_len, 0x0, len - enc->max_len);
		gf_mul_add(enc->parity[r], symbol, coefficient(r, enc->count), len);
	}
	enc->max_len = max_of(enc->max_len, len);
	enc->count++;
}

bool fec_next_parity(struct fec_link *fl, uint64_t now, struct fec_parity *parity)
{
	struct fec_encoder *enc = fl->enc;

	if (enc == NULL || enc->count == 0)
		return false;

	if (enc->parity_total == 0) {
		if (enc->count < FEC_MAX_DATA && now - enc->opened < FEC_FLUSH_MS)
			return false;
		enc->parity_total = enc->counts[enc->count - 1];
	}

	if (enc->parity_sent == enc->parity_total) {
		enc->count = 0;
		enc->parity_total = 0;
		return false;
	}

	parity->hdr.flags = FEC_F_CODED;
	parity->hdr.block_id = htonl(enc->block_id);
	parity->hdr.index = (__u8)enc->parity_sent;
	parity->hdr.k = (__u8)enc->count;
	parity->hdr.m = (__u8)enc->parity_total;
	parity->hdr.symbol_len = htons((uint16_t)enc->max_len);
	parity->symbol = enc->parity[enc->parity_sent];
	parity->len = enc->max_len;
	enc->parity_sent++;
	return true;
}

int fec_send_timeout(const struct fec_link *fl, uint64_t now)
{
	const struct fec_encoder *enc = fl->enc;

	if (enc == NULL || enc->count == 0)
		return -1;
	if (enc->parity_total > 0 || enc->count == FEC_MAX_DATA || now - enc->opened >= FEC_FLUSH_MS)
		return 0;
	return (int)(FEC_FLUSH_MS - (now - enc->opened));
}

/* =-=-=-=-=-=-=-=-=-=-=-= Receiving =-=-=-=-=-=-=-=-=-=-=-= */

struct fec_block {
	bool used;
	bool closed;             /* Complete, rebuilt or given up. No packets are stored any more */
	uint32_t id;
	uint64_t opened;
	uint8_t k;               /* 0: unknown, no parity has arrived */
	uint16_t symbol_len;
	uint16_t have_data;      /* Bitmap of the packets arrived or rebuilt. Kept after closing, */
	uint16_t have_parity;    /* in order to recognize late ones */
	uint8_t *data[FEC_MAX_DATA];
	uint16_t data_len[FEC_MAX_DATA];
	uint8_t *parity[FEC_MAX_PARITY];
};

struct fec_decoder {
	struct fec_block blocks[FEC_WINDOW];  /* Indexed by id % FEC_WINDOW */

	/* Rebuilt packets which are not fetched yet */
	uint8_t *rebuilt[FEC_MAX_PARITY];
	unsigned rebuilt_count;
	unsigned rebuilt_next;
	size_t rebuilt_len;
};

static unsigned bit_count(uint16_t bits)
{
	unsigned n = 0;
	for (; bits; bits &= bits - 1)
		n++;
	return n;
}

static uint8_t *copy_of(const void *data, size_t len)
{
	uint8_t *p = malloc(len);
	if (p)
		memcpy(p, data, len);
	return p;
}

/* Free the stored packets, but still remember which ones have arrived. */
static void block_close(struct fec_block *b)
{
	unsigned i;

	for (i = 0; i < FEC_MAX_DATA; i++) {
		free(b->data[i]);
		b->data[i] = NULL;
	}
	for (i = 0; i < FEC_MAX_PARITY; i++) {
		free(b->parity[i]);
		b->parity[i] = NULL;
	}
	b->closed = true;
}

/* The block leaves the window. Whatever is still missing is lost. */
static void block_discard(struct fec_link *fl, struct fec_block *b)
{
	unsigned expected = b->k;

	/* All the parity is lost, too. At least the packets before the last one we have were sent. */
	if (expected == 0)
		while (b->have_data >> expected)
			expected++;

	fl->lost += expected - bit_count(b->have_data);
	block_close(b);
	b->used = false;
}

static void rebuilt_clear(struct fec_decoder *dec)
{
	unsigned i;

	for (i = 0; i < dec->rebuilt_count; i++)
		free(dec->rebuilt[i]);
	dec->rebuilt_count = dec->rebuilt_next = 0;
}

/* Find or create the block. Return NULL if it is too old, or out of memory. */
static struct fec_block *block_get(struct fec_link *fl, uint32_t id, uint64_t now)
{
	struct fec_decoder *dec = fl->dec;
	struct fec_block *b;
	unsigned i;

	if (dec == NULL) {
		if ((dec = calloc(1, sizeof(*dec))) == NULL)
			return NULL;
		gf_init();
		fl->dec = dec;
	}
	rebuilt_clear(dec);

	for (i = 0; i < FEC_WINDOW; i++) {
		b = &dec->blocks[i];
		if (b->used && !b->closed && now - b->opened > FEC_EXPIRE_MS)
			block_close(b);
	}

	b = &dec->blocks[id % FEC_WINDOW];
	if (b->used) {
		if (b->id == id)
			return b;
		/*
		 * An older id in place of a live block: the packet is very late. If the block
		 * has expired, the peer has more likely restarted with other ids.
		 */
		if ((int32_t)(id - b->id) < 0 && now - b->opened <= FEC_EXPIRE_MS)
			return NULL;
		block_discard(fl, b);
	}

	memset(b, 0x0, sizeof(*b));
	b->used = true;
	b->id = id;
	b->opened = now;
	return b;
}

/* Rebuild the missing data packets of the block if there are enough packets. */
static void block_try_rebuild(struct fec_link *fl, struct fec_block *b)
{
	struct fec_decoder *dec = fl->dec;
	uint8_t matrix[FEC_MAX_PARITY][FEC_MAX_PARITY], inverse[FEC_MAX_PARITY][FEC_MAX_PARITY];
	unsigned missing[FEC_MAX_PARITY], rows[FEC_MAX_PARITY];
	unsigned n, i, j, r;

	if (b->k == 0)
		return;

	n = b->k - bit_count(b->have_data);
	if (n == 0) {
		block_close(b);
		return;
	}
	if (n > bit_count(b->have_parity))
		return;

	for (i = 0, j = 0; i < b->k; i++)
		if (!(b->have_data & (1 << i)))
			missing[j++] = i;
	for (r = 0, j = 0; j < n; r++)
		if (b->have_parity & (1 << r))
			rows[j++] = r;

	/* Remove the data packets we have from the parity. What remains depends on the missing ones only. */
	for (j = 0; j < n; j++) {
		for (i = 0; i < b->k; i++)
			if (b->have_data & (1 << i))
				gf_mul_add(b->parity[rows[j]], b->data[i], coefficient(rows[j], i), b->data_len[i]);
		for (i = 0; i < n; i++)
			matrix[j][i] = coefficient(rows[j], missing[i]);
	}

	if (gf_invert(matrix, inverse, n)) {
		for (i = 0; i < n; i++) {
			uint8_t *p = calloc(1, b->symbol_len);
			if (p == NULL)
				break;
			for (j = 0; j < n; j++)
				gf_mul_add(p, b->parity[rows[j]], inverse[i][j], b->symbol_len);
			dec->rebuilt[dec->rebuilt_count++] = p;
			b->have_data |= 1 << missing[i];
			fl->rebuilt++;
		}
		dec->rebuilt_len = b->symbol_len;
	}
	block_close(b);
}

bool fec_recv_data(struct fec_link *fl, const struct fec_hdr *hdr, const void *symbol, size_t len, uint64_t now)
{
	struct fec_block *b;
	uint16_t bit;

	if (!(hdr->flags & FEC_F_CODED) || hdr->index >= FEC_MAX_DATA || len == 0 || len > FEC_MAX_SYMBOL)
		return true;
	if ((b = block_get(fl, ntohl(hdr->block_id), now)) == NULL)
		return true;

	bit = 1 << hdr->index;
	if (b->have_data & bit)
		return false;
	if (b->k && (hdr->index >= b->k || len > b->symbol_len)) {
		/* It contradicts the parity, so nothing can be rebuilt. */
		block_close(b);
		return true;
	}

	b->have_data |= bit;
	if (b->closed)
		return true;

	if ((b->data[hdr->index] = copy_of(symbol, len)) == NULL) {
		block_close(b);
		return true;
	}
	b->data_len[hdr->index] = (uint16_t)len;
	block_try_rebuild(fl, b);
	return true;
}

void fec_recv_parity(struct fec_link *fl, const struct fec_hdr *hdr, const void *symbol, size_t len, uint64_t now)
{
	size_t symbol_len = ntohs(hdr->symbol_len);
	struct fec_block *b;
	uint16_t bit;
	unsigned i;

	/* The decrypted message may have a padding, so len may be larger. */
	if (!(hdr->flags & FEC_F_CODED) || hdr->index >= FEC_MAX_PARITY || hdr->k == 0 || hdr->k > FEC_MAX_DATA ||
		symbol_len == 0 || symbol_len > FEC_MAX_SYMBOL || symbol_len > len)
		return;
	if ((b = block_get(fl, ntohl(hdr->block_id), now)) == NULL)
		return;

	bit = 1 << hdr->index;
	if (b->have_parity & bit)
		return;

	if (b->k == 0) {
		/* Check the data packets which have arrived before. */
		bool valid = (b->have_data >> hdr->k) == 0;
		for (i = 0; i < FEC_MAX_DATA; i++)
			if (b->data_len[i] > symbol_len)
				valid = false;
		if (!valid) {
			block_close(b);
			return;
		}
		b->k = hdr->k;
		b->symbol_len = (uint16_t)symbol_len;
	} else if (b->k != hdr->k || b->symbol_len != symbol_len) {
		block_close(b);
		return;
	}

	b->have_parity |= bit;
	if (b->closed)
		return;

	if ((b->parity[hdr->index] = copy_of(symbol, symbol_len)) == NULL) {
		block_close(b);
		return;
	}
	block_try_rebuild(fl, b);
}

const void *fec_next_rebuilt(struct fec_link *fl, size_t *len)
{
	struct fec_decoder *dec = fl->dec;

	if (dec == NULL || dec->rebuilt_next == dec->rebuilt_count)
		return NULL;
	*len = dec->rebuilt_len;
	return dec->rebuilt[dec->rebuilt_next++];
}

/* =-=-=-=-=-=-=-=-=-=-=-=-=-=-=-=-=-=-=-=-=-=-= */

void fec_link_reset(struct fec_link *fl)
{
	unsigned i;

	if (fl->dec) {
		rebuilt_clear(fl->dec);
		for (i = 0; i < FEC_WINDOW; i++)
			block_close(&fl->dec->blocks[i]);
		free(fl->dec);
	}
	free(fl->enc);
	memset(fl, 0x0, sizeof(*fl));
}
