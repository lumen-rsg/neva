#pragma once

#include "neva_abi.h"

#include <stddef.h>
#include <stdint.h>

// Item C7 process and job-control ABI. Published values are append-only within
// version 1.

#define NEVA_JOB_CONTROL_ABI_VERSION 1U

#define NEVA_PROCESS_JOB_INFO_MAGIC 0x314A504EU // "NPJ1"
#define NEVA_JOB_CONTROL_INFO_MAGIC 0x31434A4EU // "NJC1"
#define NEVA_PROCESS_GROUP_INFO_MAGIC 0x3147504EU // "NPG1"
#define NEVA_PROCESS_GROUP_CREATE_MAGIC 0x3143474EU // "NGC1"
#define NEVA_PROCESS_GROUP_MEMBER_MAGIC 0x314D474EU // "NGM1"
#define NEVA_JOB_CONTROL_CREATE_MAGIC 0x314B4A4EU // "NJK1"
#define NEVA_JOB_CONTROL_ENUMERATE_MAGIC 0x31454A4EU // "NJE1"

#define NEVA_JOB_CONTROL_MAX_GROUPS 32U
#define NEVA_PROCESS_GROUP_MAX_MEMBERS 40U
#define NEVA_PROCESS_REPORT_MAX 8U

// Appended job-control signal values implemented by C7.
#define NEVA_SIGNAL_CHLD 18U
#define NEVA_SIGNAL_CONT 19U
#define NEVA_SIGNAL_STOP 20U
#define NEVA_SIGNAL_TSTP 21U
#define NEVA_SIGNAL_TTIN 22U
#define NEVA_SIGNAL_TTOU 23U
#define NEVA_SIGNAL_COUNT 24U

typedef enum {
    JOB_CONTROL_RPC_QUERY = 1,
    JOB_CONTROL_RPC_CREATE_GROUP = 2,
    JOB_CONTROL_RPC_JOIN = 3,
    JOB_CONTROL_RPC_LEAVE = 4,
    JOB_CONTROL_RPC_ENUMERATE = 5,
    JOB_CONTROL_RPC_REGISTER_MANAGER_PORT = 6,
    JOB_CONTROL_RPC_DUP_MANAGER_PORT = 7,
    JOB_CONTROL_RPC_RECOVER_GROUP = 8,
    JOB_CONTROL_RPC_DUP_MEMBER_GROUP = 9,
} JobControlRpc;

typedef enum {
    PROCESS_GROUP_RPC_QUERY = 1,
    PROCESS_GROUP_RPC_SIGNAL = 2,
    PROCESS_GROUP_RPC_DUP_STATE_EVENT = 3,
    PROCESS_GROUP_RPC_VALIDATE_SIGNAL_AUTHORITY = 4,
    PROCESS_GROUP_RPC_CONTAINS_PROCESS = 5,
    PROCESS_GROUP_RPC_SIGNAL_IF_MEMBER = 6,
    // As method 6, but atomically suppress generation for the whole group
    // when the named member blocks or ignores the signal. WOULD_BLOCK means
    // suppressed (no pending signal); OK means generated. SIGKILL is invalid.
    PROCESS_GROUP_RPC_SIGNAL_IF_MEMBER_UNMASKED = 7,
    PROCESS_GROUP_RPC_DUP_SESSION_LEADER = 8,
    PROCESS_GROUP_RPC_DUP_MEMBER_PROCESS = 9,
} ProcessGroupRpc;

typedef enum {
    NEVA_PROCESS_TRANSITION_CREATED = 1,
    NEVA_PROCESS_TRANSITION_RUNNING = 2,
    NEVA_PROCESS_TRANSITION_STOPPED = 3,
    NEVA_PROCESS_TRANSITION_CONTINUED = 4,
    NEVA_PROCESS_TRANSITION_EXITED = 5,
} NevaProcessTransition;

#define NEVA_PROCESS_JOB_FLAG_ATTACHED (1U << 0)
#define NEVA_PROCESS_JOB_FLAG_GROUP_LEADER (1U << 1)
#define NEVA_PROCESS_JOB_FLAG_SESSION_LEADER (1U << 2)
#define NEVA_PROCESS_JOB_FLAGS_MASK \
    (NEVA_PROCESS_JOB_FLAG_ATTACHED | NEVA_PROCESS_JOB_FLAG_GROUP_LEADER \
     | NEVA_PROCESS_JOB_FLAG_SESSION_LEADER)

#define NEVA_PROCESS_GROUP_FLAG_ORPHANED (1U << 0)
#define NEVA_PROCESS_GROUP_FLAGS_MASK NEVA_PROCESS_GROUP_FLAG_ORPHANED

// This generation- and sequence-qualified Process query reports zero
// job-control, session, and group identities when no membership is attached;
// numeric identities are observation only and never authority.
typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t process_id;
    uint32_t process_generation;
    uint32_t state;
    uint32_t last_transition;
    uint64_t state_sequence;
    uint64_t job_control_id;
    uint64_t session_id;
    uint64_t process_group_id;
    uint32_t process_group_generation;
    uint32_t flags;
} NevaProcessJobInfoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t job_control_id;
    uint32_t generation;
    uint32_t manager_process_id;
    uint32_t manager_process_generation;
    uint32_t group_count;
    uint32_t member_count;
    uint32_t flags;
    uint32_t reserved0;
    uint64_t reserved[2];
} NevaJobControlInfoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t job_control_id;
    uint64_t session_id;
    uint64_t process_group_id;
    uint32_t generation;
    uint32_t leader_process_id;
    uint32_t leader_process_generation;
    uint32_t member_count;
    uint32_t flags;
    uint32_t reserved0;
    uint64_t state_sequence;
} NevaProcessGroupInfoV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t leader_process_handle;
    uint32_t flags;
    uint64_t session_id;
    uint64_t reserved[2];
} NevaProcessGroupCreateV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t process_handle;
    uint32_t group_handle;
    uint32_t expected_process_generation;
    uint32_t expected_group_generation;
    uint32_t flags;
    uint32_t reserved0;
    uint64_t reserved[2];
} NevaProcessGroupMemberV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t flags;
    uint32_t max_groups;
    uint32_t max_members;
    uint32_t reserved0;
    uint64_t reserved1;
} NevaJobControlCreateV1;

// ENUMERATE publishes one entry per live membership. Handles are minted with
// query-only rights and are authority; the accompanying numeric identities are
// generation-qualified recovery metadata only. The caller supplies storage for
// entries and must provide capacity for the complete snapshot.
typedef struct {
    uint32_t group_handle;
    uint32_t process_handle;
    uint64_t process_group_id;
    uint32_t process_group_generation;
    uint32_t process_id;
    uint32_t process_generation;
    uint32_t flags;
} NevaJobControlEnumerateEntryV1;

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint64_t entries_address;
    uint32_t capacity;
    uint32_t count;
    uint32_t flags;
    uint32_t reserved0;
    uint64_t reserved[2];
} NevaJobControlEnumerateV1;

_Static_assert(sizeof(NevaProcessJobInfoV1) == 64U,
               "C7 Process job-info ABI changed");
_Static_assert(offsetof(NevaProcessJobInfoV1, state_sequence) == 24U,
               "C7 Process sequence offset changed");
_Static_assert(sizeof(NevaJobControlInfoV1) == 64U,
               "C7 JobControl info ABI changed");
_Static_assert(sizeof(NevaProcessGroupInfoV1) == 64U,
               "C7 ProcessGroup info ABI changed");
_Static_assert(sizeof(NevaProcessGroupCreateV1) == 40U,
               "C7 group-create ABI changed");
_Static_assert(sizeof(NevaProcessGroupMemberV1) == 48U,
               "C7 group-member ABI changed");
_Static_assert(sizeof(NevaJobControlCreateV1) == 32U,
               "C7 JobControl create ABI changed");
_Static_assert(sizeof(NevaJobControlEnumerateEntryV1) == 32U,
               "C7 enumeration-entry ABI changed");
_Static_assert(sizeof(NevaJobControlEnumerateV1) == 48U,
               "C7 enumeration ABI changed");
