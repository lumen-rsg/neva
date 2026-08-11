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
    backend->last_force = force;
    return INIT_STATUS_OK;
}

static size_t read_file(const char* path) {
    FILE* file = fopen(path, "rb");
    if (!file) return 0;
    size_t size = fread(g_bytes, 1, sizeof(g_bytes), file);
    int extra = fgetc(file);
    fclose(file);
    return extra == EOF ? size : 0;
}

static int test_manifest_and_transaction(size_t size) {
    int failed = 0;
    failed += expect(init_manifest_parse(g_bytes, size, &g_manifest)
                         == INIT_STATUS_OK,
                     "compiled manifest parses");
    failed += expect(g_manifest.unit_count == 3 && g_manifest.edge_count == 6
                         && g_manifest.capability_count == 0
                         && g_manifest.fs_rule_count == 2,
                     "manifest record counts");

    int compositor = init_manifest_find_unit(&g_manifest, "compositor.service");
    int shell = init_manifest_find_unit(&g_manifest, "shell.service");
    int target = init_manifest_find_unit(&g_manifest, "default.target");
    failed += expect(compositor >= 0 && shell >= 0 && target >= 0,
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
    failed += expect(transaction.job_count == 3
                         && transaction.units[0] == (uint16_t)compositor
                         && transaction.units[1] == (uint16_t)shell
                         && transaction.units[2] == (uint16_t)target,
                     "transaction order is deterministic");
    failed += expect(transaction.levels[0] == 0
                         && transaction.levels[1] == 1
                         && transaction.levels[2] == 2,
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
    int shell = init_manifest_find_unit(&g_manifest, "shell.service");
    int target = init_manifest_find_unit(&g_manifest, "default.target");
    FakeBackend fake = { 0 };
    static const InitBackendVTable vtable = {
        .start = fake_start,
        .request_stop = fake_stop,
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
    failed += expect(supervisor.units[compositor].state == INIT_STATE_STARTING
                         && supervisor.units[shell].state == INIT_STATE_QUEUED
                         && supervisor.units[target].state == INIT_STATE_QUEUED
                         && fake.start_calls[compositor] == 1
                         && fake.start_calls[shell] == 0,
                     "hard dependency waits for explicit readiness");

    uint32_t first_generation = supervisor.units[compositor].generation;
    failed += expect(init_supervisor_notify_ready(
                         &supervisor, (uint16_t)compositor,
                         first_generation, 10) == INIT_STATUS_OK,
                     "notify service reaches ready");
    failed += expect(supervisor.units[compositor].state == INIT_STATE_READY
                         && supervisor.units[shell].state == INIT_STATE_READY
                         && supervisor.units[target].state == INIT_STATE_READY
                         && fake.start_calls[shell] == 1
                         && !supervisor.transaction_active,
                     "readiness advances dependent and target");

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
    if (failed) return 1;
    puts("initd_core_test: PASS");
    return 0;
}
