//
// tcpipd — TCP/IP userspace daemon for Neva OS
//
// Provides ARP, IPv4, ICMP, UDP, TCP, DHCP, and loopback over the supervised
// net.driver packet-ring service (or loopback-only in headless mode).
//

#include "libneva.h"
#include "device_service.h"
#include "net_packet.h"

#define INITD_CONTROL_READY 1U

static uint32_t startup_handle(const char* name, uint32_t type) {
    NevaStartupHandleV1 record;
    if (neva_startup_find(name, &record) != NEVA_STATUS_OK
        || (type != 0 && record.object_type != type)) {
        return NEVA_INVALID_HANDLE;
    }
    return record.handle;
}

static int notify_ready(void) {
    uint32_t control = startup_handle("control", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    const NevaStartupInfoV1* startup =
        (const NevaStartupInfoV1*)(uintptr_t)USER_STARTUP_INFO_BASE;
    NevaServiceResult result = sys_service_call(
        control, INITD_CONTROL_READY, startup->unit_id,
        startup->instance_generation, 0, 0, NEVA_DEADLINE_INFINITE);
    return control != 0 && result.status == NEVA_STATUS_OK;
}

// ============================================================================
// Protocol Constants
// ============================================================================

#define ETH_ADDR_LEN     6
#define ETH_TYPE_ARP     0x0806
#define ETH_TYPE_IPV4    0x0800

#define IP_PROTO_ICMP    1
#define IP_PROTO_TCP     6
#define IP_PROTO_UDP     17
#define IP_VERSION_IHL   0x45

#define ICMP_TYPE_ECHO_REPLY   0
#define ICMP_TYPE_ECHO_REQUEST 8

#define TCP_FIN   0x01
#define TCP_SYN   0x02
#define TCP_RST   0x04
#define TCP_PSH   0x08
#define TCP_ACK   0x10

#define DHCPDISCOVER 1
#define DHCPOFFER    2
#define DHCPREQUEST  3
#define DHCPACK      5

#define TCP_CLOSED       TCPIP_TCP_CLOSED
#define TCP_LISTEN       TCPIP_TCP_LISTEN
#define TCP_SYN_SENT     TCPIP_TCP_SYN_SENT
#define TCP_SYN_RECEIVED TCPIP_TCP_SYN_RECEIVED
#define TCP_ESTABLISHED  TCPIP_TCP_ESTABLISHED
#define TCP_FIN_WAIT_1   TCPIP_TCP_FIN_WAIT_1
#define TCP_FIN_WAIT_2   TCPIP_TCP_FIN_WAIT_2
#define TCP_CLOSING      TCPIP_TCP_CLOSING
#define TCP_TIME_WAIT    TCPIP_TCP_TIME_WAIT
#define TCP_CLOSE_WAIT   TCPIP_TCP_CLOSE_WAIT
#define TCP_LAST_ACK     TCPIP_TCP_LAST_ACK

#define MAX_SOCKETS       32
#define SOCK_BUF_CAP      8192U
#define MAX_UDP_PACKETS   32
#define UDP_PAYLOAD_MAX   1500U
#define MAX_PENDING_CONNS 8
#define ARP_CACHE_SIZE    8
#define ARP_PENDING_PKTS  4
#define LO_QUEUE_CAP      16
#define TCP_WINDOW        SOCK_BUF_CAP
#define TCP_MSS           1400U
#define TCP_RETRANSMIT_MS 500U
#define TCP_MAX_RETRIES   5
#define FRAME_BUF_SIZE    1514U
#define DHCP_RETRY_MS     500U
#define DHCP_MAX_RETRIES  6

// ============================================================================
// Header Structures
// ============================================================================

typedef struct {
    uint8_t  dst[ETH_ADDR_LEN];
    uint8_t  src[ETH_ADDR_LEN];
    uint16_t type;
} EthHeader;

typedef struct {
    uint8_t  version_ihl;
    uint8_t  dscp_ecn;
    uint16_t total_len;
    uint16_t id;
    uint16_t flags_offset;
    uint8_t  ttl;
    uint8_t  protocol;
    uint16_t checksum;
    uint32_t src_ip;
    uint32_t dst_ip;
} Ipv4Header;

typedef struct {
    uint16_t src_port;
    uint16_t dst_port;
    uint16_t length;
    uint16_t checksum;
} UdpHeader;

typedef struct {
    uint16_t src_port;
    uint16_t dst_port;
    uint32_t seq_num;
    uint32_t ack_num;
    uint8_t  data_offset;
    uint8_t  flags;
    uint16_t window;
    uint16_t checksum;
    uint16_t urgent_ptr;
} TcpHeader;

typedef struct __attribute__((packed)) {
    uint16_t hardware_type;
    uint16_t protocol_type;
    uint8_t  hardware_len;
    uint8_t  protocol_len;
    uint16_t operation;
    uint8_t  sender_mac[ETH_ADDR_LEN];
    uint32_t sender_ip;
    uint8_t  target_mac[ETH_ADDR_LEN];
    uint32_t target_ip;
} ArpPacket;

_Static_assert(sizeof(ArpPacket) == 28, "ArpPacket must be 28 bytes");

typedef struct {
    uint8_t  type;
    uint8_t  code;
    uint16_t checksum;
    uint16_t id;
    uint16_t seq;
} IcmpHeader;

// ============================================================================
// Static Pools & Socket State
// ============================================================================

typedef struct {
    uint8_t  used;
    uint32_t src_ip;
    uint16_t src_port;
    uint16_t len;
    int      next;
    uint8_t  data[UDP_PAYLOAD_MAX];
} UdpPacketSlot;

typedef struct {
    uint8_t  active;
    uint8_t  type;
    uint8_t  shut_rd;
    uint8_t  shut_wr;
    uint8_t  reuseaddr;
    uint8_t  nodelay;
    uint16_t refcount;
    uint32_t local_ip;
    uint16_t local_port;
    uint32_t remote_ip;
    uint16_t remote_port;
    int32_t  last_error;

    // UDP receive queue (indices into g_udp_pool)
    int      udp_head;
    int      udp_tail;
    int      udp_count;

    // TCP state
    int      tcp_state;
    uint32_t seq_num;
    uint32_t send_una_seq;
    uint32_t ack_num;
    uint32_t send_buf_len;
    uint32_t recv_buf_len;
    uint64_t retransmit_time;
    int      retransmit_count;

    // Listen backlog
    int      pending[MAX_PENDING_CONNS];
    int      pending_count;
} Socket;

typedef struct {
    uint32_t ip;
    uint8_t  mac[ETH_ADDR_LEN];
    uint64_t timestamp;
    uint8_t  valid;
} ArpEntry;

typedef struct {
    uint8_t  used;
    uint32_t route_ip;
    uint32_t len;
    uint8_t  pkt[FRAME_BUF_SIZE - sizeof(EthHeader)];
} ArpPendingPkt;

typedef struct {
    uint32_t src_ip;
    uint32_t dst_ip;
    uint8_t  protocol;
    uint16_t len;
    uint8_t  data[FRAME_BUF_SIZE - sizeof(EthHeader) - sizeof(Ipv4Header)];
} LoopbackPkt;

static uint8_t  g_mac[ETH_ADDR_LEN];
static uint32_t g_ip;
static uint32_t g_gateway_ip;
static uint32_t g_subnet_mask;
static uint32_t g_dns_ip;
static uint32_t g_next_port = 49152;
static int      g_net_ready = 0;

static Socket        g_sockets[MAX_SOCKETS];
static uint8_t       g_sock_send_bufs[MAX_SOCKETS][SOCK_BUF_CAP];
static uint8_t       g_sock_recv_bufs[MAX_SOCKETS][SOCK_BUF_CAP];
static UdpPacketSlot g_udp_pool[MAX_UDP_PACKETS];

static ArpEntry      g_arp_cache[ARP_CACHE_SIZE];
static ArpPendingPkt g_arp_pending[ARP_PENDING_PKTS];
static uint32_t      g_arp_pending_ip;
static uint64_t      g_arp_pending_time;
static int           g_arp_pending_count;

static LoopbackPkt   g_lo_queue[LO_QUEUE_CAP];
static uint32_t      g_lo_head = 0;
static uint32_t      g_lo_count = 0;

static int      g_dhcp_state;
static uint32_t g_dhcp_xid;
static int      g_dhcp_retries;
static uint64_t g_dhcp_retry_time;

static uint32_t g_system_h;
static uint32_t g_net_h;
static uint32_t g_net_ring_h;
static uint32_t g_net_event_h;
static NevaPacketRingHeaderV1* g_net_ring;
static uint32_t g_net_packet_id = 1;
static uint32_t g_my_pid;
static uint32_t g_state_event = 0;
static uint16_t g_ip_id = 1;

// ============================================================================
// Utility Functions
// ============================================================================

static uint16_t htons(uint16_t v) {
    return (uint16_t)(((v & 0xFFU) << 8) | ((v >> 8) & 0xFFU));
}
static uint32_t htonl(uint32_t v) {
    return ((v & 0xFFU) << 24) | (((v >> 8) & 0xFFU) << 16)
         | (((v >> 16) & 0xFFU) << 8) | ((v >> 24) & 0xFFU);
}
static uint16_t ntohs(uint16_t v) { return htons(v); }
static uint32_t ntohl(uint32_t v) { return htonl(v); }

static uint32_t pack_ip(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
    return ((uint32_t)a << 24) | ((uint32_t)b << 16)
         | ((uint32_t)c << 8) | (uint32_t)d;
}

static int is_loopback_ip(uint32_t ip) {
    return (ip >> 24) == 127U;
}

static uint64_t uptime_ms(void) {
    return g_system_h ? sys_rpc(g_system_h, SYSTEM_RPC_UPTIME, 0, 0) : 0;
}

static void tcpip_notify_state(void) {
    if (g_state_event) {
        (void)sys_event_signal(g_state_event, 64);
        (void)sys_handle_close(g_state_event);
        g_state_event = 0;
    }
}

static uint16_t compute_checksum(const uint8_t* data, uint32_t len) {
    uint32_t sum = 0;
    while (len > 1) {
        sum += ((uint32_t)data[0] << 8) | data[1];
        data += 2;
        len -= 2;
    }
    if (len == 1) sum += (uint32_t)data[0] << 8;
    while (sum >> 16) sum = (sum & 0xFFFFU) + (sum >> 16);
    return (uint16_t)~sum;
}

static void checksum_accum(uint32_t* sum, const uint8_t* data, uint32_t len) {
    while (len > 1) {
        *sum += ((uint32_t)data[0] << 8) | data[1];
        data += 2;
        len -= 2;
    }
    if (len == 1) *sum += (uint32_t)data[0] << 8;
}

static uint16_t alloc_ephemeral_port(void) {
    for (uint32_t tries = 0; tries < 16384U; tries++) {
        uint16_t port = (uint16_t)g_next_port;
        g_next_port++;
        if (g_next_port > 65535U) g_next_port = 49152U;
        int used = 0;
        for (int i = 0; i < MAX_SOCKETS; i++) {
            if (g_sockets[i].active && g_sockets[i].local_port == port) {
                used = 1;
                break;
            }
        }
        if (!used) return port;
    }
    return 49152U;
}

static int socket_index(const Socket* s) {
    return (int)(s - g_sockets);
}

static void free_udp_queue(Socket* s) {
    int cur = s->udp_head;
    while (cur >= 0) {
        int next = g_udp_pool[cur].next;
        g_udp_pool[cur].used = 0;
        g_udp_pool[cur].next = -1;
        cur = next;
    }
    s->udp_head = -1;
    s->udp_tail = -1;
    s->udp_count = 0;
}

// ============================================================================
// Network I/O
// ============================================================================

static int net_send(const uint8_t* frame, uint32_t len) {
    if (!g_net_ring || !frame || len == 0 || len > NEVA_PACKET_BYTES_MAX
        || g_net_ring->magic != NEVA_PACKET_RING_MAGIC
        || g_net_ring->tx_producer - g_net_ring->tx_consumer
               >= NEVA_PACKET_RING_DEPTH) {
        return -1;
    }
    uint32_t slot = g_net_ring->tx_producer % NEVA_PACKET_RING_DEPTH;
    uint32_t offset = neva_packet_tx_data_offset(slot);
    NevaPacketDescriptorV1* descriptors =
        (NevaPacketDescriptorV1*)((uint8_t*)g_net_ring + sizeof(*g_net_ring));
    memcpy((uint8_t*)g_net_ring + offset, frame, len);
    descriptors[slot] = (NevaPacketDescriptorV1){
        .packet_id = g_net_packet_id++,
        .length = (uint16_t)len,
        .flags = NEVA_PACKET_FLAG_TX,
        .data_offset = offset,
    };
    if (g_net_packet_id == 0) g_net_packet_id = 1;
    __asm__ volatile("dmb ish" ::: "memory");
    g_net_ring->tx_producer++;
    NevaServiceResult kicked = sys_service_call(
        g_net_h, NET_DRIVER_RPC_KICK, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
    __asm__ volatile("dmb ish" ::: "memory");
    return kicked.status == NEVA_STATUS_OK
            && descriptors[slot].status == NEVA_STATUS_OK
        ? 0 : -1;
}

static int net_recv(uint8_t* buf, uint32_t size) {
    if (!g_net_ring || !buf || size == 0) return -1;
    if (g_net_ring->rx_consumer == g_net_ring->rx_producer) {
        (void)sys_service_call(g_net_h, NET_DRIVER_RPC_KICK, 0, 0, 0, 0,
                               NEVA_DEADLINE_INFINITE);
    }
    __asm__ volatile("dmb ish" ::: "memory");
    if (g_net_ring->rx_consumer == g_net_ring->rx_producer) return 0;
    uint32_t slot = g_net_ring->rx_consumer % NEVA_PACKET_RING_DEPTH;
    NevaPacketDescriptorV1* descriptors =
        (NevaPacketDescriptorV1*)((uint8_t*)g_net_ring + sizeof(*g_net_ring))
        + NEVA_PACKET_RING_DEPTH;
    NevaPacketDescriptorV1 descriptor = descriptors[slot];
    if (descriptor.flags != NEVA_PACKET_FLAG_RX || descriptor.length == 0
        || descriptor.length > NEVA_PACKET_BYTES_MAX
        || descriptor.length > size
        || descriptor.data_offset != neva_packet_rx_data_offset(slot)) {
        return -1;
    }
    memcpy(buf, (uint8_t*)g_net_ring + descriptor.data_offset, descriptor.length);
    g_net_ring->rx_consumer++;
    return (int)descriptor.length;
}

static int net_open_ring(void) {
    NevaNetDriverInfoV1 info;
    NevaServiceResult queried = sys_service_call(
        g_net_h, NET_DRIVER_RPC_QUERY, (uint64_t)(uintptr_t)&info, 0, 0,
        sizeof(info), NEVA_DEADLINE_INFINITE);
    if (queried.status != NEVA_STATUS_OK
        || info.magic != NEVA_NET_DRIVER_INFO_MAGIC
        || info.maximum_packet_bytes != NEVA_PACKET_BYTES_MAX) {
        return -1;
    }
    memcpy(g_mac, info.mac, sizeof(g_mac));
    g_net_ring_h = sys_shm_create(NEVA_PACKET_RING_BYTES);
    int64_t event = sys_event_create(0, 1);
    if (!g_net_ring_h || event <= 0 || event > UINT32_MAX) return -1;
    g_net_event_h = (uint32_t)event;
    g_net_ring = (NevaPacketRingHeaderV1*)sys_shm_map(g_net_ring_h);
    uint32_t ring_transfer = sys_handle_dup(
        g_net_ring_h, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
    uint32_t event_transfer = sys_handle_dup(
        g_net_event_h, HANDLE_RIGHT_WRITE | HANDLE_RIGHT_TRANSFER);
    NevaPacketRingOpenV1 open = {
        .magic = NEVA_PACKET_RING_OPEN_MAGIC,
        .version = NEVA_DEVICE_SERVICE_ABI_VERSION,
        .size = sizeof(open),
        .ring_handle = ring_transfer,
        .event_handle = event_transfer,
        .queue_depth = NEVA_PACKET_RING_DEPTH,
        .maximum_packet_bytes = NEVA_PACKET_BYTES_MAX,
        .expected_generation = info.reset_generation,
    };
    NevaServiceResult opened = sys_service_call_pair(
        g_net_h, NET_DRIVER_RPC_OPEN_RING, (uint64_t)(uintptr_t)&open, 0,
        ring_transfer, event_transfer, sizeof(open), NEVA_DEADLINE_INFINITE);
    (void)sys_handle_close(ring_transfer);
    (void)sys_handle_close(event_transfer);
    return g_net_ring && g_net_ring != (void*)-1
            && opened.status == NEVA_STATUS_OK
        ? 0 : -1;
}

// ============================================================================
// Ethernet & ARP
// ============================================================================

static int eth_send(const uint8_t* dst_mac, uint16_t ethertype,
                    const uint8_t* payload, uint32_t len) {
    uint8_t frame[FRAME_BUF_SIZE];
    if (len + sizeof(EthHeader) > FRAME_BUF_SIZE) return -1;

    EthHeader* eth = (EthHeader*)frame;
    for (int i = 0; i < ETH_ADDR_LEN; i++) eth->dst[i] = dst_mac[i];
    for (int i = 0; i < ETH_ADDR_LEN; i++) eth->src[i] = g_mac[i];
    eth->type = htons(ethertype);
    memcpy(frame + sizeof(EthHeader), payload, len);

    uint32_t total = (uint32_t)sizeof(EthHeader) + len;
    if (total < 64U) {
        memset(frame + total, 0, 64U - total);
        total = 64U;
    }
    return net_send(frame, total);
}

static void arp_send_request(uint32_t target_ip) {
    uint8_t broadcast[ETH_ADDR_LEN] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
    ArpPacket arp;
    arp.hardware_type = htons(1);
    arp.protocol_type = htons(ETH_TYPE_IPV4);
    arp.hardware_len = ETH_ADDR_LEN;
    arp.protocol_len = 4;
    arp.operation = htons(1);
    memcpy(arp.sender_mac, g_mac, ETH_ADDR_LEN);
    arp.sender_ip = htonl(g_ip);
    memset(arp.target_mac, 0, ETH_ADDR_LEN);
    arp.target_ip = htonl(target_ip);
    (void)eth_send(broadcast, ETH_TYPE_ARP, (const uint8_t*)&arp, sizeof(ArpPacket));
}

static void arp_send_reply(uint32_t target_ip, const uint8_t* target_mac) {
    ArpPacket arp;
    arp.hardware_type = htons(1);
    arp.protocol_type = htons(ETH_TYPE_IPV4);
    arp.hardware_len = ETH_ADDR_LEN;
    arp.protocol_len = 4;
    arp.operation = htons(2);
    memcpy(arp.sender_mac, g_mac, ETH_ADDR_LEN);
    arp.sender_ip = htonl(g_ip);
    memcpy(arp.target_mac, target_mac, ETH_ADDR_LEN);
    arp.target_ip = htonl(target_ip);
    (void)eth_send(target_mac, ETH_TYPE_ARP, (const uint8_t*)&arp, sizeof(ArpPacket));
}

static void arp_cache_update(uint32_t ip, const uint8_t* mac) {
    for (int i = 0; i < ARP_CACHE_SIZE; i++) {
        if (g_arp_cache[i].valid && g_arp_cache[i].ip == ip) {
            memcpy(g_arp_cache[i].mac, mac, ETH_ADDR_LEN);
            g_arp_cache[i].timestamp = uptime_ms();
            return;
        }
    }
    int slot = 0;
    uint64_t oldest = UINT64_MAX;
    for (int i = 0; i < ARP_CACHE_SIZE; i++) {
        if (!g_arp_cache[i].valid) { slot = i; break; }
        if (g_arp_cache[i].timestamp < oldest) {
            oldest = g_arp_cache[i].timestamp;
            slot = i;
        }
    }
    g_arp_cache[slot].ip = ip;
    memcpy(g_arp_cache[slot].mac, mac, ETH_ADDR_LEN);
    g_arp_cache[slot].timestamp = uptime_ms();
    g_arp_cache[slot].valid = 1;
}

static const uint8_t* arp_lookup(uint32_t ip) {
    for (int i = 0; i < ARP_CACHE_SIZE; i++) {
        if (g_arp_cache[i].valid && g_arp_cache[i].ip == ip) {
            return g_arp_cache[i].mac;
        }
    }
    return NULL;
}

static const uint8_t* arp_resolve(uint32_t ip) {
    const uint8_t* mac = arp_lookup(ip);
    if (mac) return mac;
    if (g_arp_pending_ip == ip && g_arp_pending_count < 3) return NULL;
    g_arp_pending_ip = ip;
    g_arp_pending_count = 1;
    g_arp_pending_time = uptime_ms() + 200U;
    arp_send_request(ip);
    return NULL;
}

static void arp_flush_pending(uint32_t ip, const uint8_t* mac) {
    for (int i = 0; i < ARP_PENDING_PKTS; i++) {
        if (g_arp_pending[i].used && g_arp_pending[i].route_ip == ip) {
            (void)eth_send(mac, ETH_TYPE_IPV4, g_arp_pending[i].pkt, g_arp_pending[i].len);
            g_arp_pending[i].used = 0;
        }
    }
}

static void arp_process(const uint8_t* data, uint32_t len) {
    if (len < sizeof(ArpPacket)) return;
    const ArpPacket* arp = (const ArpPacket*)data;
    uint16_t op = ntohs(arp->operation);
    uint32_t sender_ip = ntohl(arp->sender_ip);
    uint32_t target_ip = ntohl(arp->target_ip);

    if (sender_ip != 0) {
        arp_cache_update(sender_ip, arp->sender_mac);
        arp_flush_pending(sender_ip, arp->sender_mac);
    }
    if (g_arp_pending_ip == sender_ip) {
        g_arp_pending_ip = 0;
        g_arp_pending_count = 0;
    }
    if (op == 1 && target_ip == g_ip) {
        arp_send_reply(sender_ip, arp->sender_mac);
    }
}

// ============================================================================
// IPv4 & Loopback
// ============================================================================

static int ipv4_send(uint32_t dst_ip, uint8_t protocol,
                     const uint8_t* payload, uint32_t len) {
    if (is_loopback_ip(dst_ip) || (g_ip != 0 && dst_ip == g_ip)) {
        if (g_lo_count >= LO_QUEUE_CAP
            || len > sizeof(g_lo_queue[0].data)) {
            return -1;
        }
        uint32_t slot = (g_lo_head + g_lo_count) % LO_QUEUE_CAP;
        g_lo_queue[slot].src_ip = is_loopback_ip(dst_ip) ? dst_ip : g_ip;
        g_lo_queue[slot].dst_ip = dst_ip;
        g_lo_queue[slot].protocol = protocol;
        g_lo_queue[slot].len = (uint16_t)len;
        if (len > 0) memcpy(g_lo_queue[slot].data, payload, len);
        g_lo_count++;
        return 0;
    }

    if (!g_net_ready) return -1;

    uint8_t pkt[FRAME_BUF_SIZE - sizeof(EthHeader)];
    if (sizeof(Ipv4Header) + len > sizeof(pkt)) return -1;

    Ipv4Header* ip = (Ipv4Header*)pkt;
    ip->version_ihl = IP_VERSION_IHL;
    ip->dscp_ecn = 0;
    ip->total_len = htons((uint16_t)(sizeof(Ipv4Header) + len));
    ip->id = htons(g_ip_id++);
    ip->flags_offset = 0;
    ip->ttl = 64;
    ip->protocol = protocol;
    ip->checksum = 0;
    ip->src_ip = htonl(g_ip);
    ip->dst_ip = htonl(dst_ip);
    ip->checksum = htons(compute_checksum((const uint8_t*)ip, sizeof(Ipv4Header)));
    if (len > 0) memcpy(pkt + sizeof(Ipv4Header), payload, len);

    uint32_t pkt_len = (uint32_t)sizeof(Ipv4Header) + len;
    if (dst_ip == 0xFFFFFFFFU) {
        uint8_t bcast[ETH_ADDR_LEN] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };
        return eth_send(bcast, ETH_TYPE_IPV4, pkt, pkt_len);
    }

    uint32_t route_ip = dst_ip;
    if ((dst_ip & g_subnet_mask) != (g_ip & g_subnet_mask)) {
        route_ip = g_gateway_ip;
    }
    const uint8_t* dst_mac = arp_resolve(route_ip);
    if (!dst_mac) {
        for (int i = 0; i < ARP_PENDING_PKTS; i++) {
            if (!g_arp_pending[i].used) {
                g_arp_pending[i].used = 1;
                g_arp_pending[i].route_ip = route_ip;
                g_arp_pending[i].len = pkt_len;
                memcpy(g_arp_pending[i].pkt, pkt, pkt_len);
                break;
            }
        }
        return 0;
    }
    return eth_send(dst_mac, ETH_TYPE_IPV4, pkt, pkt_len);
}

// ============================================================================
// ICMP
// ============================================================================

static void icmp_send_echo_reply(uint32_t dst_ip, uint16_t id,
                                  uint16_t seq, const uint8_t* data,
                                  uint32_t data_len) {
    uint8_t buf[128];
    uint32_t total = (uint32_t)sizeof(IcmpHeader) + data_len;
    if (total > sizeof(buf)) {
        data_len = (uint32_t)sizeof(buf) - (uint32_t)sizeof(IcmpHeader);
        total = sizeof(buf);
    }
    IcmpHeader* icmp = (IcmpHeader*)buf;
    icmp->type = ICMP_TYPE_ECHO_REPLY;
    icmp->code = 0;
    icmp->checksum = 0;
    icmp->id = id;
    icmp->seq = seq;
    if (data_len > 0) memcpy(buf + sizeof(IcmpHeader), data, data_len);
    icmp->checksum = htons(compute_checksum(buf, total));
    (void)ipv4_send(dst_ip, IP_PROTO_ICMP, buf, total);
}

static void icmp_process(uint32_t src_ip, const uint8_t* data, uint32_t len) {
    if (len < sizeof(IcmpHeader)) return;
    const IcmpHeader* icmp = (const IcmpHeader*)data;
    if (icmp->type == ICMP_TYPE_ECHO_REQUEST && icmp->code == 0) {
        icmp_send_echo_reply(src_ip, icmp->id, icmp->seq,
                             data + sizeof(IcmpHeader),
                             len - (uint32_t)sizeof(IcmpHeader));
    }
}

// ============================================================================
// UDP
// ============================================================================

static void udp_send_packet(uint32_t dst_ip, uint16_t src_port,
                            uint16_t dst_port, const uint8_t* data,
                            uint32_t data_len) {
    uint8_t buf[FRAME_BUF_SIZE];
    if (sizeof(UdpHeader) + data_len > sizeof(buf)) return;
    uint32_t udp_len = (uint32_t)sizeof(UdpHeader) + data_len;

    UdpHeader* udp = (UdpHeader*)buf;
    udp->src_port = htons(src_port);
    udp->dst_port = htons(dst_port);
    udp->length = htons((uint16_t)udp_len);
    udp->checksum = 0;
    if (data_len > 0) memcpy(buf + sizeof(UdpHeader), data, data_len);
    (void)ipv4_send(dst_ip, IP_PROTO_UDP, buf, udp_len);
}

static Socket* udp_find_socket(uint32_t dst_ip, uint16_t dst_port) {
    for (int i = 0; i < MAX_SOCKETS; i++) {
        Socket* s = &g_sockets[i];
        if (s->active && s->type == SOCK_DGRAM && s->local_port == dst_port
            && (s->local_ip == 0 || s->local_ip == dst_ip)) {
            return s;
        }
    }
    return NULL;
}

static void udp_process(uint32_t src_ip, uint32_t dst_ip,
                        const uint8_t* data, uint32_t len) {
    if (len < sizeof(UdpHeader)) return;
    const UdpHeader* udp = (const UdpHeader*)data;
    uint16_t src_port = ntohs(udp->src_port);
    uint16_t dst_port = ntohs(udp->dst_port);
    uint16_t udp_len = ntohs(udp->length);

    uint32_t payload_off = (uint32_t)sizeof(UdpHeader);
    uint32_t payload_len = udp_len > payload_off ? udp_len - payload_off : 0;
    if (payload_len > len - payload_off) payload_len = len - payload_off;
    if (payload_len > UDP_PAYLOAD_MAX) payload_len = UDP_PAYLOAD_MAX;

    Socket* s = udp_find_socket(dst_ip, dst_port);
    if (!s) return;

    int slot_idx = -1;
    for (int i = 0; i < MAX_UDP_PACKETS; i++) {
        if (!g_udp_pool[i].used) { slot_idx = i; break; }
    }
    if (slot_idx < 0) return;

    UdpPacketSlot* pkt = &g_udp_pool[slot_idx];
    pkt->used = 1;
    pkt->src_ip = src_ip;
    pkt->src_port = src_port;
    pkt->len = (uint16_t)payload_len;
    pkt->next = -1;
    if (payload_len > 0) memcpy(pkt->data, data + payload_off, payload_len);

    if (s->udp_tail >= 0) g_udp_pool[s->udp_tail].next = slot_idx;
    else s->udp_head = slot_idx;
    s->udp_tail = slot_idx;
    s->udp_count++;
    tcpip_notify_state();
}

// ============================================================================
// TCP
// ============================================================================

static Socket* tcp_find_socket(uint32_t dst_ip, uint16_t local_port,
                               uint32_t remote_ip, uint16_t remote_port) {
    for (int i = 0; i < MAX_SOCKETS; i++) {
        Socket* s = &g_sockets[i];
        if (s->active && s->type == SOCK_STREAM
            && s->tcp_state != TCP_LISTEN
            && s->local_port == local_port
            && s->remote_ip == remote_ip
            && s->remote_port == remote_port) {
            return s;
        }
    }
    for (int i = 0; i < MAX_SOCKETS; i++) {
        Socket* s = &g_sockets[i];
        if (s->active && s->type == SOCK_STREAM
            && s->tcp_state == TCP_LISTEN
            && s->local_port == local_port
            && (s->local_ip == 0 || s->local_ip == dst_ip)) {
            return s;
        }
    }
    return NULL;
}

static uint16_t tcp_checksum(uint32_t src_ip, uint32_t dst_ip,
                              const uint8_t* tcp_hdr, uint32_t tcp_len) {
    uint32_t sum = 0;
    uint8_t pseudo[12];
    uint32_t sip = htonl(src_ip);
    uint32_t dip = htonl(dst_ip);
    pseudo[0] = (uint8_t)(sip & 0xFFU);
    pseudo[1] = (uint8_t)((sip >> 8) & 0xFFU);
    pseudo[2] = (uint8_t)((sip >> 16) & 0xFFU);
    pseudo[3] = (uint8_t)((sip >> 24) & 0xFFU);
    pseudo[4] = (uint8_t)(dip & 0xFFU);
    pseudo[5] = (uint8_t)((dip >> 8) & 0xFFU);
    pseudo[6] = (uint8_t)((dip >> 16) & 0xFFU);
    pseudo[7] = (uint8_t)((dip >> 24) & 0xFFU);
    pseudo[8] = 0;
    pseudo[9] = IP_PROTO_TCP;
    pseudo[10] = (uint8_t)((tcp_len >> 8) & 0xFFU);
    pseudo[11] = (uint8_t)(tcp_len & 0xFFU);
    checksum_accum(&sum, pseudo, 12);
    checksum_accum(&sum, tcp_hdr, tcp_len);
    while (sum >> 16) sum = (sum & 0xFFFFU) + (sum >> 16);
    return (uint16_t)~sum;
}

static void tcp_send_segment(uint32_t src_ip, uint32_t dst_ip, uint16_t src_port,
                             uint16_t dst_port, uint32_t seq, uint32_t ack,
                             uint8_t flags, const uint8_t* data,
                             uint16_t data_len) {
    uint8_t buf[FRAME_BUF_SIZE];
    uint32_t hdr_len = (uint32_t)sizeof(TcpHeader);
    uint32_t total = hdr_len + data_len;
    if (total > sizeof(buf) - sizeof(Ipv4Header)) return;

    TcpHeader* tcp = (TcpHeader*)buf;
    tcp->src_port = htons(src_port);
    tcp->dst_port = htons(dst_port);
    tcp->seq_num = htonl(seq);
    tcp->ack_num = htonl(ack);
    tcp->data_offset = (uint8_t)((hdr_len / 4U) << 4);
    tcp->flags = flags;
    tcp->window = htons((uint16_t)TCP_WINDOW);
    tcp->checksum = 0;
    tcp->urgent_ptr = 0;
    if (data && data_len > 0) memcpy(buf + hdr_len, data, data_len);

    uint32_t eff_src = src_ip ? src_ip : (is_loopback_ip(dst_ip) ? dst_ip : g_ip);
    tcp->checksum = htons(tcp_checksum(eff_src, dst_ip, buf, total));
    (void)ipv4_send(dst_ip, IP_PROTO_TCP, buf, total);
}

static void tcp_send_rst(uint32_t src_ip, uint32_t dst_ip,
                         uint16_t src_port, uint16_t dst_port, uint32_t seq) {
    tcp_send_segment(src_ip, dst_ip, src_port, dst_port, seq, 0, TCP_RST, NULL, 0);
}

static uint32_t socket_ready_mask(const Socket* s) {
    if (!s || !s->active) return TCPIP_READY_ERR;
    uint32_t mask = 0;
    if (s->type == SOCK_DGRAM) {
        if (s->udp_count > 0) mask |= TCPIP_READY_READ;
        mask |= TCPIP_READY_WRITE;
        return mask;
    }
    if (s->tcp_state == TCP_LISTEN) {
        for (int i = 0; i < s->pending_count; i++) {
            int cidx = s->pending[i];
            if (cidx >= 0 && cidx < MAX_SOCKETS && g_sockets[cidx].active
                && g_sockets[cidx].tcp_state != TCP_SYN_RECEIVED) {
                mask |= TCPIP_READY_READ;
                break;
            }
        }
        return mask;
    }
    if (s->recv_buf_len > 0 || s->shut_rd
        || s->tcp_state == TCP_CLOSE_WAIT || s->tcp_state == TCP_LAST_ACK
        || s->tcp_state == TCP_TIME_WAIT || s->tcp_state == TCP_CLOSED) {
        mask |= TCPIP_READY_READ;
    }
    if (!s->shut_wr
        && (s->tcp_state == TCP_ESTABLISHED || s->tcp_state == TCP_CLOSE_WAIT)
        && s->send_buf_len < SOCK_BUF_CAP) {
        mask |= TCPIP_READY_WRITE;
    }
    if (s->tcp_state == TCP_CLOSE_WAIT || s->tcp_state == TCP_LAST_ACK
        || s->tcp_state == TCP_TIME_WAIT || s->tcp_state == TCP_CLOSED) {
        mask |= TCPIP_READY_HUP;
    }
    if (s->last_error != 0) mask |= TCPIP_READY_ERR;
    return mask;
}

static void tcp_process(uint32_t src_ip, uint32_t dst_ip,
                        const uint8_t* data, uint32_t len) {
    if (len < sizeof(TcpHeader)) return;
    const TcpHeader* tcp = (const TcpHeader*)data;
    uint16_t src_port = ntohs(tcp->src_port);
    uint16_t dst_port = ntohs(tcp->dst_port);
    uint32_t seq = ntohl(tcp->seq_num);
    uint32_t ack = ntohl(tcp->ack_num);
    uint8_t flags = tcp->flags;

    if (flags & TCP_RST) {
        Socket* s = tcp_find_socket(dst_ip, dst_port, src_ip, src_port);
        if (s && s->tcp_state != TCP_LISTEN) {
            s->last_error = (s->tcp_state == TCP_SYN_SENT)
                ? NEVA_STATUS_ACCESS_DENIED : NEVA_STATUS_PEER_CLOSED;
            s->tcp_state = TCP_CLOSED;
            tcpip_notify_state();
        }
        return;
    }

    uint8_t hdr_size = (uint8_t)((tcp->data_offset >> 4) * 4U);
    if (hdr_size < sizeof(TcpHeader) || hdr_size > len) return;
    const uint8_t* payload = data + hdr_size;
    uint32_t payload_len = len - hdr_size;

    if ((flags & TCP_SYN) && !(flags & TCP_ACK)) {
        Socket* ls = tcp_find_socket(dst_ip, dst_port, src_ip, src_port);
        if (!ls || ls->tcp_state != TCP_LISTEN) {
            tcp_send_rst(dst_ip, src_ip, dst_port, src_port, 0);
            return;
        }
        int idx = -1;
        for (int i = 0; i < MAX_SOCKETS; i++) {
            if (!g_sockets[i].active) { idx = i; break; }
        }
        if (idx < 0 || ls->pending_count >= MAX_PENDING_CONNS) {
            tcp_send_rst(dst_ip, src_ip, dst_port, src_port, 0);
            return;
        }
        Socket* ns = &g_sockets[idx];
        memset(ns, 0, sizeof(*ns));
        ns->active = 1;
        ns->refcount = 1;
        ns->type = SOCK_STREAM;
        ns->udp_head = -1;
        ns->udp_tail = -1;
        ns->local_ip = dst_ip;
        ns->local_port = dst_port;
        ns->remote_ip = src_ip;
        ns->remote_port = src_port;
        ns->tcp_state = TCP_SYN_RECEIVED;
        uint32_t isn = (uint32_t)(uptime_ms() ^ ((uint32_t)g_my_pid << 16) ^ ((uint32_t)idx << 8));
        ns->ack_num = seq + 1U;
        tcp_send_segment(ns->local_ip, src_ip, dst_port, src_port,
                         isn, ns->ack_num, TCP_SYN | TCP_ACK, NULL, 0);
        ns->seq_num = isn + 1U;
        ns->send_una_seq = ns->seq_num;
        ls->pending[ls->pending_count++] = idx;
        tcpip_notify_state();
        return;
    }

    Socket* s = tcp_find_socket(dst_ip, dst_port, src_ip, src_port);
    if (!s || s->tcp_state == TCP_LISTEN) {
        if (!(flags & TCP_RST)) {
            tcp_send_rst(dst_ip, src_ip, dst_port, src_port, (flags & TCP_ACK) ? ack : 0);
        }
        return;
    }

    switch (s->tcp_state) {
    case TCP_SYN_SENT:
        if ((flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK)) {
            s->ack_num = seq + 1U;
            s->send_una_seq = s->seq_num;
            s->tcp_state = TCP_ESTABLISHED;
            s->retransmit_count = 0;
            tcp_send_segment(s->local_ip, src_ip, dst_port, src_port,
                             s->seq_num, s->ack_num, TCP_ACK, NULL, 0);
            tcpip_notify_state();
        }
        break;

    case TCP_SYN_RECEIVED:
        if (flags & TCP_ACK) {
            s->tcp_state = TCP_ESTABLISHED;
            tcpip_notify_state();
        }
        break;

    case TCP_ESTABLISHED:
    case TCP_FIN_WAIT_1:
    case TCP_FIN_WAIT_2: {
        int sidx = socket_index(s);
        int send_ack = 0;
        int state_changed = 0;

        if ((flags & TCP_ACK) && s->send_buf_len > 0) {
            int32_t diff = (int32_t)(ack - s->send_una_seq);
            if (diff > 0 && (uint32_t)diff <= s->send_buf_len) {
                uint32_t acked = (uint32_t)diff;
                uint32_t rem = s->send_buf_len - acked;
                if (rem > 0) {
                    memmove(g_sock_send_bufs[sidx],
                            g_sock_send_bufs[sidx] + acked, rem);
                }
                s->send_buf_len = rem;
                s->send_una_seq += acked;
                s->retransmit_count = 0;
                state_changed = 1;
            }
        }

        if (payload_len > 0 && seq == s->ack_num) {
            uint32_t space = SOCK_BUF_CAP - s->recv_buf_len;
            uint32_t copy = payload_len <= space ? payload_len : space;
            if (copy > 0) {
                memcpy(g_sock_recv_bufs[sidx] + s->recv_buf_len, payload, copy);
                s->recv_buf_len += copy;
                s->ack_num += copy;
                send_ack = 1;
                state_changed = 1;
            }
        } else if (payload_len > 0) {
            send_ack = 1;
        }

        if (flags & TCP_FIN) {
            if (seq + payload_len == s->ack_num) s->ack_num++;
            send_ack = 1;
            state_changed = 1;
            if (s->tcp_state == TCP_ESTABLISHED) {
                s->tcp_state = TCP_CLOSE_WAIT;
            } else if (s->tcp_state == TCP_FIN_WAIT_1) {
                s->tcp_state = (flags & TCP_ACK) ? TCP_TIME_WAIT : TCP_CLOSING;
                if (s->tcp_state == TCP_TIME_WAIT) s->retransmit_time = uptime_ms() + 1000U;
            } else if (s->tcp_state == TCP_FIN_WAIT_2) {
                s->tcp_state = TCP_TIME_WAIT;
                s->retransmit_time = uptime_ms() + 1000U;
            }
        } else if (s->tcp_state == TCP_FIN_WAIT_1 && (flags & TCP_ACK)
                   && s->send_buf_len == 0) {
            s->tcp_state = TCP_FIN_WAIT_2;
            state_changed = 1;
        }

        if (send_ack) {
            tcp_send_segment(s->local_ip, src_ip, dst_port, src_port,
                             s->seq_num, s->ack_num, TCP_ACK, NULL, 0);
        }
        if (state_changed) tcpip_notify_state();
        break;
    }

    case TCP_CLOSING:
        if (flags & TCP_ACK) {
            s->tcp_state = TCP_CLOSED;
            if (s->refcount == 0) s->active = 0;
            tcpip_notify_state();
        }
        break;

    case TCP_LAST_ACK:
        if (flags & TCP_ACK) {
            s->tcp_state = TCP_CLOSED;
            if (s->refcount == 0) s->active = 0;
            tcpip_notify_state();
        }
        break;

    default:
        break;
    }
}

// ============================================================================
// IPv4 Demultiplexer & Loopback
// ============================================================================

static void ipv4_deliver_payload(uint32_t src_ip, uint32_t dst_ip,
                                 uint8_t protocol, const uint8_t* payload,
                                 uint32_t payload_len) {
    switch (protocol) {
    case IP_PROTO_ICMP:
        icmp_process(src_ip, payload, payload_len);
        break;
    case IP_PROTO_UDP:
        udp_process(src_ip, dst_ip, payload, payload_len);
        break;
    case IP_PROTO_TCP:
        tcp_process(src_ip, dst_ip, payload, payload_len);
        break;
    default:
        break;
    }
}

static void ipv4_process(const uint8_t* data, uint32_t len) {
    if (len < sizeof(Ipv4Header)) return;
    const Ipv4Header* ip = (const Ipv4Header*)data;
    uint16_t total_len = ntohs(ip->total_len);
    if (total_len > len) return;
    uint8_t hdr_len = (uint8_t)((ip->version_ihl & 0x0FU) * 4U);
    if (hdr_len < sizeof(Ipv4Header) || hdr_len > total_len) return;

    uint32_t dst_ip = ntohl(ip->dst_ip);
    if (dst_ip != g_ip && dst_ip != 0xFFFFFFFFU && !is_loopback_ip(dst_ip)) return;
    uint32_t src_ip = ntohl(ip->src_ip);
    ipv4_deliver_payload(src_ip, dst_ip, ip->protocol,
                         data + hdr_len, total_len - hdr_len);
}

static int drain_loopback(void) {
    int processed = 0;
    uint32_t budget = g_lo_count;
    while (budget > 0 && g_lo_count > 0) {
        LoopbackPkt pkt = g_lo_queue[g_lo_head];
        g_lo_head = (g_lo_head + 1U) % LO_QUEUE_CAP;
        g_lo_count--;
        budget--;
        processed = 1;
        ipv4_deliver_payload(pkt.src_ip, pkt.dst_ip, pkt.protocol,
                             pkt.data, pkt.len);
    }
    return processed;
}

// ============================================================================
// DHCP Client
// ============================================================================

static uint32_t g_dhcp_server_ip;

static void dhcp_parse_options(const uint8_t* data, uint32_t len) {
    uint32_t pos = 240U;
    while (pos < len) {
        uint8_t opt = data[pos++];
        if (opt == 0) continue;
        if (opt == 255) break;
        if (pos >= len) break;
        uint8_t olen = data[pos++];
        if (pos + olen > len) break;
        if (opt == 1 && olen == 4) {
            g_subnet_mask = ((uint32_t)data[pos] << 24)
                          | ((uint32_t)data[pos + 1] << 16)
                          | ((uint32_t)data[pos + 2] << 8)
                          | (uint32_t)data[pos + 3];
        } else if (opt == 3 && olen >= 4) {
            g_gateway_ip = ((uint32_t)data[pos] << 24)
                         | ((uint32_t)data[pos + 1] << 16)
                         | ((uint32_t)data[pos + 2] << 8)
                         | (uint32_t)data[pos + 3];
        } else if (opt == 6 && olen >= 4) {
            g_dns_ip = ((uint32_t)data[pos] << 24)
                     | ((uint32_t)data[pos + 1] << 16)
                     | ((uint32_t)data[pos + 2] << 8)
                     | (uint32_t)data[pos + 3];
        } else if (opt == 54 && olen == 4) {
            g_dhcp_server_ip = ((uint32_t)data[pos] << 24)
                             | ((uint32_t)data[pos + 1] << 16)
                             | ((uint32_t)data[pos + 2] << 8)
                             | (uint32_t)data[pos + 3];
        }
        pos += olen;
    }
}

static void dhcp_build_packet(uint8_t msg_type, uint32_t requested_ip) {
    uint8_t pkt[300];
    memset(pkt, 0, sizeof(pkt));
    pkt[0] = 1;
    pkt[1] = 1;
    pkt[2] = 6;
    pkt[4] = (uint8_t)((g_dhcp_xid >> 24) & 0xFFU);
    pkt[5] = (uint8_t)((g_dhcp_xid >> 16) & 0xFFU);
    pkt[6] = (uint8_t)((g_dhcp_xid >> 8) & 0xFFU);
    pkt[7] = (uint8_t)(g_dhcp_xid & 0xFFU);
    pkt[10] = 0x80;
    memcpy(pkt + 28, g_mac, 6);
    pkt[236] = 0x63;
    pkt[237] = 0x82;
    pkt[238] = 0x53;
    pkt[239] = 0x63;

    int opt = 240;
    pkt[opt++] = 53;
    pkt[opt++] = 1;
    pkt[opt++] = msg_type;
    if (msg_type == DHCPREQUEST) {
        pkt[opt++] = 50;
        pkt[opt++] = 4;
        pkt[opt++] = (uint8_t)((requested_ip >> 24) & 0xFFU);
        pkt[opt++] = (uint8_t)((requested_ip >> 16) & 0xFFU);
        pkt[opt++] = (uint8_t)((requested_ip >> 8) & 0xFFU);
        pkt[opt++] = (uint8_t)(requested_ip & 0xFFU);
        if (g_dhcp_server_ip != 0) {
            pkt[opt++] = 54;
            pkt[opt++] = 4;
            pkt[opt++] = (uint8_t)((g_dhcp_server_ip >> 24) & 0xFFU);
            pkt[opt++] = (uint8_t)((g_dhcp_server_ip >> 16) & 0xFFU);
            pkt[opt++] = (uint8_t)((g_dhcp_server_ip >> 8) & 0xFFU);
            pkt[opt++] = (uint8_t)(g_dhcp_server_ip & 0xFFU);
        }
    }
    pkt[opt++] = 255;
    udp_send_packet(0xFFFFFFFFU, 68, 67, pkt, sizeof(pkt));
}

static void dhcp_process(const uint8_t* data, uint32_t len) {
    if (len < 240 || data[0] != 2) return;
    uint32_t xid = ((uint32_t)data[4] << 24) | ((uint32_t)data[5] << 16)
                 | ((uint32_t)data[6] << 8) | (uint32_t)data[7];
    if (xid != g_dhcp_xid) return;
    if (data[236] != 0x63 || data[237] != 0x82
        || data[238] != 0x53 || data[239] != 0x63) return;

    uint32_t offered_ip = ((uint32_t)data[16] << 24) | ((uint32_t)data[17] << 16)
                        | ((uint32_t)data[18] << 8) | (uint32_t)data[19];
    uint8_t msg_type;
    if (net_dhcp_message_type(data, len, &msg_type) < 0) return;

    if (msg_type == DHCPOFFER && g_dhcp_state == 1) {
        dhcp_parse_options(data, len);
        g_dhcp_state = 2;
        dhcp_build_packet(DHCPREQUEST, offered_ip);
        g_dhcp_state = 3;
        g_dhcp_retry_time = uptime_ms() + DHCP_RETRY_MS;
    } else if (msg_type == DHCPACK && g_dhcp_state == 3) {
        g_ip = offered_ip;
        dhcp_parse_options(data, len);
        g_dhcp_state = 4;
        neva_print("tcpipd: DHCP bound, ip=");
        neva_print_int((g_ip >> 24) & 0xFFU);
        neva_putc('.');
        neva_print_int((g_ip >> 16) & 0xFFU);
        neva_putc('.');
        neva_print_int((g_ip >> 8) & 0xFFU);
        neva_putc('.');
        neva_print_int(g_ip & 0xFFU);
        neva_putc('\n');
    }
}

// ============================================================================
// Frame Processing & Timers
// ============================================================================

static void process_frame(const uint8_t* frame, uint32_t len) {
    NetPacketView packet;
    if (net_packet_parse(frame, len, &packet) < 0) return;
    switch (packet.ethertype) {
    case ETH_TYPE_ARP:
        arp_process(packet.ethernet_payload, (uint32_t)packet.ethernet_payload_size);
        break;
    case ETH_TYPE_IPV4:
        if (packet.ip_protocol == IP_PROTO_UDP
            && packet.source_port == 67 && packet.destination_port == 68) {
            dhcp_process(packet.payload, (uint32_t)packet.payload_size);
            return;
        }
        ipv4_process(packet.ethernet_payload, (uint32_t)packet.ethernet_payload_size);
        break;
    default:
        break;
    }
}

static int drain_packets(void) {
    if (!g_net_ready) return 0;
    uint8_t buf[FRAME_BUF_SIZE];
    int processed = 0;
    while (1) {
        int len = net_recv(buf, sizeof(buf));
        if (len <= 0) break;
        process_frame(buf, (uint32_t)len);
        processed = 1;
    }
    return processed;
}

static void process_timers(void) {
    uint64_t now = uptime_ms();

    if (g_net_ready && g_arp_pending_ip != 0 && now >= g_arp_pending_time) {
        if (g_arp_pending_count < 3) {
            g_arp_pending_count++;
            g_arp_pending_time = now + 200U;
            arp_send_request(g_arp_pending_ip);
        } else {
            g_arp_pending_ip = 0;
            g_arp_pending_count = 0;
        }
    }

    if (g_net_ready && g_dhcp_state > 0 && g_dhcp_state < 4
        && now >= g_dhcp_retry_time) {
        if (g_dhcp_retries < DHCP_MAX_RETRIES) {
            g_dhcp_retries++;
            g_dhcp_retry_time = now + DHCP_RETRY_MS;
            dhcp_build_packet(DHCPDISCOVER, 0);
        }
    }

    for (int i = 0; i < MAX_SOCKETS; i++) {
        Socket* s = &g_sockets[i];
        if (!s->active || s->type != SOCK_STREAM) continue;

        if (s->tcp_state == TCP_SYN_SENT && now >= s->retransmit_time) {
            if (s->retransmit_count < TCP_MAX_RETRIES) {
                tcp_send_segment(s->local_ip, s->remote_ip,
                                 s->local_port, s->remote_port,
                                 s->seq_num - 1U, 0, TCP_SYN, NULL, 0);
                s->retransmit_count++;
                s->retransmit_time = now + TCP_RETRANSMIT_MS;
            } else {
                s->last_error = NEVA_STATUS_TIMED_OUT;
                s->tcp_state = TCP_CLOSED;
                tcpip_notify_state();
            }
        }

        if ((s->tcp_state == TCP_ESTABLISHED || s->tcp_state == TCP_CLOSE_WAIT)
            && s->send_buf_len > 0 && s->retransmit_time > 0
            && now >= s->retransmit_time) {
            if (s->retransmit_count < TCP_MAX_RETRIES) {
                uint32_t seg = s->send_buf_len > TCP_MSS ? TCP_MSS : s->send_buf_len;
                tcp_send_segment(s->local_ip, s->remote_ip,
                                 s->local_port, s->remote_port,
                                 s->send_una_seq, s->ack_num,
                                 TCP_ACK | TCP_PSH, g_sock_send_bufs[i], (uint16_t)seg);
                s->retransmit_count++;
                s->retransmit_time = now + TCP_RETRANSMIT_MS;
            } else {
                s->last_error = NEVA_STATUS_TIMED_OUT;
                s->tcp_state = TCP_CLOSED;
                tcpip_notify_state();
            }
        }

        if (s->tcp_state == TCP_TIME_WAIT && now >= s->retransmit_time) {
            s->tcp_state = TCP_CLOSED;
            if (s->refcount == 0) s->active = 0;
            tcpip_notify_state();
        }
    }
}

// ============================================================================
// Socket API — IPC Request Handling
// ============================================================================

static int socket_alloc(void) {
    for (int i = 0; i < MAX_SOCKETS; i++) {
        if (!g_sockets[i].active) return i;
    }
    return -1;
}

static void handle_request(IpcMessage* msg) {
    uint32_t method = msg->method;
    uint8_t* ipc_buf = (uint8_t*)USER_IPCBUF_BASE;
    if (msg->handle != 0) (void)sys_handle_close(msg->handle);

    switch (method) {
    case TCPIP_SOCKET: {
        int type = (int)msg->arg0;
        if (type != SOCK_STREAM && type != SOCK_DGRAM) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED, 0);
            return;
        }
        int idx = socket_alloc();
        if (idx < 0) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_LIMIT_REACHED, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        memset(s, 0, sizeof(*s));
        s->active = 1;
        s->refcount = 1;
        s->type = type;
        s->udp_head = -1;
        s->udp_tail = -1;
        s->tcp_state = (type == SOCK_STREAM) ? TCP_CLOSED : 0;
        sys_ipc_reply((uint64_t)idx, 0);
        break;
    }

    case TCPIP_BIND: {
        int idx = (int)msg->arg0;
        uint32_t ip = (uint32_t)(msg->arg1 >> 32);
        uint16_t port = (uint16_t)(msg->arg1 & 0xFFFFU);
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        if (port == 0) port = alloc_ephemeral_port();
        Socket* s = &g_sockets[idx];
        for (int i = 0; i < MAX_SOCKETS; i++) {
            if (i == idx || !g_sockets[i].active || g_sockets[i].type != s->type
                || g_sockets[i].local_port != port) {
                continue;
            }
            if (g_sockets[i].local_ip == 0 || ip == 0 || g_sockets[i].local_ip == ip) {
                if (!s->reuseaddr || g_sockets[i].tcp_state == TCP_LISTEN) {
                    sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_ALREADY_EXISTS, 0);
                    return;
                }
            }
        }
        s->local_ip = ip;
        s->local_port = port;
        sys_ipc_reply(0, 0);
        break;
    }

    case TCPIP_LISTEN: {
        int idx = (int)msg->arg0;
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        if (s->type != SOCK_STREAM) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED, 0);
            return;
        }
        if (s->local_port == 0) s->local_port = alloc_ephemeral_port();
        s->tcp_state = TCP_LISTEN;
        sys_ipc_reply(0, 0);
        break;
    }

    case TCPIP_ACCEPT: {
        int idx = (int)msg->arg0;
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        if (s->tcp_state != TCP_LISTEN) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        int ready_pos = -1;
        for (int i = 0; i < s->pending_count; i++) {
            int cidx = s->pending[i];
            if (cidx >= 0 && cidx < MAX_SOCKETS && g_sockets[cidx].active
                && g_sockets[cidx].tcp_state != TCP_SYN_RECEIVED) {
                ready_pos = i;
                break;
            }
        }
        if (ready_pos < 0) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_WOULD_BLOCK, 0);
            return;
        }
        int new_idx = s->pending[ready_pos];
        for (int i = ready_pos + 1; i < s->pending_count; i++) {
            s->pending[i - 1] = s->pending[i];
        }
        s->pending_count--;
        sys_ipc_reply((uint64_t)new_idx, 0);
        break;
    }

    case TCPIP_CONNECT: {
        int idx = (int)msg->arg0;
        uint32_t dst_ip = (uint32_t)(msg->arg1 >> 32);
        uint16_t dst_port = (uint16_t)(msg->arg1 & 0xFFFFU);
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        if (dst_port == 0) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        if (s->type == SOCK_DGRAM) {
            s->remote_ip = dst_ip;
            s->remote_port = dst_port;
            if (s->local_port == 0) s->local_port = alloc_ephemeral_port();
            sys_ipc_reply(0, 0);
            return;
        }
        s->remote_ip = dst_ip;
        s->remote_port = dst_port;
        if (s->local_ip == 0) {
            s->local_ip = is_loopback_ip(dst_ip) ? dst_ip : g_ip;
        }
        if (s->local_port == 0) s->local_port = alloc_ephemeral_port();
        s->last_error = 0;
        s->send_buf_len = 0;
        s->recv_buf_len = 0;
        s->retransmit_count = 0;
        uint32_t isn = (uint32_t)(uptime_ms() ^ ((uint32_t)g_my_pid << 16)
                                  ^ ((uint32_t)s->local_port << 8) ^ (uint32_t)idx);
        s->tcp_state = TCP_SYN_SENT;
        tcp_send_segment(s->local_ip, dst_ip, s->local_port, dst_port,
                         isn, 0, TCP_SYN, NULL, 0);
        s->seq_num = isn + 1U;
        s->send_una_seq = s->seq_num;
        s->retransmit_time = uptime_ms() + TCP_RETRANSMIT_MS;
        sys_ipc_reply(0, 0);
        break;
    }

    case TCPIP_SEND: {
        int idx = (int)msg->arg1;
        uint32_t data_len = msg->buf_len;
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        if (s->type == SOCK_DGRAM) {
            if (s->remote_port == 0) {
                sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_STATE, 0);
                return;
            }
            if (s->local_port == 0) s->local_port = alloc_ephemeral_port();
            udp_send_packet(s->remote_ip, s->local_port, s->remote_port,
                            ipc_buf, data_len);
            sys_ipc_reply((uint64_t)data_len, 0);
            return;
        }
        if (s->shut_wr
            || (s->tcp_state != TCP_ESTABLISHED && s->tcp_state != TCP_CLOSE_WAIT)) {
            sys_ipc_reply((uint64_t)(int64_t)(s->last_error ? s->last_error
                                                            : NEVA_STATUS_PEER_CLOSED), 0);
            return;
        }
        uint32_t free_space = SOCK_BUF_CAP - s->send_buf_len;
        if (free_space == 0) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_WOULD_BLOCK, 0);
            return;
        }
        uint32_t accept = data_len <= free_space ? data_len : free_space;
        if (accept > 0) {
            memcpy(g_sock_send_bufs[idx] + s->send_buf_len, ipc_buf, accept);
            uint32_t off = 0;
            while (off < accept) {
                uint32_t seg = accept - off;
                if (seg > TCP_MSS) seg = TCP_MSS;
                tcp_send_segment(s->local_ip, s->remote_ip,
                                 s->local_port, s->remote_port,
                                 s->seq_num, s->ack_num, TCP_ACK | TCP_PSH,
                                 g_sock_send_bufs[idx] + s->send_buf_len + off,
                                 (uint16_t)seg);
                s->seq_num += seg;
                off += seg;
            }
            s->send_buf_len += accept;
            s->retransmit_time = uptime_ms() + TCP_RETRANSMIT_MS;
        }
        sys_ipc_reply((uint64_t)accept, 0);
        break;
    }

    case TCPIP_RECV: {
        int idx = (int)(msg->arg1 & 0xFFFFU);
        int peek = (int)((msg->arg1 >> 16) & 1U);
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        if (s->type == SOCK_DGRAM) {
            if (s->udp_head < 0) {
                sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_WOULD_BLOCK, 0);
                return;
            }
            int slot_idx = s->udp_head;
            UdpPacketSlot* pkt = &g_udp_pool[slot_idx];
            uint32_t copy_len = pkt->len <= msg->buf_len ? pkt->len : msg->buf_len;
            if (copy_len > 0) memcpy(ipc_buf, pkt->data, copy_len);
            if (!peek) {
                s->udp_head = pkt->next;
                if (s->udp_head < 0) s->udp_tail = -1;
                s->udp_count--;
                pkt->used = 0;
                pkt->next = -1;
            }
            sys_ipc_reply((uint64_t)copy_len, 0);
            return;
        }
        if (s->recv_buf_len > 0) {
            uint32_t copy_len = s->recv_buf_len <= msg->buf_len
                ? s->recv_buf_len : msg->buf_len;
            if (copy_len > 0) memcpy(ipc_buf, g_sock_recv_bufs[idx], copy_len);
            if (!peek && copy_len > 0) {
                uint32_t rem = s->recv_buf_len - copy_len;
                if (rem > 0) {
                    memmove(g_sock_recv_bufs[idx],
                            g_sock_recv_bufs[idx] + copy_len, rem);
                }
                s->recv_buf_len = rem;
            }
            sys_ipc_reply((uint64_t)copy_len, 0);
            return;
        }
        if (s->last_error != 0) {
            sys_ipc_reply((uint64_t)(int64_t)s->last_error, 0);
            return;
        }
        if (s->shut_rd || s->tcp_state == TCP_CLOSE_WAIT
            || s->tcp_state == TCP_LAST_ACK || s->tcp_state == TCP_TIME_WAIT
            || s->tcp_state == TCP_CLOSED) {
            sys_ipc_reply(0, 0);
            return;
        }
        sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_WOULD_BLOCK, 0);
        break;
    }

    case TCPIP_CLOSE: {
        int idx = (int)msg->arg0;
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        if (s->refcount > 1U) {
            s->refcount--;
            sys_ipc_reply(0, 0);
            return;
        }
        s->refcount = 0;
        if (s->type == SOCK_DGRAM) {
            free_udp_queue(s);
            s->active = 0;
            tcpip_notify_state();
            sys_ipc_reply(0, 0);
            return;
        }
        if (s->tcp_state == TCP_ESTABLISHED) {
            if (!s->shut_wr) {
                tcp_send_segment(s->local_ip, s->remote_ip,
                                 s->local_port, s->remote_port,
                                 s->seq_num, s->ack_num, TCP_FIN | TCP_ACK, NULL, 0);
                s->seq_num++;
                s->shut_wr = 1;
            }
            s->tcp_state = TCP_FIN_WAIT_1;
        } else if (s->tcp_state == TCP_CLOSE_WAIT) {
            if (!s->shut_wr) {
                tcp_send_segment(s->local_ip, s->remote_ip,
                                 s->local_port, s->remote_port,
                                 s->seq_num, s->ack_num, TCP_FIN | TCP_ACK, NULL, 0);
                s->seq_num++;
                s->shut_wr = 1;
            }
            s->tcp_state = TCP_LAST_ACK;
        } else if (s->tcp_state != TCP_TIME_WAIT) {
            s->tcp_state = TCP_CLOSED;
            s->active = 0;
        }
        tcpip_notify_state();
        sys_ipc_reply(0, 0);
        break;
    }

    case TCPIP_SENDTO: {
        uint64_t packed = msg->arg1;
        int idx = (int)((packed >> 16) & 0xFFFFU);
        uint32_t dst_ip = (uint32_t)(packed >> 32);
        uint16_t dst_port = (uint16_t)(packed & 0xFFFFU);
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active
            || g_sockets[idx].type != SOCK_DGRAM) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        if (s->local_port == 0) s->local_port = alloc_ephemeral_port();
        udp_send_packet(dst_ip, s->local_port, dst_port, ipc_buf, msg->buf_len);
        sys_ipc_reply((uint64_t)msg->buf_len, 0);
        break;
    }

    case TCPIP_RECVFROM: {
        int idx = (int)(msg->arg1 & 0xFFFFU);
        int peek = (int)((msg->arg1 >> 16) & 1U);
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active
            || g_sockets[idx].type != SOCK_DGRAM) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        if (msg->buf_len < sizeof(NevaTcpipUdpHeaderV1)) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_INVALID_ARGUMENT, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        if (s->udp_head < 0) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_WOULD_BLOCK, 0);
            return;
        }
        int slot_idx = s->udp_head;
        UdpPacketSlot* pkt = &g_udp_pool[slot_idx];
        uint32_t max_payload = msg->buf_len - (uint32_t)sizeof(NevaTcpipUdpHeaderV1);
        uint32_t copy_len = pkt->len <= max_payload ? pkt->len : max_payload;
        NevaTcpipUdpHeaderV1 hdr = {
            .src_ip = pkt->src_ip,
            .src_port = pkt->src_port,
            .data_len = pkt->len,
        };
        memcpy(ipc_buf, &hdr, sizeof(hdr));
        if (copy_len > 0) memcpy(ipc_buf + sizeof(hdr), pkt->data, copy_len);
        if (!peek) {
            s->udp_head = pkt->next;
            if (s->udp_head < 0) s->udp_tail = -1;
            s->udp_count--;
            pkt->used = 0;
            pkt->next = -1;
        }
        sys_ipc_reply((uint64_t)copy_len, 0);
        break;
    }

    case TCPIP_GETADDR:
        sys_ipc_reply((uint64_t)g_ip, 0);
        break;

    case TCPIP_GETMAC:
        sys_ipc_reply(((uint64_t)g_mac[0] << 40) | ((uint64_t)g_mac[1] << 32)
                     | ((uint64_t)g_mac[2] << 24) | ((uint64_t)g_mac[3] << 16)
                     | ((uint64_t)g_mac[4] << 8) | (uint64_t)g_mac[5], 0);
        break;

    case TCPIP_POLL: {
        int idx = (int)msg->arg0;
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)TCPIP_READY_ERR, 0);
            return;
        }
        sys_ipc_reply((uint64_t)socket_ready_mask(&g_sockets[idx]), 0);
        break;
    }

    case TCPIP_SHUTDOWN: {
        int idx = (int)msg->arg0;
        int how = (int)msg->arg1;
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        if (how == 0 || how == 2) s->shut_rd = 1;
        if ((how == 1 || how == 2) && !s->shut_wr) {
            s->shut_wr = 1;
            if (s->type == SOCK_STREAM
                && (s->tcp_state == TCP_ESTABLISHED || s->tcp_state == TCP_CLOSE_WAIT)) {
                tcp_send_segment(s->local_ip, s->remote_ip,
                                 s->local_port, s->remote_port,
                                 s->seq_num, s->ack_num, TCP_FIN | TCP_ACK, NULL, 0);
                s->seq_num++;
                s->tcp_state = (s->tcp_state == TCP_ESTABLISHED)
                    ? TCP_FIN_WAIT_1 : TCP_LAST_ACK;
            }
        }
        tcpip_notify_state();
        sys_ipc_reply(0, 0);
        break;
    }

    case TCPIP_GETSOCKNAME: {
        int idx = (int)msg->arg0;
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        uint32_t ip = s->local_ip ? s->local_ip : g_ip;
        sys_ipc_reply(((uint64_t)ip << 32) | (uint64_t)s->local_port, 0);
        break;
    }

    case TCPIP_GETPEERNAME: {
        int idx = (int)msg->arg0;
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        if (s->remote_port == 0) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_NOT_FOUND, 0);
            return;
        }
        sys_ipc_reply(((uint64_t)s->remote_ip << 32) | (uint64_t)s->remote_port, 0);
        break;
    }

    case TCPIP_GETSTATE: {
        int idx = (int)msg->arg0;
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        uint64_t val = ((uint64_t)(uint32_t)s->last_error << 32)
                     | (uint32_t)s->tcp_state;
        sys_ipc_reply(val, 0);
        break;
    }

    case TCPIP_DUP_EVENT: {
        if (!g_state_event) {
            int64_t ev = sys_event_create(0, 64);
            if (ev <= 0 || ev > UINT32_MAX) {
                sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY, 0);
                return;
            }
            g_state_event = (uint32_t)ev;
        }
        uint32_t dup = sys_handle_dup(
            g_state_event, HANDLE_RIGHT_READ | HANDLE_RIGHT_TRANSFER);
        if (!dup) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_NO_MEMORY, 0);
            return;
        }
        sys_ipc_reply(0, dup);
        (void)sys_handle_close(dup);
        break;
    }

    case TCPIP_GETDNS:
        sys_ipc_reply((uint64_t)g_dns_ip, 0);
        break;

    case TCPIP_SETOPT: {
        int idx = (int)msg->arg0;
        uint32_t opt = (uint32_t)(msg->arg1 >> 32);
        uint32_t val = (uint32_t)(msg->arg1 & 0xFFFFFFFFU);
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        if (opt == TCPIP_OPT_REUSEADDR) s->reuseaddr = val ? 1 : 0;
        else if (opt == TCPIP_OPT_NODELAY) s->nodelay = val ? 1 : 0;
        sys_ipc_reply(0, 0);
        break;
    }

    case TCPIP_ADDREF: {
        int idx = (int)msg->arg0;
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_BAD_HANDLE, 0);
            return;
        }
        g_sockets[idx].refcount++;
        sys_ipc_reply(0, 0);
        break;
    }

    default:
        sys_ipc_reply((uint64_t)(int64_t)NEVA_STATUS_NOT_SUPPORTED, 0);
        break;
    }
}

static void dhcp_start(void) {
    g_dhcp_xid = (uint32_t)(uptime_ms() ^ ((uint32_t)g_my_pid << 16));
    if (g_dhcp_xid == 0) g_dhcp_xid = 0x53494C54U;
    g_dhcp_state = 1;
    g_dhcp_retries = 0;
    g_dhcp_retry_time = uptime_ms() + DHCP_RETRY_MS;
    dhcp_build_packet(DHCPDISCOVER, 0);
    neva_println("tcpipd: DHCP discover sent");
}

void main(void) {
    g_my_pid = sys_getpid();
    g_system_h = startup_handle("system", 0);
    uint32_t endpoint = sys_ipc_endpoint_create();
    uint32_t activation = neva_activation_bind();
    if (!g_system_h || !endpoint || !activation) {
        neva_println("tcpipd: activation binding failed");
        sys_exit(1);
    }

    neva_print("tcpipd: started, pid=");
    neva_print_int(g_my_pid);
    neva_putc('\n');

    g_net_h = startup_handle("net.driver", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    if (g_net_h != 0 && net_open_ring() == 0) {
        uint32_t ring_magic = g_net_ring->magic;
        g_net_ring->magic = 0;
        NevaServiceResult corrupt = sys_service_call(
            g_net_h, NET_DRIVER_RPC_KICK, 0, 0, 0, 0, NEVA_DEADLINE_INFINITE);
        g_net_ring->magic = ring_magic;
        if (corrupt.status != NEVA_STATUS_INVALID_ARGUMENT) sys_exit(1);

        neva_println("B7_NET_RING_CORRUPTION: fail-closed PASS");
        neva_println("B7_NET_PACKET_RING: bounded shared transport PASS");
        neva_print("tcpipd: MAC=");
        for (int i = 0; i < 6; i++) {
            const char* hex = "0123456789ABCDEF";
            neva_putc(hex[(g_mac[i] >> 4) & 0xFU]);
            neva_putc(hex[g_mac[i] & 0xFU]);
            if (i < 5) neva_putc(':');
        }
        neva_putc('\n');

        g_net_ready = 1;
        g_gateway_ip = pack_ip(10, 0, 2, 2);
        g_subnet_mask = pack_ip(255, 255, 255, 0);
        g_dns_ip = pack_ip(10, 0, 2, 3);
        dhcp_start();
    } else {
        neva_println("tcpipd: headless ready");
    }

    if (!notify_ready()) sys_exit(1);

    while (1) {
        int busy = 1;
        while (busy) {
            busy = 0;
            if (drain_packets()) busy = 1;
            if (drain_loopback()) busy = 1;
            IpcMessage msg;
            while (sys_ipc_poll(&msg) != (uint64_t)-1) {
                handle_request(&msg);
                busy = 1;
            }
            if (drain_loopback()) busy = 1;
            process_timers();
        }
        uint64_t now = uptime_ms();
        neva_activation_serve_once(activation, endpoint, (now + 1U) * 1000000ULL);
    }
}
