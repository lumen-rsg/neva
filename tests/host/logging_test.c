#include "debug.h"
#include "kmsg.h"
#include "cpulocal.h"
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define TEST_CPUS 4U
#define RECORDS_PER_CPU 20U
#define CAPTURE_SIZE 16384U

typedef struct {
    IConsole console;
    char output[CAPTURE_SIZE];
    size_t length;
    int overflowed;
} TestConsole;

static TestConsole g_test_console;
IConsole* g_console;
static int g_failed;

static void fail(const char* message) {
    fprintf(stderr, "logging_test: %s\n", message);
    g_failed = 1;
}

static void test_print(IConsole* self, const char* text) {
    TestConsole* console = (TestConsole*)self;
    size_t length = strlen(text);
    if (console->length + length >= sizeof(console->output)) {
        console->overflowed = 1;
        return;
    }
    memcpy(&console->output[console->length], text, length);
    console->length += length;
    console->output[console->length] = '\0';
}

static const IConsoleVTable g_test_vtable = {
    .base_vtable = {
        .rpc = NULL,
        .get_type = NULL,
        .destroy = NULL,
    },
    .putc = NULL,
    .print = test_print,
    .getc = NULL,
};

static void* writer(void* argument) {
    uint32_t cpu_id = (uint32_t)(uintptr_t)argument;
    kmsg_test_set_cpu_id(cpu_id);
    for (uint32_t record = 0; record < RECORDS_PER_CPU; record++) {
        LOG_INFO_U("record=", (uint64_t)cpu_id * 1000U + record);
    }
    return NULL;
}

static int contains(const char* data, size_t data_length,
                    const char* needle, size_t needle_length) {
    if (needle_length > data_length) return 0;
    for (size_t i = 0; i <= data_length - needle_length; i++) {
        if (memcmp(&data[i], needle, needle_length) == 0) return 1;
    }
    return 0;
}

static size_t count_records(const char* data, size_t length, uint32_t expected_cpu) {
    size_t count = 0;
    size_t start = 0;
    for (size_t i = 0; i < length; i++) {
        if (data[i] != '\n') continue;
        size_t line_length = i - start;
        char cpu_marker[16];
        int marker_length = snprintf(cpu_marker, sizeof(cpu_marker), " cpu=%u]", expected_cpu);
        if (line_length == 0 || marker_length <= 0
            || !contains(&data[start], line_length, LOG_TAG_OK,
                         sizeof(LOG_TAG_OK) - 1U)
            || !contains(&data[start], line_length, cpu_marker,
                         (size_t)marker_length)
            || !contains(&data[start], line_length, "record=", 7)) {
            fail("record was torn, malformed, or attributed to the wrong CPU");
            return count;
        }
        count++;
        start = i + 1;
    }
    if (start != length) fail("unterminated record in ring");
    return count;
}

int main(void) {
    g_test_console.console.base.vtable =
        (const INevaObjectVTable*)&g_test_vtable;
    g_console = &g_test_console.console;
    kmsg_init();

    pthread_t threads[TEST_CPUS];
    for (uint32_t cpu = 0; cpu < TEST_CPUS; cpu++) {
        if (pthread_create(&threads[cpu], NULL, writer,
                           (void*)(uintptr_t)cpu) != 0) {
            fail("pthread_create failed");
            return 1;
        }
    }
    for (uint32_t cpu = 0; cpu < TEST_CPUS; cpu++) pthread_join(threads[cpu], NULL);

    char global[CAPTURE_SIZE];
    size_t global_length = kmsg_read(global, sizeof(global), 0);
    if (g_test_console.overflowed || global_length != g_test_console.length
        || memcmp(global, g_test_console.output, global_length) != 0) {
        fail("console and global ring do not contain identical atomic records");
    }

    size_t global_records = 0;
    for (size_t i = 0; i < global_length; i++) {
        if (global[i] == '\n') global_records++;
    }
    if (global_records != TEST_CPUS * RECORDS_PER_CPU) {
        fail("global ring lost or merged records");
    }

    for (uint32_t cpu = 0; cpu < TEST_CPUS; cpu++) {
        char per_cpu[KMSG_CPU_RING_SIZE];
        size_t length = kmsg_read_cpu(cpu, per_cpu, sizeof(per_cpu), 0);
        if (length != kmsg_total_written_cpu(cpu)
            || count_records(per_cpu, length, cpu) != RECORDS_PER_CPU) {
            fail("per-CPU ring did not preserve its complete record stream");
        }
    }

    if (kmsg_read_cpu(MAX_CPUS, global, sizeof(global), 0) != 0
        || kmsg_total_written_cpu(MAX_CPUS) != 0) {
        fail("invalid per-CPU log selector was accepted");
    }

    LOG_WARN0("warn-tag-check\n");
    LOG_ERROR0("err-tag-check\n");
    LOG_NOTICE0("info-tag-check\n");
    char tail[CAPTURE_SIZE];
    size_t tail_length = kmsg_read(tail, sizeof(tail), global_length);
    if (!contains(tail, tail_length, LOG_TAG_WARN, sizeof(LOG_TAG_WARN) - 1U)
        || !contains(tail, tail_length, LOG_TAG_ERR, sizeof(LOG_TAG_ERR) - 1U)
        || !contains(tail, tail_length, LOG_TAG_INFO, sizeof(LOG_TAG_INFO) - 1U)
        || !contains(tail, tail_length, "warn-tag-check", 14)
        || !contains(tail, tail_length, "err-tag-check", 13)
        || !contains(tail, tail_length, "info-tag-check", 14)) {
        fail("unified level tags missing from kmsg output");
    }

    if (g_failed) return 1;
    puts("logging_test: PASS");
    return 0;
}
