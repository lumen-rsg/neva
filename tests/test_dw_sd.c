#include "dw_sd.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    uint32_t regs[129], fifo, last_command, writes, delay_status;
    uint64_t time;
    int timeout, data_error;
} Fake;
static uint32_t read_reg(void* context, uint32_t offset) {
    Fake* f = context;
    if (offset == 0x200) return f->fifo++;
    if (offset == 0x48) return 128U << 17;
    return f->regs[offset / 4];
}
static void write_reg(void* context, uint32_t offset, uint32_t value) {
    Fake* f = context;
    if (offset == 0) { f->regs[0] = 0; return; }
    if (offset == 0x44) { f->regs[offset / 4] &= ~value; return; }
    if (offset == 0x200) { f->writes++; return; }
    f->regs[offset / 4] = value;
    if (offset != 0x2c) return;
    f->regs[offset / 4] &= ~(1U << 31);
    if (value & (1U << 21)) return;
    f->last_command = value & 63;
    if (f->timeout) return;
    f->regs[0x44 / 4] = 4;
    uint32_t* response = &f->regs[0x30 / 4];
    *response = 0;
    switch (f->last_command) {
        case 8: *response = 0x1aa; break;
        case 55: *response = 0x20; break;
        case 41: *response = 0xc0ff8000; break;
        case 3: *response = 0x12340000; break;
        case 9: response[3] = 1U << 30; response[2] = 0; response[1] = 0xedc80000; break;
        case 13: *response = f->delay_status ? (f->delay_status--, 0xe00) : 0x900; break;
        case 17: case 24:
            f->regs[0x44 / 4] |= f->data_error ? 0x80 : 8;
            break;
    }
}
static uint64_t milliseconds(void* context) { return ((Fake*)context)->time++; }
static void relax(void* context) { ((Fake*)context)->time += 10; }
static DwSd new_sd(Fake* f) {
    return (DwSd){.context=f, .read=read_reg, .write=write_reg,
        .milliseconds=milliseconds, .relax=relax};
}
static void put32(uint8_t* p, uint32_t v) {
    for (unsigned i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}
int main(void) {
    Fake f = {0}; DwSd sd = new_sd(&f);
    assert(dw_sd_init(&sd) == 0 && sd.rca == 0x12340000 && sd.sectors == 62333952);
    uint8_t data[512];
    assert(dw_sd_sector(&sd, 0, data, 0) == 0);
    assert(data[4] == 1 && data[508] == 127);
    f.delay_status = 3;
    assert(dw_sd_sector(&sd, sd.sectors - 1, data, 1) == 0 && f.writes == 128);
    assert(dw_sd_sector(&sd, sd.sectors, data, 1) < 0);
    f.data_error = 1;
    assert(dw_sd_sector(&sd, 0, data, 0) < 0 && sd.failed);
    assert(dw_sd_flush(&sd) < 0);
    f = (Fake){.timeout=1}; sd = new_sd(&f);
    assert(dw_sd_init(&sd) < 0 && sd.failed && f.time < 3000);
    uint8_t mbr[512] = {0}; uint64_t start = 0, count = 0;
    put32(mbr + 440, 0x544c4953); mbr[510] = 0x55; mbr[511] = 0xaa;
    mbr[446] = 0x80; mbr[450] = 0x0c; mbr[466] = 0xda;
    put32(mbr + 454, 2048); put32(mbr + 458, 131072);
    put32(mbr + 470, 133120); put32(mbr + 474, 16384);
    assert(silt_sd_partition(mbr, 149504, &start, &count) == 0);
    assert(start == 133120 && count == 16384);
    assert(silt_sd_partition(mbr, 149503, &start, &count) < 0);
    put32(mbr + 470, 133119);
    assert(silt_sd_partition(mbr, 149504, &start, &count) < 0);
    put32(mbr + 470, 133120); mbr[478] = 1;
    assert(silt_sd_partition(mbr, 149504, &start, &count) < 0);
    mbr[478] = 0; mbr[440] = 0;
    assert(silt_sd_partition(mbr, 149504, &start, &count) < 0);
    puts("DW SD protocol, timeout, media errors and partition bounds PASS");
}
