#include "initd/manifest.h"
#include "initd/supervisor.h"
#include "initd/transaction.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#define TEST_MANIFEST_MAX (128U * 1024U)

typedef struct {
    uint32_t start_calls[INITD_MAX_UNITS];
    uint32_t stop_calls[INITD_MAX_UNITS];
    uint16_t stop_order[INITD_MAX_UNITS * 2U];
    uint16_t stop_order_count;
    uint16_t terminal_unit;
    InitCriticalAction terminal_action;
    InitUnitResult terminal_result;
    int last_force;
} FakeBackend;

static uint8_t g_bytes[TEST_MANIFEST_MAX];
static uint8_t g_corrupt[TEST_MANIFEST_MAX];
static InitManifest g_manifest;
static InitManifest g_cycle;
static InitManifest g_conflict;

static uint32_t read_le32(const uint8_t* bytes) {
    return (uint32_t)bytes[0]
        | ((uint32_t)bytes[1] << 8)
        | ((uint32_t)bytes[2] << 16)
        | ((uint32_t)bytes[3] << 24);
}

static void write_le32(uint8_t* bytes, uint32_t value) {
    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8);
    bytes[2] = (uint8_t)(value >> 16);
    bytes[3] = (uint8_t)(value >> 24);
}

static int expect(int condition, const char* name) {
    if (condition) return 0;
    printf("FAIL: %s\n", name);
    return 1;
}

static InitStatus fake_start(void* context, const InitManifest* manifest,
                             uint16_t unit, uint32_t generation,
                             uint64_t* process_cookie) {
    FakeBackend* backend = (FakeBackend*)context;
    if (!manifest || !process_cookie || unit >= manifest->unit_count) {
        return INIT_STATUS_INVALID_ARGUMENT;
    }
    backend->start_calls[unit]++;
    *process_cookie = 1000U + (uint64_t)unit * 100U + generation;
    return INIT_STATUS_OK;
}

static InitStatus fake_stop(void* context, uint16_t unit,
                            uint32_t generation, uint64_t process_cookie,
                            int force) {
    (void)generation;
    (void)process_cookie;
    FakeBackend* backend = (FakeBackend*)context;
    backend->stop_calls[unit]++;
    if (backend->stop_order_count < INITD_MAX_UNITS * 2U) {
        backend->stop_order[backend->stop_order_count++] = unit;
    }
    backend->last_force = force;
    return INIT_STATUS_OK;
}

static void fake_terminal(void* context, uint16_t unit,
                          InitCriticalAction action,
                          InitUnitResult result) {
    FakeBackend* backend = (FakeBackend*)context;
    backend->terminal_unit = unit;
    backend->terminal_action = action;
    backend->terminal_result = result;
}

static size_t read_file(const char* path) {
    FILE* file = fopen(path, "rb");
    if (!file) return 0;
    size_t size = fread(g_bytes, 1, sizeof(g_bytes), file);
    int extra = fgetc(file);
    fclose(file);
    return extra == EOF ? size : 0;
}

static int transaction_level(const InitTransaction* transaction, int unit) {
    for (uint16_t index = 0; index < transaction->job_count; index++) {
        if (transaction->units[index] == (uint16_t)unit) {
            return transaction->levels[index];
        }
    }
    return -1;
}

static int test_manifest_and_transaction(size_t size) {
    int failed = 0;
    failed += expect(init_manifest_parse(g_bytes, size, &g_manifest)
                         == INIT_STATUS_OK,
                     "compiled manifest parses");
    failed += expect(g_manifest.unit_count == 23 && g_manifest.edge_count == 97
                         && g_manifest.capability_count == 48
                         && g_manifest.fs_rule_count == 13,
                     "manifest record counts");

    int compositor = init_manifest_find_unit(&g_manifest, "compositor.service");
    int compositor_endpoint = init_manifest_find_unit(
        &g_manifest, "compositor.endpoint");
    int auth_endpoint = init_manifest_find_unit(&g_manifest, "auth.endpoint");
    int auth = init_manifest_find_unit(&g_manifest, "auth.service");
    int blockd = init_manifest_find_unit(&g_manifest, "blockd.service");
    int block_client = init_manifest_find_unit(
        &g_manifest, "block-client.service");
    int fat32fs = init_manifest_find_unit(&g_manifest, "fat32fs.service");
    int ext4fs = init_manifest_find_unit(&g_manifest, "ext4fs.service");
    int nevfsfs = init_manifest_find_unit(&g_manifest, "nevfsfs.service");
    int vfsd = init_manifest_find_unit(&g_manifest, "vfsd.service");
    int vfs_client = init_manifest_find_unit(
        &g_manifest, "vfs-client.service");
    int vm_failure = init_manifest_find_unit(
        &g_manifest, "vm-failure.service");
    int provision = init_manifest_find_unit(&g_manifest, "provision.service");
    int named = init_manifest_find_unit(&g_manifest, "named.service");
    int netd = init_manifest_find_unit(&g_manifest, "netd.service");
    int root_mount = init_manifest_find_unit(&g_manifest, "root.mount");
    int shell = init_manifest_find_unit(&g_manifest, "shell.service");
    int tcpip_endpoint = init_manifest_find_unit(
        &g_manifest, "tcpip.endpoint");
    int tcpip = init_manifest_find_unit(&g_manifest, "tcpip.service");
    int tty_endpoint = init_manifest_find_unit(&g_manifest, "tty.endpoint");
    int ttyd = init_manifest_find_unit(&g_manifest, "ttyd.service");
    int terminal = init_manifest_find_unit(
        &g_manifest, "terminal.service");
    int target = init_manifest_find_unit(&g_manifest, "default.target");
    failed += expect(compositor >= 0 && compositor_endpoint >= 0
                         && auth_endpoint >= 0 && auth >= 0 && blockd >= 0
                         && block_client >= 0 && fat32fs >= 0 && ext4fs >= 0
                         && nevfsfs >= 0 && vfsd >= 0 && vfs_client >= 0
                         && vm_failure >= 0
                         && provision >= 0 && root_mount >= 0
                         && shell >= 0 && named >= 0 && netd >= 0
                         && tcpip_endpoint >= 0
                         && tcpip >= 0 && tty_endpoint >= 0 && ttyd >= 0
                         && terminal >= 0
                         && target >= 0,
                     "unit lookup");
    failed += expect(init_manifest_string_equals(
                         &g_manifest, g_manifest.units[compositor].executable,
                         "compositord"),
                     "unit executable string");

    InitTransaction transaction;
    failed += expect(init_transaction_plan(
                         &g_manifest, "default.target", &transaction)
                         == INIT_STATUS_OK,
                     "default transaction plans");
    failed += expect(transaction.job_count == 22,
                     "transaction order is deterministic");
    failed += expect(transaction_level(&transaction, auth_endpoint) == 0
                         && transaction_level(&transaction,
                                              compositor_endpoint) == 0
                         && transaction_level(&transaction, tcpip_endpoint) == 0
                         && transaction_level(&transaction, tty_endpoint) == 0
                         && transaction_level(&transaction, root_mount) == 0
                         && transaction_level(&transaction, provision) == 4
                         && transaction_level(&transaction, blockd) == 1
                         && transaction_level(&transaction, block_client) == 6
                         && transaction_level(&transaction, fat32fs) == 2
                         && transaction_level(&transaction, ext4fs) == 2
                         && transaction_level(&transaction, nevfsfs) == 2
                         && transaction_level(&transaction, vfsd) == 3
                         && transaction_level(&transaction, vfs_client) == 7
                         && transaction_level(&transaction, named) == 1
                         && transaction_level(&transaction, netd) == 1
                         && transaction_level(&transaction, auth) == 5
                         && transaction_level(&transaction, compositor) == 2
                         && transaction_level(&transaction, tcpip) == 2
                         && transaction_level(&transaction, ttyd) == 1
                         && transaction_level(&transaction, terminal) == 3
                         && transaction_level(&transaction, shell) == 6
                         && transaction_level(&transaction, target) == 8,
                     "transaction readiness levels");

    for (size_t index = 0; index < size; index++) g_corrupt[index] = g_bytes[index];
    g_corrupt[size - 1] ^= 0x80U;
    InitManifest rejected;
    failed += expect(init_manifest_parse(g_corrupt, size, &rejected)
                         == INIT_STATUS_CORRUPT,
                     "checksum corruption fails closed");

    for (size_t index = 0; index < size; index++) g_corrupt[index] = g_bytes[index];
    uint32_t fs_rules_offset = read_le32(g_corrupt + 48);
    uint32_t strings_offset = read_le32(g_corrupt + 52);
    uint32_t target_offset = read_le32(g_corrupt + fs_rules_offset + 12);
    g_corrupt[strings_offset + target_offset] = 'x';
    write_le32(g_corrupt + 12, init_manifest_crc32(g_corrupt, size));
    failed += expect(init_manifest_parse(g_corrupt, size, &rejected)
                         == INIT_STATUS_CORRUPT,
                     "nonabsolute binary filesystem target fails closed");

    g_cycle = g_manifest;
    g_cycle.edges[g_cycle.edge_count++] = (InitEdge) {
        .source = (uint16_t)compositor,
        .target = (uint16_t)shell,
        .type = INIT_EDGE_REQUIRES,
    };
    failed += expect(init_transaction_plan(
                         &g_cycle, "default.target", &transaction)
                         == INIT_STATUS_CYCLE,
                     "hard readiness cycle rejected");

    g_conflict = g_manifest;
    g_conflict.edges[g_conflict.edge_count++] = (InitEdge) {
        .source = (uint16_t)target,
        .target = (uint16_t)compositor,
        .type = INIT_EDGE_CONFLICTS,
    };
    failed += expect(init_transaction_plan(
                         &g_conflict, "default.target", &transaction)
                         == INIT_STATUS_CONFLICT,
                     "included conflict rejected");
    return failed;
}

static int test_supervisor(void) {
    int failed = 0;
    int compositor = init_manifest_find_unit(&g_manifest, "compositor.service");
    int auth = init_manifest_find_unit(&g_manifest, "auth.service");
    int blockd = init_manifest_find_unit(&g_manifest, "blockd.service");
    int block_client = init_manifest_find_unit(
        &g_manifest, "block-client.service");
    int fat32fs = init_manifest_find_unit(&g_manifest, "fat32fs.service");
    int ext4fs = init_manifest_find_unit(&g_manifest, "ext4fs.service");
    int nevfsfs = init_manifest_find_unit(&g_manifest, "nevfsfs.service");
    int vfsd = init_manifest_find_unit(&g_manifest, "vfsd.service");
    int vfs_client = init_manifest_find_unit(
        &g_manifest, "vfs-client.service");
    int provision = init_manifest_find_unit(&g_manifest, "provision.service");
    int named = init_manifest_find_unit(&g_manifest, "named.service");
    int netd = init_manifest_find_unit(&g_manifest, "netd.service");
    int tcpip = init_manifest_find_unit(&g_manifest, "tcpip.service");
    int shell = init_manifest_find_unit(&g_manifest, "shell.service");
    int ttyd = init_manifest_find_unit(&g_manifest, "ttyd.service");
    int terminal = init_manifest_find_unit(
        &g_manifest, "terminal.service");
    int target = init_manifest_find_unit(&g_manifest, "default.target");
    FakeBackend fake = { 0 };
    static const InitBackendVTable vtable = {
        .start = fake_start,
        .request_stop = fake_stop,
        .terminal_action = fake_terminal,
    };
    InitBackend backend = { .vtable = &vtable, .context = &fake };
    InitSupervisor supervisor;

    failed += expect(init_supervisor_init(&supervisor, &g_manifest, backend)
                         == INIT_STATUS_OK,
                     "supervisor initializes");
    failed += expect(init_supervisor_start(
                         &supervisor, "default.target", 0)
                         == INIT_STATUS_OK,
                     "default transaction starts");
    failed += expect(supervisor.units[named].state == INIT_STATE_STARTING
                         && supervisor.units[compositor].state == INIT_STATE_QUEUED
                         && supervisor.units[provision].state == INIT_STATE_QUEUED
                         && supervisor.units[blockd].state == INIT_STATE_STARTING
                         && supervisor.units[auth].state == INIT_STATE_QUEUED
                         && supervisor.units[shell].state == INIT_STATE_QUEUED
                         && supervisor.units[target].state == INIT_STATE_QUEUED
                         && fake.start_calls[compositor] == 0
                         && fake.start_calls[shell] == 0
                         && fake.start_calls[provision] == 0,
                     "hard dependency waits for explicit readiness");

    uint32_t named_generation = supervisor.units[named].generation;
    failed += expect(init_supervisor_notify_ready(
                         &supervisor, (uint16_t)named,
                         named_generation, 4) == INIT_STATUS_OK
                         && supervisor.units[compositor].state
                                == INIT_STATE_STARTING
                         && supervisor.units[tcpip].state == INIT_STATE_QUEUED,
                     "named readiness advances activation services");

    uint32_t netd_generation = supervisor.units[netd].generation;
    failed += expect(init_supervisor_notify_ready(
                         &supervisor, (uint16_t)netd,
                         netd_generation, 5) == INIT_STATUS_OK
                         && supervisor.units[tcpip].state
                                == INIT_STATE_STARTING,
                     "network driver readiness advances tcpip");
    failed += expect(init_supervisor_notify_ready(
                         &supervisor, (uint16_t)ttyd,
                         supervisor.units[ttyd].generation, 5)
                         == INIT_STATUS_OK,
                     "terminal service readiness is explicit");

    failed += expect(supervisor.units[provision].state == INIT_STATE_QUEUED
                         && supervisor.units[auth].state == INIT_STATE_QUEUED,
                     "provision waits for the namespace service");

    failed += expect(supervisor.units[block_client].state == INIT_STATE_QUEUED
                         && fake.start_calls[block_client] == 0,
                     "block client also waits for authenticated services");

    uint32_t first_generation = supervisor.units[compositor].generation;
    failed += expect(init_supervisor_notify_ready(
                         &supervisor, (uint16_t)compositor,
                         first_generation, 10) == INIT_STATUS_OK,
                     "notify service reaches ready");
    failed += expect(supervisor.units[compositor].state == INIT_STATE_READY
                         && supervisor.units[shell].state == INIT_STATE_QUEUED
                         && supervisor.units[target].state == INIT_STATE_QUEUED
                         && fake.start_calls[shell] == 0
                         && supervisor.transaction_active,
                     "session manager waits for auth and filesystem readiness");
    uint32_t tcpip_generation = supervisor.units[tcpip].generation;
    failed += expect(init_supervisor_notify_ready(
                         &supervisor, (uint16_t)tcpip,
                         tcpip_generation, 11) == INIT_STATUS_OK,
                     "tcpip readiness is recorded");
    uint32_t blockd_generation = supervisor.units[blockd].generation;
    failed += expect(init_supervisor_notify_ready(
                         &supervisor, (uint16_t)blockd,
                         blockd_generation, 13) == INIT_STATUS_OK
                         && supervisor.units[block_client].state
                                == INIT_STATE_QUEUED
                         && fake.start_calls[block_client] == 0
                         && supervisor.units[fat32fs].state
                                == INIT_STATE_STARTING
                         && supervisor.units[ext4fs].state
                                == INIT_STATE_STARTING
                         && supervisor.units[nevfsfs].state
                                == INIT_STATE_STARTING
                         && supervisor.units[target].state == INIT_STATE_QUEUED,
                     "blockd readiness advances filesystem providers");
    failed += expect(init_supervisor_notify_ready(
                         &supervisor, (uint16_t)fat32fs,
                         supervisor.units[fat32fs].generation, 14)
                             == INIT_STATUS_OK
                         && init_supervisor_notify_ready(
                                &supervisor, (uint16_t)ext4fs,
                                supervisor.units[ext4fs].generation, 14)
                                == INIT_STATUS_OK
                         && init_supervisor_notify_ready(
                                &supervisor, (uint16_t)nevfsfs,
                                supervisor.units[nevfsfs].generation, 14)
                                == INIT_STATUS_OK
                         && supervisor.units[vfsd].state
                                == INIT_STATE_STARTING,
                     "provider readiness advances vfsd");
    failed += expect(init_supervisor_notify_ready(
                         &supervisor, (uint16_t)vfsd,
                         supervisor.units[vfsd].generation, 15)
                             == INIT_STATUS_OK
                         && supervisor.units[provision].state
                                == INIT_STATE_STARTING
                         && supervisor.units[auth].state == INIT_STATE_QUEUED
                         && supervisor.units[vfs_client].state
                                == INIT_STATE_QUEUED
                         && supervisor.units[target].state == INIT_STATE_QUEUED,
                     "vfsd readiness advances account provisioning");
    uint32_t provision_generation = supervisor.units[provision].generation;
    failed += expect(init_supervisor_notify_ready(
                         &supervisor, (uint16_t)provision,
                         provision_generation, 15) == INIT_STATUS_OK
                         && supervisor.units[auth].state == INIT_STATE_STARTING,
                     "provision readiness advances account service");
    uint32_t auth_generation = supervisor.units[auth].generation;
    failed += expect(init_supervisor_notify_ready(
                         &supervisor, (uint16_t)auth,
                         auth_generation, 16) == INIT_STATUS_OK
                         && supervisor.units[block_client].state
                                == INIT_STATE_READY
                         && fake.start_calls[block_client] == 1
                         && supervisor.units[vfs_client].state
                                == INIT_STATE_READY
                         && supervisor.units[shell].state == INIT_STATE_READY
                         && supervisor.units[terminal].state == INIT_STATE_READY
                         && fake.start_calls[shell] == 1
                         && supervisor.units[target].state == INIT_STATE_READY
                         && !supervisor.transaction_active,
                     "auth readiness completes dependent consumers");

    failed += expect(init_supervisor_notify_watchdog(
                         &supervisor, (uint16_t)compositor,
                         first_generation, 100) == INIT_STATUS_OK,
                     "watchdog heartbeat accepted");
    failed += expect(init_supervisor_step(&supervisor, 2099)
                         == INIT_STATUS_OK
                         && supervisor.units[compositor].state
                             == INIT_STATE_READY,
                     "watchdog does not fire early");
    failed += expect(init_supervisor_step(&supervisor, 2100)
                         == INIT_STATUS_OK
                         && supervisor.units[compositor].state
                             == INIT_STATE_STOPPING
                         && fake.stop_calls[compositor] == 1
                         && fake.last_force == 1,
                     "watchdog requests forced stop");
    failed += expect(init_supervisor_notify_exit(
                         &supervisor, (uint16_t)compositor,
                         first_generation, INIT_RESULT_SIGNAL, 2101)
                         == INIT_STATUS_OK
                         && supervisor.units[compositor].state
                             == INIT_STATE_BACKOFF
                         && supervisor.units[compositor].result
                             == INIT_RESULT_WATCHDOG,
                     "watchdog result survives exit and backs off");

    uint64_t restart_at = supervisor.units[compositor].restart_at_ms;
    failed += expect(init_supervisor_step(&supervisor, restart_at - 1)
                         == INIT_STATUS_OK
                         && supervisor.units[compositor].state
                             == INIT_STATE_BACKOFF,
                     "restart delay is absolute");
    failed += expect(init_supervisor_step(&supervisor, restart_at)
                         == INIT_STATUS_OK
                         && supervisor.units[compositor].state
                             == INIT_STATE_STARTING
                         && supervisor.units[compositor].generation
                             == first_generation + 1,
                     "service restarts with a new generation");
    failed += expect(init_supervisor_notify_ready(
                         &supervisor, (uint16_t)compositor,
                         first_generation, restart_at + 1)
                         == INIT_STATUS_STALE,
                     "stale readiness is rejected");
    failed += expect(init_supervisor_notify_ready(
                         &supervisor, (uint16_t)compositor,
                         first_generation + 1, restart_at + 1)
                         == INIT_STATUS_OK,
                     "new generation readiness accepted");

    uint16_t shutdown_stop_base = fake.stop_order_count;
    failed += expect(init_supervisor_shutdown(
                         &supervisor, restart_at + 2) == INIT_STATUS_OK
                         && supervisor.shutdown_active
                         && fake.stop_order_count == shutdown_stop_base + 1U,
                     "shutdown begins in reverse transaction order");
    uint64_t shutdown_now = restart_at + 3;
    while (supervisor.shutdown_active) {
        int stopping = -1;
        for (uint16_t unit = 0; unit < g_manifest.unit_count; unit++) {
            if (supervisor.units[unit].state == INIT_STATE_STOPPING) {
                stopping = unit;
                break;
            }
        }
        if (stopping < 0) {
            failed += expect(0, "shutdown always has a terminal or stopping unit");
            break;
        }
        uint32_t generation = supervisor.units[stopping].generation;
        failed += expect(init_supervisor_notify_exit(
                             &supervisor, (uint16_t)stopping, generation,
                             INIT_RESULT_SIGNAL, shutdown_now++)
                             == INIT_STATUS_OK,
                         "expected shutdown signal is accepted as success");
    }
    failed += expect(!supervisor.shutdown_active
                         && fake.stop_order_count == shutdown_stop_base + 16U
                         && fake.stop_calls[shell] > 0
                         && fake.stop_calls[auth] > 0
                         && fake.stop_calls[provision] > 0
                         && fake.stop_calls[blockd] > 0
                         && fake.stop_calls[block_client] > 0
                         && fake.stop_calls[fat32fs] > 0
                         && fake.stop_calls[ext4fs] > 0
                         && fake.stop_calls[nevfsfs] > 0
                         && fake.stop_calls[vfsd] > 0
                         && fake.stop_calls[vfs_client] > 0
                         && fake.stop_calls[compositor] > 0
                         && fake.stop_calls[named] > 0
                         && fake.stop_calls[netd] > 0
                         && fake.stop_calls[tcpip] > 0
                         && fake.stop_calls[ttyd] > 0
                         && fake.stop_calls[terminal] > 0,
                     "services stop in reverse readiness order");
    return failed;
}

static int test_rate_limit_and_rescue(void) {
    int failed = 0;
    static InitManifest limited;
    limited = g_manifest;
    int compositor = init_manifest_find_unit(&limited, "compositor.service");
    int named = init_manifest_find_unit(&limited, "named.service");
    limited.units[compositor].start_limit_burst = 1;
    limited.units[compositor].restart_delay_ms = 1;
    limited.units[compositor].restart_backoff_max_ms = 1;
    FakeBackend fake = { 0 };
    static const InitBackendVTable vtable = {
        .start = fake_start,
        .request_stop = fake_stop,
        .terminal_action = fake_terminal,
    };
    InitSupervisor supervisor;
    failed += expect(init_supervisor_init(
                         &supervisor, &limited,
                         (InitBackend){ .vtable = &vtable, .context = &fake })
                         == INIT_STATUS_OK
                         && init_supervisor_start(
                                &supervisor, "default.target", 0)
                                == INIT_STATUS_OK,
                     "rate-limit scenario starts");
    failed += expect(init_supervisor_notify_ready(
                         &supervisor, (uint16_t)named,
                         supervisor.units[named].generation, 1)
                         == INIT_STATUS_OK,
                     "rate-limit dependencies advance");
    uint32_t generation = supervisor.units[compositor].generation;
    failed += expect(init_supervisor_notify_exit(
                         &supervisor, (uint16_t)compositor, generation,
                         INIT_RESULT_EXIT_CODE, 2) == INIT_STATUS_OK
                         && supervisor.units[compositor].state == INIT_STATE_BACKOFF,
                     "critical crash enters bounded backoff");
    InitStatus rate_status = init_supervisor_step(&supervisor, 3);
    failed += expect(rate_status == INIT_STATUS_OK
                         && supervisor.units[compositor].state == INIT_STATE_FAILED
                         && supervisor.units[compositor].result
                                == INIT_RESULT_RATE_LIMIT
                         && fake.terminal_unit == (uint16_t)compositor
                         && fake.terminal_action == INIT_CRITICAL_RESCUE
                         && fake.terminal_result == INIT_RESULT_RATE_LIMIT,
                     "crash loop enters deterministic rescue action");
    return failed;
}

static int test_shutdown_deadline(void) {
    int failed = 0;
    int compositor = init_manifest_find_unit(&g_manifest, "compositor.service");
    int named = init_manifest_find_unit(&g_manifest, "named.service");
    int netd = init_manifest_find_unit(&g_manifest, "netd.service");
    int tcpip = init_manifest_find_unit(&g_manifest, "tcpip.service");
    FakeBackend fake = { 0 };
    static const InitBackendVTable vtable = {
        .start = fake_start,
        .request_stop = fake_stop,
        .terminal_action = fake_terminal,
    };
    InitSupervisor supervisor;
    failed += expect(init_supervisor_init(
                         &supervisor, &g_manifest,
                         (InitBackend){ .vtable = &vtable, .context = &fake })
                         == INIT_STATUS_OK
                         && init_supervisor_start(
                                &supervisor, "default.target", 0)
                                == INIT_STATUS_OK,
                     "shutdown-deadline scenario starts");
    failed += expect(init_supervisor_notify_ready(
                         &supervisor, (uint16_t)named,
                         supervisor.units[named].generation, 1)
                         == INIT_STATUS_OK
                         && init_supervisor_notify_ready(
                                &supervisor, (uint16_t)netd,
                                supervisor.units[netd].generation, 2)
                                == INIT_STATUS_OK
                         && init_supervisor_notify_ready(
                                &supervisor, (uint16_t)compositor,
                                supervisor.units[compositor].generation, 3)
                                == INIT_STATUS_OK
                         && init_supervisor_notify_ready(
                                &supervisor, (uint16_t)tcpip,
                                supervisor.units[tcpip].generation, 4)
                                == INIT_STATUS_OK,
                     "shutdown-deadline services reach ready");
    InitStatus shutdown_status = init_supervisor_shutdown(&supervisor, 4);
    int stopping = -1;
    for (uint16_t unit = 0; unit < g_manifest.unit_count; unit++) {
        if (supervisor.units[unit].state == INIT_STATE_STOPPING) {
            stopping = unit;
            break;
        }
    }
    failed += expect(shutdown_status == INIT_STATUS_OK && stopping >= 0,
                     "shutdown requests graceful stop");
    if (stopping < 0) return failed;
    uint64_t deadline = supervisor.units[stopping].deadline_ms;
    failed += expect(init_supervisor_step(&supervisor, deadline)
                         == INIT_STATUS_OK
                         && fake.stop_calls[stopping] == 2
                         && fake.last_force == 1
                         && supervisor.units[stopping].result
                                == INIT_RESULT_STOP_TIMEOUT,
                     "shutdown deadline escalates exactly to forced stop");
    failed += expect(init_supervisor_notify_exit(
                         &supervisor, (uint16_t)stopping,
                         supervisor.units[stopping].generation,
                         INIT_RESULT_SIGNAL, deadline + 1U) == INIT_STATUS_OK
                         && supervisor.units[stopping].state == INIT_STATE_FAILED
                         && supervisor.units[stopping].result
                                == INIT_RESULT_STOP_TIMEOUT,
                     "shutdown timeout remains the terminal result");
    return failed;
}

int main(int argc, char** argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s <manifest>\n", argv[0]);
        return 2;
    }
    size_t size = read_file(argv[1]);
    if (size == 0) {
        fprintf(stderr, "failed to read manifest\n");
        return 2;
    }
    int failed = test_manifest_and_transaction(size);
    if (!failed) failed += test_supervisor();
    if (!failed) failed += test_rate_limit_and_rescue();
    if (!failed) failed += test_shutdown_deadline();
    if (failed) return 1;
    puts("initd_core_test: PASS");
    return 0;
}
