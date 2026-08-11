//
// nettest — Userspace network device test for Neva OS
//
// Looks up the bounded "net0" catalog entry, prints its MAC address,
// sends a test broadcast Ethernet frame, and receives packets.
//

#include "libneva.h"

static void print_mac(const uint8_t* mac) {
    const char* digits = "0123456789ABCDEF";
    for (int i = 0; i < 6; i++) {
        neva_putc(digits[(mac[i] >> 4) & 0xF]);
        neva_putc(digits[mac[i] & 0xF]);
        if (i < 5) neva_putc(':');
    }
}

static void print_hex_byte(uint8_t b) {
    const char* digits = "0123456789ABCDEF";
    neva_putc(digits[(b >> 4) & 0xF]);
    neva_putc(digits[b & 0xF]);
}

void main(void) {
    // Look up the network device
    uint32_t net_h = neva_catalog_lookup("net0");
    if (net_h == 0) {
        neva_println("nettest: net0 not found");
        sys_exit(0);
    }

    // Get MAC address
    uint8_t mac[6];
    sys_rpc(net_h, NET_RPC_GET_MAC, (uint64_t)mac, 0);

    neva_print("nettest: MAC = ");
    print_mac(mac);
    neva_putc('\n');

    // Get link status
    uint64_t status = sys_rpc(net_h, NET_RPC_GET_STATUS, 0, 0);
    neva_print("nettest: link status = 0x");
    print_hex_byte((uint8_t)status);
    neva_putc('\n');

    // Build a test Ethernet broadcast frame
    uint8_t frame[64];
    memset(frame, 0, sizeof(frame));
    // Destination: broadcast
    for (int i = 0; i < 6; i++) frame[i] = 0xFF;
    // Source: our MAC
    for (int i = 0; i < 6; i++) frame[6 + i] = mac[i];
    // EtherType: 0x0800 (IPv4) — arbitrary test payload
    frame[12] = 0x08;
    frame[13] = 0x00;
    // Payload: "Neva nettest"
    const char* payload = "Neva nettest packet!";
    for (int i = 0; payload[i] && i < 46; i++)
        frame[14 + i] = (uint8_t)payload[i];

    // Send the frame
    int rc = (int)sys_rpc(net_h, NET_RPC_SEND, (uint64_t)frame, sizeof(frame));
    neva_print("nettest: send returned ");
    neva_print_int((uint64_t)rc);
    neva_putc('\n');

    // Receive packets in a loop
    neva_println("nettest: waiting for packets...");
    uint8_t rxbuf[1514];
    while (1) {
        int len = (int)sys_rpc(net_h, NET_RPC_RECV, (uint64_t)rxbuf, sizeof(rxbuf));
        if (len > 14) {
            neva_print("nettest: ");
            neva_print_int((uint64_t)len);
            neva_print(" bytes  dst=");
            print_mac(rxbuf);
            neva_print(" src=");
            print_mac(rxbuf + 6);
            neva_print(" type=0x");
            print_hex_byte(rxbuf[12]);
            print_hex_byte(rxbuf[13]);
            neva_putc('\n');
        } else {
            sys_yield();
        }
    }
}
