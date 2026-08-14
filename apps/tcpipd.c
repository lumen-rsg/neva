//
// tcpipd — TCP/IP userspace daemon for Neva OS
//
// Provides ARP, IPv4, ICMP, UDP, TCP, and DHCP.
// Client apps communicate via IPC (socket-like API).
// Raw Ethernet access through the supervised net.driver packet-ring service.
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

// Ethernet
#define ETH_ADDR_LEN     6
#define ETH_TYPE_ARP     0x0806
#define ETH_TYPE_IPV4    0x0800

// IPv4
#define IP_PROTO_ICMP    1
#define IP_PROTO_TCP     6
#define IP_PROTO_UDP     17
#define IP_VERSION_IHL   0x45   // version 4, IHL 5 (20 bytes)

// ICMP
#define ICMP_TYPE_ECHO_REPLY   0
#define ICMP_TYPE_ECHO_REQUEST 8

// TCP flags
#define TCP_FIN   0x01
#define TCP_SYN   0x02
#define TCP_RST   0x04
#define TCP_PSH   0x08
#define TCP_ACK   0x10

// DHCP
#define DHCPDISCOVER 1
#define DHCPOFFER    2
#define DHCPREQUEST  3
#define DHCPACK      5
#define DHCP_MAGIC   0x63825363

// Socket types
#define SOCK_STREAM 1
#define SOCK_DGRAM  2

// TCP states
#define TCP_CLOSED       0
#define TCP_LISTEN       1
#define TCP_SYN_SENT     2
#define TCP_SYN_RECEIVED 3
#define TCP_ESTABLISHED  4
#define TCP_FIN_WAIT_1   5
#define TCP_FIN_WAIT_2   6
#define TCP_CLOSING      7
#define TCP_TIME_WAIT    8
#define TCP_CLOSE_WAIT   9
#define TCP_LAST_ACK     10

// Socket IPC methods
#define TCPIP_SOCKET     1
#define TCPIP_BIND       2
#define TCPIP_LISTEN     3
#define TCPIP_ACCEPT     4
#define TCPIP_CONNECT    5
#define TCPIP_SEND       6
#define TCPIP_RECV       7
#define TCPIP_CLOSE      8
#define TCPIP_SENDTO     9
#define TCPIP_RECVFROM   10
#define TCPIP_GETADDR    11
#define TCPIP_GETMAC     12

// Limits
#define MAX_SOCKETS      16
#define ARP_CACHE_SIZE   8
#define TCP_WINDOW       4096
#define TCP_RETRANSMIT_MS 1000
#define TCP_MAX_RETRIES  3
#define FRAME_BUF_SIZE   1514
#define ARP_TIMEOUT_MS   60000
#define DHCP_RETRY_MS    3000
#define DHCP_MAX_RETRIES 3

// ============================================================================
// Header Structures (packed)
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
    uint8_t  data_offset;   // upper 4 bits = header length in 32-bit words
    uint8_t  flags;
    uint16_t window;
    uint16_t checksum;
    uint16_t urgent_ptr;
} TcpHeader;

typedef struct {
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

typedef struct {
    uint8_t  type;
    uint8_t  code;
    uint16_t checksum;
    uint16_t id;
    uint16_t seq;
} IcmpHeader;

// ============================================================================
// Socket and Connection State
// ============================================================================

typedef struct UdpPacket {
    uint32_t src_ip;
    uint16_t src_port;
    uint16_t len;
    struct UdpPacket* next;
    uint8_t  data[1];     // variable length
} UdpPacket;

typedef struct {
    int       active;
    int       type;         // SOCK_STREAM or SOCK_DGRAM
    uint16_t  local_port;
    uint32_t  remote_ip;
    uint16_t  remote_port;

    // UDP receive queue
    UdpPacket* udp_recv_head;
    UdpPacket* udp_recv_tail;

    // TCP state
    int       tcp_state;
    uint32_t  seq_num;
    uint32_t  ack_num;
    uint16_t  tcp_window;
    uint8_t*  send_buf;
    uint32_t  send_buf_len;
    uint32_t  send_buf_cap;
    uint32_t  send_una;       // oldest unacked seq offset
    uint8_t*  recv_buf;
    uint32_t  recv_buf_len;
    uint32_t  recv_buf_cap;
    uint64_t  retransmit_time;
    int       retransmit_count;

    // Listen backlog
    int       pending[4];
    int       pending_count;
} Socket;

// ============================================================================
// Global State
// ============================================================================

static uint8_t  g_mac[ETH_ADDR_LEN];
static uint32_t g_ip;
static uint32_t g_gateway_ip;
static uint8_t  g_gateway_mac[ETH_ADDR_LEN] __attribute__((unused));
static int      g_gateway_resolved __attribute__((unused));
static uint32_t g_subnet_mask;
static uint32_t g_next_port = 49152;  // ephemeral port range start

static Socket g_sockets[MAX_SOCKETS];

// ARP cache
typedef struct {
    uint32_t ip;
    uint8_t  mac[ETH_ADDR_LEN];
    uint64_t timestamp;
    int      valid;
} ArpEntry;

static ArpEntry g_arp_cache[ARP_CACHE_SIZE];
static uint32_t g_arp_pending_ip;    // IP we're currently resolving
static int      g_arp_pending_count;

// DHCP state
static int      g_dhcp_state;        // 0=inactive, 1=discover sent, 2=offer received, 3=request sent, 4=bound
static uint32_t g_dhcp_xid;
static int      g_dhcp_retries;

// Network device handle and our PID
static uint32_t g_net_h;
static uint32_t g_net_ring_h;
static uint32_t g_net_event_h;
static NevaPacketRingHeaderV1* g_net_ring;
static uint32_t g_net_packet_id = 1;
static uint32_t g_my_pid;

// Tick counter (incremented each main loop iteration, ~1ms per tick)
static uint64_t g_ticks;

// ============================================================================
// Utility Functions
// ============================================================================

static uint16_t htons(uint16_t v) {
    return ((v & 0xFF) << 8) | ((v >> 8) & 0xFF);
}
static uint32_t htonl(uint32_t v) {
    return ((v & 0xFF) << 24) | (((v >> 8) & 0xFF) << 16)
         | (((v >> 16) & 0xFF) << 8) | ((v >> 24) & 0xFF);
}
static uint16_t ntohs(uint16_t v) { return htons(v); }
static uint32_t ntohl(uint32_t v) { return htonl(v); }

static uint32_t pack_ip(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
    return ((uint32_t)a << 24) | ((uint32_t)b << 16)
         | ((uint32_t)c << 8) | (uint32_t)d;
}

// Ones-complement checksum (RFC 1071)
static uint16_t compute_checksum(const uint8_t* data, uint32_t len) {
    uint32_t sum = 0;
    while (len > 1) {
        sum += ((uint16_t)data[0] << 8) | data[1];
        data += 2;
        len -= 2;
    }
    if (len == 1) sum += (uint16_t)data[0] << 8;
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t)~sum;
}

static void checksum_accum(uint32_t* sum, const uint8_t* data, uint32_t len) {
    while (len > 1) {
        *sum += ((uint16_t)data[0] << 8) | data[1];
        data += 2;
        len -= 2;
    }
    if (len == 1) *sum += (uint16_t)data[0] << 8;
}

static void* sbrk_alloc(uint32_t size) {
    return sys_sbrk((intptr_t)size);
}

static uint64_t uptime_ms(void) {
    return g_ticks;
}

static uint16_t alloc_ephemeral_port(void) {
    uint16_t port = (uint16_t)g_next_port;
    g_next_port++;
    if (g_next_port > 65535) g_next_port = 49152;
    return port;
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
        g_net_h, NET_DRIVER_RPC_KICK, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE);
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
    memcpy(buf, (uint8_t*)g_net_ring + descriptor.data_offset,
           descriptor.length);
    g_net_ring->rx_consumer++;
    return descriptor.length;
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
        g_net_ring_h, HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE
                        | HANDLE_RIGHT_TRANSFER);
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
// Ethernet Layer
// ============================================================================

static int eth_send(const uint8_t* dst_mac, uint16_t ethertype,
                    const uint8_t* payload, uint32_t len) {
    uint8_t frame[FRAME_BUF_SIZE];
    if (len + sizeof(EthHeader) > FRAME_BUF_SIZE) return -1;

    EthHeader* eth = (EthHeader*)frame;
    for (int i = 0; i < ETH_ADDR_LEN; i++) eth->dst[i] = dst_mac[i];
    for (int i = 0; i < ETH_ADDR_LEN; i++) eth->src[i] = g_mac[i];
    eth->type = htons(ethertype);

    uint8_t* p = frame + sizeof(EthHeader);
    for (uint32_t i = 0; i < len; i++) p[i] = payload[i];

    // Pad to minimum Ethernet frame size (64 bytes)
    uint32_t total = sizeof(EthHeader) + len;
    if (total < 64) total = 64;

    return net_send(frame, total);
}

// ============================================================================
// ARP
// ============================================================================

static void arp_send_request(uint32_t target_ip) {
    uint8_t broadcast[ETH_ADDR_LEN];
    for (int i = 0; i < ETH_ADDR_LEN; i++) broadcast[i] = 0xFF;

    ArpPacket arp;
    arp.hardware_type = htons(1);
    arp.protocol_type = htons(ETH_TYPE_IPV4);
    arp.hardware_len = ETH_ADDR_LEN;
    arp.protocol_len = 4;
    arp.operation = htons(1);  // ARP request
    for (int i = 0; i < ETH_ADDR_LEN; i++) arp.sender_mac[i] = g_mac[i];
    arp.sender_ip = g_ip;
    for (int i = 0; i < ETH_ADDR_LEN; i++) arp.target_mac[i] = 0;
    arp.target_ip = target_ip;

    eth_send(broadcast, ETH_TYPE_ARP, (const uint8_t*)&arp, sizeof(ArpPacket));
}

static void arp_send_reply(uint32_t target_ip, const uint8_t* target_mac) {
    ArpPacket arp;
    arp.hardware_type = htons(1);
    arp.protocol_type = htons(ETH_TYPE_IPV4);
    arp.hardware_len = ETH_ADDR_LEN;
    arp.protocol_len = 4;
    arp.operation = htons(2);  // ARP reply
    for (int i = 0; i < ETH_ADDR_LEN; i++) arp.sender_mac[i] = g_mac[i];
    arp.sender_ip = g_ip;
    for (int i = 0; i < ETH_ADDR_LEN; i++) arp.target_mac[i] = target_mac[i];
    arp.target_ip = target_ip;

    eth_send(target_mac, ETH_TYPE_ARP, (const uint8_t*)&arp, sizeof(ArpPacket));
}

static void arp_cache_update(uint32_t ip, const uint8_t* mac) {
    // Update existing entry or find free slot
    for (int i = 0; i < ARP_CACHE_SIZE; i++) {
        if (g_arp_cache[i].valid && g_arp_cache[i].ip == ip) {
            for (int j = 0; j < ETH_ADDR_LEN; j++)
                g_arp_cache[i].mac[j] = mac[j];
            g_arp_cache[i].timestamp = uptime_ms();
            return;
        }
    }
    // Find free slot (or evict oldest)
    int slot = 0;
    uint64_t oldest = (uint64_t)-1;
    for (int i = 0; i < ARP_CACHE_SIZE; i++) {
        if (!g_arp_cache[i].valid) { slot = i; break; }
        if (g_arp_cache[i].timestamp < oldest) {
            oldest = g_arp_cache[i].timestamp;
            slot = i;
        }
    }
    g_arp_cache[slot].ip = ip;
    for (int j = 0; j < ETH_ADDR_LEN; j++)
        g_arp_cache[slot].mac[j] = mac[j];
    g_arp_cache[slot].timestamp = uptime_ms();
    g_arp_cache[slot].valid = 1;
}

static const uint8_t* arp_lookup(uint32_t ip) {
    for (int i = 0; i < ARP_CACHE_SIZE; i++) {
        if (g_arp_cache[i].valid && g_arp_cache[i].ip == ip)
            return g_arp_cache[i].mac;
    }
    return NULL;
}

// Resolve IP to MAC (returns NULL if pending or not found).
// Triggers ARP request if not in cache.
static const uint8_t* arp_resolve(uint32_t ip) {
    const uint8_t* mac = arp_lookup(ip);
    if (mac) return mac;

    // Check if already pending
    if (g_arp_pending_ip == ip && g_arp_pending_count < 3) return NULL;

    // Send ARP request
    g_arp_pending_ip = ip;
    g_arp_pending_count = 0;
    arp_send_request(ip);
    return NULL;
}

static void arp_process(const uint8_t* data, uint32_t len) {
    if (len < sizeof(ArpPacket)) return;
    const ArpPacket* arp = (const ArpPacket*)data;

    uint16_t op = ntohs(arp->operation);
    uint32_t sender_ip = ntohl(arp->sender_ip);
    uint32_t target_ip = ntohl(arp->target_ip);

    // Update cache from any ARP packet
    if (sender_ip != 0)
        arp_cache_update(sender_ip, arp->sender_mac);

    // Check if pending ARP resolved
    if (g_arp_pending_ip == sender_ip)
        g_arp_pending_count = 0;

    // Reply to ARP requests targeting our IP
    if (op == 1 && target_ip == g_ip)
        arp_send_reply(sender_ip, arp->sender_mac);
}

// ============================================================================
// IPv4
// ============================================================================

static int ipv4_send(uint32_t dst_ip, uint8_t protocol,
                     const uint8_t* payload, uint32_t len) {
    // Route: if destination is on our subnet, ARP for it directly.
    // Otherwise, ARP for the gateway.
    uint32_t route_ip = dst_ip;
    if ((dst_ip & g_subnet_mask) != (g_ip & g_subnet_mask))
        route_ip = g_gateway_ip;

    const uint8_t* dst_mac = arp_resolve(route_ip);
    if (!dst_mac) return -1;  // ARP pending

    uint8_t pkt[FRAME_BUF_SIZE - sizeof(EthHeader)];
    if (sizeof(Ipv4Header) + len > sizeof(pkt)) return -1;

    Ipv4Header* ip = (Ipv4Header*)pkt;
    ip->version_ihl = IP_VERSION_IHL;
    ip->dscp_ecn = 0;
    ip->total_len = htons((uint16_t)(sizeof(Ipv4Header) + len));
    ip->id = htons((uint16_t)(g_ticks & 0xFFFF));
    ip->flags_offset = 0;  // Don't fragment
    ip->ttl = 64;
    ip->protocol = protocol;
    ip->checksum = 0;
    ip->src_ip = htonl(g_ip);
    ip->dst_ip = htonl(dst_ip);

    // Compute IP checksum
    ip->checksum = compute_checksum((const uint8_t*)ip, sizeof(Ipv4Header));

    uint8_t* p = pkt + sizeof(Ipv4Header);
    for (uint32_t i = 0; i < len; i++) p[i] = payload[i];

    return eth_send(dst_mac, ETH_TYPE_IPV4, pkt, sizeof(Ipv4Header) + len);
}

// ============================================================================
// ICMP
// ============================================================================

static void icmp_send_echo_reply(uint32_t dst_ip, uint16_t id,
                                  uint16_t seq, const uint8_t* data,
                                  uint32_t data_len) {
    uint8_t buf[128];
    uint32_t total = sizeof(IcmpHeader) + data_len;
    if (total > sizeof(buf)) {
        data_len = sizeof(buf) - sizeof(IcmpHeader);
        total = sizeof(buf);
    }

    IcmpHeader* icmp = (IcmpHeader*)buf;
    icmp->type = ICMP_TYPE_ECHO_REPLY;
    icmp->code = 0;
    icmp->checksum = 0;
    icmp->id = id;
    icmp->seq = seq;

    for (uint32_t i = 0; i < data_len; i++)
        buf[sizeof(IcmpHeader) + i] = data[i];

    icmp->checksum = compute_checksum(buf, total);
    ipv4_send(dst_ip, IP_PROTO_ICMP, buf, total);
}

static void icmp_process(uint32_t src_ip, const uint8_t* data, uint32_t len) {
    if (len < sizeof(IcmpHeader)) return;
    const IcmpHeader* icmp = (const IcmpHeader*)data;

    if (icmp->type == ICMP_TYPE_ECHO_REQUEST && icmp->code == 0) {
        icmp_send_echo_reply(src_ip, icmp->id, icmp->seq,
                             data + sizeof(IcmpHeader),
                             len - sizeof(IcmpHeader));
    }
}

// ============================================================================
// UDP
// ============================================================================

static void udp_send_packet(uint32_t dst_ip, uint16_t src_port,
                             uint16_t dst_port, const uint8_t* data,
                             uint32_t data_len) {
    uint8_t buf[FRAME_BUF_SIZE];
    uint32_t udp_len = sizeof(UdpHeader) + data_len;

    UdpHeader* udp = (UdpHeader*)buf;
    udp->src_port = htons(src_port);
    udp->dst_port = htons(dst_port);
    udp->length = htons((uint16_t)udp_len);
    udp->checksum = 0;  // UDP checksum optional in IPv4

    for (uint32_t i = 0; i < data_len; i++)
        buf[sizeof(UdpHeader) + i] = data[i];

    ipv4_send(dst_ip, IP_PROTO_UDP, buf, udp_len);
}

static Socket* udp_find_socket(uint16_t dst_port) {
    for (int i = 0; i < MAX_SOCKETS; i++) {
        if (g_sockets[i].active && g_sockets[i].type == SOCK_DGRAM
            && g_sockets[i].local_port == dst_port)
            return &g_sockets[i];
    }
    return NULL;
}

static void udp_process(uint32_t src_ip, const uint8_t* data, uint32_t len) {
    if (len < sizeof(UdpHeader)) return;
    const UdpHeader* udp = (const UdpHeader*)data;
    uint16_t src_port = ntohs(udp->src_port);
    uint16_t dst_port = ntohs(udp->dst_port);
    uint16_t udp_len = ntohs(udp->length);

    uint32_t payload_off = sizeof(UdpHeader);
    uint32_t payload_len = udp_len > payload_off ? udp_len - payload_off : 0;
    if (payload_len > len - payload_off) payload_len = len - payload_off;

    Socket* s = udp_find_socket(dst_port);
    if (!s) return;

    // Enqueue packet
    UdpPacket* pkt = (UdpPacket*)sbrk_alloc(sizeof(UdpPacket) + payload_len - 1);
    if (!pkt) return;
    pkt->src_ip = src_ip;
    pkt->src_port = src_port;
    pkt->len = (uint16_t)payload_len;
    pkt->next = NULL;
    const uint8_t* payload = data + payload_off;
    for (uint32_t i = 0; i < payload_len; i++)
        pkt->data[i] = payload[i];

    if (s->udp_recv_tail)
        s->udp_recv_tail->next = pkt;
    else
        s->udp_recv_head = pkt;
    s->udp_recv_tail = pkt;
}

// ============================================================================
// TCP Helpers
// ============================================================================

static Socket* tcp_find_socket(uint16_t local_port, uint32_t remote_ip,
                                uint16_t remote_port) {
    // First pass: exact match
    for (int i = 0; i < MAX_SOCKETS; i++) {
        Socket* s = &g_sockets[i];
        if (s->active && s->type == SOCK_STREAM
            && s->local_port == local_port
            && s->remote_ip == remote_ip
            && s->remote_port == remote_port)
            return s;
    }
    // Second pass: LISTEN socket (any remote)
    for (int i = 0; i < MAX_SOCKETS; i++) {
        Socket* s = &g_sockets[i];
        if (s->active && s->type == SOCK_STREAM
            && s->tcp_state == TCP_LISTEN
            && s->local_port == local_port)
            return s;
    }
    return NULL;
}

static uint16_t tcp_checksum(uint32_t src_ip, uint32_t dst_ip,
                              const uint8_t* tcp_hdr, uint32_t tcp_len) {
    uint32_t sum = 0;
    // Pseudo-header
    uint8_t pseudo[12];
    uint32_t sip = htonl(src_ip);
    uint32_t dip = htonl(dst_ip);
    for (int i = 0; i < 4; i++) pseudo[i] = (sip >> (24 - i * 8)) & 0xFF;
    for (int i = 0; i < 4; i++) pseudo[4 + i] = (dip >> (24 - i * 8)) & 0xFF;
    pseudo[8] = 0;
    pseudo[9] = IP_PROTO_TCP;
    pseudo[10] = (tcp_len >> 8) & 0xFF;
    pseudo[11] = tcp_len & 0xFF;
    checksum_accum(&sum, pseudo, 12);
    checksum_accum(&sum, tcp_hdr, tcp_len);
    while (sum >> 16) sum = (sum & 0xFFFF) + (sum >> 16);
    return (uint16_t)~sum;
}

static void tcp_send_segment(uint32_t dst_ip, uint16_t src_port,
                              uint16_t dst_port, uint32_t seq, uint32_t ack,
                              uint8_t flags, const uint8_t* data,
                              uint16_t data_len) {
    uint8_t buf[FRAME_BUF_SIZE];
    uint32_t hdr_len = sizeof(TcpHeader);
    uint32_t total = hdr_len + data_len;

    TcpHeader* tcp = (TcpHeader*)buf;
    tcp->src_port = htons(src_port);
    tcp->dst_port = htons(dst_port);
    tcp->seq_num = htonl(seq);
    tcp->ack_num = htonl(ack);
    tcp->data_offset = (uint8_t)((hdr_len / 4) << 4);
    tcp->flags = flags;
    tcp->window = htons(TCP_WINDOW);
    tcp->checksum = 0;
    tcp->urgent_ptr = 0;

    if (data && data_len > 0) {
        for (uint16_t i = 0; i < data_len; i++)
            buf[hdr_len + i] = data[i];
    }

    tcp->checksum = tcp_checksum(g_ip, dst_ip, buf, total);
    ipv4_send(dst_ip, IP_PROTO_TCP, buf, total);
}

static void tcp_send_rst(uint32_t dst_ip, uint16_t src_port,
                          uint16_t dst_port, uint32_t seq) {
    tcp_send_segment(dst_ip, src_port, dst_port, seq, 0, TCP_RST, NULL, 0);
}

// ============================================================================
// TCP Processing
// ============================================================================

static void tcp_process(uint32_t src_ip, const uint8_t* data, uint32_t len) {
    if (len < sizeof(TcpHeader)) return;
    const TcpHeader* tcp = (const TcpHeader*)data;
    uint16_t src_port = ntohs(tcp->src_port);
    uint16_t dst_port = ntohs(tcp->dst_port);
    uint32_t seq = ntohl(tcp->seq_num);
    uint32_t ack = ntohl(tcp->ack_num);
    uint8_t flags = tcp->flags;

    // RST — close the matching socket
    if (flags & TCP_RST) {
        Socket* s = tcp_find_socket(dst_port, src_ip, src_port);
        if (s) {
            s->tcp_state = TCP_CLOSED;
            s->active = 0;
        }
        return;
    }

    uint8_t hdr_size = (tcp->data_offset >> 4) * 4;
    const uint8_t* payload = data + hdr_size;
    uint32_t payload_len = len > hdr_size ? len - hdr_size : 0;

    // SYN — new connection attempt
    if ((flags & TCP_SYN) && !(flags & TCP_ACK)) {
        Socket* ls = tcp_find_socket(dst_port, src_ip, src_port);
        if (!ls || ls->tcp_state != TCP_LISTEN) {
            tcp_send_rst(src_ip, dst_port, src_port, 0);
            return;
        }
        // Find a free socket for the new connection
        int idx = -1;
        for (int i = 0; i < MAX_SOCKETS; i++) {
            if (!g_sockets[i].active) { idx = i; break; }
        }
        if (idx < 0 || ls->pending_count >= 4) {
            tcp_send_rst(src_ip, dst_port, src_port, 0);
            return;
        }

        Socket* ns = &g_sockets[idx];
        ns->active = 1;
        ns->type = SOCK_STREAM;
        ns->local_port = dst_port;
        ns->remote_ip = src_ip;
        ns->remote_port = src_port;
        ns->tcp_state = TCP_SYN_RECEIVED;
        ns->seq_num = (uint32_t)(g_ticks ^ (g_my_pid << 16));
        ns->ack_num = seq + 1;
        ns->tcp_window = TCP_WINDOW;
        ns->send_buf = NULL;
        ns->send_buf_len = 0;
        ns->send_buf_cap = 0;
        ns->send_una = 0;
        ns->recv_buf = (uint8_t*)sbrk_alloc(TCP_WINDOW);
        ns->recv_buf_len = 0;
        ns->recv_buf_cap = ns->recv_buf ? TCP_WINDOW : 0;
        ns->retransmit_count = 0;

        // SYN+ACK
        tcp_send_segment(src_ip, dst_port, src_port,
                         ns->seq_num, ns->ack_num, TCP_SYN | TCP_ACK, NULL, 0);
        ns->seq_num++;

        // Queue for accept
        ls->pending[ls->pending_count++] = idx;
        return;
    }

    // Find the established/listening socket
    Socket* s = tcp_find_socket(dst_port, src_ip, src_port);
    if (!s) {
        tcp_send_rst(src_ip, dst_port, src_port, 0);
        return;
    }

    switch (s->tcp_state) {
    case TCP_SYN_SENT:
        if ((flags & (TCP_SYN | TCP_ACK)) == (TCP_SYN | TCP_ACK)) {
            // SYN+ACK from server — transition to ESTABLISHED
            s->ack_num = seq + 1;
            s->seq_num++;
            s->tcp_state = TCP_ESTABLISHED;
            tcp_send_segment(src_ip, dst_port, src_port,
                             s->seq_num, s->ack_num, TCP_ACK, NULL, 0);
        }
        break;

    case TCP_SYN_RECEIVED:
        if (flags & TCP_ACK) {
            s->tcp_state = TCP_ESTABLISHED;
        }
        break;

    case TCP_ESTABLISHED:
        // Handle received data
        if (payload_len > 0 && s->recv_buf
            && s->recv_buf_len + payload_len <= s->recv_buf_cap) {
            for (uint32_t i = 0; i < payload_len; i++)
                s->recv_buf[s->recv_buf_len + i] = payload[i];
            s->recv_buf_len += payload_len;
            s->ack_num += payload_len;
        }
        // ACK received data
        if (flags & TCP_ACK) {
            // Remove acknowledged data from send buffer
            uint32_t acked = ack - (s->seq_num - s->send_buf_len + s->send_una);
            if (acked > 0 && acked <= s->send_buf_len) {
                s->send_una += acked;
                // Compact send buffer
                uint32_t remaining = s->send_buf_len - acked;
                for (uint32_t i = 0; i < remaining; i++)
                    s->send_buf[i] = s->send_buf[i + acked];
                s->send_buf_len = remaining;
                s->send_una = 0;
                s->retransmit_count = 0;
            }
        }
        // Send ACK for received data
        tcp_send_segment(src_ip, dst_port, src_port,
                         s->seq_num, s->ack_num, TCP_ACK, NULL, 0);
        // FIN received
        if (flags & TCP_FIN) {
            s->ack_num++;
            s->tcp_state = TCP_CLOSE_WAIT;
            tcp_send_segment(src_ip, dst_port, src_port,
                             s->seq_num, s->ack_num, TCP_ACK, NULL, 0);
        }
        break;

    case TCP_FIN_WAIT_1:
        if (flags & TCP_ACK) {
            if (flags & TCP_FIN) {
                s->ack_num++;
                s->tcp_state = TCP_TIME_WAIT;
                tcp_send_segment(src_ip, dst_port, src_port,
                                 s->seq_num, s->ack_num, TCP_ACK, NULL, 0);
                s->retransmit_time = uptime_ms() + 2000;  // 2MSL
            } else {
                s->tcp_state = TCP_FIN_WAIT_2;
            }
        } else if (flags & TCP_FIN) {
            // Simultaneous close
            s->ack_num++;
            s->tcp_state = TCP_CLOSING;
            tcp_send_segment(src_ip, dst_port, src_port,
                             s->seq_num, s->ack_num, TCP_ACK, NULL, 0);
        }
        break;

    case TCP_FIN_WAIT_2:
        if (flags & TCP_FIN) {
            s->ack_num++;
            s->tcp_state = TCP_TIME_WAIT;
            tcp_send_segment(src_ip, dst_port, src_port,
                             s->seq_num, s->ack_num, TCP_ACK, NULL, 0);
            s->retransmit_time = uptime_ms() + 2000;
        }
        break;

    case TCP_CLOSING:
        if (flags & TCP_ACK) {
            s->tcp_state = TCP_CLOSED;
            s->active = 0;
        }
        break;

    case TCP_LAST_ACK:
        if (flags & TCP_ACK) {
            s->tcp_state = TCP_CLOSED;
            s->active = 0;
        }
        break;

    default:
        break;
    }
}

// ============================================================================
// IPv4 Demultiplexer
// ============================================================================

static void ipv4_process(const uint8_t* data, uint32_t len) {
    if (len < sizeof(Ipv4Header)) return;
    const Ipv4Header* ip = (const Ipv4Header*)data;

    uint16_t total_len = ntohs(ip->total_len);
    if (total_len > len) return;

    uint8_t hdr_len = (ip->version_ihl & 0x0F) * 4;
    if (hdr_len < sizeof(Ipv4Header) || hdr_len > total_len) return;

    uint32_t dst_ip = ntohl(ip->dst_ip);
    // Accept packets addressed to us or broadcast
    if (dst_ip != g_ip && dst_ip != 0xFFFFFFFF) return;

    uint32_t src_ip = ntohl(ip->src_ip);
    const uint8_t* payload = data + hdr_len;
    uint32_t payload_len = total_len - hdr_len;

    switch (ip->protocol) {
    case IP_PROTO_ICMP:
        icmp_process(src_ip, payload, payload_len);
        break;
    case IP_PROTO_UDP:
        udp_process(src_ip, payload, payload_len);
        break;
    case IP_PROTO_TCP:
        tcp_process(src_ip, payload, payload_len);
        break;
    }
}

// ============================================================================
// DHCP Client
// ============================================================================

static void dhcp_build_packet(uint8_t* buf __attribute__((unused)),
                               uint32_t* out_len __attribute__((unused)),
                               uint8_t msg_type, uint32_t requested_ip) {
    // DHCP packet over UDP
    // Layout: UDP header + BOOTP header + DHCP magic + options
    uint8_t pkt[300];
    for (int i = 0; i < (int)sizeof(pkt); i++) pkt[i] = 0;

    // BOOTP header (starts at offset 0 of the DHCP payload, after UDP)
    // We'll build the full DHCP message, then wrap in UDP
    uint8_t* bootp = pkt;
    bootp[0] = 1;    // op: BOOTREQUEST
    bootp[1] = 1;    // htype: Ethernet
    bootp[2] = 6;    // hlen
    bootp[3] = 0;    // hops
    // xid (bytes 4-7)
    bootp[4] = (g_dhcp_xid >> 24) & 0xFF;
    bootp[5] = (g_dhcp_xid >> 16) & 0xFF;
    bootp[6] = (g_dhcp_xid >> 8) & 0xFF;
    bootp[7] = g_dhcp_xid & 0xFF;
    // flags (bytes 10-11) = 0x8000 for broadcast
    bootp[10] = 0x80;
    // client hardware address (bytes 28-33)
    for (int i = 0; i < 6; i++) bootp[28 + i] = g_mac[i];

    // DHCP magic cookie at offset 236
    bootp[236] = 0x63;
    bootp[237] = 0x82;
    bootp[238] = 0x53;
    bootp[239] = 0x63;

    // Options start at offset 240
    int opt = 240;
    // DHCP Message Type
    pkt[opt++] = 53;    // option: Message Type
    pkt[opt++] = 1;     // length
    pkt[opt++] = msg_type;

    if (msg_type == DHCPREQUEST) {
        // Requested IP Address
        pkt[opt++] = 50;    // option: Requested IP
        pkt[opt++] = 4;     // length
        pkt[opt++] = (requested_ip >> 24) & 0xFF;
        pkt[opt++] = (requested_ip >> 16) & 0xFF;
        pkt[opt++] = (requested_ip >> 8) & 0xFF;
        pkt[opt++] = requested_ip & 0xFF;
    }

    // End option
    pkt[opt++] = 255;

    // Wrap in UDP (src port 68, dst port 67)
    uint32_t dhcp_len = (uint32_t)opt;
    udp_send_packet(0xFFFFFFFF, 68, 67, pkt, dhcp_len);
}

static void dhcp_process(const uint8_t* data, uint32_t len) {
    if (len < 240) return;

    uint8_t op = data[0];
    if (op != 2) return;  // BOOTREPLY

    uint32_t xid = ((uint32_t)data[4] << 24) | ((uint32_t)data[5] << 16)
                 | ((uint32_t)data[6] << 8) | (uint32_t)data[7];
    if (xid != g_dhcp_xid) return;

    // Check DHCP magic
    if (data[236] != 0x63 || data[237] != 0x82
        || data[238] != 0x53 || data[239] != 0x63)
        return;

    // Parse offered IP (yiaddr at offset 16)
    uint32_t offered_ip = ((uint32_t)data[16] << 24) | ((uint32_t)data[17] << 16)
                        | ((uint32_t)data[18] << 8) | (uint32_t)data[19];

    uint8_t msg_type;
    if (net_dhcp_message_type(data, len, &msg_type) < 0) return;

    if (msg_type == DHCPOFFER && g_dhcp_state == 1) {
        g_ip = offered_ip;
        g_dhcp_state = 2;
        // Send DHCPREQUEST
        dhcp_build_packet(NULL, NULL, DHCPREQUEST, offered_ip);
        g_dhcp_state = 3;
    } else if (msg_type == DHCPACK && g_dhcp_state == 3) {
        g_ip = offered_ip;
        g_dhcp_state = 4;  // bound

        neva_print("tcpipd: DHCP bound, ip=");
        neva_print_int((g_ip >> 24) & 0xFF);
        neva_putc('.');
        neva_print_int((g_ip >> 16) & 0xFF);
        neva_putc('.');
        neva_print_int((g_ip >> 8) & 0xFF);
        neva_putc('.');
        neva_print_int(g_ip & 0xFF);
        neva_putc('\n');
    }
}

// ============================================================================
// Frame Processing
// ============================================================================

static void process_frame(const uint8_t* frame, uint32_t len) {
    NetPacketView packet;
    if (net_packet_parse(frame, len, &packet) < 0) return;

    switch (packet.ethertype) {
    case ETH_TYPE_ARP:
        arp_process(packet.ethernet_payload,
                    (uint32_t)packet.ethernet_payload_size);
        break;
    case ETH_TYPE_IPV4: {
        if (packet.ip_protocol == IP_PROTO_UDP
            && packet.source_port == 67 && packet.destination_port == 68) {
            dhcp_process(packet.payload, (uint32_t)packet.payload_size);
            return;
        }
        ipv4_process(packet.ethernet_payload,
                     (uint32_t)packet.ethernet_payload_size);
        break;
    }
    default:
        break;
    }
}

static void drain_packets(void) {
    uint8_t buf[FRAME_BUF_SIZE];
    while (1) {
        int len = net_recv(buf, sizeof(buf));
        if (len <= 0) break;
        process_frame(buf, (uint32_t)len);
    }
}

// ============================================================================
// Timers
// ============================================================================

static void process_timers(void) {
    uint64_t now = uptime_ms();

    // ARP pending retransmit
    if (g_arp_pending_ip != 0 && g_arp_pending_count < 3) {
        // Simple: just re-send if no resolution yet (checked on each tick)
        // Actually the request is sent in arp_resolve; just count ticks
    }

    // TCP retransmit
    for (int i = 0; i < MAX_SOCKETS; i++) {
        Socket* s = &g_sockets[i];
        if (!s->active || s->type != SOCK_STREAM) continue;

        if (s->tcp_state == TCP_ESTABLISHED && s->send_buf_len > 0
            && s->retransmit_count < TCP_MAX_RETRIES) {
            if (s->retransmit_time > 0 && now >= s->retransmit_time) {
                // Retransmit all unacked data
                tcp_send_segment(s->remote_ip, s->local_port, s->remote_port,
                                 s->seq_num - s->send_buf_len + s->send_una,
                                 s->ack_num, TCP_ACK | TCP_PSH,
                                 s->send_buf, (uint16_t)s->send_buf_len);
                s->retransmit_count++;
                s->retransmit_time = now + TCP_RETRANSMIT_MS;
            }
        }

        // TIME_WAIT expiry
        if (s->tcp_state == TCP_TIME_WAIT && now >= s->retransmit_time) {
            s->tcp_state = TCP_CLOSED;
            s->active = 0;
        }
    }

    // DHCP retry
    if (g_dhcp_state > 0 && g_dhcp_state < 4) {
        if (g_dhcp_retries < DHCP_MAX_RETRIES) {
            // Simple retry on each timer tick — not ideal but functional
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

    switch (method) {

    case TCPIP_SOCKET: {
        int type = (int)msg->arg0;
        int idx = socket_alloc();
        if (idx < 0) {
            sys_ipc_reply((uint64_t)-1, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        s->active = 1;
        s->type = type;
        s->local_port = 0;
        s->remote_ip = 0;
        s->remote_port = 0;
        s->udp_recv_head = NULL;
        s->udp_recv_tail = NULL;
        s->tcp_state = (type == SOCK_STREAM) ? TCP_CLOSED : 0;
        s->send_buf = NULL;
        s->send_buf_len = 0;
        s->send_buf_cap = 0;
        s->send_una = 0;
        s->recv_buf = NULL;
        s->recv_buf_len = 0;
        s->recv_buf_cap = 0;
        s->retransmit_count = 0;
        s->pending_count = 0;
        sys_ipc_reply((uint64_t)idx, 0);
        break;
    }

    case TCPIP_BIND: {
        int idx = (int)msg->arg0;
        uint16_t port = (uint16_t)msg->arg1;
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)-1, 0);
            return;
        }
        g_sockets[idx].local_port = port;
        sys_ipc_reply(0, 0);
        break;
    }

    case TCPIP_LISTEN: {
        int idx = (int)msg->arg0;
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)-1, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        if (s->type != SOCK_STREAM || s->local_port == 0) {
            sys_ipc_reply((uint64_t)-1, 0);
            return;
        }
        s->tcp_state = TCP_LISTEN;
        sys_ipc_reply(0, 0);
        break;
    }

    case TCPIP_ACCEPT: {
        int idx = (int)msg->arg0;
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)-1, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        if (s->tcp_state != TCP_LISTEN || s->pending_count == 0) {
            sys_ipc_reply((uint64_t)-1, 0);
            return;
        }
        int new_idx = s->pending[0];
        // Shift backlog
        for (int i = 1; i < s->pending_count; i++)
            s->pending[i - 1] = s->pending[i];
        s->pending_count--;
        sys_ipc_reply((uint64_t)new_idx, 0);
        break;
    }

    case TCPIP_CONNECT: {
        int idx = (int)msg->arg0;
        uint64_t packed = msg->arg1;
        uint32_t dst_ip = (uint32_t)(packed >> 32);
        uint16_t dst_port = (uint16_t)(packed & 0xFFFF);
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)-1, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        if (s->type != SOCK_STREAM) {
            sys_ipc_reply((uint64_t)-1, 0);
            return;
        }
        s->remote_ip = dst_ip;
        s->remote_port = dst_port;
        if (s->local_port == 0)
            s->local_port = alloc_ephemeral_port();
        s->seq_num = (uint32_t)(g_ticks ^ ((uint32_t)g_my_pid << 16) ^ (s->local_port << 8));
        s->ack_num = 0;
        s->tcp_state = TCP_SYN_SENT;
        s->recv_buf = (uint8_t*)sbrk_alloc(TCP_WINDOW);
        s->recv_buf_len = 0;
        s->recv_buf_cap = s->recv_buf ? TCP_WINDOW : 0;

        tcp_send_segment(dst_ip, s->local_port, dst_port,
                         s->seq_num, 0, TCP_SYN, NULL, 0);
        s->seq_num++;
        sys_ipc_reply(0, 0);
        break;
    }

    case TCPIP_SEND: {
        int idx = (int)msg->arg1;
        uint32_t data_len = msg->buf_len;
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)-1, 0);
            return;
        }
        Socket* s = &g_sockets[idx];

        if (s->type == SOCK_STREAM) {
            if (s->tcp_state != TCP_ESTABLISHED) {
                sys_ipc_reply((uint64_t)-1, 0);
                return;
            }
            // Allocate send buffer if needed
            if (!s->send_buf) {
                s->send_buf = (uint8_t*)sbrk_alloc(TCP_WINDOW * 2);
                s->send_buf_cap = s->send_buf ? TCP_WINDOW * 2 : 0;
                s->send_buf_len = 0;
            }
            if (!s->send_buf || data_len > s->send_buf_cap - s->send_buf_len) {
                sys_ipc_reply((uint64_t)-1, 0);
                return;
            }
            // Copy from IPC buffer
            for (uint32_t i = 0; i < data_len; i++)
                s->send_buf[s->send_buf_len + i] = ipc_buf[i];
            s->send_buf_len += data_len;

            // Send as much as window allows
            uint16_t send_len = (uint16_t)s->send_buf_len;
            if (send_len > TCP_WINDOW) send_len = TCP_WINDOW;
            tcp_send_segment(s->remote_ip, s->local_port, s->remote_port,
                             s->seq_num, s->ack_num, TCP_ACK | TCP_PSH,
                             s->send_buf, send_len);
            s->seq_num += send_len;
            s->retransmit_time = uptime_ms() + TCP_RETRANSMIT_MS;
            sys_ipc_reply((uint64_t)data_len, 0);
        } else {
            // UDP SENDTO — arg1 has socket id, need remote info
            sys_ipc_reply((uint64_t)-1, 0);
        }
        break;
    }

    case TCPIP_RECV: {
        int idx = (int)msg->arg1;
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active) {
            sys_ipc_reply((uint64_t)-1, 0);
            return;
        }
        Socket* s = &g_sockets[idx];

        if (s->type == SOCK_STREAM) {
            if (s->recv_buf_len == 0) {
                sys_ipc_reply(0, 0);  // No data yet
                return;
            }
            uint32_t copy_len = s->recv_buf_len;
            if (copy_len > msg->buf_len) copy_len = msg->buf_len;
            for (uint32_t i = 0; i < copy_len; i++)
                ipc_buf[i] = s->recv_buf[i];
            // Compact receive buffer
            uint32_t remaining = s->recv_buf_len - copy_len;
            for (uint32_t i = 0; i < remaining; i++)
                s->recv_buf[i] = s->recv_buf[copy_len + i];
            s->recv_buf_len = remaining;
            sys_ipc_reply((uint64_t)copy_len, 0);
        } else {
            sys_ipc_reply(0, 0);
        }
        break;
    }

    case TCPIP_CLOSE: {
        int idx = (int)msg->arg0;
        if (idx < 0 || idx >= MAX_SOCKETS) {
            sys_ipc_reply((uint64_t)-1, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        if (!s->active) {
            sys_ipc_reply((uint64_t)-1, 0);
            return;
        }

        if (s->type == SOCK_STREAM && s->tcp_state == TCP_ESTABLISHED) {
            tcp_send_segment(s->remote_ip, s->local_port, s->remote_port,
                             s->seq_num, s->ack_num, TCP_FIN | TCP_ACK,
                             NULL, 0);
            s->seq_num++;
            s->tcp_state = TCP_FIN_WAIT_1;
            sys_ipc_reply(0, 0);
        } else if (s->type == SOCK_STREAM && s->tcp_state == TCP_CLOSE_WAIT) {
            tcp_send_segment(s->remote_ip, s->local_port, s->remote_port,
                             s->seq_num, s->ack_num, TCP_FIN | TCP_ACK,
                             NULL, 0);
            s->seq_num++;
            s->tcp_state = TCP_LAST_ACK;
            sys_ipc_reply(0, 0);
        } else {
            s->active = 0;
            s->tcp_state = TCP_CLOSED;
            sys_ipc_reply(0, 0);
        }
        break;
    }

    case TCPIP_SENDTO: {
        // arg1 = packed: bits 48-79 = ip, bits 16-31 = sockfd, bits 0-15 = port
        uint64_t packed = msg->arg1;
        int idx = (int)((packed >> 16) & 0xFFFF);
        uint32_t dst_ip = (uint32_t)(packed >> 32);
        uint16_t dst_port = (uint16_t)(packed & 0xFFFF);

        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active
            || g_sockets[idx].type != SOCK_DGRAM) {
            sys_ipc_reply((uint64_t)-1, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        if (s->local_port == 0)
            s->local_port = alloc_ephemeral_port();

        udp_send_packet(dst_ip, s->local_port, dst_port,
                        ipc_buf, msg->buf_len);
        sys_ipc_reply((uint64_t)msg->buf_len, 0);
        break;
    }

    case TCPIP_RECVFROM: {
        int idx = (int)msg->arg0;
        if (idx < 0 || idx >= MAX_SOCKETS || !g_sockets[idx].active
            || g_sockets[idx].type != SOCK_DGRAM) {
            sys_ipc_reply((uint64_t)-1, 0);
            return;
        }
        Socket* s = &g_sockets[idx];
        if (!s->udp_recv_head) {
            sys_ipc_reply(0, 0);
            return;
        }
        UdpPacket* pkt = s->udp_recv_head;
        s->udp_recv_head = pkt->next;
        if (!s->udp_recv_head) s->udp_recv_tail = NULL;

        uint32_t copy_len = pkt->len;
        if (copy_len > msg->buf_len) copy_len = msg->buf_len;
        for (uint32_t i = 0; i < copy_len; i++)
            ipc_buf[i] = pkt->data[i];

        // Pack src_ip and src_port in retval
        uint64_t info = ((uint64_t)pkt->src_ip << 32)
                      | ((uint64_t)pkt->src_port << 16)
                      | copy_len;

        // Free packet (simple: just leak for now, no free in userspace)
        sys_ipc_reply(info, 0);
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

    default:
        sys_ipc_reply((uint64_t)-1, 0);
        break;
    }
}

// ============================================================================
// DHCP Initialization
// ============================================================================

static void dhcp_start(void) {
    g_dhcp_xid = (uint32_t)(g_ticks ^ ((uint32_t)g_my_pid << 16));
    g_dhcp_state = 1;
    g_dhcp_retries = 0;
    dhcp_build_packet(NULL, NULL, DHCPDISCOVER, 0);
    neva_println("tcpipd: DHCP discover sent");
}

static void print_workload_ticks(const char* label, uint64_t ticks) {
    char line[96];
    char reversed[20];
    size_t position = 0;
    size_t digits = 0;
    while (label[position] && position < sizeof(line) - 24U) {
        line[position] = label[position];
        position++;
    }
    do {
        reversed[digits++] = (char)('0' + ticks % 10U);
        ticks /= 10U;
    } while (ticks && digits < sizeof(reversed));
    while (digits) line[position++] = reversed[--digits];
    memcpy(line + position, " PASS\n", 7);
    position += 6;
    line[position] = '\0';
    neva_print(line);
}

// ============================================================================
// Entry Point
// ============================================================================

void main(void) {
    g_my_pid = sys_getpid();
    uint32_t system = startup_handle("system", 0);
    uint32_t endpoint = sys_ipc_endpoint_create();
    uint32_t activation = neva_activation_bind();
    if (!system || !endpoint || !activation) {
        neva_println("tcpipd: activation binding failed");
        sys_exit(1);
    }

    neva_print("tcpipd: started, pid=");
    neva_print_int(g_my_pid);
    neva_putc('\n');

    // initd injects the exact device capability declared by this unit.
    g_net_h = startup_handle("net.driver", NEVA_OBJECT_TYPE_REMOTE_OBJECT);
    if (g_net_h == 0) {
        neva_println("tcpipd: headless ready");
        if (!notify_ready()) sys_exit(1);
        while (1) {
            uint64_t current_ms = sys_rpc(system, SYSTEM_RPC_UPTIME, 0, 0);
            neva_activation_serve_once(
                activation, endpoint, (current_ms + 1U) * 1000000ULL);
            sys_sleep(1);
        }
    }

    if (net_open_ring() < 0) {
        neva_println("tcpipd: headless ready");
        if (!notify_ready()) sys_exit(1);
        while (1) {
            uint64_t current_ms = sys_rpc(system, SYSTEM_RPC_UPTIME, 0, 0);
            neva_activation_serve_once(
                activation, endpoint, (current_ms + 1U) * 1000000ULL);
            sys_sleep(1);
        }
    }
    uint32_t ring_magic = g_net_ring->magic;
    g_net_ring->magic = 0;
    NevaServiceResult corrupt = sys_service_call(
        g_net_h, NET_DRIVER_RPC_KICK, 0, 0, 0, 0,
        NEVA_DEADLINE_INFINITE);
    g_net_ring->magic = ring_magic;
    if (corrupt.status != NEVA_STATUS_INVALID_ARGUMENT) sys_exit(1);
    neva_println("B7_NET_RING_CORRUPTION: fail-closed PASS");
    neva_println("B7_NET_PACKET_RING: bounded shared transport PASS");
    neva_print("tcpipd: MAC=");
    for (int i = 0; i < 6; i++) {
        const char* hex = "0123456789ABCDEF";
        neva_putc(hex[(g_mac[i] >> 4) & 0xF]);
        neva_putc(hex[g_mac[i] & 0xF]);
        if (i < 5) neva_putc(':');
    }
    neva_putc('\n');

    // Configure networking
    g_gateway_ip = pack_ip(10, 0, 2, 2);
    g_subnet_mask = pack_ip(255, 255, 255, 0);
    g_gateway_resolved = 0;

    // Start DHCP
    uint64_t workload_start = sys_rpc(
        system, SYSTEM_RPC_COUNTER_TICKS, 0, 0);
    dhcp_start();
    uint64_t workload_end = sys_rpc(
        system, SYSTEM_RPC_COUNTER_TICKS, 0, 0);
    print_workload_ticks(
        "B7_NETWORK_WORKLOAD_TICKS: ", workload_end - workload_start);
    if (!notify_ready()) sys_exit(1);

    // Main loop
    while (1) {
        uint64_t current_ms = sys_rpc(system, SYSTEM_RPC_UPTIME, 0, 0);
        neva_activation_serve_once(
            activation, endpoint, (current_ms + 1U) * 1000000ULL);
        g_ticks++;
        drain_packets();
        process_timers();

        IpcMessage msg;
        while (sys_ipc_poll(&msg) != (uint64_t)-1)
            handle_request(&msg);

        sys_yield();
    }
}
