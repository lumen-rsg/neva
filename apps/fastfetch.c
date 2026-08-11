//
// fastfetch — System information display for Neva OS
//
// Displays OS logo alongside system information (fastfetch/neofetch clone).
//

#include "libneva.h"

// ============================================================================
// ASCII Art Logo — Letter "N" for Neva
// ============================================================================

static const char* logo[] = {
    "    _   _       ",
    "   | \\ | |      ",
    "   |  \\| |      ",
    "   | |\\  |      ",
    "   |_| \\_|      ",
};
#define LOGO_HEIGHT 5
#define LOGO_WIDTH  15

// ============================================================================
// Info line builder
// ============================================================================

static char info_lines[12][80];
static int info_count;

static void info_set(const char* text) {
    int i = 0;
    while (text[i] && i < 78) { info_lines[info_count][i] = text[i]; i++; }
    info_lines[info_count][i] = '\0';
    info_count++;
}

// ============================================================================
// Username lookup from /etc/passwd
// ============================================================================

static void get_username(uint16_t uid, char* out, int maxlen) {
    out[0] = '\0';
    uint32_t vfs_h = neva_catalog_lookup("vfs");
    if (!vfs_h) return;

    static char pwbuf[2048];
    uint32_t ph = (uint32_t)sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)"/etc/passwd", 0);
    if (!ph) return;
    int plen = (int)sys_rpc(ph, FILE_RPC_READ, (uint64_t)pwbuf, sizeof(pwbuf) - 1);
    sys_rpc(ph, FILE_RPC_CLOSE, 0, 0);
    if (plen <= 0) return;
    pwbuf[plen] = '\0';

    int pos = 0;
    while (pos < plen) {
        int ls = pos;
        while (pos < plen && pwbuf[pos] != '\n') pos++;
        int ll = pos - ls;
        if (pos < plen) pos++;

        int colon = 0, fstart = ls, name_end = 0;
        uint16_t line_uid = 0;
        for (int i = ls; i < ls + ll; i++) {
            if (pwbuf[i] == ':') {
                colon++;
                if (colon == 1) name_end = i;
                if (colon == 2) fstart = i + 1;
                if (colon == 3) {
                    for (int j = fstart; j < i; j++)
                        if (pwbuf[j] >= '0' && pwbuf[j] <= '9')
                            line_uid = line_uid * 10 + (pwbuf[j] - '0');
                    break;
                }
            }
        }
        if (line_uid == uid && name_end > ls) {
            int len = name_end - ls;
            if (len >= maxlen) len = maxlen - 1;
            for (int i = 0; i < len; i++) out[i] = pwbuf[ls + i];
            out[len] = '\0';
            return;
        }
    }
}

// ============================================================================
// Formatting helpers
// ============================================================================

static void str_append(char* dest, int maxlen, const char* src) {
    int d = 0;
    while (dest[d]) d++;
    int i = 0;
    while (src[i] && d < maxlen - 1) dest[d++] = src[i++];
    dest[d] = '\0';
}

static void format_uptime(uint64_t ms, char* buf, int bufsize) {
    uint64_t secs = ms / 1000;
    uint64_t mins = secs / 60;
    uint64_t hours = mins / 60;
    secs %= 60;
    mins %= 60;

    buf[0] = '\0';
    char tmp[8];

    if (hours > 0) {
        int_to_str_buf(hours, tmp, sizeof(tmp));
        str_append(buf, bufsize, tmp);
        str_append(buf, bufsize, "h ");
    }
    if (mins > 0 || hours > 0) {
        int_to_str_buf(mins, tmp, sizeof(tmp));
        str_append(buf, bufsize, tmp);
        str_append(buf, bufsize, "m ");
    }
    int_to_str_buf(secs, tmp, sizeof(tmp));
    str_append(buf, bufsize, tmp);
    str_append(buf, bufsize, "s");
}

static void format_kib(uint64_t kib, char* buf, int bufsize) {
    char tmp[8];
    buf[0] = '\0';
    if (kib >= 1024) {
        uint64_t whole = kib / 1024;
        uint64_t frac = (kib % 1024) * 10 / 1024;
        int_to_str_buf(whole, tmp, sizeof(tmp));
        str_append(buf, bufsize, tmp);
        str_append(buf, bufsize, ".");
        int_to_str_buf(frac, tmp, sizeof(tmp));
        str_append(buf, bufsize, tmp);
        str_append(buf, bufsize, " MiB");
    } else {
        int_to_str_buf(kib, tmp, sizeof(tmp));
        str_append(buf, bufsize, tmp);
        str_append(buf, bufsize, " KiB");
    }
}

// ============================================================================
// Main
// ============================================================================

void main(void) {
    info_count = 0;

    // --- Gather system info ---
    uint64_t uptime_ms = sys_rpc(3, SYSTEM_RPC_UPTIME, 0, 0);

    uint64_t minfo[4];
    sys_rpc(3, SYSTEM_RPC_MEM_INFO, (uint64_t)minfo, sizeof(minfo));
    // minfo: [0]=heap_used, [1]=heap_cap, [2]=free_pages, [3]=total_pages
    uint64_t total_kib = minfo[3] * 4;   // 4 KiB pages
    uint64_t used_kib = (minfo[3] - minfo[2]) * 4;

    // Username
    char username[32];
    uint16_t uid = neva_getuid();
    get_username(uid, username, sizeof(username));
    if (!username[0]) int_to_str_buf(uid, username, sizeof(username));

    // Kernel version from /proc/version
    static char kname[32];
    static char krelease[16];
    memmove(kname, "neva\0", 5);
    memmove(krelease, "0.1.0\0", 6);

    uint32_t vfs_h = neva_catalog_lookup("vfs");
    if (vfs_h) {
        static char verbuf[128];
        uint32_t fh = (uint32_t)sys_rpc(vfs_h, VFS_RPC_OPEN,
                                         (uint64_t)"/proc/version", 0);
        if (fh) {
            int vn = (int)sys_rpc(fh, FILE_RPC_READ, (uint64_t)verbuf,
                                   sizeof(verbuf) - 1);
            sys_rpc(fh, FILE_RPC_CLOSE, 0, 0);
            if (vn > 0) {
                verbuf[vn] = '\0';
                int wi = 0;
                while (verbuf[wi] == ' ') wi++;
                int ks = wi;
                while (verbuf[wi] && verbuf[wi] != ' ' && verbuf[wi] != '\n') wi++;
                int kn = wi - ks;
                if (kn > 0 && kn < (int)sizeof(kname)) {
                    for (int i = 0; i < kn; i++) kname[i] = verbuf[ks + i];
                    kname[kn] = '\0';
                }
                while (verbuf[wi] == ' ') wi++;
                int rs = wi;
                while (verbuf[wi] && verbuf[wi] != ' ' && verbuf[wi] != '\n') wi++;
                int rn = wi - rs;
                if (rn > 0 && rn < (int)sizeof(krelease)) {
                    for (int i = 0; i < rn; i++) krelease[i] = verbuf[rs + i];
                    krelease[rn] = '\0';
                }
            }
        }
    }

    // --- Build info lines ---
    // Line 0: user@host
    static char hdr[64];
    hdr[0] = '\0';
    str_append(hdr, sizeof(hdr), username);
    str_append(hdr, sizeof(hdr), "@neva");
    info_set(hdr);

    // Line 1: separator matching header length
    static char sep[32];
    int hlen = 0;
    while (hdr[hlen]) hlen++;
    for (int i = 0; i < hlen && i < 30; i++) sep[i] = '-';
    sep[hlen < 30 ? hlen : 30] = '\0';
    info_set(sep);

    // Line 2: OS
    static char os_line[80];
    os_line[0] = '\0';
    str_append(os_line, sizeof(os_line), "OS: Neva ");
    str_append(os_line, sizeof(os_line), krelease);
    str_append(os_line, sizeof(os_line), " aarch64");
    info_set(os_line);

    // Line 3: Kernel
    static char kern_line[80];
    kern_line[0] = '\0';
    str_append(kern_line, sizeof(kern_line), "Kernel: ");
    str_append(kern_line, sizeof(kern_line), kname);
    str_append(kern_line, sizeof(kern_line), " ");
    str_append(kern_line, sizeof(kern_line), krelease);
    info_set(kern_line);

    // Line 4: Uptime
    static char up_line[80];
    up_line[0] = '\0';
    str_append(up_line, sizeof(up_line), "Uptime: ");
    static char up_val[32];
    format_uptime(uptime_ms, up_val, sizeof(up_val));
    str_append(up_line, sizeof(up_line), up_val);
    info_set(up_line);

    // Line 5: Shell
    info_set("Shell: nsh 1.0");

    // Line 6: Terminal
    info_set("Terminal: pl011 uart");

    // Line 7: CPU
    info_set("CPU: Cortex-A72 (4)");

    // Line 8: Memory
    static char mem_line[80];
    mem_line[0] = '\0';
    str_append(mem_line, sizeof(mem_line), "Memory: ");
    static char used_str[24], total_str[24];
    format_kib(used_kib, used_str, sizeof(used_str));
    format_kib(total_kib, total_str, sizeof(total_str));
    str_append(mem_line, sizeof(mem_line), used_str);
    str_append(mem_line, sizeof(mem_line), " / ");
    str_append(mem_line, sizeof(mem_line), total_str);
    info_set(mem_line);

    // --- Render logo + info side by side ---
    neva_putc('\n');
    for (int li = 0; li < info_count; li++) {
        if (li < LOGO_HEIGHT) {
            neva_print(logo[li]);
        } else {
            for (int s = 0; s < LOGO_WIDTH; s++) neva_putc(' ');
        }
        neva_print("  ");
        neva_println(info_lines[li]);
    }
    neva_putc('\n');

    sys_exit(0);
}
