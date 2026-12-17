#pragma once

#include "libneva/ipc.h"

#include <stdint.h>

// ============================================================================
// TCP/IP Daemon IPC Protocol
// ============================================================================

// Socket types
#ifndef SOCK_STREAM
#define SOCK_STREAM 1
#endif
#ifndef SOCK_DGRAM
#define SOCK_DGRAM 2
#endif

// TCPIP daemon IPC methods
#define TCPIP_SOCKET                1
#define TCPIP_BIND                  2
#define TCPIP_LISTEN                3
#define TCPIP_ACCEPT                4
#define TCPIP_CONNECT               5
#define TCPIP_SEND                  6
#define TCPIP_RECV                  7
#define TCPIP_CLOSE                 8
#define TCPIP_SENDTO                9
#define TCPIP_RECVFROM              10
#define TCPIP_GETADDR               11
#define TCPIP_GETMAC                12
#define TCPIP_POLL                  13
#define TCPIP_SHUTDOWN              14
#define TCPIP_GETSOCKNAME           15
#define TCPIP_GETPEERNAME           16
#define TCPIP_GETSTATE              17
#define TCPIP_DUP_EVENT             18
#define TCPIP_GETDNS                19
#define TCPIP_SETOPT                20
#define TCPIP_ADDREF                21
#define TCPIP_RENDEZVOUS_REGISTER   22
#define TCPIP_RENDEZVOUS_LOOKUP     23
#define TCPIP_RENDEZVOUS_UNREGISTER 24
#define TCPIP_GETTYPE               25

#define TCPIP_READY_READ  (1U << 0)
#define TCPIP_READY_WRITE (1U << 1)
#define TCPIP_READY_HUP   (1U << 2)
#define TCPIP_READY_ERR   (1U << 3)

#define TCPIP_OPT_REUSEADDR 1U
#define TCPIP_OPT_NODELAY   2U

#define TCPIP_TCP_CLOSED       0
#define TCPIP_TCP_LISTEN       1
#define TCPIP_TCP_SYN_SENT     2
#define TCPIP_TCP_SYN_RECEIVED 3
#define TCPIP_TCP_ESTABLISHED  4
#define TCPIP_TCP_FIN_WAIT_1   5
#define TCPIP_TCP_FIN_WAIT_2   6
#define TCPIP_TCP_CLOSING      7
#define TCPIP_TCP_TIME_WAIT    8
#define TCPIP_TCP_CLOSE_WAIT   9
#define TCPIP_TCP_LAST_ACK     10

// TCPIP_GETSTATE packed reply layout:
//   bits 31..0:  tcp_state (uint32_t)
//   bits 63..32: last_error ((uint32_t)int32_t)
//
// All NevaStatus error codes fall in [-4095, -1], whereas valid packed
// (ip, port) and TCPIP_GETSTATE values always have either >= 0 or bits 63..32
// representing a negative uint32/int32 error or IP >= 128.0.0.0 (magnitude
// >= 2^31), so no valid packed value can ever lie in [-4095, -1].
static inline int tcpip_packed_is_error(int64_t val) {
    return val < 0 && val >= -4095;
}

typedef struct {
    uint32_t src_ip;
    uint16_t src_port;
    uint16_t data_len;
} NevaTcpipUdpHeaderV1;

_Static_assert(sizeof(NevaTcpipUdpHeaderV1) == 8,
               "NevaTcpipUdpHeaderV1 layout changed");

// Socket convenience wrappers (communicate with tcpipd via IPC)
// The endpoint capability must be resolved through the public named catalog.

static inline int tcpip_socket(uint32_t tcpip_endpoint, int type) {
    return (int)sys_ipc_call(tcpip_endpoint, TCPIP_SOCKET, (uint64_t)type,
                             0, 0);
}

static inline int tcpip_bind(uint32_t tcpip_endpoint, int sockfd,
                             uint16_t port) {
    return (int)sys_ipc_call(tcpip_endpoint, TCPIP_BIND, (uint64_t)sockfd,
                             (uint64_t)port, 0);
}

static inline int tcpip_listen(uint32_t tcpip_endpoint, int sockfd) {
    return (int)sys_ipc_call(tcpip_endpoint, TCPIP_LISTEN, (uint64_t)sockfd,
                             0, 0);
}

static inline int tcpip_accept(uint32_t tcpip_endpoint, int sockfd) {
    return (int)sys_ipc_call(tcpip_endpoint, TCPIP_ACCEPT, (uint64_t)sockfd,
                             0, 0);
}

static inline int tcpip_connect(uint32_t tcpip_endpoint, int sockfd,
                                uint32_t ip, uint16_t port) {
    uint64_t packed = ((uint64_t)ip << 32) | (uint64_t)port;
    return (int)sys_ipc_call(tcpip_endpoint, TCPIP_CONNECT, (uint64_t)sockfd,
                             packed, 0);
}

static inline int tcpip_send(uint32_t tcpip_endpoint, int sockfd,
                             const void* data, uint32_t len) {
    return (int)sys_ipc_call_buf(tcpip_endpoint, TCPIP_SEND, data, len,
                                 (uint64_t)sockfd, 0);
}

static inline int tcpip_recv(uint32_t tcpip_endpoint, int sockfd,
                             void* buf, uint32_t max_len) {
    return (int)sys_ipc_call_buf(tcpip_endpoint, TCPIP_RECV, buf, max_len,
                                 (uint64_t)sockfd, 0);
}

static inline int tcpip_close(uint32_t tcpip_endpoint, int sockfd) {
    return (int)sys_ipc_call(tcpip_endpoint, TCPIP_CLOSE, (uint64_t)sockfd,
                             0, 0);
}

static inline int tcpip_sendto(uint32_t tcpip_endpoint, int sockfd,
                               uint32_t ip, uint16_t port,
                               const void* data, uint32_t len) {
    // Pack sockfd, ip, port into arg1: upper 32 = ip, lower 16 = port,
    // bits 16-31 = sockfd.
    uint64_t packed = ((uint64_t)ip << 32)
        | ((uint64_t)(sockfd & 0xFFFF) << 16) | (uint64_t)port;
    return (int)sys_ipc_call_buf(tcpip_endpoint, TCPIP_SENDTO, data, len,
                                 packed, 0);
}

static inline uint32_t tcpip_getaddr(uint32_t tcpip_endpoint) {
    return (uint32_t)sys_ipc_call(tcpip_endpoint, TCPIP_GETADDR, 0, 0, 0);
}
