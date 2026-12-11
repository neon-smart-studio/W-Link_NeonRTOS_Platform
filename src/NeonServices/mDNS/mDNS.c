/**
 * @file
 * MDNS responder implementation
 *
 * @defgroup mdns MDNS
 * @ingroup apps
 *
 * RFC 6762 - Multicast DNS\n
 * RFC 6763 - DNS-Based Service Discovery\n
 * 
 * @verbinclude mdns.txt
 * 
 * Remaining limitations:
 * - Probing, conflict detection/defense and goodbye announcements.
 * - Source on-link verification for IPv6 direct unicast queries.
 * - Timer-based multicast response delay/rate limiting, QU recency tracking.
 * - Direct unicast detection requires optional IPv4 IP_PKTINFO support.
 * - Socket IPv6 hop-limit options depend on the lwIP port.
 * - Network settings are polled; changes are automatically reannounced.
 * - Multi-packet known-answer suppression and individual AAAA suppression.
 * - Additional RRs may be omitted when full; clients can query them separately.
 * - This is a responder, not an active DNS-SD browser.
 */

/*
 * Copyright (c) 2015 Verisure Innovation AB
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without modification,
 * are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice,
 *    this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 * 3. The name of the author may not be used to endorse or promote products
 *    derived from this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR IMPLIED
 * WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT
 * SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT
 * OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING
 * IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY
 * OF SUCH DAMAGE.
 *
 * This file is part of the lwIP TCP/IP stack.
 *
 * Author: Erik Ekman <erik@kryo.se>
 *
 */

#include <string.h>
#include <stdbool.h>
#include <stdint.h>

#include "lwip/netif.h"
#include "lwip/ip_addr.h"
#include "lwip/def.h"
#include "lwip/err.h"
#include "lwip/sys.h"
#include "lwip/tcpip.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "NeonRTOS.h"
#include "mDNS.h"

#if NO_SYS || !LWIP_SOCKET || !LWIP_UDP
#error "MDNS task requires NO_SYS=0, LWIP_SOCKET=1 and LWIP_UDP=1"
#endif
#if !LWIP_IPV4 && !LWIP_IPV6
#error "MDNS requires IPv4 or IPv6"
#endif
#if LWIP_IPV4 && !LWIP_IGMP
#error "MDNS IPv4 requires LWIP_IGMP=1"
#endif
#if LWIP_IPV6 && !LWIP_IPV6_MLD
#error "MDNS IPv6 requires LWIP_IPV6_MLD=1"
#endif
#if LWIP_IPV6 && LWIP_IPV6_NUM_ADDRESSES > 32
#error "MDNS supports at most 32 IPv6 addresses per netif"
#endif

#if LWIP_IPV6
#if defined(IPV6_JOIN_GROUP)
#define MDNS_IPV6_JOIN_OPT IPV6_JOIN_GROUP
#elif defined(IPV6_ADD_MEMBERSHIP)
#define MDNS_IPV6_JOIN_OPT IPV6_ADD_MEMBERSHIP
#else
#error "This lwIP port lacks IPv6 multicast socket membership support"
#endif
#endif

#ifndef MDNS_TASK_STACK_SIZE
#define MDNS_TASK_STACK_SIZE 2048
#endif
#ifndef MDNS_TASK_PRIORITY
#define MDNS_TASK_PRIORITY 2
#endif
#ifndef MDNS_RX_PACKET_SIZE
#define MDNS_RX_PACKET_SIZE 2048
#endif
#if MDNS_RX_PACKET_SIZE < 512 || MDNS_RX_PACKET_SIZE > 9000
#error "MDNS_RX_PACKET_SIZE must be between 512 and 9000"
#endif
#ifndef MDNS_POLL_MS
#define MDNS_POLL_MS 200
#endif
#ifndef MDNS_NETIF_POLL_MS
#define MDNS_NETIF_POLL_MS 500
#endif
#ifndef MDNS_STOP_TIMEOUT_MS
#define MDNS_STOP_TIMEOUT_MS 5000
#endif

/* Older lwIP versions always provided select(); newer ones can disable it.
 * Fall back to a bounded recv timeout if the user disabled Socket select. */
#if defined(LWIP_SOCKET_SELECT) && !LWIP_SOCKET_SELECT
#define MDNS_USE_SELECT 0
#if !LWIP_SO_RCVTIMEO
#error "Enable LWIP_SOCKET_SELECT or LWIP_SO_RCVTIMEO for the MDNS task"
#endif
#else
#define MDNS_USE_SELECT 1
#endif
#if MDNS_USE_SELECT && defined(MSG_DONTWAIT)
#define MDNS_RECV_FLAGS MSG_DONTWAIT
#else
#define MDNS_RECV_FLAGS 0
#endif
#if MDNS_POLL_MS == 0 || MDNS_NETIF_POLL_MS == 0 || MDNS_STOP_TIMEOUT_MS == 0
#error "MDNS polling and shutdown timeouts must be positive"
#endif

/* IP_PKTINFO is optional in lwIP. With older recvfrom-only ports, QU and
 * legacy-unicast requests are supported but the query's destination is unknown. */
#if LWIP_IPV4 && LWIP_NETBUF_RECVINFO && defined(IP_PKTINFO) && defined(CMSG_FIRSTHDR) && defined(CMSG_NXTHDR) && defined(CMSG_SPACE) && defined(CMSG_LEN)
#define MDNS_HAVE_IPV4_PKTINFO 1
#else
#define MDNS_HAVE_IPV4_PKTINFO 0
#endif

#define MDNS_PORT 5353
#define MDNS_TTL  255

/* DNS wire constants are local to this responder. Some lwIP releases
 * expose them only in lwip/prot/dns.h; others hide them when LWIP_DNS=0.
 * Do not depend on an optional unicast DNS resolver or its private headers. */
#define MDNS_DNS_HEADER_SIZE 12U

#define MDNS_RRTYPE_A       1U
#define MDNS_RRTYPE_PTR     12U
#define MDNS_RRTYPE_TXT     16U
#define MDNS_RRTYPE_AAAA    28U
#define MDNS_RRTYPE_SRV     33U
#define MDNS_RRTYPE_ANY     255U
#define MDNS_RRCLASS_IN     1U
#define MDNS_RRCLASS_ANY    255U

#define MDNS_FLAG1_RESPONSE      0x80U
#define MDNS_FLAG1_OPCODE_MASK   0x78U
#define MDNS_FLAG1_AUTHORITATIVE 0x04U
#define MDNS_FLAG1_TRUNCATED     0x02U

/* RFC 1035 header offsets; explicit byte access avoids alignment, structure
 * packing and endianness differences between MCU toolchains. */
#define MDNS_HDR_ID      0U
#define MDNS_HDR_FLAGS1  2U
#define MDNS_HDR_QDCOUNT 4U
#define MDNS_HDR_ANCOUNT 6U
#define MDNS_HDR_NSCOUNT 8U
#define MDNS_HDR_ARCOUNT 10U

static u16_t
mdns_get_u16(const u8_t *p)
{
  return (u16_t)(((u16_t)p[0] << 8) | p[1]);
}

static void
mdns_put_u16(u8_t *p, u16_t value)
{
  p[0] = (u8_t)(value >> 8);
  p[1] = (u8_t)value;
}


/* Stored offsets to beginning of domain names
 * Used for compression.
 */
#define NUM_DOMAIN_OFFSETS 10
#define DOMAIN_JUMP_SIZE 2
#define DOMAIN_JUMP 0xc000

/* Shared API state is protected by one NeonRTOS lock object. The task alone owns sockets
 * and touches the network/receive/transmit buffers. */
static NeonRTOS_LockObj_t mdns_mutex;
static bool mdns_mutex_created;

/* Preserve the blocking mutex contract; do not enter a protected region
 * unless NeonRTOS confirms that the lock was acquired. */
static void
mdns_lock(void)
{
  while (NeonRTOS_LockObjLock(&mdns_mutex, NEONRT_WAIT_FOREVER) != NeonRTOS_OK) {
    NeonRTOS_Sleep(1);
  }
}

static bool mdns_running;
static bool mdns_stopping;
static bool mdns_ready;
static bool mdns_notify_pending;
static struct mdns_host *mdns_active_host;
#ifndef MDNS_DEFAULT_HOST_TTL
#define MDNS_DEFAULT_HOST_TTL 120U
#endif
#if MDNS_DEFAULT_HOST_TTL == 0
#error "MDNS_DEFAULT_HOST_TTL must be greater than 0"
#endif
static char mdns_config_hostname[MDNS_LABEL_MAXLEN + 1];
static u32_t mdns_config_ttl = MDNS_DEFAULT_HOST_TTL;

/* Immutable-in-use snapshot, obtained on the TCPIP core solely to read
 * default interface data. Never dereference the actual netif in the task. */
struct mdns_interface {
  const struct netif *identity;
  u8_t index;
  u8_t up;
  u8_t hwaddr_len;
  u8_t hwaddr[16];
  char hostname[MDNS_LABEL_MAXLEN + 1];
#if LWIP_IPV4
  ip4_addr_t ip4;
  ip4_addr_t mask4;
#endif
#if LWIP_IPV6
  ip6_addr_t ip6[LWIP_IPV6_NUM_ADDRESSES];
  u8_t ip6_state[LWIP_IPV6_NUM_ADDRESSES];
#endif
};
static struct mdns_interface mdns_iface;
#define NETIF_TO_HOST(netif) (((netif) == &mdns_iface) ? mdns_active_host : NULL)
#define MDNS_IP4_ADDR(n) (&(n)->ip4)
#define MDNS_IP6_ADDR(n,i) (&(n)->ip6[i])
#define MDNS_IP6_STATE(n,i) ((n)->ip6_state[i])

#define TOPDOMAIN_LOCAL "local"

#define REVERSE_PTR_TOPDOMAIN "arpa"
#define REVERSE_PTR_V4_DOMAIN "in-addr"
#define REVERSE_PTR_V6_DOMAIN "ip6"

#define SRV_PRIORITY 0
#define SRV_WEIGHT   0

/* Payload size allocated for each outgoing UDP packet */
#ifndef MDNS_OUTPACKET_SIZE
#define MDNS_OUTPACKET_SIZE 1400
#endif
#if MDNS_OUTPACKET_SIZE < 512 || MDNS_OUTPACKET_SIZE > 1400
#error "MDNS_OUTPACKET_SIZE must be between 512 and 1400"
#endif
#define MDNS_LEGACY_PACKET_SIZE 512
#define MDNS_DOMAIN_MAXLEN 256
#define MDNS_WIRE_NAME_MAXLEN 255
#define MDNS_READNAME_ERROR 0xffffU

struct mdns_buffer {
  u8_t *data;
  u16_t len;  /* RX length or writable TX capacity */
};
static struct mdns_buffer mdns_tx;
static u8_t *mdns_rx_data;

static u8_t mdns_buffer_get_at(const struct mdns_buffer *b, u16_t off)
{
  return (off < b->len) ? b->data[off] : 0;
}
static u16_t mdns_buffer_copy(const struct mdns_buffer *b, void *dest, u16_t len, u16_t off)
{
  if (off > b->len) return 0;
  len = LWIP_MIN(len, b->len - off);
  if (len) memcpy(dest, b->data + off, len);
  return len;
}
static err_t mdns_buffer_write(struct mdns_buffer *b, const void *src, u16_t len, u16_t off)
{
  if ((u32_t)off + len > b->len) return ERR_MEM;
  if (len) memcpy(b->data + off, src, len);
  return ERR_OK;
}
static int mdns_buffer_cmp(const struct mdns_buffer *b, u16_t off, const void *src, u16_t len)
{
  if ((u32_t)off + len > b->len) return 1;
  return memcmp(b->data + off, src, len);
}
static struct mdns_buffer *mdns_buffer_begin(u16_t capacity)
{
  if (!mdns_tx.data || capacity > MDNS_OUTPACKET_SIZE) return NULL;
  mdns_tx.len = capacity;
  return &mdns_tx;
}

/* Keep private domain representation independent of upstream mdns.h versions. */
struct mdns_domain {
  u8_t name[MDNS_DOMAIN_MAXLEN];
  u16_t length;
  u8_t skip_compression;
};

/* Lookup from hostname -> IPv4 */
#define REPLY_HOST_A            0x01
/* Lookup from IPv4/v6 -> hostname */
#define REPLY_HOST_PTR_V4       0x02
/* Lookup from hostname -> IPv6 */
#define REPLY_HOST_AAAA         0x04
/* Lookup from hostname -> IPv6 */
#define REPLY_HOST_PTR_V6       0x08

/* Lookup for service types */
#define REPLY_SERVICE_TYPE_PTR  0x10
/* Lookup for instances of service */
#define REPLY_SERVICE_NAME_PTR  0x20
/* Lookup for location of service instance */
#define REPLY_SERVICE_SRV       0x40
/* Lookup for text info on service instance */
#define REPLY_SERVICE_TXT       0x80

static const char *dnssd_protos[] = {
    "_udp", /* DNSSD_PROTO_UDP */
    "_tcp", /* DNSSD_PROTO_TCP */
};

/** Description of a service */
struct mdns_service {
  /** TXT record to answer with */
  struct mdns_domain txtdata;
  /** Name of service, like 'myweb' */
  char name[MDNS_LABEL_MAXLEN + 1];
  /** Type of service, like '_http' */
  char service[MDNS_LABEL_MAXLEN + 1];
  /** Callback function and userdata
   * to update txtdata buffer */
  service_get_txt_fn_t txt_fn;
  void *txt_userdata;
  /** TTL in seconds of SRV/TXT replies */
  u32_t dns_ttl;
  /** Protocol, TCP or UDP */
  u16_t proto;
  /** Port of the service */
  u16_t port;
};

/** Description of a host/netif */
struct mdns_host {
  /** Hostname */
  char name[MDNS_LABEL_MAXLEN + 1];
  /** Pointer to services */
  struct mdns_service *services[MDNS_MAX_SERVICES];
  /** TTL in seconds of A/AAAA/PTR replies */
  u32_t dns_ttl;
};

/** Information about received packet */
struct mdns_packet {
  /** Sender IP/port */
  struct sockaddr_storage source_addr;
  socklen_t source_len;
  int socket_fd;
  int family;
  u16_t source_port;
  /** If packet was received unicast */
  u16_t recv_unicast;
  /** Netif that received the packet */
  struct mdns_interface *netif;
  /** Packet data */
  struct mdns_buffer *buffer;
  /** Current parsing offset in packet */
  u16_t parse_offset;
  /** Identifier. Used in legacy queries */
  u16_t tx_id;
  /** Number of questions in packet,
   *  read from packet header */
  u16_t questions;
  /** Number of unparsed questions */
  u16_t questions_left;
  /** Number of answers in packet,
   *  (sum of normal, authorative and additional answers)
   *  read from packet header */
  u16_t answers;
  /** Number of unparsed RRs (all sections). */
  u16_t answers_left;
  /** Only the Answer section contains known answers in queries. */
  u16_t known_answers_left;
};

/** Information about outgoing packet */
struct mdns_outpacket {
  /** Netif to send the packet on */
  struct mdns_interface *netif;
  /** Packet data */
  struct mdns_buffer *buffer;
  /** Current write offset in packet */
  u16_t write_offset;
  /** Identifier. Used in legacy queries */
  u16_t tx_id;
  /** Destination IP/port if sent unicast */
  struct sockaddr_storage dest_addr;
  socklen_t dest_len;
  int socket_fd;
  int family;
  u16_t dest_port;
  /** Number of questions written */
  u16_t questions;
  /** Number of normal answers written */
  u16_t answers;
  /** Number of additional answers written */
  u16_t additional;
  /** Offsets for written domain names in packet.
   *  Used for compression */
  u16_t domain_offsets[NUM_DOMAIN_OFFSETS];
  /** If all answers in packet should set cache_flush bit */
  u8_t cache_flush;
  /** If reply should be sent unicast */
  u8_t unicast_reply;
  /** If legacy query. (tx_id needed, and write
   *  question again in reply before answer) */
  u8_t legacy_query;
  u8_t writing_additional;
  u8_t truncated;
  /* Reply bitmask for host information */
  u8_t host_replies;
  /* Bitmask for which reverse IPv6 hosts to answer */
  u32_t host_reverse_v6_replies;
  /* Reply bitmask per service */
  u8_t serv_replies[MDNS_MAX_SERVICES];
};

/** Domain, type and class.
 *  Shared between questions and answers */
struct mdns_rr_info {
  struct mdns_domain domain;
  u16_t type;
  u16_t klass;
};

struct mdns_question {
  struct mdns_rr_info info;
  /** unicast reply requested */
  u16_t unicast;
};

struct mdns_answer {
  struct mdns_rr_info info;
  /** cache flush command bit */
  u16_t cache_flush;
  /* Validity time in seconds */
  u32_t ttl;
  /** Length of variable answer */
  u16_t rd_length;
  /** Offset of start of variable answer in packet */
  u16_t rd_offset;
};

/**
 * Add a label part to a domain
 * @param domain The domain to add a label to
 * @param label The label to add, like &lt;hostname&gt;, 'local', 'com' or ''
 * @param len The length of the label
 * @return ERR_OK on success, an err_t otherwise if label too long
 */
err_t
mdns_domain_add_label(struct mdns_domain *domain, const char *label, u8_t len)
{
  if (!domain || (len && !label) || len > MDNS_LABEL_MAXLEN ||
      (u32_t)domain->length + 1U + len + (len != 0) > MDNS_WIRE_NAME_MAXLEN) {
    return ERR_VAL;
  }
  domain->name[domain->length++] = len;
  if (len) {
    memcpy(&domain->name[domain->length], label, len);
    domain->length += len;
  }
  return ERR_OK;
}

/* Follow only backward compression pointers and preserve the original end offset.
 * Bound pointer hops independently of packet length; no recursive stack growth. */
static u16_t
mdns_readname_loop(struct mdns_buffer *p, u16_t offset, struct mdns_domain *domain)
{
  u16_t end = MDNS_READNAME_ERROR;
  unsigned hops = 0;
  if (!p || offset < MDNS_DNS_HEADER_SIZE) {
    return MDNS_READNAME_ERROR;
  }
  while (offset < p->len) {
    u8_t c = mdns_buffer_get_at(p, offset++);
    if ((c & 0xc0) == 0xc0) {
      u16_t pointer_pos = offset - 1;
      u16_t target;
      if (offset >= p->len || ++hops > 128) {
        return MDNS_READNAME_ERROR;
      }
      target = (u16_t)(((c & 0x3f) << 8) | mdns_buffer_get_at(p, offset++));
      if (target < MDNS_DNS_HEADER_SIZE || target >= pointer_pos) {
        return MDNS_READNAME_ERROR;
      }
      if (end == MDNS_READNAME_ERROR) {
        end = offset;
      }
      offset = target;
      continue;
    }
    if (c > MDNS_LABEL_MAXLEN ||
        (u32_t)offset + c > p->len ||
        (u32_t)domain->length + 1U + c + (c != 0) > MDNS_WIRE_NAME_MAXLEN) {
      return MDNS_READNAME_ERROR;
    }
    domain->name[domain->length++] = c;
    if (!c) {
      return end == MDNS_READNAME_ERROR ? offset : end;
    }
    if (mdns_buffer_copy(p, &domain->name[domain->length], c, offset) != c) {
      return MDNS_READNAME_ERROR;
    }
    domain->length += c;
    offset += c;
  }
  return MDNS_READNAME_ERROR;
}

/**
 * Read possibly compressed domain name from packet buffer
 * @param p The packet
 * @param offset start position of domain name in packet
 * @param domain The domain name destination
 * @return The new offset after the domain, or MDNS_READNAME_ERROR
 *         if reading failed
 */
u16_t
mdns_readname(struct mdns_buffer *p, u16_t offset, struct mdns_domain *domain)
{
  if (!domain) {
    return MDNS_READNAME_ERROR;
  }
  memset(domain, 0, sizeof(struct mdns_domain));
  return mdns_readname_loop(p, offset, domain);
}

/**
 * Print domain name to debug output
 * @param domain The domain name
 */
static void
mdns_domain_debug_print(struct mdns_domain *domain)
{
  u8_t *src = domain->name;
  u8_t i;

  while (*src) {
    u8_t label_len = *src;
    src++;
    for (i = 0; i < label_len; i++) {
      LWIP_DEBUGF(MDNS_DEBUG, ("%c", src[i]));
    }
    src += label_len;
    LWIP_DEBUGF(MDNS_DEBUG, ("."));
  }
}

/**
 * Return 1 if contents of domains match (case-insensitive)
 * @param a Domain name to compare 1
 * @param b Domain name to compare 2
 * @return 1 if domains are equal ignoring case, 0 otherwise
 */
int
mdns_domain_eq(struct mdns_domain *a, struct mdns_domain *b)
{
  u16_t pos = 0;
  if (!a || !b || a->length != b->length ||
      a->length == 0 || a->length > MDNS_WIRE_NAME_MAXLEN) {
    return 0;
  }
  while (pos < a->length) {
    u8_t len = a->name[pos];
    u8_t i;
    if (len != b->name[pos++] || len > MDNS_LABEL_MAXLEN ||
        (u32_t)pos + len > a->length) {
      return 0;
    }
    if (!len) {
      return pos == a->length;
    }
    for (i = 0; i < len; i++, pos++) {
      u8_t ca = a->name[pos];
      u8_t cb = b->name[pos];
      if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
      if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
      if (ca != cb) return 0;
    }
  }
  return 0;
}

/**
 * Call user supplied function (MDNS task) to setup TXT data
 * @param service The service to build TXT record for
 */
static void
mdns_prepare_txtdata(struct mdns_service *service)
{
  memset(&service->txtdata, 0, sizeof(struct mdns_domain));
  if (service->txt_fn) {
    service->txt_fn(service, service->txt_userdata);
  }
  /* DNS-SD requires at least one (possibly empty) TXT string. */
  if (service->txtdata.length == 0) {
    service->txtdata.name[0] = 0;
    service->txtdata.length = 1;
  }
}

#if LWIP_IPV4
/**
 * Build domain for reverse lookup of IPv4 address
 * like 12.0.168.192.in-addr.arpa. for 192.168.0.12
 * @param domain Where to write the domain name
 * @param addr Pointer to an IPv4 address to encode
 * @return ERR_OK if domain was written, an err_t otherwise
 */
static err_t
mdns_build_reverse_v4_domain(struct mdns_domain *domain, const ip4_addr_t *addr)
{
  int i;
  err_t res;
  const u8_t *ptr;
  if (!domain || !addr) {
    return ERR_ARG;
  }
  memset(domain, 0, sizeof(struct mdns_domain));
  ptr = (const u8_t *) addr;
  for (i = sizeof(ip4_addr_t) - 1; i >= 0; i--) {
    char buf[4];
    u8_t val = ptr[i];

    lwip_itoa(buf, sizeof(buf), val);
    res = mdns_domain_add_label(domain, buf, (u8_t)strlen(buf));
    LWIP_ERROR("mdns_build_reverse_v4_domain: Failed to add label", (res == ERR_OK), return res);
  }
  res = mdns_domain_add_label(domain, REVERSE_PTR_V4_DOMAIN, (u8_t)(sizeof(REVERSE_PTR_V4_DOMAIN)-1));
  LWIP_ERROR("mdns_build_reverse_v4_domain: Failed to add label", (res == ERR_OK), return res);
  res = mdns_domain_add_label(domain, REVERSE_PTR_TOPDOMAIN, (u8_t)(sizeof(REVERSE_PTR_TOPDOMAIN)-1));
  LWIP_ERROR("mdns_build_reverse_v4_domain: Failed to add label", (res == ERR_OK), return res);
  res = mdns_domain_add_label(domain, NULL, 0);
  LWIP_ERROR("mdns_build_reverse_v4_domain: Failed to add label", (res == ERR_OK), return res);

  return ERR_OK;
}
#endif

#if LWIP_IPV6
/**
 * Build domain for reverse lookup of IP address
 * like b.a.9.8.7.6.5.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.0.8.b.d.0.1.0.0.2.ip6.arpa. for 2001:db8::567:89ab
 * @param domain Where to write the domain name
 * @param addr Pointer to an IPv6 address to encode
 * @return ERR_OK if domain was written, an err_t otherwise
 */
static err_t
mdns_build_reverse_v6_domain(struct mdns_domain *domain, const ip6_addr_t *addr)
{
  int i;
  err_t res;
  const u8_t *ptr;
  if (!domain || !addr) {
    return ERR_ARG;
  }
  memset(domain, 0, sizeof(struct mdns_domain));
  ptr = (const u8_t *) addr;
  for (i = 16 - 1; i >= 0; i--) {
    char buf;
    u8_t byte = ptr[i];
    int j;
    for (j = 0; j < 2; j++) {
      if ((byte & 0x0F) < 0xA) {
        buf = '0' + (byte & 0x0F);
      } else {
        buf = 'a' + (byte & 0x0F) - 0xA;
      }
      res = mdns_domain_add_label(domain, &buf, sizeof(buf));
      LWIP_ERROR("mdns_build_reverse_v6_domain: Failed to add label", (res == ERR_OK), return res);
      byte >>= 4;
    }
  }
  res = mdns_domain_add_label(domain, REVERSE_PTR_V6_DOMAIN, (u8_t)(sizeof(REVERSE_PTR_V6_DOMAIN)-1));
  LWIP_ERROR("mdns_build_reverse_v6_domain: Failed to add label", (res == ERR_OK), return res);
  res = mdns_domain_add_label(domain, REVERSE_PTR_TOPDOMAIN, (u8_t)(sizeof(REVERSE_PTR_TOPDOMAIN)-1));
  LWIP_ERROR("mdns_build_reverse_v6_domain: Failed to add label", (res == ERR_OK), return res);
  res = mdns_domain_add_label(domain, NULL, 0);
  LWIP_ERROR("mdns_build_reverse_v6_domain: Failed to add label", (res == ERR_OK), return res);

  return ERR_OK;
}
#endif

/* Add .local. to domain */
static err_t
mdns_add_dotlocal(struct mdns_domain *domain)
{
  err_t res = mdns_domain_add_label(domain, TOPDOMAIN_LOCAL, (u8_t)(sizeof(TOPDOMAIN_LOCAL)-1));
  LWIP_ERROR("mdns_add_dotlocal: Failed to add label", (res == ERR_OK), return res);
  return mdns_domain_add_label(domain, NULL, 0);
}

/**
 * Build the <hostname>.local. domain name
 * @param domain Where to write the domain name
 * @param mdns TMDNS netif descriptor.
 * @return ERR_OK if domain <hostname>.local. was written, an err_t otherwise
 */
static err_t
mdns_build_host_domain(struct mdns_domain *domain, struct mdns_host *mdns)
{
  err_t res;
  memset(domain, 0, sizeof(struct mdns_domain));
  LWIP_ERROR("mdns_build_host_domain: mdns != NULL", (mdns != NULL), return ERR_VAL);
  res = mdns_domain_add_label(domain, mdns->name, (u8_t)strlen(mdns->name));
  LWIP_ERROR("mdns_build_host_domain: Failed to add label", (res == ERR_OK), return res);
  return mdns_add_dotlocal(domain);
}

/**
 * Build the lookup-all-services special DNS-SD domain name
 * @param domain Where to write the domain name
 * @return ERR_OK if domain _services._dns-sd._udp.local. was written, an err_t otherwise
 */
static err_t
mdns_build_dnssd_domain(struct mdns_domain *domain)
{
  err_t res;
  memset(domain, 0, sizeof(struct mdns_domain));
  res = mdns_domain_add_label(domain, "_services", (u8_t)(sizeof("_services")-1));
  LWIP_ERROR("mdns_build_dnssd_domain: Failed to add label", (res == ERR_OK), return res);
  res = mdns_domain_add_label(domain, "_dns-sd", (u8_t)(sizeof("_dns-sd")-1));
  LWIP_ERROR("mdns_build_dnssd_domain: Failed to add label", (res == ERR_OK), return res);
  res = mdns_domain_add_label(domain, dnssd_protos[DNSSD_PROTO_UDP], (u8_t)strlen(dnssd_protos[DNSSD_PROTO_UDP]));
  LWIP_ERROR("mdns_build_dnssd_domain: Failed to add label", (res == ERR_OK), return res);
  return mdns_add_dotlocal(domain);
}

/**
 * Build domain name for a service
 * @param domain Where to write the domain name
 * @param service The service struct, containing service name, type and protocol
 * @param include_name Whether to include the service name in the domain
 * @return ERR_OK if domain was written. If service name is included,
 *         <name>.<type>.<proto>.local. will be written, otherwise <type>.<proto>.local.
 *         An err_t is returned on error.
 */
static err_t
mdns_build_service_domain(struct mdns_domain *domain, struct mdns_service *service, int include_name)
{
  err_t res;
  memset(domain, 0, sizeof(struct mdns_domain));
  if (include_name) {
    res = mdns_domain_add_label(domain, service->name, (u8_t)strlen(service->name));
    LWIP_ERROR("mdns_build_service_domain: Failed to add label", (res == ERR_OK), return res);
  }
  res = mdns_domain_add_label(domain, service->service, (u8_t)strlen(service->service));
  LWIP_ERROR("mdns_build_service_domain: Failed to add label", (res == ERR_OK), return res);
  res = mdns_domain_add_label(domain, dnssd_protos[service->proto], (u8_t)strlen(dnssd_protos[service->proto]));
  LWIP_ERROR("mdns_build_service_domain: Failed to add label", (res == ERR_OK), return res);
  return mdns_add_dotlocal(domain);
}

/**
 * Check which replies we should send for a host/netif based on question
 * @param netif The network interface that received the question
 * @param rr Domain/type/class from a question
 * @param reverse_v6_reply Bitmask of which IPv6 addresses to send reverse PTRs for
 *                         if reply bit has REPLY_HOST_PTR_V6 set
 * @return Bitmask of which replies to send
 */
static int
check_host(struct mdns_interface *netif, struct mdns_rr_info *rr, u32_t *reverse_v6_reply)
{
  err_t res;
  int replies = 0;
  struct mdns_domain mydomain;

  LWIP_UNUSED_ARG(reverse_v6_reply); /* if ipv6 is disabled */

  if (rr->klass != MDNS_RRCLASS_IN && rr->klass != MDNS_RRCLASS_ANY) {
    /* Invalid class */
    return replies;
  }

  /* Handle PTR for our addresses */
  if (rr->type == MDNS_RRTYPE_PTR || rr->type == MDNS_RRTYPE_ANY) {
#if LWIP_IPV6
    int i;
    for (i = 0; i < LWIP_IPV6_NUM_ADDRESSES; i++) {
      if (ip6_addr_isvalid(MDNS_IP6_STATE(netif, i))) {
        res = mdns_build_reverse_v6_domain(&mydomain, MDNS_IP6_ADDR(netif, i));
        if (res == ERR_OK && mdns_domain_eq(&rr->domain, &mydomain)) {
          replies |= REPLY_HOST_PTR_V6;
          /* Mark which addresses where requested */
          if (reverse_v6_reply) {
            *reverse_v6_reply |= (1UL << i);
          }
        }
      }
    }
#endif
#if LWIP_IPV4
    if (!ip4_addr_isany_val(*MDNS_IP4_ADDR(netif))) {
      res = mdns_build_reverse_v4_domain(&mydomain, MDNS_IP4_ADDR(netif));
      if (res == ERR_OK && mdns_domain_eq(&rr->domain, &mydomain)) {
        replies |= REPLY_HOST_PTR_V4;
      }
    }
#endif
  }

  res = mdns_build_host_domain(&mydomain, NETIF_TO_HOST(netif));
  /* Handle requests for our hostname */
  if (res == ERR_OK && mdns_domain_eq(&rr->domain, &mydomain)) {
    /* TODO return NSEC if unsupported protocol requested */
#if LWIP_IPV4
    if (!ip4_addr_isany_val(*MDNS_IP4_ADDR(netif))
        && (rr->type == MDNS_RRTYPE_A || rr->type == MDNS_RRTYPE_ANY)) {
      replies |= REPLY_HOST_A;
    }
#endif
#if LWIP_IPV6
    if (rr->type == MDNS_RRTYPE_AAAA || rr->type == MDNS_RRTYPE_ANY) {
      replies |= REPLY_HOST_AAAA;
    }
#endif
  }

  return replies;
}

/**
 * Check which replies we should send for a service based on question
 * @param service A registered MDNS service
 * @param rr Domain/type/class from a question
 * @return Bitmask of which replies to send
 */
static int
check_service(struct mdns_service *service, struct mdns_rr_info *rr)
{
  err_t res;
  int replies = 0;
  struct mdns_domain mydomain;

  if (rr->klass != MDNS_RRCLASS_IN && rr->klass != MDNS_RRCLASS_ANY) {
    /* Invalid class */
    return 0;
  }

  res = mdns_build_dnssd_domain(&mydomain);
  if (res == ERR_OK && mdns_domain_eq(&rr->domain, &mydomain) &&
      (rr->type == MDNS_RRTYPE_PTR || rr->type == MDNS_RRTYPE_ANY)) {
    /* Request for all service types */
    replies |= REPLY_SERVICE_TYPE_PTR;
  }

  res = mdns_build_service_domain(&mydomain, service, 0);
  if (res == ERR_OK && mdns_domain_eq(&rr->domain, &mydomain) &&
      (rr->type == MDNS_RRTYPE_PTR || rr->type == MDNS_RRTYPE_ANY)) {
    /* Request for the instance of my service */
    replies |= REPLY_SERVICE_NAME_PTR;
  }

  res = mdns_build_service_domain(&mydomain, service, 1);
  if (res == ERR_OK && mdns_domain_eq(&rr->domain, &mydomain)) {
    /* Request for info about my service */
    if (rr->type == MDNS_RRTYPE_SRV || rr->type == MDNS_RRTYPE_ANY) {
      replies |= REPLY_SERVICE_SRV;
    }
    if (rr->type == MDNS_RRTYPE_TXT || rr->type == MDNS_RRTYPE_ANY) {
      replies |= REPLY_SERVICE_TXT;
    }
  }

  return replies;
}

/**
 * Return bytes needed to write before jump for best result of compressing supplied domain
 * against domain in outpacket starting at specified offset.
 * If a match is found, offset is updated to where to jump to
 * @param buffer Pointer to buffer with the partially constructed DNS packet
 * @param offset Start position of a domain written earlier. If this location is suitable
 *               for compression, the pointer is updated to where in the domain to jump to.
 * @param domain The domain to write
 * @return Number of bytes to write of the new domain before writing a jump to the offset.
 *         If compression can not be done against this previous domain name, the full new
 *         domain length is returned.
 */
u16_t
mdns_compress_domain(struct mdns_buffer *buffer, u16_t *offset, struct mdns_domain *domain)
{
  struct mdns_domain target;
  u16_t target_end;
  u16_t target_len;
  u16_t writelen = 0;
  u8_t *ptr;
  if (buffer == NULL) {
    return domain->length;
  }
  target_end = mdns_readname(buffer, *offset, &target);
  if (target_end == MDNS_READNAME_ERROR) {
    return domain->length;
  }
  target_len = target_end - *offset;
  ptr = domain->name;
  while (writelen < domain->length) {
    u16_t domainlen = domain->length - writelen;
    u8_t labellen;
    if (domainlen <= target.length && domainlen > DOMAIN_JUMP_SIZE) {
      /* Compare domains if target is long enough, and we have enough left of the domain */
      u16_t targetpos = target.length - domainlen;
      if ((targetpos + DOMAIN_JUMP_SIZE) >= target_len) {
        /* We are checking at or beyond a jump in the original, stop looking */
        break;
      }
      if (target.length >= domainlen &&
          memcmp(&domain->name[writelen], &target.name[targetpos], domainlen) == 0) {
        *offset += targetpos;
        return writelen;
      }
    }
    /* Skip to next label in domain */
    labellen = *ptr;
    writelen += 1 + labellen;
    ptr += 1 + labellen;
  }
  /* Nothing found */
  return domain->length;
}

/**
 * Write domain to outpacket. Compression will be attempted,
 * unless domain->skip_compression is set.
 * @param outpkt The outpacket to write to
 * @param domain The domain name to write
 * @return ERR_OK on success, an err_t otherwise
 */
static err_t
mdns_write_domain(struct mdns_outpacket *outpkt, struct mdns_domain *domain)
{
  int i;
  err_t res;
  u16_t writelen = domain->length;
  u16_t jump_offset = 0;
  u16_t jump;

  if (!domain->skip_compression) {
    for (i = 0; i < NUM_DOMAIN_OFFSETS; ++i) {
      u16_t offset = outpkt->domain_offsets[i];
      if (offset) {
        u16_t len = mdns_compress_domain(outpkt->buffer, &offset, domain);
        if (len < writelen && offset < DOMAIN_JUMP && offset < outpkt->write_offset) {
          writelen = len;
          jump_offset = offset;
        }
      }
    }
  }

  if (writelen) {
    /* Write uncompressed part of name */
    res = mdns_buffer_write(outpkt->buffer, domain->name, writelen, outpkt->write_offset);
    if (res != ERR_OK) {
      return res;
    }

    /* Store offset of this new domain */
    for (i = 0; i < NUM_DOMAIN_OFFSETS; ++i) {
      if (outpkt->domain_offsets[i] == 0) {
        outpkt->domain_offsets[i] = outpkt->write_offset;
        break;
      }
    }

    outpkt->write_offset += writelen;
  }
  if (jump_offset) {
    /* Write jump */
    jump = lwip_htons(DOMAIN_JUMP | jump_offset);
    res = mdns_buffer_write(outpkt->buffer, &jump, DOMAIN_JUMP_SIZE, outpkt->write_offset);
    if (res != ERR_OK) {
      return res;
    }
    outpkt->write_offset += DOMAIN_JUMP_SIZE;
  }
  return ERR_OK;
}

/**
 * Write a question to an outpacket
 * A question contains domain, type and class. Since an answer also starts with these fields this function is also
 * called from mdns_add_answer().
 * @param outpkt The outpacket to write to
 * @param domain The domain name the answer is for
 * @param type The DNS type of the answer (like 'AAAA', 'SRV')
 * @param klass The DNS type of the answer (like 'IN')
 * @param unicast If highest bit in class should be set, to instruct the responder to
 *                reply with a unicast packet
 * @return ERR_OK on success, an err_t otherwise
 */
static void mdns_finish_packet(struct mdns_outpacket *outpkt);

static u16_t
mdns_packet_capacity(const struct mdns_outpacket *outpkt)
{
  return outpkt->legacy_query ? MDNS_LEGACY_PACKET_SIZE : MDNS_OUTPACKET_SIZE;
}

static err_t
mdns_add_question(struct mdns_outpacket *outpkt, struct mdns_domain *domain, u16_t type, u16_t klass, u16_t unicast)
{
  u16_t question_len;
  u16_t field16;
  err_t res;

  if (!outpkt->buffer) {
    /* Select the task-owned transmit buffer. */
    outpkt->buffer = mdns_buffer_begin(mdns_packet_capacity(outpkt));
    if (!outpkt->buffer) {
      return ERR_MEM;
    }
    outpkt->write_offset = MDNS_DNS_HEADER_SIZE;
  }

  /* Worst case calculation. Domain string might be compressed */
  question_len = domain->length + sizeof(type) + sizeof(klass);
  if (outpkt->write_offset + question_len > outpkt->buffer->len) {
    /* No space */
    return ERR_MEM;
  }

  /* Write name */
  res = mdns_write_domain(outpkt, domain);
  if (res != ERR_OK) {
    return res;
  }

  /* Write type */
  field16 = lwip_htons(type);
  res = mdns_buffer_write(outpkt->buffer, &field16, sizeof(field16), outpkt->write_offset);
  if (res != ERR_OK) {
    return res;
  }
  outpkt->write_offset += sizeof(field16);

  /* Write class */
  if (unicast) {
    klass |= 0x8000;
  }
  field16 = lwip_htons(klass);
  res = mdns_buffer_write(outpkt->buffer, &field16, sizeof(field16), outpkt->write_offset);
  if (res != ERR_OK) {
    return res;
  }
  outpkt->write_offset += sizeof(field16);

  return ERR_OK;
}

/**
 * Write answer to reply packet.
 * buf or answer_domain can be null. The rd_length written will be buf_length +
 * size of (compressed) domain. Most uses will need either buf or answer_domain,
 * special case is SRV that starts with 3 u16 and then a domain name.
 * @param reply The outpacket to write to
 * @param domain The domain name the answer is for
 * @param type The DNS type of the answer (like 'AAAA', 'SRV')
 * @param klass The DNS type of the answer (like 'IN')
 * @param cache_flush If highest bit in class should be set, to instruct receiver that
 *                    this reply replaces any earlier answer for this domain/type/class
 * @param ttl Validity time in seconds to send out for IP address data in DNS replies
 * @param buf Pointer to buffer of answer data
 * @param buf_length Length of variable data
 * @param answer_domain A domain to write after any buffer data as answer
 * @return ERR_OK on success, an err_t otherwise
 */
static err_t
mdns_write_answer(struct mdns_outpacket *reply, struct mdns_domain *domain, u16_t type, u16_t klass, u16_t cache_flush,
                u32_t ttl, const u8_t *buf, size_t buf_length, struct mdns_domain *answer_domain)
{
  u16_t answer_len;
  u16_t field16;
  u16_t rdlen_offset;
  u16_t answer_offset;
  u32_t field32;
  err_t res;

  if (!reply->buffer) {
    /* Select the task-owned transmit buffer. */
    reply->buffer = mdns_buffer_begin(mdns_packet_capacity(reply));
    if (!reply->buffer) {
      return ERR_MEM;
    }
    reply->write_offset = MDNS_DNS_HEADER_SIZE;
  }

  /* Worst case calculation. Domain strings might be compressed */
  answer_len = domain->length + sizeof(type) + sizeof(klass) + sizeof(ttl) + sizeof(field16)/*rd_length*/;
  if (buf) {
    answer_len += (u16_t)buf_length;
  }
  if (answer_domain) {
    answer_len += answer_domain->length;
  }
  if (reply->write_offset + answer_len > reply->buffer->len) {
    /* No space */
    return ERR_MEM;
  }

  /* Answer starts with same data as question, then more fields */
  res = mdns_add_question(reply, domain, type, klass, cache_flush);
  if (res != ERR_OK) {
    return res;
  }

  /* Write TTL */
  if (reply->legacy_query && ttl > 10) {
    ttl = 10;
  }
  field32 = lwip_htonl(ttl);
  res = mdns_buffer_write(reply->buffer, &field32, sizeof(field32), reply->write_offset);
  if (res != ERR_OK) {
    return res;
  }
  reply->write_offset += sizeof(field32);

  /* Store offsets and skip forward to the data */
  rdlen_offset = reply->write_offset;
  reply->write_offset += sizeof(field16);
  answer_offset = reply->write_offset;

  if (buf) {
    /* Write static data */
    res = mdns_buffer_write(reply->buffer, buf, (u16_t)buf_length, reply->write_offset);
    if (res != ERR_OK) {
      return res;
    }
    reply->write_offset += (u16_t)buf_length;
  }

  if (answer_domain) {
    /* Write name answer (compressed if possible) */
    res = mdns_write_domain(reply, answer_domain);
    if (res != ERR_OK) {
      return res;
    }
  }

  /* Write rd_length after when we know the answer size */
  field16 = lwip_htons(reply->write_offset - answer_offset);
  res = mdns_buffer_write(reply->buffer, &field16, sizeof(field16), rdlen_offset);

  return res;
}

/* Each record write is transactional. Mandatory records can start another
 * multicast/QU packet; optional additional data never destroys valid answers. */
static err_t
mdns_add_answer(struct mdns_outpacket *reply, struct mdns_domain *domain,
                u16_t type, u16_t klass, u16_t cache_flush, u32_t ttl,
                const u8_t *buf, size_t buf_length, struct mdns_domain *answer_domain)
{
  err_t res;
  u16_t saved_offset;
  u16_t saved_domains[NUM_DOMAIN_OFFSETS];
  unsigned attempt;

  for (attempt = 0; attempt < 2; attempt++) {
    saved_offset = reply->buffer ? reply->write_offset : MDNS_DNS_HEADER_SIZE;
    memcpy(saved_domains, reply->domain_offsets, sizeof(saved_domains));
    res = mdns_write_answer(reply, domain, type, klass, cache_flush, ttl,
                            buf, buf_length, answer_domain);
    if (res == ERR_OK) {
      return ERR_OK;
    }
    reply->write_offset = saved_offset;
    memcpy(reply->domain_offsets, saved_domains, sizeof(saved_domains));
    if (res != ERR_MEM || !reply->buffer || !reply->answers ||
        reply->writing_additional || reply->legacy_query || attempt != 0) {
      if (reply->legacy_query && !reply->writing_additional) {
        reply->truncated = 1;
      }
      return res;
    }
    mdns_finish_packet(reply);
  }
  return ERR_MEM;
}

/**
 * Helper function for mdns_read_question/mdns_read_answer
 * Reads a domain, type and class from the packet
 * @param pkt The MDNS packet to read from. The parse_offset field will be
 *            incremented to point to the next unparsed byte.
 * @param info The struct to fill with domain, type and class
 * @return ERR_OK on success, an err_t otherwise
 */
static err_t
mdns_read_rr_info(struct mdns_packet *pkt, struct mdns_rr_info *info)
{
  u16_t field16, copied;
  pkt->parse_offset = mdns_readname(pkt->buffer, pkt->parse_offset, &info->domain);
  if (pkt->parse_offset == MDNS_READNAME_ERROR) {
    return ERR_VAL;
  }

  copied = mdns_buffer_copy(pkt->buffer, &field16, sizeof(field16), pkt->parse_offset);
  if (copied != sizeof(field16)) {
    return ERR_VAL;
  }
  pkt->parse_offset += copied;
  info->type = lwip_ntohs(field16);

  copied = mdns_buffer_copy(pkt->buffer, &field16, sizeof(field16), pkt->parse_offset);
  if (copied != sizeof(field16)) {
    return ERR_VAL;
  }
  pkt->parse_offset += copied;
  info->klass = lwip_ntohs(field16);

  return ERR_OK;
}

/**
 * Read a question from the packet.
 * All questions have to be read before the answers.
 * @param pkt The MDNS packet to read from. The questions_left field will be decremented
 *            and the parse_offset will be updated.
 * @param question The struct to fill with question data
 * @return ERR_OK on success, an err_t otherwise
 */
static err_t
mdns_read_question(struct mdns_packet *pkt, struct mdns_question *question)
{
  /* Safety check */
  if (pkt->buffer->len < pkt->parse_offset) {
    return ERR_VAL;
  }

  if (pkt->questions_left) {
    err_t res;
    pkt->questions_left--;

    memset(question, 0, sizeof(struct mdns_question));
    res = mdns_read_rr_info(pkt, &question->info);
    if (res != ERR_OK) {
      return res;
    }

    /* Extract unicast flag from class field */
    question->unicast = question->info.klass & 0x8000;
    question->info.klass &= 0x7FFF;

    return ERR_OK;
  }
  return ERR_VAL;
}

/**
 * Read an answer from the packet
 * The variable length reply is not copied, its buffer offset and length is stored instead.
 * @param pkt The MDNS packet to read. The answers_left field will be decremented and
 *            the parse_offset will be updated.
 * @param answer The struct to fill with answer data
 * @return ERR_OK on success, an err_t otherwise
 */
static err_t
mdns_read_answer(struct mdns_packet *pkt, struct mdns_answer *answer)
{
  /* Read questions first */
  if (pkt->questions_left) {
    return ERR_VAL;
  }

  /* Safety check */
  if (pkt->buffer->len < pkt->parse_offset) {
    return ERR_VAL;
  }

  if (pkt->answers_left) {
    u16_t copied, field16;
    u32_t ttl;
    err_t res;
    pkt->answers_left--;

    memset(answer, 0, sizeof(struct mdns_answer));
    res = mdns_read_rr_info(pkt, &answer->info);
    if (res != ERR_OK) {
      return res;
    }

    /* Extract cache_flush flag from class field */
    answer->cache_flush = answer->info.klass & 0x8000;
    answer->info.klass &= 0x7FFF;

    copied = mdns_buffer_copy(pkt->buffer, &ttl, sizeof(ttl), pkt->parse_offset);
    if (copied != sizeof(ttl)) {
      return ERR_VAL;
    }
    pkt->parse_offset += copied;
    answer->ttl = lwip_ntohl(ttl);

    copied = mdns_buffer_copy(pkt->buffer, &field16, sizeof(field16), pkt->parse_offset);
    if (copied != sizeof(field16)) {
      return ERR_VAL;
    }
    pkt->parse_offset += copied;
    answer->rd_length = lwip_ntohs(field16);

    answer->rd_offset = pkt->parse_offset;
    if ((u32_t)pkt->parse_offset + answer->rd_length > pkt->buffer->len) {
      return ERR_VAL;
    }
    pkt->parse_offset += answer->rd_length;

    return ERR_OK;
  }
  return ERR_VAL;
}

#if LWIP_IPV4
/** Write an IPv4 address (A) RR to outpacket */
static err_t
mdns_add_a_answer(struct mdns_outpacket *reply, u16_t cache_flush, struct mdns_interface *netif)
{
  struct mdns_domain host;
  mdns_build_host_domain(&host, NETIF_TO_HOST(netif));
  LWIP_DEBUGF(MDNS_DEBUG, ("MDNS: Responding with A record\n"));
  return mdns_add_answer(reply, &host, MDNS_RRTYPE_A, MDNS_RRCLASS_IN, cache_flush, (NETIF_TO_HOST(netif))->dns_ttl, (const u8_t *) MDNS_IP4_ADDR(netif), sizeof(ip4_addr_t), NULL);
}

/** Write a 4.3.2.1.in-addr.arpa -> hostname.local PTR RR to outpacket */
static err_t
mdns_add_hostv4_ptr_answer(struct mdns_outpacket *reply, u16_t cache_flush, struct mdns_interface *netif)
{
  struct mdns_domain host, revhost;
  mdns_build_host_domain(&host, NETIF_TO_HOST(netif));
  mdns_build_reverse_v4_domain(&revhost, MDNS_IP4_ADDR(netif));
  LWIP_DEBUGF(MDNS_DEBUG, ("MDNS: Responding with v4 PTR record\n"));
  return mdns_add_answer(reply, &revhost, MDNS_RRTYPE_PTR, MDNS_RRCLASS_IN, cache_flush, (NETIF_TO_HOST(netif))->dns_ttl, NULL, 0, &host);
}
#endif

#if LWIP_IPV6
/** Write an IPv6 address (AAAA) RR to outpacket */
static err_t
mdns_add_aaaa_answer(struct mdns_outpacket *reply, u16_t cache_flush, struct mdns_interface *netif, int addrindex)
{
  struct mdns_domain host;
  mdns_build_host_domain(&host, NETIF_TO_HOST(netif));
  LWIP_DEBUGF(MDNS_DEBUG, ("MDNS: Responding with AAAA record\n"));
  return mdns_add_answer(reply, &host, MDNS_RRTYPE_AAAA, MDNS_RRCLASS_IN, cache_flush, (NETIF_TO_HOST(netif))->dns_ttl, (const u8_t *) MDNS_IP6_ADDR(netif, addrindex), 16, NULL);
}

/** Write a x.y.z.ip6.arpa -> hostname.local PTR RR to outpacket */
static err_t
mdns_add_hostv6_ptr_answer(struct mdns_outpacket *reply, u16_t cache_flush, struct mdns_interface *netif, int addrindex)
{
  struct mdns_domain host, revhost;
  mdns_build_host_domain(&host, NETIF_TO_HOST(netif));
  mdns_build_reverse_v6_domain(&revhost, MDNS_IP6_ADDR(netif, addrindex));
  LWIP_DEBUGF(MDNS_DEBUG, ("MDNS: Responding with v6 PTR record\n"));
  return mdns_add_answer(reply, &revhost, MDNS_RRTYPE_PTR, MDNS_RRCLASS_IN, cache_flush, (NETIF_TO_HOST(netif))->dns_ttl, NULL, 0, &host);
}
#endif

/** Write an all-services -> servicetype PTR RR to outpacket */
static err_t
mdns_add_servicetype_ptr_answer(struct mdns_outpacket *reply, struct mdns_service *service)
{
  struct mdns_domain service_type, service_dnssd;
  mdns_build_service_domain(&service_type, service, 0);
  mdns_build_dnssd_domain(&service_dnssd);
  LWIP_DEBUGF(MDNS_DEBUG, ("MDNS: Responding with service type PTR record\n"));
  return mdns_add_answer(reply, &service_dnssd, MDNS_RRTYPE_PTR, MDNS_RRCLASS_IN, 0, service->dns_ttl, NULL, 0, &service_type);
}

/** Write a servicetype -> servicename PTR RR to outpacket */
static err_t
mdns_add_servicename_ptr_answer(struct mdns_outpacket *reply, struct mdns_service *service)
{
  struct mdns_domain service_type, service_instance;
  mdns_build_service_domain(&service_type, service, 0);
  mdns_build_service_domain(&service_instance, service, 1);
  LWIP_DEBUGF(MDNS_DEBUG, ("MDNS: Responding with service name PTR record\n"));
  return mdns_add_answer(reply, &service_type, MDNS_RRTYPE_PTR, MDNS_RRCLASS_IN, 0, service->dns_ttl, NULL, 0, &service_instance);
}

/** Write a SRV RR to outpacket */
static err_t
mdns_add_srv_answer(struct mdns_outpacket *reply, u16_t cache_flush, struct mdns_host *mdns, struct mdns_service *service)
{
  struct mdns_domain service_instance, srvhost;
  u16_t srvdata[3];
  mdns_build_service_domain(&service_instance, service, 1);
  mdns_build_host_domain(&srvhost, mdns);
  if (reply->legacy_query) {
    /* RFC 6762 section 18.14:
     * In legacy unicast responses generated to answer legacy queries,
     * name compression MUST NOT be performed on SRV records.
     */
    srvhost.skip_compression = 1;
  }
  srvdata[0] = lwip_htons(SRV_PRIORITY);
  srvdata[1] = lwip_htons(SRV_WEIGHT);
  srvdata[2] = lwip_htons(service->port);
  LWIP_DEBUGF(MDNS_DEBUG, ("MDNS: Responding with SRV record\n"));
  return mdns_add_answer(reply, &service_instance, MDNS_RRTYPE_SRV, MDNS_RRCLASS_IN, cache_flush, service->dns_ttl,
                         (const u8_t *) &srvdata, sizeof(srvdata), &srvhost);
}

/** Write a TXT RR to outpacket */
static err_t
mdns_add_txt_answer(struct mdns_outpacket *reply, u16_t cache_flush, struct mdns_service *service)
{
  struct mdns_domain service_instance;
  mdns_build_service_domain(&service_instance, service, 1);
  mdns_prepare_txtdata(service);
  LWIP_DEBUGF(MDNS_DEBUG, ("MDNS: Responding with TXT record\n"));
  return mdns_add_answer(reply, &service_instance, MDNS_RRTYPE_TXT, MDNS_RRCLASS_IN, cache_flush, service->dns_ttl,
                         (u8_t *) &service->txtdata.name, service->txtdata.length, NULL);
}

/**
 * Setup outpacket as a reply to the incoming packet
 */
static void
mdns_init_outpacket(struct mdns_outpacket *out, struct mdns_packet *in)
{
  memset(out, 0, sizeof(struct mdns_outpacket));
  out->cache_flush = 1;
  out->netif = in->netif;

  /* Copy source IP/port to use when responding unicast, or to choose
   * which socket to use for multicast (IPv4/IPv6)
   */
  out->dest_addr = in->source_addr;
  out->dest_len = in->source_len;
  out->socket_fd = in->socket_fd;
  out->family = in->family;
  out->dest_port = in->source_port;

  if (in->source_port != MDNS_PORT) {
    out->unicast_reply = 1;
    out->cache_flush = 0;
    out->legacy_query = 1;
    out->tx_id = in->tx_id;
  }

  if (in->recv_unicast) {
    out->unicast_reply = 1;
  }
}

/**
 * Send chosen answers as a reply
 *
 * Add all selected answers (first write selects the task-owned TX buffer)
 * Add additional answers based on the selected answers
 * Send the packet
 */
static void
mdns_send_outpacket(struct mdns_outpacket *outpkt)
{
  struct mdns_service *service;
  err_t res;
  int i;
  int j;
  int add_addresses = (outpkt->host_replies & (REPLY_HOST_A | REPLY_HOST_AAAA)) != 0;
  struct mdns_host* mdns = NETIF_TO_HOST(outpkt->netif);

  /* Write answers to host questions */
#if LWIP_IPV4
  if (outpkt->host_replies & REPLY_HOST_A) {
    res = mdns_add_a_answer(outpkt, outpkt->cache_flush, outpkt->netif);
    if (res != ERR_OK) {
      goto cleanup;
    }
    outpkt->answers++;
  }
  if (outpkt->host_replies & REPLY_HOST_PTR_V4) {
    res = mdns_add_hostv4_ptr_answer(outpkt, outpkt->cache_flush, outpkt->netif);
    if (res != ERR_OK) {
      goto cleanup;
    }
    outpkt->answers++;
  }
#endif
#if LWIP_IPV6
  if (outpkt->host_replies & REPLY_HOST_AAAA) {
    int addrindex;
    for (addrindex = 0; addrindex < LWIP_IPV6_NUM_ADDRESSES; ++addrindex) {
      if (ip6_addr_isvalid(MDNS_IP6_STATE(outpkt->netif, addrindex))) {
        res = mdns_add_aaaa_answer(outpkt, outpkt->cache_flush, outpkt->netif, addrindex);
        if (res != ERR_OK) {
          goto cleanup;
        }
        outpkt->answers++;
      }
    }
  }
  if (outpkt->host_replies & REPLY_HOST_PTR_V6) {
    u32_t rev_addrs = outpkt->host_reverse_v6_replies;
    int addrindex = 0;
    while (rev_addrs) {
      if (rev_addrs & 1) {
        res = mdns_add_hostv6_ptr_answer(outpkt, outpkt->cache_flush, outpkt->netif, addrindex);
        if (res != ERR_OK) {
          goto cleanup;
        }
        outpkt->answers++;
      }
      addrindex++;
      rev_addrs >>= 1;
    }
  }
#endif

  /* Write answers to service questions */
  for (i = 0; i < MDNS_MAX_SERVICES; ++i) {
    service = mdns->services[i];
    if (!service) {
      continue;
    }

    if (outpkt->serv_replies[i] & REPLY_SERVICE_TYPE_PTR) {
      for (j = 0; j < i; j++) {
        struct mdns_service *prior = mdns->services[j];
        if (prior && (outpkt->serv_replies[j] & REPLY_SERVICE_TYPE_PTR) &&
            prior->proto == service->proto &&
            lwip_strnicmp(prior->service, service->service, MDNS_LABEL_MAXLEN + 1) == 0) {
          break;
        }
      }
      if (j == i) {
        res = mdns_add_servicetype_ptr_answer(outpkt, service);
        if (res != ERR_OK) {
          goto cleanup;
        }
        outpkt->answers++;
      }
    }

    if (outpkt->serv_replies[i] & REPLY_SERVICE_NAME_PTR) {
      res = mdns_add_servicename_ptr_answer(outpkt, service);
      if (res != ERR_OK) {
        goto cleanup;
      }
      outpkt->answers++;
    }

    if (outpkt->serv_replies[i] & REPLY_SERVICE_SRV) {
      res = mdns_add_srv_answer(outpkt, outpkt->cache_flush, mdns, service);
      if (res != ERR_OK) {
        goto cleanup;
      }
      outpkt->answers++;
    }

    if (outpkt->serv_replies[i] & REPLY_SERVICE_TXT) {
      res = mdns_add_txt_answer(outpkt, outpkt->cache_flush, service);
      if (res != ERR_OK) {
        goto cleanup;
      }
      outpkt->answers++;
    }
  }

  /* Additional data is optional. Prefer addresses and SRV before large TXT
   * items, so a browser can connect even if not all additional RRs fit. */
  if (!outpkt->answers) goto cleanup;
  outpkt->writing_additional = 1;
  for (i = 0; i < MDNS_MAX_SERVICES; ++i) {
    if (outpkt->serv_replies[i] & (REPLY_SERVICE_NAME_PTR | REPLY_SERVICE_SRV)) {
      add_addresses = 1;
    }
  }

  if (add_addresses) {
#if LWIP_IPV4
    if (!(outpkt->host_replies & REPLY_HOST_A) &&
        !ip4_addr_isany_val(*MDNS_IP4_ADDR(outpkt->netif))) {
      res = mdns_add_a_answer(outpkt, outpkt->cache_flush, outpkt->netif);
      if (res == ERR_OK) outpkt->additional++;
    }
#endif
#if LWIP_IPV6
    if (!(outpkt->host_replies & REPLY_HOST_AAAA)) {
      int addrindex;
      for (addrindex = 0; addrindex < LWIP_IPV6_NUM_ADDRESSES; addrindex++) {
        if (ip6_addr_isvalid(MDNS_IP6_STATE(outpkt->netif, addrindex))) {
          res = mdns_add_aaaa_answer(outpkt, outpkt->cache_flush, outpkt->netif, addrindex);
          if (res == ERR_OK) outpkt->additional++;
        }
      }
    }
#endif
  }

  for (i = 0; i < MDNS_MAX_SERVICES; ++i) {
    service = mdns->services[i];
    if (service && (outpkt->serv_replies[i] & REPLY_SERVICE_NAME_PTR) &&
        !(outpkt->serv_replies[i] & REPLY_SERVICE_SRV)) {
      res = mdns_add_srv_answer(outpkt, outpkt->cache_flush, mdns, service);
      if (res == ERR_OK) outpkt->additional++;
    }
  }
  for (i = 0; i < MDNS_MAX_SERVICES; ++i) {
    service = mdns->services[i];
    if (service && (outpkt->serv_replies[i] & REPLY_SERVICE_NAME_PTR) &&
        !(outpkt->serv_replies[i] & REPLY_SERVICE_TXT)) {
      res = mdns_add_txt_answer(outpkt, outpkt->cache_flush, service);
      if (res == ERR_OK) outpkt->additional++;
    }
  }

cleanup:
  mdns_finish_packet(outpkt);
}

/* Finalize only complete records. Reset packet-local counters and compression
 * offsets before constructing the next packet. */
static void
mdns_finish_packet(struct mdns_outpacket *outpkt)
{
  struct sockaddr_storage multicast;
  const struct sockaddr *dest = (const struct sockaddr *)&outpkt->dest_addr;
  socklen_t dest_len = outpkt->dest_len;
  u8_t hdr[MDNS_DNS_HEADER_SIZE];
  int res;
  if (!outpkt->buffer) return;

  if (outpkt->answers || (outpkt->legacy_query && outpkt->truncated)) {
    memset(hdr, 0, sizeof(hdr));
    hdr[MDNS_HDR_FLAGS1] = MDNS_FLAG1_RESPONSE | MDNS_FLAG1_AUTHORITATIVE;
    if (outpkt->truncated) hdr[MDNS_HDR_FLAGS1] |= MDNS_FLAG1_TRUNCATED;
    mdns_put_u16(&hdr[MDNS_HDR_ANCOUNT], outpkt->answers);
    mdns_put_u16(&hdr[MDNS_HDR_ARCOUNT], outpkt->additional);
    if (outpkt->legacy_query) {
      mdns_put_u16(&hdr[MDNS_HDR_QDCOUNT], outpkt->questions);
      mdns_put_u16(&hdr[MDNS_HDR_ID], outpkt->tx_id);
    }

    if (!outpkt->unicast_reply) {
      memset(&multicast, 0, sizeof(multicast));
#if LWIP_IPV4
      if (outpkt->family == AF_INET) {
        struct sockaddr_in *v4 = (struct sockaddr_in *)&multicast;
        v4->sin_family = AF_INET;
        v4->sin_len = sizeof(*v4);
        v4->sin_port = htons(MDNS_PORT);
        v4->sin_addr.s_addr = htonl(0xe00000fbUL);
        dest_len = sizeof(*v4);
      }
#endif
#if LWIP_IPV6
      if (outpkt->family == AF_INET6) {
        struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)&multicast;
        static const u8_t addr[16] = {0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xfb};
        v6->sin6_family = AF_INET6;
        v6->sin6_len = sizeof(*v6);
        v6->sin6_port = htons(MDNS_PORT);
        v6->sin6_scope_id = outpkt->netif->index;
        memcpy(&v6->sin6_addr, addr, sizeof(addr));
        dest_len = sizeof(*v6);
      }
#endif
      dest = (const struct sockaddr *)&multicast;
    }
    res = mdns_buffer_write(outpkt->buffer, hdr, MDNS_DNS_HEADER_SIZE, 0);
    if (res == ERR_OK && outpkt->socket_fd >= 0 && dest_len != 0) {
      res = sendto(outpkt->socket_fd, outpkt->buffer->data,
                   outpkt->write_offset, 0, dest, dest_len);
    }
    LWIP_DEBUGF(MDNS_DEBUG, ("MDNS: send result %d\n", res));
    LWIP_UNUSED_ARG(res);
  }

  /* No free: task-owned TX buffer is reused for the next datagram. */
  outpkt->buffer = NULL;
  outpkt->write_offset = MDNS_DNS_HEADER_SIZE;
  outpkt->answers = outpkt->additional = outpkt->questions = 0;
  outpkt->truncated = 0;
  memset(outpkt->domain_offsets, 0, sizeof(outpkt->domain_offsets));
}

/**
 * Send unsolicited answer containing all our known data
 * @param netif The network interface to send on
 * @param fd Task-owned socket
 * @param family Address family
 */
static void
mdns_announce(struct mdns_interface *netif, int fd, int family)
{
  struct mdns_outpacket announce;
  int i;
  struct mdns_host* mdns = NETIF_TO_HOST(netif);

  memset(&announce, 0, sizeof(announce));
  announce.netif = netif;
  announce.cache_flush = 1;
#if LWIP_IPV4
  if (!ip4_addr_isany_val(*MDNS_IP4_ADDR(netif)))
    announce.host_replies = REPLY_HOST_A | REPLY_HOST_PTR_V4;
#endif
#if LWIP_IPV6
  for (i = 0; i < LWIP_IPV6_NUM_ADDRESSES; ++i) {
    if (ip6_addr_isvalid(MDNS_IP6_STATE(netif, i))) {
      announce.host_replies |= REPLY_HOST_AAAA | REPLY_HOST_PTR_V6;
      announce.host_reverse_v6_replies |= (1UL << i);
    }
  }
#endif

  for (i = 0; i < MDNS_MAX_SERVICES; i++) {
    struct mdns_service *serv = mdns->services[i];
    if (serv) {
      announce.serv_replies[i] = REPLY_SERVICE_TYPE_PTR | REPLY_SERVICE_NAME_PTR |
          REPLY_SERVICE_SRV | REPLY_SERVICE_TXT;
    }
  }

  announce.dest_port = MDNS_PORT;
  announce.socket_fd = fd;
  announce.family = family;
  mdns_send_outpacket(&announce);
}

/**
 * Handle question MDNS packet
 * 1. Parse all questions and set bits what answers to send
 * 2. Clear pending answers if known answers are supplied
 * 3. Put chosen answers in new packet and send as reply
 */
static void
mdns_handle_question(struct mdns_packet *pkt)
{
  struct mdns_service *service;
  struct mdns_outpacket reply;
  int replies = 0;
  int any_qm = 0;
  int any_qu = 0;
  int i;
  err_t res;
  struct mdns_host* mdns = NETIF_TO_HOST(pkt->netif);

  mdns_init_outpacket(&reply, pkt);

  while (pkt->questions_left) {
    struct mdns_question q;
    int matched;

    res = mdns_read_question(pkt, &q);
    if (res != ERR_OK) {
      LWIP_DEBUGF(MDNS_DEBUG, ("MDNS: Failed to parse question, skipping query packet\n"));
      goto cleanup;
    }

    LWIP_DEBUGF(MDNS_DEBUG, ("MDNS: Query for domain "));
    mdns_domain_debug_print(&q.info.domain);
    LWIP_DEBUGF(MDNS_DEBUG, (" type %d class %d\n", q.info.type, q.info.klass));

    matched = check_host(pkt->netif, &q.info, &reply.host_reverse_v6_replies);
    reply.host_replies |= matched;

    for (i = 0; i < MDNS_MAX_SERVICES; ++i) {
      int smatch;
      service = mdns->services[i];
      if (!service) continue;
      smatch = check_service(service, &q.info);
      reply.serv_replies[i] |= smatch;
      matched |= smatch;
    }
    replies |= matched;
    if (matched) {
      if (q.unicast) any_qu = 1;
      else any_qm = 1;
    }

    if (reply.legacy_query) {
      res = mdns_add_question(&reply, &q.info.domain, q.info.type, q.info.klass, 0);
      if (res != ERR_OK) goto cleanup;
      reply.questions++;
    }
  }

  if (!replies) goto cleanup;
  if (!reply.legacy_query && !pkt->recv_unicast) {
    reply.unicast_reply = any_qu && !any_qm;
  }

  /* Handle known answers */
  while (pkt->answers_left) {
    struct mdns_answer ans;
    u32_t rev_v6;
    int match;

    int known = pkt->known_answers_left != 0;
    if (known) pkt->known_answers_left--;
    res = mdns_read_answer(pkt, &ans);
    if (res != ERR_OK) {
      LWIP_DEBUGF(MDNS_DEBUG, ("MDNS: Failed to parse answer, skipping query packet\n"));
      goto cleanup;
    }

    LWIP_DEBUGF(MDNS_DEBUG, ("MDNS: Known answer for domain "));
    mdns_domain_debug_print(&ans.info.domain);
    LWIP_DEBUGF(MDNS_DEBUG, (" type %d class %d\n", ans.info.type, ans.info.klass));


    if (!known || reply.unicast_reply ||
        ans.info.type == MDNS_RRTYPE_ANY || ans.info.klass != MDNS_RRCLASS_IN) {
      /* Skip known answers for ANY type & class */
      continue;
    }

    rev_v6 = 0;
    match = reply.host_replies & check_host(pkt->netif, &ans.info, &rev_v6);
    if (match && (ans.ttl >= (mdns->dns_ttl / 2 + mdns->dns_ttl % 2))) {
      /* The RR in the known answer matches an RR we are planning to send,
       * and the TTL is less than half gone.
       * If the payload matches we should not send that answer.
       */
      if (ans.info.type == MDNS_RRTYPE_PTR) {
        /* Read domain and compare */
        struct mdns_domain known_ans, my_ans;
        u16_t len;
        len = mdns_readname(pkt->buffer, ans.rd_offset, &known_ans);
        res = mdns_build_host_domain(&my_ans, mdns);
        if (len != MDNS_READNAME_ERROR && len == (u32_t)ans.rd_offset + ans.rd_length && res == ERR_OK && mdns_domain_eq(&known_ans, &my_ans)) {
#if LWIP_IPV4
          if (match & REPLY_HOST_PTR_V4) {
              LWIP_DEBUGF(MDNS_DEBUG, ("MDNS: Skipping known answer: v4 PTR\n"));
              reply.host_replies &= ~REPLY_HOST_PTR_V4;
          }
#endif
#if LWIP_IPV6
          if (match & REPLY_HOST_PTR_V6) {
              LWIP_DEBUGF(MDNS_DEBUG, ("MDNS: Skipping known answer: v6 PTR\n"));
              reply.host_reverse_v6_replies &= ~rev_v6;
              if (reply.host_reverse_v6_replies == 0) {
                reply.host_replies &= ~REPLY_HOST_PTR_V6;
              }
          }
#endif
        }
      } else if (match & REPLY_HOST_A) {
#if LWIP_IPV4
        if (ans.rd_length == sizeof(ip4_addr_t) &&
            mdns_buffer_cmp(pkt->buffer, ans.rd_offset, MDNS_IP4_ADDR(pkt->netif), ans.rd_length) == 0) {
          LWIP_DEBUGF(MDNS_DEBUG, ("MDNS: Skipping known answer: A\n"));
          reply.host_replies &= ~REPLY_HOST_A;
        }
#endif
      } else if (match & REPLY_HOST_AAAA) {
        /* Do not suppress the entire AAAA RRset based on one known address. */
      }
    }

    for (i = 0; i < MDNS_MAX_SERVICES; ++i) {
      service = mdns->services[i];
      if (!service) {
        continue;
      }
      match = reply.serv_replies[i] & check_service(service, &ans.info);
      if (match && (ans.ttl >= (service->dns_ttl / 2 + service->dns_ttl % 2))) {
        /* The RR in the known answer matches an RR we are planning to send,
         * and the TTL is less than half gone.
         * If the payload matches we should not send that answer.
         */
        if (ans.info.type == MDNS_RRTYPE_PTR) {
          /* Read domain and compare */
          struct mdns_domain known_ans, my_ans;
          u16_t len;
          len = mdns_readname(pkt->buffer, ans.rd_offset, &known_ans);
          if (len != MDNS_READNAME_ERROR && len == (u32_t)ans.rd_offset + ans.rd_length) {
            if (match & REPLY_SERVICE_TYPE_PTR) {
              res = mdns_build_service_domain(&my_ans, service, 0);
              if (res == ERR_OK && mdns_domain_eq(&known_ans, &my_ans)) {
                LWIP_DEBUGF(MDNS_DEBUG, ("MDNS: Skipping known answer: service type PTR\n"));
                reply.serv_replies[i] &= ~REPLY_SERVICE_TYPE_PTR;
              }
            }
            if (match & REPLY_SERVICE_NAME_PTR) {
              res = mdns_build_service_domain(&my_ans, service, 1);
              if (res == ERR_OK && mdns_domain_eq(&known_ans, &my_ans)) {
                LWIP_DEBUGF(MDNS_DEBUG, ("MDNS: Skipping known answer: service name PTR\n"));
                reply.serv_replies[i] &= ~REPLY_SERVICE_NAME_PTR;
              }
            }
          }
        } else if (match & REPLY_SERVICE_SRV) {
          /* Read and compare to my SRV record */
          u16_t field16, len, read_pos;
          struct mdns_domain known_ans, my_ans;
          if (ans.rd_length < 7) continue;
          read_pos = ans.rd_offset;
          do {
            /* Check priority field */
            len = mdns_buffer_copy(pkt->buffer, &field16, sizeof(field16), read_pos);
            if (len != sizeof(field16) || lwip_ntohs(field16) != SRV_PRIORITY) {
              break;
            }
            read_pos += len;
            /* Check weight field */
            len = mdns_buffer_copy(pkt->buffer, &field16, sizeof(field16), read_pos);
            if (len != sizeof(field16) || lwip_ntohs(field16) != SRV_WEIGHT) {
              break;
            }
            read_pos += len;
            /* Check port field */
            len = mdns_buffer_copy(pkt->buffer, &field16, sizeof(field16), read_pos);
            if (len != sizeof(field16) || lwip_ntohs(field16) != service->port) {
              break;
            }
            read_pos += len;
            /* Check host field */
            len = mdns_readname(pkt->buffer, read_pos, &known_ans);
            mdns_build_host_domain(&my_ans, mdns);
            if (len == MDNS_READNAME_ERROR ||
                len != (u32_t)ans.rd_offset + ans.rd_length ||
                !mdns_domain_eq(&known_ans, &my_ans)) {
              break;
            }
            LWIP_DEBUGF(MDNS_DEBUG, ("MDNS: Skipping known answer: SRV\n"));
            reply.serv_replies[i] &= ~REPLY_SERVICE_SRV;
          } while (0);
        } else if (match & REPLY_SERVICE_TXT) {
          mdns_prepare_txtdata(service);
          if (service->txtdata.length == ans.rd_length &&
              mdns_buffer_cmp(pkt->buffer, ans.rd_offset, service->txtdata.name, ans.rd_length) == 0) {
            LWIP_DEBUGF(MDNS_DEBUG, ("MDNS: Skipping known answer: TXT\n"));
            reply.serv_replies[i] &= ~REPLY_SERVICE_TXT;
          }
        }
      }
    }
  }

  mdns_send_outpacket(&reply);

cleanup:
  if (reply.buffer) {
    /* Discard an incomplete legacy reply; the task reuses its TX memory. */
    reply.buffer = NULL;
  }
}

/**
 * Handle response MDNS packet
 * Only prints debug for now. Will need more code to do conflict resolution.
 */
static void
mdns_handle_response(struct mdns_packet *pkt)
{
  /* Ignore all questions */
  while (pkt->questions_left) {
    struct mdns_question q;
    err_t res;

    res = mdns_read_question(pkt, &q);
    if (res != ERR_OK) {
      LWIP_DEBUGF(MDNS_DEBUG, ("MDNS: Failed to parse question, skipping response packet\n"));
      return;
    }
  }

  while (pkt->answers_left) {
    struct mdns_answer ans;
    err_t res;

    res = mdns_read_answer(pkt, &ans);
    if (res != ERR_OK) {
      LWIP_DEBUGF(MDNS_DEBUG, ("MDNS: Failed to parse answer, skipping response packet\n"));
      return;
    }

    LWIP_DEBUGF(MDNS_DEBUG, ("MDNS: Answer for domain "));
    mdns_domain_debug_print(&ans.info.domain);
    LWIP_DEBUGF(MDNS_DEBUG, (" type %d class %d\n", ans.info.type, ans.info.klass));
  }
}

/* Read a socket datagram. recvfrom-only lwIP ports cannot identify whether a
 * port-5353 QM query was originally sent to a unicast or multicast address. */
static void
mdns_process_datagram(int fd, int family, const struct sockaddr_storage *src,
                      socklen_t fromlen, const u8_t *data, u16_t length,
                      bool direct_unicast)
{
  const u8_t *hdr = data;
  struct mdns_buffer buffer;
  struct mdns_packet packet;
  u32_t count;

  if (length < MDNS_DNS_HEADER_SIZE ||
      (hdr[MDNS_HDR_FLAGS1] & MDNS_FLAG1_OPCODE_MASK)) return;
  memset(&packet, 0, sizeof(packet));
  packet.source_addr = *src;
  packet.source_len = fromlen;
  packet.socket_fd = fd;
  packet.family = family;
  packet.netif = &mdns_iface;
  packet.recv_unicast = direct_unicast;
  buffer.data = (u8_t *)data;
  buffer.len = length;
  packet.buffer = &buffer;
  packet.parse_offset = MDNS_DNS_HEADER_SIZE;
  packet.tx_id = mdns_get_u16(&hdr[MDNS_HDR_ID]);
  packet.questions = packet.questions_left = mdns_get_u16(&hdr[MDNS_HDR_QDCOUNT]);
  count = (u32_t)mdns_get_u16(&hdr[MDNS_HDR_ANCOUNT]) +
          mdns_get_u16(&hdr[MDNS_HDR_NSCOUNT]) +
          mdns_get_u16(&hdr[MDNS_HDR_ARCOUNT]);
  if ((u32_t)packet.questions * 5U + count * 11U >
      (u32_t)length - MDNS_DNS_HEADER_SIZE) return;
  packet.answers = packet.answers_left = (u16_t)count;
  packet.known_answers_left = mdns_get_u16(&hdr[MDNS_HDR_ANCOUNT]);

#if LWIP_IPV4
  if (family == AF_INET) {
    const struct sockaddr_in *v4 = (const struct sockaddr_in *)src;
    u32_t ip = v4->sin_addr.s_addr;
    u32_t local = ip4_addr_get_u32(&mdns_iface.ip4);
    u32_t mask = ip4_addr_get_u32(&mdns_iface.mask4);
    if (fromlen < sizeof(*v4) || v4->sin_family != AF_INET || !ip ||
        (ntohl(ip) >> 28) == 0xe || ip == htonl(INADDR_BROADCAST)) return;
    /* A direct or legacy/QU unicast reply must stay on the local subnet.
     * Restrict all IPv4 queries to this registered interface's network. */
    if (mask && ((ip ^ local) & mask)) return;
    packet.source_port = ntohs(v4->sin_port);
  } else
#endif
#if LWIP_IPV6
  if (family == AF_INET6) {
    struct sockaddr_in6 *v6 = (struct sockaddr_in6 *)&packet.source_addr;
    static const u8_t zero[16] = {0};
    const u8_t *ip = (const u8_t *)&v6->sin6_addr;
    if (fromlen < sizeof(*v6) || v6->sin6_family != AF_INET6 ||
        !memcmp(ip, zero, 16) || ip[0] == 0xff) return;
    if (v6->sin6_scope_id && v6->sin6_scope_id != mdns_iface.index) return;
    if (ip[0] == 0xfe && (ip[1] & 0xc0) == 0x80) {
      v6->sin6_scope_id = mdns_iface.index;
    }
    packet.source_port = ntohs(v6->sin6_port);
  } else
#endif
  {
    return;
  }
  if (!packet.source_port) return;

  if (hdr[MDNS_HDR_FLAGS1] & MDNS_FLAG1_RESPONSE) {
    mdns_handle_response(&packet);
  } else {
    mdns_handle_question(&packet);
  }
}

/* Snapshot interface data with the core lock, or a short TCPIP callback
 * when core locking is disabled. Socket operations never run in the callback. */
static void
mdns_snapshot_fill(struct mdns_interface *out)
{
  struct netif *netif = netif_default;
#if LWIP_IPV6
  int i;
#endif
  memset(out, 0, sizeof(*out));
  if (!netif) return;
  out->identity = netif;
  out->up = netif_is_up(netif) && netif_is_link_up(netif);
#ifdef netif_get_index
  out->index = netif_get_index(netif);
#else
  out->index = (u8_t)(netif->num + 1U);
#endif
  out->hwaddr_len = (u8_t)LWIP_MIN((size_t)netif->hwaddr_len,
                       LWIP_MIN(sizeof(netif->hwaddr), sizeof(out->hwaddr)));
  memcpy(out->hwaddr, netif->hwaddr, out->hwaddr_len);
#if LWIP_NETIF_HOSTNAME
  {
    const char *name = netif_get_hostname(netif);
    if (name && strlen(name) <= MDNS_LABEL_MAXLEN) {
      memcpy(out->hostname, name, strlen(name) + 1U);
    }
  }
#endif
#if LWIP_IPV4
  out->ip4 = *netif_ip4_addr(netif);
  out->mask4 = *netif_ip4_netmask(netif);
#endif
#if LWIP_IPV6
  for (i = 0; i < LWIP_IPV6_NUM_ADDRESSES; i++) {
    out->ip6[i] = *netif_ip6_addr(netif, i);
    out->ip6_state[i] = netif_ip6_addr_state(netif, i);
  }
#endif
}
#if !LWIP_TCPIP_CORE_LOCKING
static sys_sem_t mdns_snapshot_sem;
static void
mdns_snapshot_callback(void *arg)
{
  mdns_snapshot_fill((struct mdns_interface *)arg);
  sys_sem_signal(&mdns_snapshot_sem);
}
#endif

static bool
mdns_snapshot_get(struct mdns_interface *out)
{
#if LWIP_TCPIP_CORE_LOCKING
  LOCK_TCPIP_CORE();
  mdns_snapshot_fill(out);
  UNLOCK_TCPIP_CORE();
#else
  if (tcpip_callback(mdns_snapshot_callback, out) != ERR_OK) return false;
  /* The callback owns out until signal. No API/config lock is held here. */
  sys_arch_sem_wait(&mdns_snapshot_sem, 0);
#endif
  return true;
}

static int
mdns_valid_hostname(const char *hostname)
{
  return hostname && hostname[0] && strlen(hostname) <= MDNS_LABEL_MAXLEN &&
         strchr(hostname, '.') == NULL;
}

/* Auto name follows the selected interface; configured names take precedence. */
static void
mdns_default_hostname(const struct mdns_interface *netif, char *name)
{
  const char *hostname = mdns_config_hostname;
  static const char prefix[] = "W-Link";
  static const char hex[] = "0123456789abcdef";
  size_t count, i, pos;

  if (!mdns_valid_hostname(hostname)) hostname = netif->hostname;
  if (mdns_valid_hostname(hostname)) {
    memcpy(name, hostname, strlen(hostname) + 1U);
    return;
  }
  memcpy(name, prefix, sizeof(prefix));
  count = LWIP_MIN((size_t)netif->hwaddr_len, sizeof(netif->hwaddr));
  count = LWIP_MIN(count, (MDNS_LABEL_MAXLEN - sizeof(prefix)) / 2U);
  if (count) {
    pos = sizeof(prefix) - 1U;
    name[pos++] = '-';
    for (i = 0; i < count; i++) {
      name[pos++] = hex[netif->hwaddr[i] >> 4];
      name[pos++] = hex[netif->hwaddr[i] & 0xfU];
    }
    name[pos] = '\0';
  }
}

/* With select disabled, a receive timeout bounds task shutdown and allows
 * the loop to poll both address families. Match lwIP's timeout ABI. */
#if !MDNS_USE_SELECT
static int
mdns_receive_timeout(int fd)
{
#if LWIP_SO_RCVTIMEO_NONSTANDARD
  int timeout = MDNS_POLL_MS;
#else
  struct timeval timeout;
  timeout.tv_sec = MDNS_POLL_MS / 1000;
  timeout.tv_usec = (MDNS_POLL_MS % 1000) * 1000;
#endif
  return setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
}
#endif

#if LWIP_IPV4
static void
mdns_v4_membership(struct ip_mreq *group, const struct mdns_interface *iface)
{
  memset(group, 0, sizeof(*group));
  group->imr_multiaddr.s_addr = htonl(0xe00000fbUL);
  group->imr_interface.s_addr = ip4_addr_get_u32(&iface->ip4);
}

static int
mdns_open_v4(const struct mdns_interface *iface, bool *pktinfo)
{
  struct sockaddr_in addr;
  struct ip_mreq group;
  int fd, ttl = MDNS_TTL;
#if LWIP_MULTICAST_TX_OPTIONS
  u8_t mttl = MDNS_TTL;
#endif
#if MDNS_HAVE_IPV4_PKTINFO
  int enable = 1;
#endif
  *pktinfo = false;
  if (!iface->up || ip4_addr_isany_val(iface->ip4)) return -1;
  fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (fd < 0) return -1;
#if !MDNS_USE_SELECT
  if (mdns_receive_timeout(fd) < 0) goto fail;
#endif
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_len = sizeof(addr);
  addr.sin_port = htons(MDNS_PORT);
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) goto fail;
  if (setsockopt(fd, IPPROTO_IP, IP_TTL, &ttl, sizeof(ttl)) < 0) goto fail;
#if LWIP_MULTICAST_TX_OPTIONS
  if (setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &mttl, sizeof(mttl)) < 0) goto fail;
  {
    struct in_addr source;
    source.s_addr = ip4_addr_get_u32(&iface->ip4);
    if (setsockopt(fd, IPPROTO_IP, IP_MULTICAST_IF, &source, sizeof(source)) < 0) goto fail;
  }
#endif
  mdns_v4_membership(&group, iface);
  if (setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &group, sizeof(group)) < 0) goto fail;
#if MDNS_HAVE_IPV4_PKTINFO
  *pktinfo = setsockopt(fd, IPPROTO_IP, IP_PKTINFO, &enable, sizeof(enable)) == 0;
#endif
  return fd;
fail:
  close(fd);
  return -1;
}

/* Drop membership explicitly for ports without automatic close cleanup. If a
 * DHCP readdress has already happened on the same interface, retry with its
 * current address (lwIP resolves IPv4 multicast membership by interface IP). */
static void
mdns_close_v4(int fd, const struct mdns_interface *old,
              const struct mdns_interface *current)
{
  struct ip_mreq group;
  if (fd < 0) return;
  mdns_v4_membership(&group, old);
  if (setsockopt(fd, IPPROTO_IP, IP_DROP_MEMBERSHIP, &group, sizeof(group)) < 0 &&
      current && current->identity == old->identity &&
      !ip4_addr_isany_val(current->ip4) &&
      ip4_addr_get_u32(&current->ip4) != ip4_addr_get_u32(&old->ip4)) {
    mdns_v4_membership(&group, current);
    setsockopt(fd, IPPROTO_IP, IP_DROP_MEMBERSHIP, &group, sizeof(group));
  }
  close(fd);
}
#endif

#if LWIP_IPV6
static bool
mdns_v6_usable(const struct mdns_interface *iface)
{
  int i;
  if (!iface->up || !iface->index) return false;
  for (i = 0; i < LWIP_IPV6_NUM_ADDRESSES; i++) {
    if (ip6_addr_isvalid(iface->ip6_state[i])) return true;
  }
  return false;
}

static void
mdns_v6_membership(struct ipv6_mreq *group, const struct mdns_interface *iface)
{
  static const u8_t addr[16] = {0xff, 2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xfb};
  memset(group, 0, sizeof(*group));
  memcpy(&group->ipv6mr_multiaddr, addr, 16);
  group->ipv6mr_interface = iface->index;
}

static int
mdns_open_v6(const struct mdns_interface *iface)
{
  struct sockaddr_in6 addr;
  struct ipv6_mreq group;
  int fd, ttl = MDNS_TTL;
#if LWIP_IPV4
  int v6only = 1;
#endif
  if (!mdns_v6_usable(iface)) return -1;
  fd = socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
  if (fd < 0) return -1;
#if !MDNS_USE_SELECT
  if (mdns_receive_timeout(fd) < 0) goto fail;
#endif
#if LWIP_IPV4
  if (setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, sizeof(v6only)) < 0) goto fail;
#endif
  memset(&addr, 0, sizeof(addr));
  addr.sin6_family = AF_INET6;
  addr.sin6_len = sizeof(addr);
  addr.sin6_port = htons(MDNS_PORT);
  if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) goto fail;
#ifdef IPV6_UNICAST_HOPS
  if (setsockopt(fd, IPPROTO_IPV6, IPV6_UNICAST_HOPS, &ttl, sizeof(ttl)) < 0) goto fail;
#else
  /* lwIP commonly exposes IP_TTL for both PCB types. */
  (void)setsockopt(fd, IPPROTO_IP, IP_TTL, &ttl, sizeof(ttl));
#endif
#ifdef IPV6_MULTICAST_HOPS
  if (setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, &ttl, sizeof(ttl)) < 0) goto fail;
#elif LWIP_MULTICAST_TX_OPTIONS
  {
    u8_t mttl = MDNS_TTL;
    (void)setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &mttl, sizeof(mttl));
  }
#endif
#ifdef IPV6_MULTICAST_IF
  {
    unsigned int index = iface->index;
    if (setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_IF, &index, sizeof(index)) < 0) goto fail;
  }
#endif
  mdns_v6_membership(&group, iface);
  if (setsockopt(fd, IPPROTO_IPV6, MDNS_IPV6_JOIN_OPT, &group, sizeof(group)) < 0) goto fail;
  return fd;
fail:
  close(fd);
  return -1;
}

static void
mdns_close_v6(int fd, const struct mdns_interface *iface)
{
  if (fd < 0) return;
#if defined(IPV6_LEAVE_GROUP) || defined(IPV6_DROP_MEMBERSHIP)
  {
    struct ipv6_mreq group;
    mdns_v6_membership(&group, iface);
#ifdef IPV6_LEAVE_GROUP
    (void)setsockopt(fd, IPPROTO_IPV6, IPV6_LEAVE_GROUP, &group, sizeof(group));
#else
    (void)setsockopt(fd, IPPROTO_IPV6, IPV6_DROP_MEMBERSHIP, &group, sizeof(group));
#endif
  }
#else
  (void)iface;
#endif
  close(fd);
}
#endif

static void
mdns_read_socket(int fd, int family, bool pktinfo)
{
  struct sockaddr_storage src;
  socklen_t fromlen = sizeof(src);
  int n;
  bool direct = false;

  memset(&src, 0, sizeof(src));
#if MDNS_HAVE_IPV4_PKTINFO
  if (family == AF_INET && pktinfo) {
    struct msghdr msg;
    struct iovec iov;
    struct cmsghdr *cmsg;
    union {
      struct cmsghdr align;
      u8_t data[CMSG_SPACE(sizeof(struct in_pktinfo))];
    } control;
    memset(&msg, 0, sizeof(msg));
    iov.iov_base = mdns_rx_data;
    iov.iov_len = MDNS_RX_PACKET_SIZE + 1U;
    msg.msg_name = &src;
    msg.msg_namelen = fromlen;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control.data;
    msg.msg_controllen = sizeof(control.data);
    n = recvmsg(fd, &msg, MDNS_RECV_FLAGS);
    fromlen = msg.msg_namelen;
#ifdef MSG_TRUNC
    if (msg.msg_flags & MSG_TRUNC) return;
#endif
    if (n > 0) {
      for (cmsg = CMSG_FIRSTHDR(&msg); cmsg; cmsg = CMSG_NXTHDR(&msg, cmsg)) {
        if (cmsg->cmsg_level == IPPROTO_IP && cmsg->cmsg_type == IP_PKTINFO &&
            cmsg->cmsg_len >= CMSG_LEN(sizeof(struct in_pktinfo))) {
          struct in_pktinfo info;
          memcpy(&info, CMSG_DATA(cmsg), sizeof(info));
          if (info.ipi_ifindex && (unsigned int)info.ipi_ifindex != mdns_iface.index)
            return;
          direct = info.ipi_addr.s_addr != htonl(0xe00000fbUL);
          break;
        }
      }
    }
  } else
#else
  (void)pktinfo;
#endif
  {
    n = recvfrom(fd, mdns_rx_data, MDNS_RX_PACKET_SIZE + 1U, MDNS_RECV_FLAGS,
                 (struct sockaddr *)&src, &fromlen);
  }
  /* Extra byte distinguishes oversized/truncated UDP datagrams. */
  if (n < (int)MDNS_DNS_HEADER_SIZE || n > MDNS_RX_PACKET_SIZE ||
      fromlen > sizeof(src)) return;
  mdns_lock();
  if (!mdns_stopping) {
    mdns_process_datagram(fd, family, &src, fromlen, mdns_rx_data, (u16_t)n, direct);
  }
  NeonRTOS_LockObjUnlock(&mdns_mutex);
}

/* Persistent lock prevents use-after-free during shutdown or reinitialization.
 * The first call to configuration/Init must be serialized by application. */
static int
mdns_ensure_mutex(void)
{
  if (mdns_mutex_created) return ERR_OK;
  if (NeonRTOS_LockObjCreate(&mdns_mutex) != NeonRTOS_OK) return ERR_MEM;
  /* Match the NeonRTOS driver initialization convention. */
  NeonRTOS_LockObjUnlock(&mdns_mutex);
  mdns_mutex_created = true;
  return ERR_OK;
}

static void
mdns_release_memory(void)
{
  int i;
  if (mdns_active_host) {
    for (i = 0; i < MDNS_MAX_SERVICES; i++) {
      if (mdns_active_host->services[i]) mem_Free(mdns_active_host->services[i]);
    }
    mem_Free(mdns_active_host);
    mdns_active_host = NULL;
  }
  if (mdns_rx_data) {
    mem_Free(mdns_rx_data);
    mdns_rx_data = NULL;
  }
  if (mdns_tx.data) {
    mem_Free(mdns_tx.data);
    mdns_tx.data = NULL;
  }
  mdns_tx.len = 0;
}

static void MDNS_Task(void *arg)
{
  int fd4 = -1, fd6 = -1;
#if LWIP_IPV4
  bool pktinfo4 = false;
#endif
  u32_t last_poll = NeonRTOS_Millis() - MDNS_NETIF_POLL_MS;
  (void)arg;

  memset(&mdns_iface, 0, sizeof(mdns_iface));
  for (;;) {
    u32_t now = NeonRTOS_Millis();
    bool stop;
    mdns_lock();
    stop = mdns_stopping;
    NeonRTOS_LockObjUnlock(&mdns_mutex);
    if (stop) break;

    if ((u32_t)(now - last_poll) >= MDNS_NETIF_POLL_MS) {
      struct mdns_interface fresh;
      last_poll = now;
      if (mdns_snapshot_get(&fresh)) {
        bool changed = memcmp(&mdns_iface, &fresh, sizeof(fresh)) != 0;
        bool opened = false;
        if (changed) {
          mdns_lock();
          mdns_ready = false;
          NeonRTOS_LockObjUnlock(&mdns_mutex);
#if LWIP_IPV4
          mdns_close_v4(fd4, &mdns_iface, &fresh);
#endif
#if LWIP_IPV6
          mdns_close_v6(fd6, &mdns_iface);
#endif
          fd4 = fd6 = -1;
          mdns_iface = fresh;
        }
#if LWIP_IPV4
        if (fd4 < 0 && mdns_iface.up && !ip4_addr_isany_val(mdns_iface.ip4)) {
          fd4 = mdns_open_v4(&mdns_iface, &pktinfo4);
          if (fd4 >= 0) opened = true;
        }
#endif
#if LWIP_IPV6
        if (fd6 < 0 && mdns_v6_usable(&mdns_iface)) {
          fd6 = mdns_open_v6(&mdns_iface);
          if (fd6 >= 0) opened = true;
        }
#endif
        mdns_lock();
        mdns_ready = fd4 >= 0 || fd6 >= 0;
        if (changed || opened) {
          mdns_default_hostname(&mdns_iface, mdns_active_host->name);
          mdns_notify_pending = true;
        }
        NeonRTOS_LockObjUnlock(&mdns_mutex);
      }
    }

    /* Socket ownership stays in this task; API requests just set a flag. */
    mdns_lock();
    stop = mdns_stopping;
    if (!stop && mdns_notify_pending && mdns_ready) {
      mdns_notify_pending = false;
#if LWIP_IPV4
      if (fd4 >= 0) mdns_announce(&mdns_iface, fd4, AF_INET);
#endif
#if LWIP_IPV6
      if (fd6 >= 0) mdns_announce(&mdns_iface, fd6, AF_INET6);
#endif
    }
    NeonRTOS_LockObjUnlock(&mdns_mutex);
    if (stop) break;

    if (fd4 < 0 && fd6 < 0) {
      NeonRTOS_Sleep(MDNS_POLL_MS);
    } else {
#if MDNS_USE_SELECT
      fd_set readset;
      struct timeval timeout;
      int maxfd = fd4 > fd6 ? fd4 : fd6;
      int rc;
      FD_ZERO(&readset);
      if (fd4 >= 0) FD_SET(fd4, &readset);
      if (fd6 >= 0) FD_SET(fd6, &readset);
      timeout.tv_sec = MDNS_POLL_MS / 1000;
      timeout.tv_usec = (MDNS_POLL_MS % 1000) * 1000;
      rc = select(maxfd + 1, &readset, NULL, NULL, &timeout);
      if (rc > 0) {
#if LWIP_IPV4
        if (fd4 >= 0 && FD_ISSET(fd4, &readset)) mdns_read_socket(fd4, AF_INET, pktinfo4);
#endif
#if LWIP_IPV6
        if (fd6 >= 0 && FD_ISSET(fd6, &readset)) mdns_read_socket(fd6, AF_INET6, false);
#endif
      } else if (rc < 0) {
        /* No tight error loop. Reopen sockets on the next network poll. */
        mdns_lock();
        mdns_ready = false;
        NeonRTOS_LockObjUnlock(&mdns_mutex);
#if LWIP_IPV4
        mdns_close_v4(fd4, &mdns_iface, NULL);
#endif
#if LWIP_IPV6
        mdns_close_v6(fd6, &mdns_iface);
#endif
        fd4 = fd6 = -1;
        NeonRTOS_Sleep(MDNS_POLL_MS);
      }
#else
#if LWIP_IPV4
      if (fd4 >= 0) mdns_read_socket(fd4, AF_INET, pktinfo4);
#endif
#if LWIP_IPV6
      if (fd6 >= 0) mdns_read_socket(fd6, AF_INET6, false);
#endif
#endif
    }
  }

  /* Only the owning task closes sockets, and only after it stops receiving. */
#if LWIP_IPV4
  {
    struct mdns_interface current;
    bool got = fd4 >= 0 && mdns_snapshot_get(&current);
    mdns_close_v4(fd4, &mdns_iface, got ? &current : NULL);
  }
#endif
#if LWIP_IPV6
  mdns_close_v6(fd6, &mdns_iface);
#endif
#if !LWIP_TCPIP_CORE_LOCKING
  sys_sem_free(&mdns_snapshot_sem);
#endif
  mdns_lock();
  mdns_release_memory();
  mdns_ready = false;
  mdns_notify_pending = false;
  mdns_stopping = false;
  mdns_running = false;
  NeonRTOS_LockObjUnlock(&mdns_mutex);
  NeonRTOS_TaskDelete(NULL);
}

int MDNS_SetHostName(const char *hostname)
{
  if (!mdns_valid_hostname(hostname)) return ERR_ARG;
  if (mdns_ensure_mutex() != ERR_OK) return ERR_MEM;
  mdns_lock();
  memcpy(mdns_config_hostname, hostname, strlen(hostname) + 1U);
  if (mdns_running && !mdns_stopping && mdns_active_host) {
    memcpy(mdns_active_host->name, hostname, strlen(hostname) + 1U);
    mdns_notify_pending = true;
  }
  NeonRTOS_LockObjUnlock(&mdns_mutex);
  return ERR_OK;
}

int MDNS_SetHostTTL(u32_t dns_ttl)
{
  if (!dns_ttl) return ERR_ARG;
  if (mdns_ensure_mutex() != ERR_OK) return ERR_MEM;
  mdns_lock();
  mdns_config_ttl = dns_ttl;
  if (mdns_running && !mdns_stopping && mdns_active_host) {
    mdns_active_host->dns_ttl = dns_ttl;
    mdns_notify_pending = true;
  }
  NeonRTOS_LockObjUnlock(&mdns_mutex);
  return ERR_OK;
}

/* Start the task and allocate its buffers now. Registration is allowed
 * immediately, even before DHCP or the multicast socket becomes ready. */
int MDNS_Init(void)
{
  int rc = ERR_OK;
  if (mdns_ensure_mutex() != ERR_OK) return ERR_MEM;
  mdns_lock();
  if (mdns_running) {
    rc = mdns_stopping ? ERR_INPROGRESS : ERR_OK;
    goto done;
  }
  mdns_active_host = (struct mdns_host *)mem_Malloc(sizeof(*mdns_active_host));
  if (!mdns_active_host) { rc = ERR_MEM; goto fail; }
  memset(mdns_active_host, 0, sizeof(*mdns_active_host));
  if (mdns_config_hostname[0])
    memcpy(mdns_active_host->name, mdns_config_hostname, strlen(mdns_config_hostname) + 1U);
  else
    memcpy(mdns_active_host->name, "W-Link", sizeof("W-Link"));
  mdns_active_host->dns_ttl = mdns_config_ttl;
  mdns_rx_data = (u8_t *)mem_Malloc(MDNS_RX_PACKET_SIZE + 1U);
  mdns_tx.data = (u8_t *)mem_Malloc(MDNS_OUTPACKET_SIZE);
  if (!mdns_rx_data || !mdns_tx.data) { rc = ERR_MEM; goto fail; }
#if !LWIP_TCPIP_CORE_LOCKING
  if (sys_sem_new(&mdns_snapshot_sem, 0) != ERR_OK) { rc = ERR_MEM; goto fail; }
#endif
  mdns_running = true;
  mdns_stopping = false;
  mdns_ready = false;
  mdns_notify_pending = true;
  if (NeonRTOS_TaskCreate(MDNS_Task, (const signed char *)"MDNS",
                          MDNS_TASK_STACK_SIZE, NULL, MDNS_TASK_PRIORITY,
                          NULL) != NeonRTOS_OK) {
#if !LWIP_TCPIP_CORE_LOCKING
    sys_sem_free(&mdns_snapshot_sem);
#endif
    rc = ERR_MEM;
    goto fail;
  }
  goto done;
fail:
  mdns_release_memory();
  mdns_running = mdns_stopping = mdns_ready = mdns_notify_pending = false;
done:
  NeonRTOS_LockObjUnlock(&mdns_mutex);
  return rc;
}

bool MDNS_IsReady(void)
{
  bool ready;
  if (!mdns_mutex_created) return false;
  mdns_lock();
  ready = mdns_running && !mdns_stopping && mdns_ready;
  NeonRTOS_LockObjUnlock(&mdns_mutex);
  return ready;
}

void MDNS_Send_Notify(void)
{
  if (!mdns_mutex_created) return;
  mdns_lock();
  if (mdns_running && !mdns_stopping) mdns_notify_pending = true;
  NeonRTOS_LockObjUnlock(&mdns_mutex);
}

int MDNS_DeInit(void)
{
  u32_t start;
  if (!mdns_mutex_created) return ERR_OK;
  mdns_lock();
  if (!mdns_running) {
    NeonRTOS_LockObjUnlock(&mdns_mutex);
    return ERR_OK;
  }
  mdns_stopping = true;
  mdns_ready = false;
  NeonRTOS_LockObjUnlock(&mdns_mutex);
  start = sys_now();
  for (;;) {
    bool running;
    mdns_lock();
    running = mdns_running;
    NeonRTOS_LockObjUnlock(&mdns_mutex);
    if (!running) return ERR_OK;
    if ((u32_t)(sys_now() - start) >= MDNS_STOP_TIMEOUT_MS) return ERR_TIMEOUT;
    NeonRTOS_Sleep(10);
  }
}


/**
 * @ingroup mdns
 * Add a service to the selected network interface.
 * @param name The name of the service
 * @param service The service type, like "_http"
 * @param proto The service protocol, DNSSD_PROTO_TCP for TCP ("_tcp") and DNSSD_PROTO_UDP
 *              for others ("_udp")
 * @param port The port the service listens to
 * @param dns_ttl Validity time in seconds to send out for service data in DNS replies
 * @param txt_fn Callback to get TXT data. Will be called each time a TXT reply is created to
 *               allow dynamic replies.
 * @param txt_userdata Userdata pointer for txt_fn
 * @return ERR_OK if the service was added to the netif, an err_t otherwise
 */
int MDNS_AddService(const char *name, const char *service, enum mdns_sd_proto proto,
                u16_t port, u32_t dns_ttl, service_get_txt_fn_t txt_fn,
                void *txt_userdata)
{
  int i;
  int slot = -1;
  int rc = ERR_OK;
  struct mdns_service *srv;
  struct mdns_host *mdns;

  if (!name || !name[0] || !service || service[0] != '_' || !service[1] ||
      strchr(service, '.') || !port || !dns_ttl ||
      strlen(name) > MDNS_LABEL_MAXLEN || strlen(service) > MDNS_LABEL_MAXLEN ||
      (proto != DNSSD_PROTO_TCP && proto != DNSSD_PROTO_UDP)) return ERR_ARG;

  if (!mdns_mutex_created) return ERR_IF;
  mdns_lock();
  if (!mdns_running || mdns_stopping || !mdns_active_host) {
    rc = ERR_IF;
    goto done;
  }
  mdns = mdns_active_host;
  for (i = 0; i < MDNS_MAX_SERVICES; i++) {
    struct mdns_service *existing = mdns->services[i];
    if (!existing) {
      if (slot < 0) slot = i;
    } else if (existing->proto == (u16_t)proto &&
               lwip_strnicmp(existing->service, service, MDNS_LABEL_MAXLEN + 1) == 0 &&
               lwip_strnicmp(existing->name, name, MDNS_LABEL_MAXLEN + 1) == 0) {
      rc = ERR_ALREADY;
      goto done;
    }
  }
  if (slot < 0) { rc = ERR_MEM; goto done; }
  srv = (struct mdns_service *)mem_Malloc(sizeof(*srv));
  if (!srv) { rc = ERR_MEM; goto done; }
  memset(srv, 0, sizeof(*srv));
  memcpy(srv->name, name, strlen(name) + 1);
  memcpy(srv->service, service, strlen(service) + 1);
  srv->txt_fn = txt_fn;
  srv->txt_userdata = txt_userdata;
  srv->proto = (u16_t)proto;
  srv->port = port;
  srv->dns_ttl = dns_ttl;
  mdns->services[slot] = srv;
  mdns_notify_pending = true;

done:
  NeonRTOS_LockObjUnlock(&mdns_mutex);
  return rc;
}

/**
 * @ingroup mdns
 * Call this function from inside the service_get_txt_fn_t callback to add text data.
 * Buffer for TXT data is 256 bytes, and each field is prefixed with a length byte.
 * @param service The service provided to the get_txt callback
 * @param txt String to add to the TXT field.
 * @param txt_len Length of string
 * @return ERR_OK if the string was added to the reply, an err_t otherwise
 */
int MDNS_AddServiceTxtItem(struct mdns_service *service, const char *txt, u8_t txt_len)
{
  struct mdns_domain *data;
  if (!service || (txt_len && !txt)) return ERR_ARG;
  data = &service->txtdata;
  /* TXT strings use a full 8-bit length, not DNS's 63-byte label limit. */
  if ((u32_t)data->length + 1U + txt_len > sizeof(data->name)) return ERR_MEM;
  data->name[data->length++] = txt_len;
  if (txt_len) {
    memcpy(&data->name[data->length], txt, txt_len);
    data->length += txt_len;
  }
  return ERR_OK;
}
