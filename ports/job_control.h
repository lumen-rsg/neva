#pragma once

#include "neva_abi.h"

#include <stddef.h>
#include <stdint.h>

// Item C7 process and job-control ABI. Published values are append-only within
// version 1. Process groups and state-event methods remain explicit
// NOT_SUPPORTED boundaries until their documented C7 slices are implemented.

#define NEVA_JOB_CONTROL_ABI_VERSION 1U

#define NEVA_PROCESS_JOB_INFO_MAGIC 0x314A504EU // "NPJ1"
#define NEVA_JOB_CONTROL_INFO_MAGIC 0x31434A4EU // "NJC1"
#define NEVA_PROCESS_GROUP_INFO_MAGIC 0x3147504EU // "NPG1"
#define NEVA_PROCESS_GROUP_CREATE_MAGIC 0x3143474EU // "NGC1"
#define NEVA_PROCESS_GROUP_MEMBER_MAGIC 0x314D474EU // "NGM1"
#define NEVA_JOB_CONTROL_CREATE_MAGIC 0x314B4A4EU // "NJK1"

#define NEVA_JOB_CONTROL_MAX_GROUPS 32U
#define NEVA_PROCESS_GROUP_MAX_MEMBERS 40U
#define NEVA_PROCESS_REPORT_MAX 8U

// Appended signal values. They are reserved by C7a; delivery becomes live with
// the C7 stop/continue state-machine slice.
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
} JobControlRpc;

typedef enum {
    PROCESS_GROUP_RPC_QUERY = 1,
    PROCESS_GROUP_RPC_SIGNAL = 2,
    PROCESS_GROUP_RPC_DUP_STATE_EVENT = 3,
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

// C7a publishes this generation- and sequence-qualified Process query. Zero
// job-control, session, and group identities mean that no C7 membership has
// been attached; numeric identities are observation only and never authority.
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
