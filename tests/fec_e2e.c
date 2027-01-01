/*
 * End-to-end test of FEC: runs the real run_server() and run_client() in two
 * processes, with a proxy between them which drops and delays datagrams, and
 * socket pairs in place of the tun devices. No root is needed on macOS. On Linux
 * the server has to be able to write /proc/sys/net/ipv4/ip_forward.
 *
 * Usage: fec_e2e <port> <client mode> <server mode> <packets/s> <jitter ms>
 *                <police> <up loss,...> <down loss,...>
 *
 * Losses are in percent, one number for each 15 seconds. police > 0 limits the
 * datagrams/s from the client to the server, and drops the rest.
 * If the mode has a suffix "T", the client uses TCP and there is no proxy.
 *
 * Built with -D__APPLE_NETWORK_EXTENSION__, the client is a loop which uses the
 * functions for external clients in the way an Apple extension does.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <arpa/inet.h>

#include "../src/minivtun.h"

#define PHASE_MS  15000
#define SEQ_MAX   200000
#define QUEUE_MAX 4096

static char password[] = "test";

struct flow {            /* One direction inside the tunnel */
	int in, out;         /* The ends of the fake tun devices */
	uint32_t src, dst;
	uint32_t sent, got, dup, bad;
	uint32_t phase_sent[16], phase_got[16];
	uint8_t seen[SEQ_MAX], phase_of[SEQ_MAX];
};

struct wire {            /* One direction of the proxy */
	int losses[16];
	int police;
	double tokens;
	uint32_t total, dropped;
	uint32_t phase_total[16];
	uint64_t bytes;
};

static struct flow up, down;
static struct wire wup, wdown;
static struct { uint64_t due; int fd; size_t len; struct sockaddr_in to; char buf[2000]; } *queue;
static int queue_len;

static enum fec_mode mode_of(const char *s)
{
	return s[0] == 'a' ? FEC_MODE_AUTO : (s[1] == 'n' ? FEC_MODE_ON : FEC_MODE_OFF);
}

static void parse(const char *s, int *out)
{
	int i, last = 0;
	for (i = 0; i < 16; i++) {
		if (*s) {
			last = atoi(s);
			s += strcspn(s, ",");
			if (*s) s++;
		}
		out[i] = last;
	}
}

static void make_config(bool tcp, enum fec_mode mode, const char *ip)
{
	struct in_addr in;
	inet_aton(ip, &in);
#ifdef __APPLE_NETWORK_EXTENSION__
	set_config_params(password, &in, &in6addr_any, tcp);
#else
	config.crypto_passwd = password;
	fill_with_string_md5sum(password, config.crypto_key, CRYPTO_MAX_KEY_SIZE);
	config.crypto_type = get_crypto_type(CRYPTO_DEFAULT_ALGORITHM);
	config.use_tcp = tcp;
	config.local_tun_in = in;
#endif
	config.fec_mode = mode;
	setvbuf(stdout, NULL, _IOLBF, 0);
	signal(SIGPIPE, SIG_IGN);
}

#ifdef __APPLE_NETWORK_EXTENSION__
/* The client in the way of an extension */
static void run_external_client(int tunfd, int port, enum fec_mode mode)
{
	struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
	int s = socket(AF_INET, SOCK_DGRAM, 0), timeout = 1000;
	uint64_t next_keepalive = 0;

	connect(s, (struct sockaddr *)&sa, sizeof(sa));
	enable_client_fec(mode);

	for (;;) {
		struct pollfd p[2] = { { s, POLLIN }, { tunfd, POLLIN } };
		char in[NM_PI_BUFFER_SIZE], out[NM_PI_BUFFER_SIZE];
		struct minivtun_msg *nmsg;
		struct tun_pi pi;
		size_t len;
		ssize_t n;

		if (fec_now_ms() >= next_keepalive) {
			_keepalive_make(out, KEEPALIVE_BUFFER_SIZE, &len);
			send(s, out, len, 0);
			next_keepalive = fec_now_ms() + 3000;
		}
		poll(p, 2, timeout >= 0 ? timeout : 1000);

		if (p[0].revents && (n = recv(s, in, sizeof(in), 0)) > 0) {
			nmsg = _network_data_handler(in, sizeof(in), n, out, sizeof(out), &pi);
			do {
				if (nmsg && nmsg->hdr.opcode == MINIVTUN_MSG_IPDATA) {
					size_t dlen = ntohs(nmsg->ipdata.ip_dlen);
					memcpy(in, &pi, sizeof(pi));
					memcpy(in + sizeof(pi), nmsg->ipdata.data, dlen);
					send(tunfd, in, sizeof(pi) + dlen, 0);
				}
			} while ((nmsg = _network_next_rebuilt(out, sizeof(out), &pi)) != NULL);
		}
		if (p[1].revents && (n = recv(tunfd, in, sizeof(in), 0)) > (ssize_t)sizeof(pi)) {
			_tunnel_data_handler(in + sizeof(pi), n - sizeof(pi), ETH_P_IP, out, sizeof(out), &len);
			send(s, out, len, 0);
		}
		while (_tunnel_next_parity(out, sizeof(out), &len))
			send(s, out, len, 0);
		timeout = _tunnel_parity_timeout();
	}
}
#endif

static size_t length_of(uint32_t seq)
{
	return seq % 4 == 0 ? 60 : 200 + (seq * 7919u) % 1100;
}

static void flow_send(struct flow *f, int phase)
{
	char buf[2000];
	uint32_t seq = f->sent;
	size_t len = length_of(seq), i;
	uint8_t *ip = (uint8_t *)buf + sizeof(struct tun_pi);

	if (seq >= SEQ_MAX)
		return;
	set_pi_with_ether_proto((struct tun_pi *)buf, ETH_P_IP);
	for (i = 0; i < len; i++)
		ip[i] = (uint8_t)(seq * 31 + i);
	ip[0] = 0x45;
	memcpy(ip + 12, &f->src, 4);
	memcpy(ip + 16, &f->dst, 4);
	memcpy(ip + 20, &seq, 4);
	f->sent++;
	f->phase_of[seq] = (uint8_t)phase;
	f->phase_sent[phase]++;
	/* Don't block if the other process has died. */
	send(f->in, buf, sizeof(struct tun_pi) + len, MSG_DONTWAIT);
}

static void flow_receive(struct flow *f)
{
	char buf[4000];
	ssize_t n;

	while ((n = recv(f->out, buf, sizeof(buf), MSG_DONTWAIT)) > 0) {
		uint8_t *ip = (uint8_t *)buf + sizeof(struct tun_pi);
		size_t len = n - sizeof(struct tun_pi), i;
		uint32_t seq;

		memcpy(&seq, ip + 20, 4);
		if (seq >= f->sent || len != length_of(seq)) {
			f->bad++;
			continue;
		}
		for (i = 24; i < len; i++)
			if (ip[i] != (uint8_t)(seq * 31 + i))
				break;
		if (i < len) {
			f->bad++;
		} else if (f->seen[seq]) {
			f->dup++;
		} else {
			f->seen[seq] = 1;
			f->got++;
			f->phase_got[f->phase_of[seq]]++;
		}
	}
}

static void proxy(int from, int to, const struct sockaddr_in *dst, struct sockaddr_in *src, struct wire *w,
		int phase, int jitter, uint64_t now)
{
	struct sockaddr_in sa;
	socklen_t salen = sizeof(sa);
	char buf[2000];
	ssize_t n;

	while ((n = recvfrom(from, buf, sizeof(buf), MSG_DONTWAIT, (struct sockaddr *)&sa, &salen)) > 0) {
		if (src)
			*src = sa;
		w->total++;
		w->bytes += n;
		w->phase_total[phase]++;
		if (w->police && w->tokens < 1) {
			w->dropped++;
			continue;
		}
		w->tokens -= 1;
		if (rand() % 1000 < w->losses[phase] * 10) {
			w->dropped++;
			continue;
		}
		if (dst->sin_port == 0 || queue_len == QUEUE_MAX)
			continue;
		queue[queue_len].due = now + 10 + (jitter ? rand() % jitter : 0);
		queue[queue_len].fd = to;
		queue[queue_len].len = n;
		queue[queue_len].to = *dst;
		memcpy(queue[queue_len++].buf, buf, n);
	}
}

static void result(const char *name, struct flow *f, struct wire *w, int phases)
{
	int i;
	printf("%s: sent %u, delivered %u, duplicated %u, corrupted %u; wire: %u datagrams, %.1f%% dropped\n",
		name, f->sent, f->got, f->dup, f->bad, w->total, w->total ? 100.0 * w->dropped / w->total : 0);
	for (i = 0; i < phases; i++)
		printf("   phase %d: wire loss %d%%, lost inside the tunnel %.2f%%, extra datagrams %.0f%%\n", i, w->losses[i],
			100.0 - 100.0 * f->phase_got[i] / f->phase_sent[i],
			w->phase_total[i] ? 100.0 * w->phase_total[i] / f->phase_sent[i] - 100 : 0);
}

int main(int argc, char *argv[])
{
	int port, pps, jitter, phases = 1, i, keep, front, back, ct[2], st[2], size = 1 << 20;
	bool tcp;
	pid_t server, client;
	struct sockaddr_in sa, server_sa, client_sa;
	uint64_t start, now, last, end;
	double due = 0;
	char addr[40];
	const char *p;

	if (argc < 9)
		return 2;
	port = atoi(argv[1]);
	tcp = strchr(argv[2], 'T') != NULL;
	pps = atoi(argv[4]);
	jitter = atoi(argv[5]);
	wup.police = atoi(argv[6]);
	parse(argv[7], wup.losses);
	parse(argv[8], wdown.losses);
	for (p = argv[7]; *p; p++)
		phases += *p == ',';

	srand(port);
	queue = calloc(QUEUE_MAX, sizeof(*queue));
	socketpair(AF_UNIX, SOCK_DGRAM, 0, ct);
	socketpair(AF_UNIX, SOCK_DGRAM, 0, st);
	for (i = 0; i < 2; i++) {
		setsockopt(ct[i], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
		setsockopt(ct[i], SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
		setsockopt(st[i], SOL_SOCKET, SO_SNDBUF, &size, sizeof(size));
		setsockopt(st[i], SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
	}

	if ((server = fork()) == 0) {
		make_config(false, mode_of(argv[3]), "10.9.0.1");
		snprintf(addr, sizeof(addr), "127.0.0.1:%d", port);
		exit(run_server(st[1], addr));
	}
	usleep(300000);
	if ((client = fork()) == 0) {
		make_config(tcp, mode_of(argv[2]), "10.9.0.2");
		snprintf(addr, sizeof(addr), "127.0.0.1:%d", tcp ? port : port + 1);
#ifdef __APPLE_NETWORK_EXTENSION__
		run_external_client(ct[1], port + 1, mode_of(argv[2]));
#else
		usleep(200000);
		exit(run_client(ct[1], addr));
#endif
	}

	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	sa.sin_port = htons(port + 1);
	server_sa = sa;
	server_sa.sin_port = htons(port);
	memset(&client_sa, 0, sizeof(client_sa));
	front = socket(AF_INET, SOCK_DGRAM, 0);
	back = socket(AF_INET, SOCK_DGRAM, 0);
	setsockopt(front, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
	setsockopt(back, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size));
	if (bind(front, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
		perror("bind");
		return 1;
	}

	up.in = ct[0]; up.out = st[0];
	down.in = st[0]; down.out = ct[0];
	up.src = down.dst = inet_addr("10.9.0.2");
	up.dst = down.src = inet_addr("10.9.0.1");

	last = start = fec_now_ms() + 1500;
	end = start + (uint64_t)phases * PHASE_MS;
	while ((now = fec_now_ms()) < end + 1500) {
		struct pollfd pfd[4] = { { front, POLLIN }, { back, POLLIN }, { ct[0], POLLIN }, { st[0], POLLIN } };
		int phase = now < start ? 0 : (int)((now - start) / PHASE_MS);

		if (phase >= phases)
			phase = phases - 1;
		if (now > last) {
			wup.tokens = min_of(wup.tokens + (now - last) * wup.police / 1000.0, 20);
			if (now < end)
				for (due += (now - last) * pps / 1000.0; due >= 1; due -= 1) {
					flow_send(&up, phase);
					flow_send(&down, phase);
				}
			last = now;
		}
		proxy(front, back, &server_sa, &client_sa, &wup, phase, jitter, now);
		proxy(back, front, &client_sa, NULL, &wdown, phase, jitter, now);
		for (i = 0, keep = 0; i < queue_len; i++) {
			if (queue[i].due <= now)
				sendto(queue[i].fd, queue[i].buf, queue[i].len, 0, (struct sockaddr *)&queue[i].to, sizeof(sa));
			else if (keep++ != i)
				queue[keep - 1] = queue[i];
		}
		queue_len = keep;
		flow_receive(&up);
		flow_receive(&down);
		poll(pfd, 4, 1);
	}

	for (i = 0; i < 2; i++) {
		int status;
		pid_t pid = i ? client : server;
		if (waitpid(pid, &status, WNOHANG) == 0) {
			kill(pid, SIGTERM);
			waitpid(pid, &status, 0);
		} else {
			printf("*** The %s died, status 0x%x\n", i ? "client" : "server", status);
		}
	}
	fflush(stdout);
	result("client -> server", &up, &wup, phases);
	result("server -> client", &down, &wdown, phases);
	return up.bad || down.bad || up.dup || down.dup;
}
