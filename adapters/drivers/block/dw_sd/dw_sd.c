#include "dw_sd.h"
#include <stddef.h>

#define SD_CTRL 0x00U
#define SD_CLKDIV 0x08U
#define SD_CLKENA 0x10U
#define SD_CTYPE 0x18U
#define SD_BLKSIZ 0x1cU
#define SD_BYTCNT 0x20U
#define SD_CMDARG 0x28U
#define SD_CMD 0x2cU
#define SD_RESP 0x30U
#define SD_INT 0x44U
#define SD_STATUS 0x48U
#define SD_WRTPRT 0x54U
#define SD_FIFO 0x200U

#define CMD_START (1U << 31)
#define CMD_HOLD (1U << 29)
#define CMD_STOP_ABORT (1U << 14)
#define CMD_WAIT (1U << 13)
#define CMD_AUTO_STOP (1U << 12)
#define CMD_WRITE (1U << 10)
#define CMD_DATA (1U << 9)
#define CMD_CRC (1U << 8)
#define CMD_LONG (1U << 7)
#define CMD_RESPONSE (1U << 6)

#define INT_CD (1U << 2)
#define INT_DTO (1U << 3)
#define INT_ACD (1U << 14)
#define IRQ_ERRORS 0xbfc2U
#define R1_ERRORS 0xfdffe008U

#define DW_SD_MULTI_MAX_SECTORS 128U

static uint32_t read_reg(DwSd* sd, uint32_t reg) { return sd->read(sd->context, reg); }
static void write_reg(DwSd* sd, uint32_t reg, uint32_t value) {
    sd->write(sd->context, reg, value);
}
static uint64_t now(DwSd* sd) { return sd->milliseconds(sd->context); }
static int error(DwSd* sd) { sd->failed = 1; return -1; }

static int wait_clear(DwSd* sd, uint32_t reg, uint32_t mask) {
    uint64_t deadline = now(sd) + 2000;
    do {
        if (!(read_reg(sd, reg) & mask)) return 0;
        sd->relax(sd->context);
    } while (now(sd) < deadline);
    return error(sd);
}

static int update_clock(DwSd* sd) {
    write_reg(sd, SD_INT, 0xffffffffU);
    write_reg(sd, SD_CMD, CMD_START | CMD_WAIT | (1U << 21));
    if (wait_clear(sd, SD_CMD, CMD_START) < 0
        || (read_reg(sd, SD_INT) & (1U << 12))) return error(sd);
    return 0;
}

static int set_clock(DwSd* sd, uint32_t divider) {
    write_reg(sd, SD_CLKENA, 0);
    if (update_clock(sd) < 0) return -1;
    write_reg(sd, SD_CLKDIV, divider);
    write_reg(sd, 0x0c, 0);
    if (update_clock(sd) < 0) return -1;
    write_reg(sd, SD_CLKENA, 1);
    return update_clock(sd);
}

static int command(DwSd* sd, uint32_t index, uint32_t argument, uint32_t flags) {
    sd->command = index;
    if (sd->failed) return -1;
    if ((flags & CMD_STOP_ABORT) == 0U
        && wait_clear(sd, SD_STATUS, 1U << 9) < 0) {
        return -1;
    }
    write_reg(sd, SD_INT, 0xffffffffU);
    write_reg(sd, SD_CMDARG, argument);
    uint32_t wait_flag = (flags & CMD_STOP_ABORT) ? 0U : CMD_WAIT;
    write_reg(sd, SD_CMD, CMD_START | CMD_HOLD | wait_flag | flags | index);
    uint64_t deadline = now(sd) + 1000;
    do {
        sd->status = read_reg(sd, SD_INT);
        if (sd->status & IRQ_ERRORS) return error(sd);
        if (sd->status & INT_CD) return 0;
        sd->relax(sd->context);
    } while (now(sd) < deadline);
    return error(sd);
}

static int r1_command(DwSd* sd, uint32_t index, uint32_t arg, uint32_t extra) {
    if (command(sd, index, arg, CMD_RESPONSE | CMD_CRC | extra) < 0) return -1;
    sd->status = read_reg(sd, SD_RESP);
    return (sd->status & R1_ERRORS) ? error(sd) : 0;
}

static int reset_fifo(DwSd* sd) {
    write_reg(sd, SD_CTRL, 2U);
    return wait_clear(sd, SD_CTRL, 2U);
}

static int transfer_pio(DwSd* sd, uint32_t total_words, uint8_t* data,
                        int write, uint32_t done_mask) {
    uint32_t words = 0;
    uint64_t deadline = now(sd) + 2000;
    for (;;) {
        sd->status = read_reg(sd, SD_INT);
        if (sd->status & IRQ_ERRORS) return error(sd);
        uint32_t fifo = (read_reg(sd, SD_STATUS) >> 17) & 0x1fffU;
        if (fifo > 256U) return error(sd);
        uint32_t available = write ? (256U - fifo) : fifo;
        if (available > total_words - words) available = total_words - words;
        for (uint32_t i = 0; i < available; i++, words++) {
            uint8_t* p = data + (size_t)words * 4U;
            if (write) {
                uint32_t value = (uint32_t)p[0] | ((uint32_t)p[1] << 8)
                    | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
                write_reg(sd, SD_FIFO, value);
            } else {
                uint32_t value = read_reg(sd, SD_FIFO);
                p[0] = (uint8_t)value;
                p[1] = (uint8_t)(value >> 8);
                p[2] = (uint8_t)(value >> 16);
                p[3] = (uint8_t)(value >> 24);
            }
        }
        if ((sd->status & done_mask) == done_mask && words == total_words) {
            write_reg(sd, SD_INT, 0xffffffffU);
            return 0;
        }
        if (!available) {
            sd->relax(sd->context);
            if (now(sd) >= deadline) return error(sd);
        }
    }
}

int dw_sd_flush(DwSd* sd) {
    if (!sd || sd->failed || !sd->rca) return -1;
    uint64_t deadline = now(sd) + 2000;
    do {
        if (r1_command(sd, 13, sd->rca, 0) < 0) return -1;
        if ((sd->status & 0x1f00U) == 0x900U) return 0; // TRAN and READY_FOR_DATA.
        sd->relax(sd->context);
    } while (now(sd) < deadline);
    return error(sd);
}

// Optional SD v1.10+ CMD6 High-Speed switch (25 MHz -> 50 MHz). Non-fatal if
// unsupported: caller stays at 25 MHz Default Speed.
static void dw_sd_try_high_speed(DwSd* sd) {
    uint8_t switch_status[64];
    if (reset_fifo(sd) < 0) {
        sd->failed = 0;
        return;
    }
    write_reg(sd, SD_BLKSIZ, 64U);
    write_reg(sd, SD_BYTCNT, 64U);
    if (r1_command(sd, 6, 0x80fffff1U, CMD_DATA) == 0
        && transfer_pio(sd, 16U, switch_status, 0, INT_DTO) == 0
        && (switch_status[16] & 0x0fU) == 1U) {
        // Card accepted High-Speed mode: step clock to 50 MHz (200 / (2 * 2)).
        if (set_clock(sd, 2U) == 0) return;
    }
    // Restore clean 25 MHz Default Speed state on unsupported cards.
    sd->failed = 0;
    (void)reset_fifo(sd);
    (void)set_clock(sd, 4U);
}

int dw_sd_init(DwSd* sd) {
    if (!sd || !sd->read || !sd->write || !sd->milliseconds || !sd->relax) return -1;
    sd->sectors = 0;
    sd->rca = 0;
    sd->failed = 0;
    write_reg(sd, 0x24, 0);
    write_reg(sd, SD_CTRL, 7);
    if (wait_clear(sd, SD_CTRL, 7) < 0) return -1;
    // Keep firmware's I/O voltage and electrical setup. Request no UHS switch.
    if (read_reg(sd, 0x74) & 0x10001U) return error(sd);
    write_reg(sd, SD_CTYPE, 0);
    write_reg(sd, 0x14, 0xffffffffU);
    write_reg(sd, 0x4c, (127U << 16) | 128U);
    if (set_clock(sd, 255) < 0
        || command(sd, 0, 0, 1U << 15) < 0
        || command(sd, 8, 0x1aa, CMD_RESPONSE | CMD_CRC) < 0
        || (read_reg(sd, SD_RESP) & 0xfffU) != 0x1aaU) return error(sd);
    uint64_t deadline = now(sd) + 2000;
    uint32_t ocr;
    do {
        if (r1_command(sd, 55, 0, 0) < 0 || !(sd->status & (1U << 5))
            || command(sd, 41, 0x40ff8000U, CMD_RESPONSE) < 0) return error(sd);
        ocr = read_reg(sd, SD_RESP);
        if (ocr & (1U << 31)) break;
        sd->relax(sd->context);
    } while (now(sd) < deadline);
    if ((ocr & 0xc0000000U) != 0xc0000000U) return error(sd);
    if (command(sd, 2, 0, CMD_RESPONSE | CMD_CRC | CMD_LONG) < 0
        || command(sd, 3, 0, CMD_RESPONSE | CMD_CRC) < 0) return -1;
    uint32_t r6 = read_reg(sd, SD_RESP);
    sd->rca = r6 & 0xffff0000U;
    if (!sd->rca || (r6 & 0xe000U)) return error(sd);
    if (command(sd, 9, sd->rca, CMD_RESPONSE | CMD_CRC | CMD_LONG) < 0) return -1;
    uint32_t csd3 = read_reg(sd, SD_RESP + 12);
    if ((csd3 >> 30) != 1U) return error(sd);
    uint32_t tran_speed = csd3 & 0xffU;
    uint32_t size = ((read_reg(sd, SD_RESP + 8) & 0x3fU) << 16)
        | (read_reg(sd, SD_RESP + 4) >> 16);
    sd->sectors = ((uint64_t)size + 1U) * 1024U;
    if (r1_command(sd, 7, sd->rca, 0) < 0
        || r1_command(sd, 55, sd->rca, 0) < 0 || !(sd->status & (1U << 5))
        || r1_command(sd, 6, 2, 0) < 0) return error(sd);
    write_reg(sd, SD_CTYPE, 1); // 4-bit SDR data bus.
    // SD v2.00+ SDHC/SDXC mandates 25 MHz Default Speed (200 MHz / (2 * 4)).
    if (set_clock(sd, 4U) < 0) return -1;
    if (dw_sd_flush(sd) < 0) return -1;
    // Attempt 50 MHz High-Speed upgrade when CSD advertises SD v2.0 TRAN_SPEED.
    if (tran_speed == 0x32U || tran_speed == 0x5aU) {
        dw_sd_try_high_speed(sd);
        return dw_sd_flush(sd);
    }
    return 0;
}

int dw_sd_sector(DwSd* sd, uint64_t sector, void* bytes, int write) {
    if (!sd || sd->failed || !bytes || sector >= sd->sectors || sector > UINT32_MAX) return -1;
    if (write && (read_reg(sd, SD_WRTPRT) & 1U)) return -1;
    if (reset_fifo(sd) < 0) return -1;
    write_reg(sd, SD_BLKSIZ, 512U);
    write_reg(sd, SD_BYTCNT, 512U);
    if (r1_command(sd, write ? 24U : 17U, (uint32_t)sector,
                   CMD_DATA | (write ? CMD_WRITE : 0U)) < 0) return -1;
    if (transfer_pio(sd, 128U, (uint8_t*)bytes, write, INT_DTO) < 0) return -1;
    return write ? dw_sd_flush(sd) : 0;
}

int dw_sd_sectors(DwSd* sd, uint64_t sector, uint32_t count, void* bytes,
                  int write) {
    if (!sd || sd->failed || !bytes || count == 0U
        || sector >= sd->sectors || count > sd->sectors - sector
        || sector + (uint64_t)(count - 1U) > UINT32_MAX) {
        return -1;
    }
    if (count == 1U) {
        return dw_sd_sector(sd, sector, bytes, write);
    }
    if (write && (read_reg(sd, SD_WRTPRT) & 1U)) return -1;

    uint8_t* ptr = (uint8_t*)bytes;
    uint64_t cur_sector = sector;
    uint32_t remaining = count;
    while (remaining > 0U) {
        uint32_t chunk = remaining > DW_SD_MULTI_MAX_SECTORS
            ? DW_SD_MULTI_MAX_SECTORS : remaining;
        if (chunk == 1U) {
            return dw_sd_sector(sd, cur_sector, ptr, write);
        }
        if (reset_fifo(sd) < 0) return -1;
        write_reg(sd, SD_BLKSIZ, 512U);
        write_reg(sd, SD_BYTCNT, chunk * 512U);
        if (r1_command(sd, write ? 25U : 18U, (uint32_t)cur_sector,
                       CMD_DATA | CMD_AUTO_STOP | (write ? CMD_WRITE : 0U)) < 0) {
            return -1;
        }
        if (transfer_pio(sd, chunk * 128U, ptr, write, INT_DTO | INT_ACD) < 0) {
            // Best-effort abort so the card does not remain stuck in DATA/RCV.
            sd->failed = 0;
            (void)command(sd, 12U, 0U, CMD_RESPONSE | CMD_CRC | CMD_STOP_ABORT);
            sd->failed = 1;
            return -1;
        }
        if (write && dw_sd_flush(sd) < 0) return -1;
        cur_sector += chunk;
        ptr += (size_t)chunk * 512U;
        remaining -= chunk;
    }
    return 0;
}

static uint32_t le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8)
        | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

int silt_sd_partition(const uint8_t mbr[512], uint64_t card_sectors,
                      uint64_t* start, uint64_t* count) {
    if (!mbr || !start || !count || mbr[510] != 0x55 || mbr[511] != 0xaa
        || le32(mbr + 440) != 0x544c4953U) return -1;
    const uint8_t* boot = mbr + 446;
    const uint8_t* root = boot + 16;
    if (boot[0] != 0x80 || boot[4] != 0x0c || root[0] || root[4] != 0xda) return -1;
    for (unsigned i = 478; i < 510; i++) if (mbr[i]) return -1;
    uint64_t boot_start = le32(boot + 8), boot_count = le32(boot + 12);
    uint64_t root_start = le32(root + 8), root_count = le32(root + 12);
    if (boot_start < 2048 || !boot_count || root_start < boot_start + boot_count
        || !root_count || root_start >= card_sectors
        || root_count > card_sectors - root_start) return -1;
    *start = root_start;
    *count = root_count;
    return 0;
}
