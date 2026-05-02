//
// libneva — Minimal user-space syscall wrappers for Neva OS
//
// Header-only library. Include in user applications to access kernel services.
//

#pragma once
#include <stdint.h>
#include <stddef.h>

// Syscall numbers
#define SYS_RPC    1
#define SYS_YIELD  2
#define SYS_SPAWN  3
#define SYS_EXIT   4
#define SYS_GETPID 5
#define SYS_WAIT   6
#define SYS_SBRK   7
#define SYS_IPC_CALL  8
#define SYS_IPC_RECV  9
#define SYS_IPC_REPLY 10
#define SYS_NS_REGISTER 11
#define SYS_NS_LOOKUP   12
#define SYS_SLEEP       13
#define SYS_SIGACTION   14
#define SYS_SIGRETURN   15
#define SYS_KILL        16
#define SYS_FORK        17
#define SYS_EXEC        18
#define SYS_IPC_ASYNC_CALL 19
#define SYS_IPC_WAIT    20
#define SYS_REVOKE      21
#define SYS_IPC_POLL    22

static inline uint64_t sys_rpc(uint32_t handle, uint32_t method,
                                uint64_t arg0, uint64_t arg1) {
    register uint64_t x0 __asm__("x0") = handle;
    register uint64_t x1 __asm__("x1") = method;
    register uint64_t x2 __asm__("x2") = arg0;
    register uint64_t x3 __asm__("x3") = arg1;
    register uint64_t x4 __asm__("x4") = 0; // arg2 unused
    register uint64_t x8 __asm__("x8") = SYS_RPC;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x8) : "memory");
    return x0;
}

// Extended RPC with arg2 (passed via x4) for path-based VFS operations.
static inline uint64_t sys_rpc5(uint32_t handle, uint32_t method,
                                 uint64_t arg0, uint64_t arg1, uint64_t arg2) {
    register uint64_t x0 __asm__("x0") = handle;
    register uint64_t x1 __asm__("x1") = method;
    register uint64_t x2 __asm__("x2") = arg0;
    register uint64_t x3 __asm__("x3") = arg1;
    register uint64_t x4 __asm__("x4") = arg2;
    register uint64_t x8 __asm__("x8") = SYS_RPC;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x8) : "memory");
    return x0;
}

static inline void sys_yield(void) {
    register uint64_t x8 __asm__("x8") = SYS_YIELD;
    __asm__ volatile("svc #0" : : "r"(x8) : "memory");
}

static inline uint64_t sys_spawn_argv(const char* name, const char* argv_buf,
                                       size_t argv_len) {
    register uint64_t x0 __asm__("x0") = (uint64_t)name;
    register uint64_t x1 __asm__("x1") = (uint64_t)argv_buf;
    register uint64_t x2 __asm__("x2") = (uint64_t)argv_len;
    register uint64_t x8 __asm__("x8") = SYS_SPAWN;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x8) : "memory");
    return x0;
}

static inline uint64_t sys_spawn(const char* name) {
    return sys_spawn_argv(name, NULL, 0);
}

static inline void __attribute__((noreturn)) sys_exit(void) {
    register uint64_t x8 __asm__("x8") = SYS_EXIT;
    __asm__ volatile("svc #0" : : "r"(x8) : "memory");
    __builtin_unreachable();
}

static inline uint32_t sys_getpid(void) {
    register uint64_t x8 __asm__("x8") = SYS_GETPID;
    __asm__ volatile("svc #0" : : "r"(x8) : "memory");
    register uint64_t x0 __asm__("x0");
    __asm__ volatile("" : "=r"(x0));
    return (uint32_t)x0;
}

static inline int sys_wait(uint32_t pid) {
    int result;
    do {
        register uint64_t x0 __asm__("x0") = pid;
        register uint64_t x8 __asm__("x8") = SYS_WAIT;
        __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
        result = (int)x0;
        // 0 = child exited, -1 = not our child, 1 = child alive (retry)
    } while (result == 1);
    return result;
}

static inline void* sys_sbrk(intptr_t increment) {
    register uint64_t x0 __asm__("x0") = (uint64_t)increment;
    register uint64_t x8 __asm__("x8") = SYS_SBRK;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
    return (void*)x0;
}

// IPC: Send a message to target_pid, optionally transferring a handle.
// Blocks until the target receives (RECV) and replies (REPLY).
// Returns the reply value.
static inline uint64_t sys_ipc_call(uint32_t target_pid, uint32_t method,
                                     uint64_t arg0, uint64_t arg1,
                                     uint32_t transfer_handle) {
    register uint64_t x0 __asm__("x0") = target_pid;
    register uint64_t x1 __asm__("x1") = method;
    register uint64_t x2 __asm__("x2") = arg0;
    register uint64_t x3 __asm__("x3") = arg1;
    register uint64_t x4 __asm__("x4") = transfer_handle;
    register uint64_t x8 __asm__("x8") = SYS_IPC_CALL;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x8) : "memory");
    return x0;
}

// IPC: Send a message with a data buffer to target_pid.
// buf points to user data of buf_len bytes (max 4088).
// x2 carries the buffer pointer, x5 carries the buffer length.
static inline uint64_t sys_ipc_call_buf(uint32_t target_pid, uint32_t method,
                                         const void* buf, uint32_t buf_len,
                                         uint64_t arg1,
                                         uint32_t transfer_handle) {
    register uint64_t x0 __asm__("x0") = target_pid;
    register uint64_t x1 __asm__("x1") = method;
    register uint64_t x2 __asm__("x2") = (uint64_t)buf;
    register uint64_t x3 __asm__("x3") = arg1;
    register uint64_t x4 __asm__("x4") = transfer_handle;
    register uint64_t x5 __asm__("x5") = buf_len;
    register uint64_t x8 __asm__("x8") = SYS_IPC_CALL;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8) : "memory");
    return x0;
}

// IPC result from sys_ipc_recv
typedef struct {
    uint32_t from_pid;
    uint32_t method;
    uint64_t arg0;
    uint64_t arg1;
    uint32_t handle;  // Transferred handle (0 = none)
    uint32_t buf_len; // Data buffer length (0 = none)
} IpcMessage;

// Fixed virtual address where received IPC buffer data is mapped
#define USER_IPCBUF_BASE 0x0000000007C80000ULL

// IPC: Receive a message. Blocks until a sender calls IPC_CALL to us.
// Fills in the IpcMessage and returns 0 on success.
static inline uint32_t sys_ipc_recv(IpcMessage* out) {
    register uint64_t x8 __asm__("x8") = SYS_IPC_RECV;
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1");
    register uint64_t x2 __asm__("x2");
    register uint64_t x3 __asm__("x3");
    register uint64_t x4 __asm__("x4");
    register uint64_t x5 __asm__("x5");
    __asm__ volatile("svc #0"
        : "=r"(x0), "=r"(x1), "=r"(x2), "=r"(x3), "=r"(x4), "=r"(x5)
        : "r"(x8) : "memory");
    if (out) {
        out->from_pid = (uint32_t)x0;
        out->method   = (uint32_t)x1;
        out->arg0     = x2;
        out->arg1     = x3;
        out->handle   = (uint32_t)x4;
        out->buf_len  = (uint32_t)x5;
    }
    return (uint32_t)x0;
}

// IPC: Reply to the last received message. Unblocks the sender.
// Optionally transfers a handle back to the caller (0 = none).
// If the callee wrote to USER_IPCBUF_BASE, the kernel copies data back
// to the caller's original buffer before freeing the page.
static inline int sys_ipc_reply(uint64_t retval, uint32_t handle) {
    register uint64_t x0 __asm__("x0") = retval;
    register uint64_t x1 __asm__("x1") = handle;
    register uint64_t x8 __asm__("x8") = SYS_IPC_REPLY;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
    return (int)x0;
}

// IPC: Non-blocking receive. Returns from_pid on success, (uint64_t)-1 if
// no message is pending. Same register layout as sys_ipc_recv.
static inline uint64_t sys_ipc_poll(IpcMessage* out) {
    register uint64_t x8 __asm__("x8") = SYS_IPC_POLL;
    register uint64_t x0 __asm__("x0");
    register uint64_t x1 __asm__("x1");
    register uint64_t x2 __asm__("x2");
    register uint64_t x3 __asm__("x3");
    register uint64_t x4 __asm__("x4");
    register uint64_t x5 __asm__("x5");
    __asm__ volatile("svc #0"
        : "=r"(x0), "=r"(x1), "=r"(x2), "=r"(x3), "=r"(x4), "=r"(x5)
        : "r"(x8) : "memory");
    if (out && x0 != (uint64_t)-1) {
        out->from_pid = (uint32_t)x0;
        out->method   = (uint32_t)x1;
        out->arg0     = x2;
        out->arg1     = x3;
        out->handle   = (uint32_t)x4;
        out->buf_len  = (uint32_t)x5;
    }
    return x0;
}

// Async IPC: Send a message without blocking. Returns slot_id (0-3) or -1.
static inline int64_t sys_ipc_async_call(uint32_t target_pid, uint32_t method,
                                          uint64_t arg0, uint64_t arg1,
                                          uint32_t transfer_handle) {
    register uint64_t x0 __asm__("x0") = target_pid;
    register uint64_t x1 __asm__("x1") = method;
    register uint64_t x2 __asm__("x2") = arg0;
    register uint64_t x3 __asm__("x3") = arg1;
    register uint64_t x4 __asm__("x4") = transfer_handle;
    register uint64_t x5 __asm__("x5") = 0; // no buffer
    register uint64_t x8 __asm__("x8") = SYS_IPC_ASYNC_CALL;
    __asm__ volatile("svc #0" : "+r"(x0)
        : "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5), "r"(x8) : "memory");
    return (int64_t)x0;
}

// Async IPC: Wait for an async reply. Pass -1 to wait for any slot.
// Returns retval for specific slot, or (slot_id << 32 | retval) for any.
static inline uint64_t sys_ipc_wait(int slot_id) {
    register uint64_t x0 __asm__("x0") = (uint64_t)slot_id;
    register uint64_t x8 __asm__("x8") = SYS_IPC_WAIT;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x8) : "memory");
    return x0;
}

// Nameserver: Register a handle under a service name.
static inline int sys_ns_register(const char* name, uint32_t handle, uint32_t rights) {
    register uint64_t x0 __asm__("x0") = (uint64_t)name;
    register uint64_t x1 __asm__("x1") = handle;
    register uint64_t x2 __asm__("x2") = rights;
    register uint64_t x8 __asm__("x8") = SYS_NS_REGISTER;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
    return (int)x0;
}

// Nameserver: Look up a service by name. Returns a handle in the caller's table.
static inline uint32_t sys_ns_lookup(const char* name) {
    register uint64_t x0 __asm__("x0") = (uint64_t)name;
    register uint64_t x8 __asm__("x8") = SYS_NS_LOOKUP;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x0), "r"(x8) : "memory");
    return (uint32_t)x0;
}

// Sleep for the specified duration in milliseconds.
static inline void sys_sleep(uint64_t ms) {
    register uint64_t x0 __asm__("x0") = ms;
    register uint64_t x8 __asm__("x8") = SYS_SLEEP;
    __asm__ volatile("svc #0" : : "r"(x0), "r"(x8) : "memory");
}

// ============================================================================
// String Functions (implemented in libneva.c)
// ============================================================================

size_t strlen(const char* s);
int strcmp(const char* s1, const char* s2);
int strncmp(const char* s1, const char* s2, size_t n);
void* memcpy(void* dest, const void* src, size_t n);
void* memset(void* s, int c, size_t n);
int memcmp(const void* s1, const void* s2, size_t n);
void* memmove(void* dest, const void* src, size_t n);

// ============================================================================
// I/O Wrappers (implemented in libneva.c)
// ============================================================================

void neva_print(const char* s);
void neva_println(const char* s);
void neva_putc(char c);
char neva_getc(void);
int neva_readline(char* buf, int max);

// ============================================================================
// String Tokenization (implemented in libneva.c)
// ============================================================================

int str_split(char* input, char* tokens[], int max_tokens);

// ============================================================================
// Number Formatting (implemented in libneva.c)
// ============================================================================

void int_to_str_buf(uint64_t val, char* buf, int bufsize);
void neva_print_int(uint64_t val);

// ============================================================================
// Signal Definitions and Wrappers
// ============================================================================

#define SIGHUP    1
#define SIGINT    2
#define SIGKILL   9
#define SIGSEGV   11
#define SIGTERM   15
#define SIGUSR1   16
#define SIGUSR2   17

typedef void (*sighandler_t)(int sig);
#define SIG_DFL  ((sighandler_t)0)
#define SIG_IGN  ((sighandler_t)1)

static inline sighandler_t sys_sigaction(int sig, sighandler_t handler) {
    register uint64_t x0 __asm__("x0") = (uint64_t)sig;
    register uint64_t x1 __asm__("x1") = (uint64_t)handler;
    register uint64_t x8 __asm__("x8") = SYS_SIGACTION;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
    return (sighandler_t)x0;
}

static inline int sys_kill(uint32_t pid, int sig) {
    register uint64_t x0 __asm__("x0") = (uint64_t)pid;
    register uint64_t x1 __asm__("x1") = (uint64_t)sig;
    register uint64_t x8 __asm__("x8") = SYS_KILL;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
    return (int)x0;
}

// Revoke a capability handle from another process (0 = all other processes)
static inline int sys_revoke(uint32_t handle, uint32_t target_pid) {
    register uint64_t x0 __asm__("x0") = handle;
    register uint64_t x1 __asm__("x1") = target_pid;
    register uint64_t x8 __asm__("x8") = SYS_REVOKE;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x8) : "memory");
    return (int)x0;
}

// ============================================================================
// fork() / exec() Wrappers
// ============================================================================

// Fork the current process. Returns child PID to parent, 0 to child, -1 on error.
static inline int64_t sys_fork(void) {
    register uint64_t x8 __asm__("x8") = SYS_FORK;
    __asm__ volatile("svc #0" : : "r"(x8) : "memory");
    register uint64_t x0 __asm__("x0");
    __asm__ volatile("" : "=r"(x0));
    return (int64_t)x0;
}

// Replace current process image with a new binary.
// Returns -1 on error (does not return on success).
static inline int sys_exec(const char* name, const char* argv_buf, size_t argv_len) {
    register uint64_t x0 __asm__("x0") = (uint64_t)name;
    register uint64_t x1 __asm__("x1") = (uint64_t)argv_buf;
    register uint64_t x2 __asm__("x2") = (uint64_t)argv_len;
    register uint64_t x8 __asm__("x8") = SYS_EXEC;
    __asm__ volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x8) : "memory");
    return (int)x0;
}

// ============================================================================
// TCP/IP Daemon IPC Protocol
// ============================================================================

// Socket types
#define SOCK_STREAM     1
#define SOCK_DGRAM      2

// TCPIP daemon IPC methods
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

// Userspace nameserver PID methods
#define NS_REGISTER_PID  3
#define NS_LOOKUP_PID    4

// Socket convenience wrappers (communicate with tcpipd via IPC)
// tcpipd_pid must be discovered via nameserv NS_LOOKUP_PID.

static inline int tcpip_socket(uint32_t tcpipd_pid, int type) {
    return (int)sys_ipc_call(tcpipd_pid, TCPIP_SOCKET, (uint64_t)type, 0, 0);
}

static inline int tcpip_bind(uint32_t tcpipd_pid, int sockfd, uint16_t port) {
    return (int)sys_ipc_call(tcpipd_pid, TCPIP_BIND, (uint64_t)sockfd, (uint64_t)port, 0);
}

static inline int tcpip_listen(uint32_t tcpipd_pid, int sockfd) {
    return (int)sys_ipc_call(tcpipd_pid, TCPIP_LISTEN, (uint64_t)sockfd, 0, 0);
}

static inline int tcpip_accept(uint32_t tcpipd_pid, int sockfd) {
    return (int)sys_ipc_call(tcpipd_pid, TCPIP_ACCEPT, (uint64_t)sockfd, 0, 0);
}

static inline int tcpip_connect(uint32_t tcpipd_pid, int sockfd,
                                 uint32_t ip, uint16_t port) {
    uint64_t packed = ((uint64_t)ip << 32) | (uint64_t)port;
    return (int)sys_ipc_call(tcpipd_pid, TCPIP_CONNECT, (uint64_t)sockfd, packed, 0);
}

static inline int tcpip_send(uint32_t tcpipd_pid, int sockfd,
                              const void* data, uint32_t len) {
    return (int)sys_ipc_call_buf(tcpipd_pid, TCPIP_SEND, data, len,
                                  (uint64_t)sockfd, 0);
}

static inline int tcpip_recv(uint32_t tcpipd_pid, int sockfd,
                              void* buf, uint32_t max_len) {
    return (int)sys_ipc_call_buf(tcpipd_pid, TCPIP_RECV, buf, max_len,
                                  (uint64_t)sockfd, 0);
}

static inline int tcpip_close(uint32_t tcpipd_pid, int sockfd) {
    return (int)sys_ipc_call(tcpipd_pid, TCPIP_CLOSE, (uint64_t)sockfd, 0, 0);
}

static inline int tcpip_sendto(uint32_t tcpipd_pid, int sockfd,
                                uint32_t ip, uint16_t port,
                                const void* data, uint32_t len) {
    // Pack sockfd, ip, port into arg1: upper 32 = ip, lower 16 = port, bits 16-31 = sockfd
    uint64_t packed = ((uint64_t)ip << 32) | ((uint64_t)(sockfd & 0xFFFF) << 16) | (uint64_t)port;
    return (int)sys_ipc_call_buf(tcpipd_pid, TCPIP_SENDTO, data, len, packed, 0);
}

static inline uint32_t tcpip_getaddr(uint32_t tcpipd_pid) {
    return (uint32_t)sys_ipc_call(tcpipd_pid, TCPIP_GETADDR, 0, 0, 0);
}
