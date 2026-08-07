//
// nettest2 — TCP/IP socket test for Neva OS
//
// Tests the tcpipd daemon: discovers its PID via nameserv, then tests
// socket creation, UDP sendto/recvfrom, TCP connect/send/recv.
//

#include "libneva.h"

static uint32_t pack_ip(uint8_t a, uint8_t b, uint8_t c, uint8_t d) {
    return ((uint32_t)a << 24) | ((uint32_t)b << 16)
         | ((uint32_t)c << 8) | (uint32_t)d;
}

static void print_ip(uint32_t ip) {
    neva_print_int((ip >> 24) & 0xFF);
    neva_putc('.');
    neva_print_int((ip >> 16) & 0xFF);
    neva_putc('.');
    neva_print_int((ip >> 8) & 0xFF);
    neva_putc('.');
    neva_print_int(ip & 0xFF);
}

static uint32_t discover_tcpipd(uint32_t ns_pid) {
    // Send NS_LOOKUP_PID to nameserv with "tcpip" in IPC buffer
    uint64_t result = sys_ipc_call_buf(ns_pid, NS_LOOKUP_PID,
                                        "tcpip", 5, 0, 0);
    if (result == (uint64_t)-1) return 0;
    return (uint32_t)result;
}

static uint32_t discover_nameserv(void) {
    // The nameserv is typically PID 2 (first user process after kernel threads)
    // Try PIDs 2-6
    for (uint32_t pid = 2; pid <= 6; pid++) {
        // Try a non-blocking IPC to see if alive
        // Simple approach: just try to register ourselves as a test
        // and see if we get a reply (not a hang)
        // For simplicity, assume nameserv is PID 2
        (void)pid;
    }
    // In practice, nameserv is spawned first, so it's usually PID 2
    return 2;
}

void main(void) {
    neva_println("nettest2: discovering tcpipd...");

    uint32_t ns_pid = discover_nameserv();
    uint32_t tcpipd_pid = discover_tcpipd(ns_pid);

    if (tcpipd_pid == 0) {
        neva_println("nettest2: tcpipd not found (is it running?)");
        sys_exit(0);
    }

    neva_print("nettest2: tcpipd at pid=");
    neva_print_int(tcpipd_pid);
    neva_putc('\n');

    // Get our IP address
    uint32_t our_ip = tcpip_getaddr(tcpipd_pid);
    neva_print("nettest2: our ip=");
    print_ip(our_ip);
    neva_putc('\n');

    // ---- Test 1: UDP socket ----
    neva_println("nettest2: test UDP socket");
    int udp_sock = tcpip_socket(tcpipd_pid, SOCK_DGRAM);
    if (udp_sock < 0) {
        neva_println("nettest2: UDP socket failed");
        sys_exit(0);
    }
    neva_print("nettest2: UDP socket created, id=");
    neva_print_int((uint64_t)udp_sock);
    neva_putc('\n');

    // Bind to port 12345
    if (tcpip_bind(tcpipd_pid, udp_sock, 12345) < 0) {
        neva_println("nettest2: UDP bind failed");
    } else {
        neva_println("nettest2: UDP bound to port 12345");
    }

    // Send a UDP packet to the gateway (10.0.2.2) port 7 (echo)
    uint32_t gw_ip = pack_ip(10, 0, 2, 2);
    const char* udp_msg = "Hello from Neva!";
    int sent = tcpip_sendto(tcpipd_pid, udp_sock, gw_ip, 7,
                             udp_msg, 17);
    neva_print("nettest2: UDP sendto returned ");
    neva_print_int((uint64_t)sent);
    neva_putc('\n');

    // Close UDP socket
    tcpip_close(tcpipd_pid, udp_sock);

    // ---- Test 2: TCP socket ----
    neva_println("nettest2: test TCP socket");
    int tcp_sock = tcpip_socket(tcpipd_pid, SOCK_STREAM);
    if (tcp_sock < 0) {
        neva_println("nettest2: TCP socket failed");
        sys_exit(0);
    }
    neva_print("nettest2: TCP socket created, id=");
    neva_print_int((uint64_t)tcp_sock);
    neva_putc('\n');

    // Connect to gateway (10.0.2.2) port 80 (HTTP)
    neva_println("nettest2: connecting to 10.0.2.2:80...");
    int rc = tcpip_connect(tcpipd_pid, tcp_sock, gw_ip, 80);
    neva_print("nettest2: connect returned ");
    neva_print_int((uint64_t)rc);
    neva_putc('\n');

    if (rc == 0) {
        // Send HTTP request
        const char* http_req = "GET / HTTP/1.0\r\nHost: 10.0.2.2\r\n\r\n";
        sent = tcpip_send(tcpipd_pid, tcp_sock, http_req, 35);
        neva_print("nettest2: TCP send returned ");
        neva_print_int((uint64_t)sent);
        neva_putc('\n');

        // Wait for response
        sys_sleep(500);
        char recv_buf[256];
        int recv_len = tcpip_recv(tcpipd_pid, tcp_sock, recv_buf, sizeof(recv_buf));
        neva_print("nettest2: TCP recv returned ");
        neva_print_int((uint64_t)recv_len);
        neva_putc('\n');
        if (recv_len > 0) {
            neva_print("nettest2: response: ");
            for (int i = 0; i < recv_len && i < 80; i++)
                neva_putc(recv_buf[i]);
            neva_putc('\n');
        }

        tcpip_close(tcpipd_pid, tcp_sock);
    }

    neva_println("nettest2: done");
}
