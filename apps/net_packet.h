//
// Length-checked Ethernet/IPv4 transport parser shared with host fuzz tests.
//
#pragma once

#include <stddef.h>
#include <stdint.h>

#define NET_ETH_TYPE_IPV4 0x0800U
#define NET_ETH_TYPE_ARP  0x0806U
#define NET_IP_PROTO_ICMP 1U
#define NET_IP_PROTO_TCP  6U
#define NET_IP_PROTO_UDP  17U

typedef struct {
    uint16_t ethertype;
    uint8_t ip_protocol;
    const uint8_t* ethernet_payload;
    size_t ethernet_payload_size;
    const uint8_t* transport;
    size_t transport_size;
    const uint8_t* payload;
    size_t payload_size;
    uint16_t source_port;
    uint16_t destination_port;
} NetPacketView;

// Returns 0 for a structurally valid supported frame and -1 for malformed data.
int net_packet_parse(const void* frame, size_t size, NetPacketView* view);

// Parse a bounded DHCP option stream after the fixed 240-byte BOOTP prefix.
int net_dhcp_message_type(const void* packet, size_t size, uint8_t* message_type);
