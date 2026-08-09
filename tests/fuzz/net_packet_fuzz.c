#include "net_packet.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

static void mutate(uint8_t* seed, size_t seed_size,
                   const uint8_t* data, size_t size) {
    for (size_t i = 0; i < size; i++) {
        size_t position = (i * 43U + data[i]) % seed_size;
        seed[position] ^= data[i];
    }
}

int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    NetPacketView view;
    uint8_t message_type;
    (void)net_packet_parse(data, size, &view);
    (void)net_dhcp_message_type(data, size, &message_type);

    uint8_t frame[42] = {0};
    frame[12] = 0x08;
    frame[13] = 0x00;
    frame[14] = 0x45;
    frame[16] = 0;
    frame[17] = 28;
    frame[23] = NET_IP_PROTO_UDP;
    frame[34] = 0;
    frame[35] = 67;
    frame[36] = 0;
    frame[37] = 68;
    frame[38] = 0;
    frame[39] = 8;
    mutate(frame, sizeof(frame), data, size);
    (void)net_packet_parse(frame, sizeof(frame), &view);

    uint8_t dhcp[256] = {0};
    dhcp[236] = 0x63;
    dhcp[237] = 0x82;
    dhcp[238] = 0x53;
    dhcp[239] = 0x63;
    dhcp[240] = 53;
    dhcp[241] = 1;
    dhcp[242] = 2;
    dhcp[243] = 255;
    mutate(dhcp, sizeof(dhcp), data, size);
    (void)net_dhcp_message_type(dhcp, sizeof(dhcp), &message_type);
    return 0;
}
