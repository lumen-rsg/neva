#include "libneva.h"

#define SAMPLE_COUNT 256U

static uint64_t counter_read(void) {
    return sys_rpc(3, SYSTEM_RPC_COUNTER_TICKS, 0, 0);
}

static void sort_samples(uint64_t* samples) {
    for (uint32_t i = 1; i < SAMPLE_COUNT; i++) {
        uint64_t value = samples[i];
        uint32_t j = i;
        while (j > 0 && samples[j - 1] > value) {
            samples[j] = samples[j - 1];
            j--;
        }
        samples[j] = value;
    }
}

void main(void) {
    uint64_t samples[SAMPLE_COUNT];
    uint64_t clock_samples[SAMPLE_COUNT];
    for (uint32_t i = 0; i < SAMPLE_COUNT; i++) {
        uint64_t clock_start = counter_read();
        clock_samples[i] = counter_read() - clock_start;
        uint64_t start = counter_read();
        uint64_t reply = sys_ipc_call(NEVA_PARENT_ENDPOINT, 1, i, 0, 0);
        samples[i] = counter_read() - start;
        if (reply != i) {
            neva_println("ITEM_B_BASELINE: FAIL (IPC reply)");
            sys_exit(1);
        }
    }

    sort_samples(samples);
    sort_samples(clock_samples);
    uint64_t clock_median = clock_samples[SAMPLE_COUNT / 2];
    uint64_t median = samples[SAMPLE_COUNT / 2];
    uint64_t p99 = samples[(SAMPLE_COUNT * 99U) / 100U];
    neva_print("ITEM_B_BASELINE: ipc_roundtrip_median_ticks=");
    neva_print_int(median > clock_median ? median - clock_median : 0);
    neva_print(" p99_ticks=");
    neva_print_int(p99 > clock_median ? p99 - clock_median : 0);
    neva_print(" raw_median_ticks=");
    neva_print_int(median);
    neva_print(" clock_pair_ticks=");
    neva_print_int(clock_median);
    neva_print(" cpu=");
    neva_print_int(sys_rpc(3, SYSTEM_RPC_GET_CPU_ID, 0, 0));
    neva_println(" samples=256");
    sys_exit(0);
}
