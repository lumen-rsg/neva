//
// Pure packet validation for tcpipd's untrusted virtio-net input.
//

#include "net_packet.h"

#include <stddef.h>
#include <stdint.h>

#define ETH_HEADER_SIZE 14U
#define IPV4_HEADER_MIN 20U
#define UDP_HEADER_SIZE 8U
#define TCP_HEADER_MIN  20U
#define ICMP_HEADER_MIN 8U
#define ARP_PACKET_SIZE 28U
#define DHCP_FIXED_SIZE 240U

static uint16_t read_be16(const uint8_t* data) {
    return (uint16_t)((uint16_t)data[0] << 8 | data[1]);
}

int net_packet_parse(const void* frame, size_t size, NetPacketView* view) {
    if (!frame || !view || size < ETH_HEADER_SIZE) return -1;
    const uint8_t* bytes = frame;
    *view = (NetPacketView){0};
    view->ethertype = read_be16(bytes + 12);
    view->ethernet_payload = bytes + ETH_HEADER_SIZE;
    view->ethernet_payload_size = size - ETH_HEADER_SIZE;

    if (view->ethertype == NET_ETH_TYPE_ARP) {
        if (view->ethernet_payload_size < ARP_PACKET_SIZE) return -1;
        view->payload = view->ethernet_payload;
        view->payload_size = ARP_PACKET_SIZE;
        return 0;
    }
    if (view->ethertype != NET_ETH_TYPE_IPV4) return 0;

    const uint8_t* ip = view->ethernet_payload;
    size_t available = view->ethernet_payload_size;
    if (available < IPV4_HEADER_MIN || (ip[0] >> 4) != 4) return -1;
    size_t header_size = (size_t)(ip[0] & 0x0FU) * 4;
    uint16_t total_size = read_be16(ip + 2);
    uint16_t fragment = read_be16(ip + 6);
    if (header_size < IPV4_HEADER_MIN || header_size > total_size
        || total_size > available || (fragment & 0x3FFFU) != 0) {
        return -1;
    }

    view->ip_protocol = ip[9];
    view->transport = ip + header_size;
    view->transport_size = total_size - header_size;
    view->payload = view->transport;
    view->payload_size = view->transport_size;

    if (view->ip_protocol == NET_IP_PROTO_UDP) {
        if (view->transport_size < UDP_HEADER_SIZE) return -1;
        uint16_t udp_size = read_be16(view->transport + 4);
        if (udp_size < UDP_HEADER_SIZE || udp_size > view->transport_size) return -1;
        view->source_port = read_be16(view->transport);
        view->destination_port = read_be16(view->transport + 2);
        view->payload = view->transport + UDP_HEADER_SIZE;
        view->payload_size = udp_size - UDP_HEADER_SIZE;
    } else if (view->ip_protocol == NET_IP_PROTO_TCP) {
        if (view->transport_size < TCP_HEADER_MIN) return -1;
        size_t tcp_header_size = (size_t)(view->transport[12] >> 4) * 4;
        if (tcp_header_size < TCP_HEADER_MIN
            || tcp_header_size > view->transport_size) return -1;
        view->source_port = read_be16(view->transport);
        view->destination_port = read_be16(view->transport + 2);
        view->payload = view->transport + tcp_header_size;
        view->payload_size = view->transport_size - tcp_header_size;
    } else if (view->ip_protocol == NET_IP_PROTO_ICMP
               && view->transport_size < ICMP_HEADER_MIN) {
        return -1;
    }
    return 0;
}

int net_dhcp_message_type(const void* packet, size_t size, uint8_t* message_type) {
    if (!packet || !message_type || size < DHCP_FIXED_SIZE) return -1;
    const uint8_t* data = packet;
    if (data[236] != 0x63 || data[237] != 0x82
        || data[238] != 0x53 || data[239] != 0x63) {
        return -1;
    }

    uint8_t found = 0;
    size_t position = DHCP_FIXED_SIZE;
    while (position < size) {
        uint8_t option = data[position++];
        if (option == 255) break;
        if (option == 0) continue;
        if (position >= size) return -1;
        size_t option_size = data[position++];
        if (option_size > size - position) return -1;
        if (option == 53) {
            if (option_size != 1) return -1;
            found = data[position];
        }
        position += option_size;
    }
    if (found == 0) return -1;
    *message_type = found;
    return 0;
}
