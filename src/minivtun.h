/*
 * Copyright (c) 2015 Justin Liu
 * Author: Justin Liu <rssnsj@gmail.com>
 * https://github.com/rssnsj/minivtun
 */

#ifndef __MINIVTUN_H
#define __MINIVTUN_H

#include "library.h"
#include "link_stats.h"
#include "fec.h"

#include <assert.h>
#include <net/if.h>

extern struct minivtun_config config;

struct minivtun_config {
	unsigned reconnect_timeo;
	unsigned keepalive_timeo;
	char devname[40];
	unsigned tun_mtu;
	char *crypto_passwd;
	const char *pid_file;
	bool in_background;
	bool wait_dns;

	char crypto_key[CRYPTO_MAX_KEY_SIZE];
	const void *crypto_type;
	struct in_addr local_tun_in;
	struct in6_addr local_tun_in6;

	int send_all_traffic;
	char bind_to_addr[64];
	char bind_if[IFNAMSIZ];

    // v2: using tcp instead of udp
    bool use_tcp;

    // UDP only. Whether to protect the packets we send with FEC. See fec.h
    enum fec_mode fec_mode;
};

enum {
	MINIVTUN_MSG_KEEPALIVE,
	MINIVTUN_MSG_IPDATA,
	MINIVTUN_MSG_DISCONNECT,
	MINIVTUN_MSG_FEC_PARITY, /* Never sent to a peer which hasn't announced FEC_F_CAPABLE */
};

#define NM_PI_BUFFER_SIZE  ((1024 * 8) + CRYPTO_MAX_KEY_SIZE)

// NOTE: A 32 bytes (potential) IV will be prepend to encrypted minivtun_msg on the wire.
struct minivtun_msg {

	struct {
		__u8 opcode;
        union {
		      __u8 rsv[15];    
		      struct fec_hdr fec; /* UDP only */
        };
		__u8 auth_key[16];
	}  __attribute__((packed)) hdr;

	union {
		struct {
			__be16 proto;   /* ETH_P_IP or ETH_P_IPV6 */ /* in network byte order! */
			__be16 ip_dlen; /* Total length of IP/IPv6 data */ 
			char data[NM_PI_BUFFER_SIZE];
		} __attribute__((packed)) ipdata;

		struct {
			struct in_addr loc_tun_in;
			struct in6_addr loc_tun_in6;    
			struct link_report report; /* For measuring the packet loss, see link_stats.h */
		} __attribute__((packed)) keepalive;

		/* FEC parity of the ipdata part of several messages, padding excluded */
		char parity[FEC_MAX_SYMBOL];
	};

} __attribute__((packed));

#define MINIVTUN_MSG_BASIC_HLEN  (sizeof(((struct minivtun_msg *)0)->hdr))
#define MINIVTUN_MSG_IPDATA_OFFSET  (offsetof(struct minivtun_msg, ipdata.data))

// The part of an IPDATA message protected by FEC: proto, ip_dlen and the IP packet
#define MINIVTUN_MSG_SYMBOL_LEN(ip_dlen)  (MINIVTUN_MSG_IPDATA_OFFSET - MINIVTUN_MSG_BASIC_HLEN + (ip_dlen))

_Static_assert(MINIVTUN_MSG_BASIC_HLEN == 32, "Unexpected header size");
_Static_assert(CRYPTO_MAX_KEY_SIZE + MINIVTUN_MSG_BASIC_HLEN + FEC_MAX_SYMBOL <= NM_PI_BUFFER_SIZE, 
               "FEC_MAX_SYMBOL is too large");

// Make a parity message. The returned @param out_data_len is 0 if failed.
void fec_parity_to_netmsg(const struct fec_parity * parity, void * out, size_t out_buffer_len, size_t * out_data_len);

// Check a rebuilt ipdata part, which @param symbol points to. Return the length of the IP packet in it, 0 if invalid.
size_t fec_check_rebuilt(const void * symbol, size_t symbol_len);

#define enabled_encryption()  (config.crypto_passwd[0])

// Convert data to what would be sent out to the transport
//
// @param in. The input buffer
// @param in_buffer_len. The whole input buffer langth, >= data len
// @param in_data_len. The input data len <= in_buffer_len
// @param out. The out buffer
// @param out_buffer_len. The whole output buffer length. 
// @param out_data_len. The data length in output buffer. <= out_buffer_len. This ths the output param.
//
// The returned @param out and @param out_data_len contains the IV in the head.
void local_to_netmsg(bool enabled_encryption, const char * crypto_key, const void * crypto_type, void *in, size_t in_buffer_len, size_t in_data_len, 
                     void *out, size_t out_buffer_len, size_t *out_data_len);

// The input data @param in include pretended IV
// The output @param out and @param out_data_len didn't include IV.
void netmsg_to_local(bool enabled_encryption, const char * crypto_key, const void * crypto_type, void *in, size_t in_buffer_len, size_t in_data_len, 
                     void *out, size_t out_buffer_len, size_t *out_data_len);

int run_client(int tunfd, const char *peer_addr_pair);
int run_server(int tunfd, const char *loc_addr_pair);
int vt_route_add(struct in_addr *network, unsigned prefix, struct in_addr *gateway);

#if DEBUG
static inline void dump_nmsg(struct minivtun_msg * nmsg, size_t nmsg_len)
{
	int i;

    // Check length
    if ( nmsg_len < sizeof(nmsg->hdr) ) {
        printf("Invalid: nmsg_len %zu < sizeof header %zu\n", nmsg_len, sizeof(nmsg->hdr));
        return;
    } 

	printf("nmsg_len = %zu. nmsg.hdr: opcode = 0x%x(%s), rsv = 0x%x, 0x%x, 0x%x, auth_key = ", 
	       nmsg_len, nmsg->hdr.opcode, 
		   nmsg->hdr.opcode == MINIVTUN_MSG_IPDATA ? "IPDATA" : (nmsg->hdr.opcode == MINIVTUN_MSG_KEEPALIVE ? "Keepalive" : 
		   (nmsg->hdr.opcode == MINIVTUN_MSG_FEC_PARITY ? "FEC parity" : "Unknown")), 
		   nmsg->hdr.rsv[0], nmsg->hdr.rsv[1], nmsg->hdr.rsv[2]);

	for ( i = 0; i < sizeof(nmsg->hdr.auth_key); i++ )
	    printf("0x%02x, ", nmsg->hdr.auth_key[i]);
	printf("\n");

    if ( nmsg->hdr.opcode == MINIVTUN_MSG_KEEPALIVE ) {

       // Check length again
       if ( nmsg_len < MINIVTUN_MSG_BASIC_HLEN + sizeof(nmsg->keepalive) ) {
          printf("Invalid. keepalive packet but len %zu < hdr + sizeof(keepalive)\n", nmsg_len);
          return;
       }

	   char in_addr_string[256];
	   char in6_addr_string[256];

	   inet_ntop(AF_INET, &(nmsg->keepalive.loc_tun_in), in_addr_string, 256);
	   inet_ntop(AF_INET6, &(nmsg->keepalive.loc_tun_in6), in6_addr_string, 256);
	   
	   printf("nmsg.keepalive: in %s, in6: %s\n", in_addr_string, in6_addr_string);
	   printf("nmsg.keepalive.report: epoch 0x%x, tx %u, echo epoch 0x%x, echo tx %u, echo rx %u\n",
	          ntohl(nmsg->keepalive.report.epoch), ntohl(nmsg->keepalive.report.tx_count),
	          ntohl(nmsg->keepalive.report.echo_epoch), ntohl(nmsg->keepalive.report.echo_tx),
	          ntohl(nmsg->keepalive.report.echo_rx));

	}

	if ( nmsg->hdr.opcode == MINIVTUN_MSG_IPDATA ) {

       // Check length
       if ( nmsg_len < MINIVTUN_MSG_IPDATA_OFFSET ) {
          printf("Invalid. Only %zu left for ipdata fields\n", nmsg_len);
          return;
       }

       // Check ip_dlen
       if ( ntohs(nmsg->ipdata.ip_dlen) > nmsg_len - MINIVTUN_MSG_IPDATA_OFFSET ) {
          printf("Invalid: ip_dlen is %u but only %zu left\n", ntohs(nmsg->ipdata.ip_dlen), nmsg_len - MINIVTUN_MSG_IPDATA_OFFSET);
          return;
       }

	   printf("nmsg.ipdata: proto = 0x%x(0x%x), ip_dlen = %d(%d), data = ", 
	          nmsg->ipdata.proto, ntohs(nmsg->ipdata.proto), nmsg->ipdata.ip_dlen, ntohs(nmsg->ipdata.ip_dlen));

	   for ( i = 0; i < ntohs(nmsg->ipdata.ip_dlen); i++ )
	       printf("0x%02x, ", nmsg->ipdata.data[i]);
	   printf("\n");

	}
}

#endif // DEBUG


struct minivtun_msg * _network_data_handler(char * data_buffer, size_t data_buffer_len, size_t data_len, 
                                            void * out_buffer, size_t out_buffer_len, struct tun_pi * ppi);

void _tunnel_data_handler(void * data_buffer, size_t data_len, uint16_t proto, void * out_data, 
                          size_t out_buffer_len, size_t * out_dlen);

// Large enough for an encrypted keepalive packet, IV included. The out_msg passed to _keepalive_make()
// must have this size at least.
#define KEEPALIVE_BUFFER_SIZE  (128)
_Static_assert(CRYPTO_MAX_KEY_SIZE + (MINIVTUN_MSG_BASIC_HLEN + sizeof(((struct minivtun_msg *)0)->keepalive) + 
               CRYPTO_MAX_BLOCK_SIZE - 1) / CRYPTO_MAX_BLOCK_SIZE * CRYPTO_MAX_BLOCK_SIZE <= KEEPALIVE_BUFFER_SIZE, 
               "KEEPALIVE_BUFFER_SIZE is too small");

void _keepalive_make(void * out_msg, size_t out_buffer_len, size_t * out_data_len);

void set_config_params(const char * crypto_key, const struct in_addr * local_tun_ip,
                       const struct in6_addr * local_tun_ip6, bool use_tcp);

// Get a copy of the client's current packet loss statistics. In @param stats, 'out' is the loss from the client
// to the server and 'in' is the reverse, both in 1/1000 and -1 if unknown yet. link_stats_max_loss() and 
// loss_meter_str() in link_stats.h can be used on it.
//
// Return false if there are no statistics: TCP is used, or no keepalive packet has been made yet. All the losses 
// in @param stats are -1 then.
//
// NOTICE: There is no lock inside. Call it in the same thread or queue as _network_data_handler(), 
// _tunnel_data_handler() and _keepalive_make().
bool get_link_stats(struct link_stats * stats);

// Forget the client's packet loss statistics and FEC state. set_config_params() calls it, since they belong to the 
// previous connection. Same NOTICE as above.
void clear_link_stats(void);

// FEC for external clients like Apple extensions, UDP only. Nothing changes for an app which doesn't call 
// enable_client_fec(): the server isn't told that the client is able to decode FEC, so it never sends parity.
//
// An app which calls it, before the first _keepalive_make(), has to:
//
// 1. After EACH _network_data_handler(), even if it returned NULL, call _network_next_rebuilt() until it returns
//    NULL, and write the packets to the tunnel like the ones from _network_data_handler(). (NULL is normal with FEC: 
//    parity packets and late duplicates have nothing to deliver.)
//
// 2. After sending the output of _tunnel_data_handler(), call _tunnel_next_parity() until it returns false, and send
//    each output to the server. Then, if _tunnel_parity_timeout() isn't negative, do the same again after that many 
//    milliseconds.
//
// The enabled state is kept by clear_link_stats() and set_config_params(). Same NOTICE as get_link_stats().
//
// @param mode. For the packets sent by the client. The server decides on its own for its packets.
void enable_client_fec(enum fec_mode mode);

// Get the next rebuilt packet. @param out_buffer must have NM_PI_BUFFER_SIZE bytes at least.
struct minivtun_msg * _network_next_rebuilt(void * out_buffer, size_t out_buffer_len, struct tun_pi * ppi);

// Get the next encrypted parity packet. @param out_data must have NM_PI_BUFFER_SIZE bytes at least.
bool _tunnel_next_parity(void * out_data, size_t out_buffer_len, size_t * out_dlen);

int _tunnel_parity_timeout(void);


#endif /* __MINIVTUN_H */

