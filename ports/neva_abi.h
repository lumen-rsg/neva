#pragma once

#include <stdint.h>

// Canonical kernel/userspace ABI values. Published numbers in this leaf header
// are append-only and require a versioned architecture-contract change.

typedef enum {
    NEVA_STATUS_OK = 0,
    NEVA_STATUS_INVALID_ARGUMENT = -1,
    NEVA_STATUS_NO_MEMORY = -2,
    NEVA_STATUS_BAD_HANDLE = -3,
    NEVA_STATUS_ACCESS_DENIED = -4,
    NEVA_STATUS_ALREADY_EXISTS = -5,
    NEVA_STATUS_NOT_FOUND = -6,
    NEVA_STATUS_BUSY = -7,
    NEVA_STATUS_WOULD_BLOCK = -8,
    NEVA_STATUS_INTERRUPTED = -9,
    NEVA_STATUS_TIMED_OUT = -10,
    NEVA_STATUS_NOT_SUPPORTED = -11,
    NEVA_STATUS_QUOTA_EXCEEDED = -12,
    NEVA_STATUS_IO = -13,
    NEVA_STATUS_PEER_CLOSED = -14,
    NEVA_STATUS_OVERFLOW = -15,
    NEVA_STATUS_CANCELLED = -16,
    NEVA_STATUS_NO_CHILD = -17,
    NEVA_STATUS_FAULT = -18,
} NevaStatus;

#define SYS_RPC                    1
#define SYS_YIELD                  2
#define SYS_SPAWN                  3
#define SYS_EXIT                   4
#define SYS_GETPID                 5
#define SYS_WAIT                   6
#define SYS_SBRK                   7
#define SYS_IPC_CALL               8
#define SYS_IPC_RECV               9
#define SYS_IPC_REPLY             10
#define SYS_NS_REGISTER           11
#define SYS_NS_LOOKUP             12
#define SYS_SLEEP                 13
#define SYS_SIGACTION             14
#define SYS_SIGRETURN             15
#define SYS_KILL                  16
#define SYS_FORK                  17
#define SYS_EXEC                  18
#define SYS_IPC_ASYNC_CALL        19
#define SYS_IPC_WAIT              20
#define SYS_REVOKE                21
#define SYS_IPC_POLL              22
#define SYS_GETUID                23
#define SYS_GETGID                24
#define SYS_SETUID                25
#define SYS_SETGID                26
#define SYS_GETEUID               27
#define SYS_GETEGID               28
#define SYS_SETEUID               29
#define SYS_SETEGID               30
#define SYS_GETGROUPS             31
#define SYS_SETGROUPS             32
#define SYS_SHM_CREATE            33
#define SYS_SHM_MAP               34
#define SYS_SHM_UNMAP             35
#define SYS_CREATE_IPC_CONSOLE    36
#define SYS_SPAWN_WITH_CONSOLE    37
#define SYS_HANDLE_CLOSE          38
#define SYS_IPC_ENDPOINT_CREATE   39
#define SYS_CREDENTIAL_MINT       40
#define SYS_CREDENTIAL_APPLY      41
#define SYS_MMAP                  42
#define SYS_MUNMAP                43
#define SYS_MPROTECT              44
#define SYS_EVENT_CREATE          45
#define SYS_EVENT_SIGNAL          46
#define SYS_EVENT_WAIT            47
#define SYS_HANDLE_GET_FLAGS      48
#define SYS_HANDLE_SET_FLAGS      49

#define NEVA_INVALID_HANDLE 0U

#define HANDLE_RIGHT_READ       (1U << 0)
#define HANDLE_RIGHT_WRITE      (1U << 1)
#define HANDLE_RIGHT_RPC        (1U << 2)
#define HANDLE_RIGHT_TRANSFER   (1U << 3)
#define HANDLE_RIGHT_ALL        (HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | \
                                 HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER)

#define HANDLE_FLAG_CLOEXEC (1U << 0)
#define HANDLE_FLAGS_MASK   HANDLE_FLAG_CLOEXEC

#define NEVA_OBJECT_TYPE_EVENT 15U

#define USER_PAGE_SIZE           0x00001000ULL
#define USER_CODE_BASE           0x00010000ULL
#define USER_DEFAULT_BRK_RESERVE 0x00800000ULL
#define USER_IMAGE_LIMIT         0x037FF000ULL
#define USER_SHM_BASE            0x04000000ULL
#define USER_SHM_TOP             0x07C80000ULL
#define USER_IPCBUF_BASE         0x07C80000ULL
#define USER_SIGTRAMP_BASE       0x07D00000ULL
#define USER_ARGV_BASE           0x07D80000ULL
#define USER_TRAMPOLINE_BASE     0x07E00000ULL
#define USER_MMAP_BASE           0x10000000ULL
#define USER_MMAP_TOP            0x3F000000ULL
#define USER_STACK_GUARD_BASE    0x3FFEF000ULL
#define USER_STACK_BASE          0x3FFF0000ULL
#define USER_STACK_TOP           0x40000000ULL

typedef enum {
    VM_PROT_NONE = 0,
    VM_PROT_READ = 1U << 0,
    VM_PROT_WRITE = 1U << 1,
    VM_PROT_EXEC = 1U << 2,
} VmProt;

#define VM_PROT_MASK (VM_PROT_READ | VM_PROT_WRITE | VM_PROT_EXEC)

typedef enum {
    VM_MAP_PRIVATE = 1U << 0,
    VM_MAP_SHARED = 1U << 1,
    VM_MAP_ANONYMOUS = 1U << 2,
    VM_MAP_FIXED_NOREPLACE = 1U << 3,
    VM_MAP_INHERIT = 1U << 4,
    VM_MAP_DONTFORK = 1U << 5,
} VmMapFlags;

#define VM_MAP_FLAGS_MASK (VM_MAP_PRIVATE | VM_MAP_SHARED | VM_MAP_ANONYMOUS | \
                           VM_MAP_FIXED_NOREPLACE | VM_MAP_INHERIT | VM_MAP_DONTFORK)

#define VM_MAX_AREAS_PER_PROCESS 64U
#define VM_GLOBAL_AREA_NODES     1024U

#define VM_LIMIT_RESERVED_PAGES           65536ULL
#define VM_LIMIT_COMMITTED_PRIVATE_PAGES   4096ULL
#define VM_LIMIT_RESIDENT_PAGES            8192ULL
#define VM_LIMIT_SHARED_MAPPED_PAGES       4096ULL
#define VM_LIMIT_PINNED_PAGES               4096ULL
#define VM_SYSTEM_RESERVE_MIN_PAGES         1024ULL

#define NEVA_DEADLINE_INFINITE UINT64_MAX
#define EVENT_WAIT_NONBLOCK    (1U << 0)
#define EVENT_WAIT_FLAGS_MASK  EVENT_WAIT_NONBLOCK

#define WAIT_REPORT_EXITED    (1U << 0)
#define WAIT_REPORT_STOPPED   (1U << 1)
#define WAIT_REPORT_CONTINUED (1U << 2)
#define WAIT_NOHANG           (1U << 3)
#define WAIT_OPTIONS_MASK     (WAIT_REPORT_EXITED | WAIT_REPORT_STOPPED | \
                               WAIT_REPORT_CONTINUED | WAIT_NOHANG)

typedef enum {
    WAIT_KIND_EXITED = 1,
    WAIT_KIND_STOPPED = 2,
    WAIT_KIND_CONTINUED = 3,
} WaitKind;

_Static_assert(SYS_MMAP == 42 && SYS_HANDLE_SET_FLAGS == 49,
               "Item C syscall allocation changed");
_Static_assert(NEVA_STATUS_FAULT == -18, "NevaStatus allocation changed");
_Static_assert(HANDLE_FLAGS_MASK == 1U, "handle flags allocation changed");
_Static_assert(NEVA_OBJECT_TYPE_EVENT == 15U, "event object type changed");
