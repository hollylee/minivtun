/*
 * Unit test of fec.c: the codec, the block handling and the on/off decision.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/fec.h"

#define CHECK(cond) \
	do { \
		if (!(cond)) { \
			printf("FAILED at line %d: %s\n", __LINE__, #cond); \
			exit(1); \
		} \
	} while (0)

#define MAX_LEN  1304

static uint8_t data[FEC_MAX_DATA][FEC_MAX_SYMBOL];
static size_t data_len[FEC_MAX_DATA];
static struct fec_hdr data_hdr[FEC_MAX_DATA];

static uint8_t par[FEC_MAX_PARITY][FEC_MAX_SYMBOL];
static struct fec_hdr par_hdr[FEC_MAX_PARITY];
static size_t par_len;

static struct link_stats stats_of(int avg)
{
	struct link_stats ls;
	link_stats_reset(&ls);
	ls.out.avg = avg;
	return ls;
}

/* Send one block of k packets. Return the number of parity packets. */
static unsigned make_block(struct fec_link *tx, int loss, unsigned k, size_t max_len, uint64_t now)
{
	struct link_stats ls = stats_of(loss);
	struct fec_parity p;
	unsigned i, m = 0;

	tx->active = true;
	for (i = 0; i < k; i++) {
		size_t j;
		data_len[i] = 24 + rand() % (max_len - 23);
		for (j = 0; j < data_len[i]; j++)
			data[i][j] = (uint8_t)rand();
		fec_send_data(tx, &ls, data[i], data_len[i], now, &data_hdr[i]);
		CHECK(data_hdr[i].flags == FEC_F_CODED && data_hdr[i].index == i);
		CHECK(data_hdr[i].block_id == data_hdr[0].block_id);
	}

	if (k < FEC_MAX_DATA) {
		CHECK(!fec_next_parity(tx, now + FEC_FLUSH_MS - 1, &p));
		CHECK(fec_send_timeout(tx, now + 10) == FEC_FLUSH_MS - 10);
		now += FEC_FLUSH_MS;
	}
	CHECK(fec_send_timeout(tx, now) == 0);

	while (fec_next_parity(tx, now, &p)) {
		CHECK(p.hdr.k == k && p.hdr.index == m);
		par_hdr[m] = p.hdr;
		par_len = p.len;
		memcpy(par[m], p.symbol, p.len);
		m++;
	}
	CHECK(m > 0 && par_hdr[0].m == m);
	CHECK(fec_send_timeout(tx, now) == -1);
	return m;
}

/* Fetch the rebuilt packets and compare them with the originals. Return a bitmap. */
static unsigned take_rebuilt(struct fec_link *rx, unsigned k)
{
	const uint8_t *p;
	unsigned got = 0, i;
	size_t len, j;

	while ((p = fec_next_rebuilt(rx, &len)) != NULL) {
		CHECK(len == par_len);
		for (i = 0; i < k; i++)
			if (!(got & (1 << i)) && memcmp(p, data[i], data_len[i]) == 0)
				break;
		CHECK(i < k);
		for (j = data_len[i]; j < len; j++)
			CHECK(p[j] == 0);
		got |= 1 << i;
	}
	return got;
}

/* Every pattern of lost packets, for every block size and loss level, in a random order of arrival. */
static void test_all_patterns(void)
{
	static const int losses[] = { 60, 100, 150, 250 };
	struct fec_link tx = { 0 }, rx = { 0 };
	unsigned l, k, patterns = 0;
	uint64_t now = 1000;

	for (l = 0; l < countof(losses); l++) {
		for (k = 1; k <= FEC_MAX_DATA; k++) {
			unsigned m = make_block(&tx, losses[l], k, 120, now), n = k + m, lost;

			for (lost = 0; lost < (1u << n); lost++) {
				unsigned order[FEC_MAX_DATA + FEC_MAX_PARITY], i, delivered = 0, rebuilt = 0, received = 0;
				unsigned id = 77 + patterns;

				for (i = 0; i < n; i++)
					order[i] = i;
				for (i = n - 1; i > 0; i--) {
					unsigned j = rand() % (i + 1), t = order[i];
					order[i] = order[j]; order[j] = t;
				}

				for (i = 0; i < n; i++) {
					unsigned x = order[i];
					if (lost & (1 << x))
						continue;
					received++;
					if (x < k) {
						struct fec_hdr h = data_hdr[x];
						bool ok;
						h.block_id = htonl(id);
						ok = fec_recv_data(&rx, &h, data[x], data_len[x], now);
						/* Delivered exactly once, either directly or rebuilt. */
						CHECK(ok == !(rebuilt & (1 << x)));
						if (ok)
							delivered |= 1 << x;
					} else {
						struct fec_hdr h = par_hdr[x - k];
						h.block_id = htonl(id);
						/* The decrypted message has a padding. */
						fec_recv_parity(&rx, &h, par[x - k], par_len + 5, now);
					}
					rebuilt |= take_rebuilt(&rx, k);
					CHECK((rebuilt & delivered) == 0);
				}

				if (received >= k)
					CHECK((delivered | rebuilt) == (1u << k) - 1);
				else
					CHECK(rebuilt == 0);
				patterns++;
			}
		}
	}
	fec_link_reset(&tx);
	fec_link_reset(&rx);
	printf("all loss patterns: %u OK\n", patterns);
}

static void test_blocks(void)
{
	struct fec_link tx = { 0 }, rx = { 0 };
	struct fec_hdr h;
	unsigned i;

	/* Largest packets */
	make_block(&tx, 60, 10, FEC_MAX_SYMBOL, 1000);
	for (i = 3; i < 10; i++)
		CHECK(fec_recv_data(&rx, &data_hdr[i], data[i], data_len[i], 1000));
	for (i = 0; i < 3; i++)
		fec_recv_parity(&rx, &par_hdr[i], par[i], par_len, 1000);
	CHECK(take_rebuilt(&rx, 10) == 0x7);
	CHECK(rx.rebuilt == 3 && rx.lost == 0);
	/* A duplicate and a late original are dropped, even after the block has expired. */
	CHECK(!fec_recv_data(&rx, &data_hdr[5], data[5], data_len[5], 1001));
	CHECK(!fec_recv_data(&rx, &data_hdr[1], data[1], data_len[1], 1000 + FEC_EXPIRE_MS + 1));

	/* Expired: no more rebuilding, but the late original is delivered. Then it leaves the window and is counted. */
	make_block(&tx, 60, 10, MAX_LEN, 2000);
	for (i = 1; i < 9; i++)
		CHECK(fec_recv_data(&rx, &data_hdr[i], data[i], data_len[i], 2000));
	fec_recv_parity(&rx, &par_hdr[0], par[0], par_len, 2000);
	fec_recv_parity(&rx, &par_hdr[1], par[1], par_len, 2001 + FEC_EXPIRE_MS);
	CHECK(take_rebuilt(&rx, 10) == 0);
	CHECK(fec_recv_data(&rx, &data_hdr[0], data[0], data_len[0], 2002 + FEC_EXPIRE_MS));
	h = data_hdr[0];
	h.block_id = htonl(ntohl(h.block_id) + FEC_WINDOW);
	CHECK(fec_recv_data(&rx, &h, data[0], data_len[0], 2600));
	CHECK(rx.lost == 1);

	/* Too old for the window: delivered as if there was no FEC, and it doesn't disturb the newer block. */
	CHECK(fec_recv_data(&rx, &data_hdr[9], data[9], data_len[9], 2601));
	CHECK(!fec_recv_data(&rx, &h, data[0], data_len[0], 2602));

	/* The peer restarted, and its ids are smaller now. */
	make_block(&tx, 60, 10, MAX_LEN, 9000);
	for (i = 0; i < 10; i++) {
		data_hdr[i].block_id = htonl(ntohl(h.block_id) - 1000 * FEC_WINDOW);
		if (i > 0)
			CHECK(fec_recv_data(&rx, &data_hdr[i], data[i], data_len[i], 9000));
	}
	par_hdr[2].block_id = data_hdr[0].block_id;
	fec_recv_parity(&rx, &par_hdr[2], par[2], par_len, 9000);
	CHECK(take_rebuilt(&rx, 10) == 1);

	/* Block ids wrap around. */
	fec_link_reset(&rx);
	for (i = 0; i < 100; i++) {
		unsigned j;
		make_block(&tx, 60, 10, 200, 10000);
		for (j = 0; j < 10; j++)
			data_hdr[j].block_id = htonl(0xffffffc0u + i);
		par_hdr[0].block_id = data_hdr[0].block_id;
		for (j = 1; j < 10; j++)
			CHECK(fec_recv_data(&rx, &data_hdr[j], data[j], data_len[j], 10000));
		fec_recv_parity(&rx, &par_hdr[0], par[0], par_len, 10000);
		CHECK(take_rebuilt(&rx, 10) == 1);
	}

	/* FEC off: the header is all zero, and the packet passes the receiver unchanged. */
	{
		static const struct fec_hdr zero;
		struct link_stats ls = stats_of(-1);
		tx.active = false;
		fec_send_data(&tx, &ls, data[0], 100, 0, &h);
		CHECK(memcmp(&h, &zero, sizeof(h)) == 0);
		CHECK(fec_recv_data(&rx, &h, data[0], 100, 0) && fec_recv_data(&rx, &h, data[0], 100, 0));
	}

	fec_link_reset(&tx);
	fec_link_reset(&rx);
	printf("block handling: OK\n");
}

/* Random headers must never crash the receiver. Run it with the address sanitizer. */
static void test_garbage(void)
{
	struct fec_link rx = { 0 };
	unsigned i;
	size_t len;

	for (i = 0; i < 2000000; i++) {
		struct fec_hdr h;
		size_t n = 1 + rand() % 64;
		uint8_t *buf = malloc(n);

		memset(buf, i, n);
		h.flags = FEC_F_CODED;
		h.block_id = htonl(rand() % 40);
		h.index = rand() % 12;
		h.k = rand() % 12;
		h.m = rand() % 8;
		h.symbol_len = htons(rand() % 70);
		if (rand() % 2)
			fec_recv_data(&rx, &h, buf, n, i / 100);
		else
			fec_recv_parity(&rx, &h, buf, n, i / 100);
		while (fec_next_rebuilt(&rx, &len))
			;
		free(buf);
	}
	CHECK(rx.lost < 40000000);
	fec_link_reset(&rx);
	printf("garbage: OK\n");
}

static bool feed(struct fec_link *fl, enum fec_mode mode, struct link_stats *ls, int loss, uint64_t now)
{
	struct loss_meter *m = &ls->out;
	m->prev = m->last;
	m->last = loss;
	m->avg = m->avg < 0 ? loss : (m->avg + loss) / 2;
	m->samples++;
	return fec_link_update(fl, mode, FEC_F_CAPABLE, ls, now);
}

static void test_decision(void)
{
	struct fec_link fl = { 0 };
	struct link_stats ls = stats_of(-1);
	uint64_t now = 0;
	unsigned i;

	/* One burst doesn't start it, even though the average is high. */
	CHECK(!feed(&fl, FEC_MODE_AUTO, &ls, 0, now));
	CHECK(!feed(&fl, FEC_MODE_AUTO, &ls, 359, now) && ls.out.avg >= FEC_START_LOSS);
	CHECK(!feed(&fl, FEC_MODE_AUTO, &ls, 0, now) && ls.out.avg >= FEC_START_LOSS);
	for (i = 0; i < 5; i++)
		CHECK(!feed(&fl, FEC_MODE_AUTO, &ls, 0, now));

	/* Two high samples do. A keepalive without a new sample changes nothing. */
	CHECK(!feed(&fl, FEC_MODE_AUTO, &ls, 150, now));
	CHECK(feed(&fl, FEC_MODE_AUTO, &ls, 150, now) && fl.active);
	CHECK(!fec_link_update(&fl, FEC_MODE_AUTO, FEC_F_CAPABLE, &ls, now) && fl.active);

	/* It stays on between the two thresholds, and stops below the lower one. */
	for (i = 0; i < 20; i++)
		CHECK(!feed(&fl, FEC_MODE_AUTO, &ls, 30, now) && fl.active);
	CHECK(feed(&fl, FEC_MODE_AUTO, &ls, 0, now) && !fl.active);

	/* Safety stop, and another try after the suspension. */
	feed(&fl, FEC_MODE_AUTO, &ls, 100, now);
	CHECK(feed(&fl, FEC_MODE_AUTO, &ls, 100, now) && fl.active);
	for (i = 0; i < FEC_TRIAL_SAMPLES; i++)
		CHECK(!feed(&fl, FEC_MODE_AUTO, &ls, 300, now) && fl.active);
	CHECK(feed(&fl, FEC_MODE_AUTO, &ls, 300, now) && !fl.active);
	now += FEC_SUSPEND_MS - 1;
	CHECK(!feed(&fl, FEC_MODE_AUTO, &ls, 100, now));
	now += 1;
	CHECK(feed(&fl, FEC_MODE_AUTO, &ls, 100, now) && fl.active);
	/* A loss rising later isn't caused by the parity. */
	for (i = 0; i < 6; i++)
		CHECK(!feed(&fl, FEC_MODE_AUTO, &ls, 100, now));
	for (i = 0; i < 20; i++)
		CHECK(!feed(&fl, FEC_MODE_AUTO, &ls, 400, now) && fl.active);

	/* The peer was replaced by an old version. */
	CHECK(fec_link_update(&fl, FEC_MODE_AUTO, 0, &ls, now) && !fl.active);
	CHECK(!fec_link_update(&fl, FEC_MODE_ON, 0, &ls, now));

	/* Fixed modes */
	CHECK(fec_link_update(&fl, FEC_MODE_ON, FEC_F_CAPABLE, &ls, now) && fl.active);
	CHECK(fec_link_update(&fl, FEC_MODE_OFF, FEC_F_CAPABLE, &ls, now) && !fl.active);

	fec_link_reset(&fl);
	printf("on/off decision: OK\n");
}

static void bench(void)
{
	struct fec_link tx = { .active = true };
	struct link_stats ls = stats_of(150);
	struct fec_parity p;
	struct fec_hdr h;
	uint64_t start = fec_now_ms(), ms;
	unsigned i, n = 100000;

	for (i = 0; i < n; i++) {
		fec_send_data(&tx, &ls, data[i % 10], MAX_LEN, 0, &h);
		while (fec_next_parity(&tx, 0, &p))
			;
	}
	ms = max_of(fec_now_ms() - start, 1);
	printf("encoding speed with 10+5: %llu MB/s\n", (unsigned long long)n * MAX_LEN / 1000 / ms);
	fec_link_reset(&tx);
}

int main(void)
{
	srand(1);
	test_all_patterns();
	test_blocks();
	test_garbage();
	test_decision();
	bench();
	return 0;
}
