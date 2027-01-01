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
    NEVA_STATUS_STALE = -19,
    NEVA_STATUS_BAD_STATE = -20,
    NEVA_STATUS_PEER_RESTARTED = -21,
    NEVA_STATUS_LIMIT_REACHED = -22,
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
#define SYS_SERVICE_CALL          50
#define SYS_SERVICE_RECV          51
#define SYS_SERVICE_REPLY         52
#define SYS_SERVICE_ASYNC_CALL    53
#define SYS_SERVICE_WAIT          54
#define SYS_HANDLE_DUP            55
#define SYS_SERVICE_CALL_PAIR     56
#define SYS_SERVICE_ASYNC_PAIR    57
#define SYS_VMO_CREATE_ANONYMOUS  58
#define SYS_PAGER_CREATE          59
#define SYS_VMO_CREATE_PAGER      60
#define SYS_PAGER_SUPPLY          61
#define SYS_PAGER_FAIL            62
#define SYS_VMO_INVALIDATE        63
#define SYS_MSYNC                 64
#define SYS_PAGER_MARK_CLEAN      65
#define SYS_WAIT_CAPABILITY       66
#define SYS_EXEC_IMAGE            67
#define SYS_SIGNAL_ACTION         68
#define SYS_SIGNAL_MASK           69
#define SYS_SIGNAL_SUSPEND        70
#define SYS_SIGNAL_UNWIND         71
#define SYS_BYTE_STREAM_CREATE    72
#define SYS_GETTID                73
#define SYS_THREAD_CREATE         74
#define SYS_SET_TID_ADDRESS       75
#define SYS_THREAD_EXIT           76
#define SYS_FUTEX                 77
#define SYS_EVENT_WAIT_ANY        78
#define SYS_MREMAP                79
#define SYS_SET_TLS_BASE          80
#define SYS_MADVISE               81
#define SYS_EVENT_WAIT_ANY_EX     82
#define SYS_WAITSET_CREATE        83
#define SYS_WAITSET_CTL           84
#define SYS_WAITSET_WAIT          85
#define SYS_TGKILL                86
#define SYS_SIGNAL_PENDING        87
#define SYS_SIGNAL_ALTSTACK       88

#define NEVA_MREMAP_MAYMOVE       (1U << 0)
#define NEVA_MREMAP_FIXED         (1U << 1)
#define NEVA_MREMAP_FLAGS_MASK    (NEVA_MREMAP_MAYMOVE | NEVA_MREMAP_FIXED)

#define NEVA_EVENT_WAIT_ANY_MAX   32U
#define NEVA_EVENT_INDEX_NONE     UINT32_MAX
#define NEVA_WAITSET_MAX_ENTRIES  128U
#define NEVA_WAITSET_CTL_ADD      1U
#define NEVA_WAITSET_CTL_MOD      2U
#define NEVA_WAITSET_CTL_DEL      3U

typedef struct {
    uint64_t key;
    uint32_t flags;
    int32_t  status; // NevaStatus
} NevaWaitSetReadyItem;

#define NEVA_THREAD_CREATE_MAGIC   0x4E544852U // "NTHR"
#define NEVA_THREAD_CREATE_VERSION 1U

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t size;
    uint32_t flags;
    uint64_t entry;
    uint64_t stack;
    uint64_t arg;
    uint64_t tls_base;
    uint64_t parent_tid_va;
    uint64_t clear_tid_va;
} NevaThreadCreateV1;

#define NEVA_SIGALTSTACK_MAGIC    0x3153414EU // "NAS1"
#define NEVA_SIGALTSTACK_VERSION  1U
#define NEVA_SS_ONSTACK           (1U << 0)
#define NEVA_SS_DISABLE           (1U << 1)
#define NEVA_MINSIGSTKSZ          4096U

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t sp;
    uint64_t size_bytes;
    uint32_t flags;
    uint32_t reserved;
} NevaSignalAltStackV1;

#define NEVA_FUTEX_WAIT           0U
#define NEVA_FUTEX_WAKE           1U
#define NEVA_FUTEX_REQUEUE        3U
#define NEVA_FUTEX_CMP_REQUEUE    4U
#define NEVA_FUTEX_CMD_MASK       0x7FU
#define NEVA_FUTEX_PRIVATE        128U
#define NEVA_FUTEX_FLAGS_MASK     (NEVA_FUTEX_CMD_MASK | NEVA_FUTEX_PRIVATE)

#define NEVA_FORK_START_SUSPENDED (1U << 0)
#define NEVA_FORK_FLAGS_MASK      NEVA_FORK_START_SUSPENDED

#define NEVA_SERVICE_TRANSFER_MAX 2U

#define NEVA_INVALID_HANDLE 0U

#define HANDLE_RIGHT_READ       (1U << 0)
#define HANDLE_RIGHT_WRITE      (1U << 1)
#define HANDLE_RIGHT_RPC        (1U << 2)
#define HANDLE_RIGHT_TRANSFER   (1U << 3)
#define HANDLE_RIGHT_EXECUTE    (1U << 4)
#define HANDLE_RIGHT_SIGNAL     (1U << 5)
#define HANDLE_RIGHT_INSPECT    (1U << 6)
#define HANDLE_RIGHT_ADMIN      (1U << 7)
#define HANDLE_RIGHT_LOOKUP     (1U << 8)
#define HANDLE_RIGHT_ENUMERATE  (1U << 9)
#define HANDLE_RIGHT_READ_DATA  (1U << 10)
#define HANDLE_RIGHT_WRITE_DATA (1U << 11)
#define HANDLE_RIGHT_CREATE     (1U << 12)
#define HANDLE_RIGHT_REMOVE     (1U << 13)
#define HANDLE_RIGHT_RENAME_LINK (1U << 14)
#define HANDLE_RIGHT_EXECUTE_MAP (1U << 15)
#define HANDLE_RIGHT_METADATA_READ (1U << 16)
#define HANDLE_RIGHT_METADATA_WRITE (1U << 17)
#define HANDLE_RIGHT_MOUNT_ADMIN (1U << 18)
#define HANDLE_RIGHT_ALL        (HANDLE_RIGHT_READ | HANDLE_RIGHT_WRITE | \
                                 HANDLE_RIGHT_RPC | HANDLE_RIGHT_TRANSFER)
#define HANDLE_RIGHT_KNOWN_MASK \
    (HANDLE_RIGHT_ALL | HANDLE_RIGHT_EXECUTE | HANDLE_RIGHT_SIGNAL \
     | HANDLE_RIGHT_INSPECT | HANDLE_RIGHT_ADMIN | HANDLE_RIGHT_LOOKUP \
     | HANDLE_RIGHT_ENUMERATE | HANDLE_RIGHT_READ_DATA \
     | HANDLE_RIGHT_WRITE_DATA | HANDLE_RIGHT_CREATE | HANDLE_RIGHT_REMOVE \
     | HANDLE_RIGHT_RENAME_LINK | HANDLE_RIGHT_EXECUTE_MAP \
     | HANDLE_RIGHT_METADATA_READ | HANDLE_RIGHT_METADATA_WRITE \
     | HANDLE_RIGHT_MOUNT_ADMIN)

#define HANDLE_FLAG_CLOEXEC (1U << 0)
#define HANDLE_FLAGS_MASK   HANDLE_FLAG_CLOEXEC

#define NEVA_OBJECT_TYPE_EVENT 15U
#define NEVA_OBJECT_TYPE_FILE 4U
#define NEVA_OBJECT_TYPE_PROCESS 16U
#define NEVA_OBJECT_TYPE_PROCESS_FACTORY 17U
#define NEVA_OBJECT_TYPE_SERVICE_DOMAIN 18U
#define NEVA_OBJECT_TYPE_SERVICE_PORT 19U
#define NEVA_OBJECT_TYPE_REMOTE_OBJECT 20U
#define NEVA_OBJECT_TYPE_SERVICE_BINDING 21U
#define NEVA_OBJECT_TYPE_BOOT_BUNDLE 22U
#define NEVA_OBJECT_TYPE_DEVICE_CATALOG 23U
#define NEVA_OBJECT_TYPE_DEVICE 24U
#define NEVA_OBJECT_TYPE_IRQ 25U
#define NEVA_OBJECT_TYPE_MMIO_REGION 26U
#define NEVA_OBJECT_TYPE_DMA_DOMAIN 27U
#define NEVA_OBJECT_TYPE_DMA_BUFFER 28U
#define NEVA_OBJECT_TYPE_NAMESPACE_VIEW 29U
#define NEVA_OBJECT_TYPE_DIRECTORY 30U
#define NEVA_OBJECT_TYPE_REMOTE_FILE 31U
#define NEVA_OBJECT_TYPE_FILE_DESCRIPTION 32U
#define NEVA_OBJECT_TYPE_MOUNT_PROVIDER 33U
#define NEVA_OBJECT_TYPE_PAGER_FILE 34U
#define NEVA_OBJECT_TYPE_VM_OBJECT 35U
#define NEVA_OBJECT_TYPE_PAGER 36U
#define NEVA_OBJECT_TYPE_FRAME_GRANT 37U
#define NEVA_OBJECT_TYPE_JOB_CONTROL 38U
#define NEVA_OBJECT_TYPE_PROCESS_GROUP 39U
#define NEVA_OBJECT_TYPE_TTY_CONTROLLER 40U
#define NEVA_OBJECT_TYPE_PTY_MASTER 41U
#define NEVA_OBJECT_TYPE_PTY_SLAVE 42U
#define NEVA_OBJECT_TYPE_BYTE_STREAM_READER 43U
#define NEVA_OBJECT_TYPE_BYTE_STREAM_WRITER 44U
#define NEVA_OBJECT_TYPE_USB_HOST 45U
#define NEVA_OBJECT_TYPE_WAITSET  46U

#define USER_PAGE_SIZE           0x00001000ULL
#define USER_CODE_BASE           0x00010000ULL
#define USER_ET_DYN_BASE         0x02000000ULL
#define USER_DEFAULT_BRK_RESERVE 0x00800000ULL
#define USER_IMAGE_LIMIT         0x037FF000ULL
#define USER_SHM_BASE            0x04000000ULL
#define USER_SHM_TOP             0x07C80000ULL
#define USER_IPCBUF_BASE         0x07C80000ULL
#define USER_SIGTRAMP_BASE       0x07D00000ULL
#define USER_ARGV_BASE           0x07D80000ULL
#define USER_EXEC_INFO_BASE      0x07D81000ULL
#define USER_TRAMPOLINE_BASE     0x07E00000ULL
#define USER_STARTUP_INFO_BASE   0x07E01000ULL
#define USER_MMAP_BASE           0x10000000ULL
#if defined(UINTPTR_MAX) && UINTPTR_MAX == 0xFFFFFFFFUL
#define USER_MMAP_TOP            0x7F000000ULL
#define USER_STACK_GUARD_BASE    0x7FFEE000ULL
#define USER_STACK_BASE          0x7FFEF000ULL
#define USER_STACK_TOP           0x7FFFF000ULL
#else
#define USER_MMAP_TOP            0x0000007FFF000000ULL
#define USER_STACK_GUARD_BASE    0x0000007FFFFEF000ULL
#define USER_STACK_BASE          0x0000007FFFFF0000ULL
#define USER_STACK_TOP           0x0000008000000000ULL
#endif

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
    VM_MAP_FIXED = 1U << 6,
} VmMapFlags;

#define VM_MAP_FLAGS_MASK (VM_MAP_PRIVATE | VM_MAP_SHARED | VM_MAP_ANONYMOUS | \
                           VM_MAP_FIXED_NOREPLACE | VM_MAP_INHERIT | VM_MAP_DONTFORK | \
                           VM_MAP_FIXED)

#define VM_MADV_NORMAL            0U
#define VM_MADV_DONTNEED          4U

#define VM_MAX_AREAS_PER_PROCESS 8192U
#define VM_GLOBAL_AREA_NODES     32768U

#define VM_LIMIT_RESERVED_PAGES          67108864ULL
#define VM_LIMIT_COMMITTED_PRIVATE_PAGES   524288ULL
#define VM_LIMIT_RESIDENT_PAGES            524288ULL
#define VM_LIMIT_SHARED_MAPPED_PAGES       524288ULL
#define VM_LIMIT_PINNED_PAGES              8192ULL
#define VM_DOMAIN_LIMIT_RESERVED_PAGES          (VM_LIMIT_RESERVED_PAGES * 4ULL)
#define VM_DOMAIN_LIMIT_COMMITTED_PRIVATE_PAGES (VM_LIMIT_COMMITTED_PRIVATE_PAGES * 4ULL)
#define VM_DOMAIN_LIMIT_RESIDENT_PAGES          (VM_LIMIT_RESIDENT_PAGES * 4ULL)
#define VM_DOMAIN_LIMIT_SHARED_MAPPED_PAGES     (VM_LIMIT_SHARED_MAPPED_PAGES * 4ULL)
#define VM_DOMAIN_LIMIT_PINNED_PAGES            VM_LIMIT_PINNED_PAGES
#define VM_SYSTEM_RESERVE_MIN_PAGES        1024ULL

#define NEVA_DEADLINE_INFINITE UINT64_MAX
#define EVENT_WAIT_NONBLOCK    (1U << 0)
#define EVENT_WAIT_SIGNAL_EPOCH (1U << 1)
// Read-only readiness/completion observation. Requires NONBLOCK; never reserves
// a token or joins the wait queue. A later consuming wait can see new state.
#define EVENT_WAIT_PEEK        (1U << 2)
#define EVENT_WAIT_FLAGS_MASK  (EVENT_WAIT_NONBLOCK | EVENT_WAIT_SIGNAL_EPOCH | EVENT_WAIT_PEEK)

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
               "memory mapping syscall allocation changed");
_Static_assert(SYS_SERVICE_CALL == 50 && SYS_SERVICE_WAIT == 54,
               "service IPC syscall allocation changed");
_Static_assert(SYS_HANDLE_DUP == 55, "handle duplication syscall allocation changed");
_Static_assert(SYS_SERVICE_CALL_PAIR == 56 && SYS_SERVICE_ASYNC_PAIR == 57,
               "paired-transfer syscall allocation changed");
_Static_assert(SYS_VMO_CREATE_ANONYMOUS == 58
               && SYS_PAGER_MARK_CLEAN == 65,
               "VMO and pager syscall allocation changed");
_Static_assert(NEVA_STATUS_FAULT == -18 && NEVA_STATUS_LIMIT_REACHED == -22,
               "NevaStatus allocation changed");
_Static_assert(HANDLE_FLAGS_MASK == 1U, "handle flags allocation changed");
_Static_assert(HANDLE_RIGHT_ALL == 15U,
               "legacy basic-rights inheritance changed");
_Static_assert(HANDLE_RIGHT_KNOWN_MASK == 0x7FFFFU,
               "capability rights allocation changed");
_Static_assert(NEVA_OBJECT_TYPE_EVENT == 15U, "event object type changed");
_Static_assert(NEVA_OBJECT_TYPE_PROCESS == 16U
               && NEVA_OBJECT_TYPE_BOOT_BUNDLE == 22U,
               "process and boot bundle object type allocation changed");
_Static_assert(NEVA_OBJECT_TYPE_DEVICE_CATALOG == 23U
               && NEVA_OBJECT_TYPE_DMA_BUFFER == 28U,
               "device object type allocation changed");
_Static_assert(NEVA_OBJECT_TYPE_NAMESPACE_VIEW == 29U
               && NEVA_OBJECT_TYPE_PAGER_FILE == 34U,
               "filesystem object type allocation changed");
_Static_assert(NEVA_OBJECT_TYPE_VM_OBJECT == 35U
               && NEVA_OBJECT_TYPE_FRAME_GRANT == 37U,
               "VM object type allocation changed");
_Static_assert(NEVA_OBJECT_TYPE_JOB_CONTROL == 38U
               && NEVA_OBJECT_TYPE_PROCESS_GROUP == 39U,
               "job-control object type allocation changed");
_Static_assert(NEVA_OBJECT_TYPE_TTY_CONTROLLER == 40U
               && NEVA_OBJECT_TYPE_PTY_MASTER == 41U
               && NEVA_OBJECT_TYPE_PTY_SLAVE == 42U,
               "terminal object type allocation changed");
_Static_assert(SYS_MADVISE == 81 && SYS_WAITSET_WAIT == 85,
               "Perf Wave 2 syscall allocation changed");
_Static_assert(NEVA_OBJECT_TYPE_WAITSET == 46U,
               "waitset object type allocation changed");
_Static_assert(sizeof(NevaWaitSetReadyItem) == 16U,
               "NevaWaitSetReadyItem ABI layout changed");
_Static_assert(SYS_TGKILL == 86 && SYS_SIGNAL_PENDING == 87
               && SYS_SIGNAL_ALTSTACK == 88,
               "Linux-compat signal syscall allocation changed");
_Static_assert(sizeof(NevaSignalAltStackV1) == 32U,
               "NevaSignalAltStackV1 ABI layout changed");
