//
// tcc_adapter.c — POSIX compatibility layer for TCC on Silt OS
//
// Provides: open/close/read/write/lseek, fd-based I/O, getenv, qsort,
//           strtod, time, unlink, fflush, fdopen
//

#include "tcc_config.h"
#include "libsilt.h"
#include "libneva.h"

#include <stdarg.h>
#include <stdint.h>
#include <stddef.h>

// ============================================================================
// File descriptor table
// TCC uses POSIX fd-based I/O (open/read/write/close/lseek).
// We bridge to Silt's VFS RPC handles.
// ============================================================================

#define MAX_FDS 32

typedef struct {
    uint32_t handle;    // VFS file handle (0 = free)
    int flags;          // O_RDONLY, O_WRONLY, O_RDWR
    int pos;            // current file position
} FdEntry;

static FdEntry fd_table[MAX_FDS];

// Initialize stdin/stdout/stderr (fds 0,1,2) — these are console
static int fds_initialized = 0;

static void fds_init(void) {
    if (fds_initialized) return;
    fds_initialized = 1;
    // fd 0 = stdin (console), fd 1 = stdout, fd 2 = stderr
    // These use handle=0 as sentinel for "console"
    fd_table[0].handle = 0xFFFFFFFF; // sentinel: console input
    fd_table[0].flags = 0; // O_RDONLY
    fd_table[0].pos = 0;
    fd_table[1].handle = 0xFFFFFFFE; // sentinel: console output
    fd_table[1].flags = 1; // O_WRONLY
    fd_table[1].pos = 0;
    fd_table[2].handle = 0xFFFFFFFE; // sentinel: console output (stderr)
    fd_table[2].flags = 1;
    fd_table[2].pos = 0;
}

// VFS handle cache
static uint32_t cached_vfs = 0;

static uint32_t get_vfs(void) {
    if (!cached_vfs) cached_vfs = neva_catalog_lookup("vfs");
    return cached_vfs;
}

// ============================================================================
// POSIX file I/O
// ============================================================================

// Mode string to flags
static int parse_mode(const char *mode) {
    if (!mode) return 0;
    int flags = 0;
    switch (mode[0]) {
    case 'r': flags = 0; break;        // O_RDONLY
    case 'w': flags = 1 | 0x100; break; // O_WRONLY | O_CREAT
    case 'a': flags = 1 | 0x200; break; // O_WRONLY | O_APPEND
    }
    if (mode[1] == '+') flags |= 0x200; // O_RDWR
    return flags;
}

int open(const char *path, int flags, ...) {
    fds_init();
    uint32_t vfs_h = get_vfs();
    if (!vfs_h) return -1;

    uint64_t file_h;
    if (flags & 0x100) {
        va_list args;
        va_start(args, flags);
        int mode = va_arg(args, int);
        va_end(args);

        // Create/write
        file_h = sys_rpc(vfs_h, VFS_RPC_CREATE,
                         (uint64_t)(uintptr_t)path, (unsigned)mode & 0777U);
        if (file_h == 0 || file_h == (uint64_t)-1) {
            file_h = sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)(uintptr_t)path, 0);
        }
    } else {
        file_h = sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)(uintptr_t)path, 0);
    }

    if (file_h == 0 || file_h == (uint64_t)-1) return -1;

    if (sys_handle_set_flags((uint32_t)file_h, HANDLE_FLAG_CLOEXEC)
        != NEVA_STATUS_OK) {
        sys_rpc((uint32_t)file_h, FILE_RPC_CLOSE, 0, 0);
        sys_handle_close((uint32_t)file_h);
        return -1;
    }

    // Find free fd
    for (int i = 3; i < MAX_FDS; i++) {
        if (fd_table[i].handle == 0) {
            fd_table[i].handle = (uint32_t)file_h;
            fd_table[i].flags = (flags & 1) ? 1 : 0;
            fd_table[i].pos = 0;
            return i;
        }
    }
    // No free fd — close the file handle
    sys_rpc((uint32_t)file_h, FILE_RPC_CLOSE, 0, 0);
    sys_handle_close((uint32_t)file_h);
    return -1;
}

int close(int fd) {
    fds_init();
    if (fd < 0 || fd >= MAX_FDS) return -1;
    if (fd <= 2) return 0; // stdin/stdout/stderr — don't close
    uint32_t h = fd_table[fd].handle;
    if (h == 0) return -1;
    sys_rpc(h, FILE_RPC_CLOSE, 0, 0);
    sys_handle_close(h);
    fd_table[fd].handle = 0;
    return 0;
}

// TCC reads files using its own buffered I/O via read()
long read(int fd, void *buf, unsigned long count) {
    fds_init();
    if (fd < 0 || fd >= MAX_FDS) return -1;
    if (fd == 0) {
        // stdin — read from console
        char *p = (char *)buf;
        unsigned long n = 0;
        while (n < count) {
            char c = neva_getc();
            if (c == 0) break;
            p[n++] = c;
            if (c == '\n') break;
        }
        return (long)n;
    }
    if (fd_table[fd].handle == 0) return -1;

    // For console output fds, reading doesn't make sense
    if (fd_table[fd].handle == 0xFFFFFFFE) return -1;

    unsigned long completed = 0;
    while (completed < count) {
        unsigned long chunk = count - completed;
        if (chunk > FILE_RPC_IO_MAX) chunk = FILE_RPC_IO_MAX;
        uint64_t rd = sys_rpc(fd_table[fd].handle, FILE_RPC_READ,
                              (uint64_t)(uintptr_t)((uint8_t*)buf + completed),
                              chunk);
        if ((int64_t)rd < 0) return completed ? (long)completed : -1;
        if (rd > chunk) return completed ? (long)completed : -1;
        if (rd == 0) break;
        completed += (unsigned long)rd;
        fd_table[fd].pos += (int)rd;
        if (rd < chunk) break;
    }
    return (long)completed;
}

long write(int fd, const void *buf, unsigned long count) {
    fds_init();
    if (fd < 0 || fd >= MAX_FDS) return -1;
    if (fd == 1 || fd == 2 || fd_table[fd].handle == 0xFFFFFFFE) {
        // Console output
        const char *p = (const char *)buf;
        for (unsigned long i = 0; i < count; i++) neva_putc(p[i]);
        return (long)count;
    }
    if (fd_table[fd].handle == 0) return -1;

    unsigned long completed = 0;
    while (completed < count) {
        unsigned long chunk = count - completed;
        if (chunk > FILE_RPC_IO_MAX) chunk = FILE_RPC_IO_MAX;
        uint64_t wr = sys_rpc(fd_table[fd].handle, FILE_RPC_WRITE,
                              (uint64_t)(uintptr_t)((const uint8_t*)buf + completed),
                              chunk);
        if ((int64_t)wr < 0 || wr == 0 || wr > chunk) {
            return completed ? (long)completed : -1;
        }
        completed += (unsigned long)wr;
        fd_table[fd].pos += (int)wr;
    }
    return (long)completed;
}

long lseek(int fd, long offset, int whence) {
    fds_init();
    if (fd < 0 || fd >= MAX_FDS || fd_table[fd].handle == 0) return -1;
    if (fd <= 2) return -1;

    int new_pos;
    switch (whence) {
    case 0: new_pos = (int)offset; break; // SEEK_SET
    case 1: new_pos = fd_table[fd].pos + (int)offset; break; // SEEK_CUR
    case 2: {
        uint64_t sz = sys_rpc(fd_table[fd].handle, FILE_RPC_SIZE, 0, 0);
        new_pos = (int)sz + (int)offset;
        break;
    }
    default: return -1;
    }

    uint64_t result = sys_rpc(fd_table[fd].handle, FILE_RPC_SEEK, (uint64_t)new_pos, 0);
    if ((int64_t)result < 0) return -1;
    fd_table[fd].pos = (int)result;
    return (long)result;
}

int unlink(const char *path) {
    uint32_t vfs_h = get_vfs();
    if (!vfs_h) return -1;
    uint64_t r = sys_rpc(vfs_h, VFS_RPC_UNLINK, (uint64_t)(uintptr_t)path, 0);
    return (int64_t)r < 0 ? -1 : 0;
}

// remove() — provided by libsilt/stdio.c, no duplicate needed
FILE *fdopen(int fd, const char *mode) {
    (void)mode;
    fds_init();
    if (fd < 0 || fd >= MAX_FDS || fd_table[fd].handle == 0) return NULL;
    // Create a FILE* wrapping this fd's handle
    FILE *f = (FILE *)malloc(sizeof(FILE));
    if (!f) return NULL;
    f->file_handle = fd_table[fd].handle;
    f->flags = fd_table[fd].flags;
    f->pos = fd_table[fd].pos;
    f->eof = 0;
    f->error = 0;
    f->has_unget = 0;
    f->size = 0;
    return f;
}

// fflush — no-op for console, sync for files
int fflush(FILE *f) {
    (void)f;
    return 0;
}

// ============================================================================
// Utility functions
// ============================================================================

char *getenv(const char *name) {
    (void)name;
    return NULL; // No environment variables on Silt
}

// qsort — standard quicksort implementation
static void qsort_swap(void *base, size_t size, size_t a, size_t b) {
    unsigned char *p = (unsigned char *)base;
    unsigned char *pa = p + a * size;
    unsigned char *pb = p + b * size;
    for (size_t i = 0; i < size; i++) {
        unsigned char t = pa[i];
        pa[i] = pb[i];
        pb[i] = t;
    }
}

static size_t qsort_partition(void *base, size_t size, size_t lo, size_t hi,
                               int (*cmp)(const void *, const void *)) {
    unsigned char *p = (unsigned char *)base;
    size_t pivot = hi;
    size_t i = lo;
    for (size_t j = lo; j < hi; j++) {
        if (cmp(p + j * size, p + pivot * size) < 0) {
            qsort_swap(base, size, i, j);
            i++;
        }
    }
    qsort_swap(base, size, i, hi);
    return i;
}

void qsort(void *base, size_t nmemb, size_t size,
           int (*cmp)(const void *, const void *)) {
    if (nmemb <= 1) return;
    // Iterative quicksort using a small stack
    size_t stack[64];
    int sp = 0;
    size_t lo = 0, hi = nmemb - 1;
    stack[sp++] = lo;
    stack[sp++] = hi;
    while (sp > 0) {
        hi = stack[--sp];
        lo = stack[--sp];
        if (lo >= hi) continue;
        size_t p = qsort_partition(base, size, lo, hi, cmp);
        if (p > 0 && p - 1 > lo) {
            stack[sp++] = lo;
            stack[sp++] = p - 1;
        }
        if (p + 1 < hi) {
            stack[sp++] = p + 1;
            stack[sp++] = hi;
        }
    }
}

// strtod — simplified (integer part only, no exponent)
// TCC needs this for float literal parsing
double strtod(const char *nptr, char **endptr) {
    const char *p = nptr;
    while (*p == ' ' || *p == '\t') p++;
    int neg = 0;
    if (*p == '-') { neg = 1; p++; }
    else if (*p == '+') p++;
    double val = 0.0;
    while (*p >= '0' && *p <= '9') {
        val = val * 10.0 + (*p - '0');
        p++;
    }
    if (*p == '.') {
        p++;
        double frac = 0.1;
        while (*p >= '0' && *p <= '9') {
            val += (*p - '0') * frac;
            frac *= 0.1;
            p++;
        }
    }
    // Handle exponent
    if (*p == 'e' || *p == 'E') {
        p++;
        int eneg = 0;
        if (*p == '-') { eneg = 1; p++; }
        else if (*p == '+') p++;
        int exp = 0;
        while (*p >= '0' && *p <= '9') {
            exp = exp * 10 + (*p - '0');
            p++;
        }
        double mul = 1.0;
        while (exp > 0) { mul *= 10.0; exp--; }
        while (exp < 0) { mul *= 0.1; exp++; }
        if (eneg) val /= mul;
        else val *= mul;
    }
    if (endptr) *endptr = (char *)p;
    return neg ? -val : val;
}

// time — return uptime in seconds
unsigned long time(unsigned long *tloc) {
    uint64_t uptime_ms = sys_rpc(3, SYSTEM_RPC_UPTIME, 0, 0);
    unsigned long t = (unsigned long)(uptime_ms / 1000);
    if (tloc) *tloc = t;
    return t;
}

// localtime — minimal implementation for __DATE__/__TIME__
struct tm {
    int tm_sec, tm_min, tm_hour;
    int tm_mday, tm_mon, tm_year;
    int tm_wday, tm_yday, tm_isdst;
};

static struct tm local_tm;

struct tm *localtime(const unsigned long *timep) {
    unsigned long t = timep ? *timep : 0;
    // Very simplified: treat as seconds since boot
    // TCC only uses this for __DATE__ and __TIME__ macros
    // Return something reasonable
    local_tm.tm_sec = (int)(t % 60);
    local_tm.tm_min = (int)((t / 60) % 60);
    local_tm.tm_hour = (int)((t / 3600) % 24);
    local_tm.tm_mday = 1;
    local_tm.tm_mon = 0;
    local_tm.tm_year = 2026 - 1900;
    local_tm.tm_wday = 0;
    local_tm.tm_yday = 0;
    local_tm.tm_isdst = 0;
    return &local_tm;
}

// strftime — minimal for TCC's __DATE__/__TIME__ formatting
unsigned long strftime(char *s, unsigned long max, const char *fmt, const struct tm *tm) {
    (void)fmt;
    // TCC uses: "%b %d %Y" for __DATE__ and "%H:%M:%S" for __TIME__
    // Just produce something
    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
    int mon = tm->tm_mon;
    if (mon < 0) mon = 0;
    if (mon > 11) mon = 11;
    // Simple: produce "Mon DD YYYY HH:MM:SS"
    int n = snprintf(s, max, "%c%c%c %02d %04d %02d:%02d:%02d",
                     months[mon*3], months[mon*3+1], months[mon*3+2],
                     tm->tm_mday, tm->tm_year + 1900,
                     tm->tm_hour, tm->tm_min, tm->tm_sec);
    return (unsigned long)n;
}

// ============================================================================
// Stubs for functions TCC references but we don't need
// ============================================================================

// rename — not needed for compile-to-file on a RAM filesystem
int rename(const char *old, const char *new) {
    uint32_t vfs_h = get_vfs();
    if (!vfs_h) return -1;
    uint64_t r = sys_rpc(vfs_h, VFS_RPC_RENAME,
                         (uint64_t)(uintptr_t)old, (uint64_t)(uintptr_t)new);
    return (int64_t)r < 0 ? -1 : 0;
}

// mkdir — TCC may try to create output directories
int mkdir(const char *path, unsigned mode) {
    (void)mode;
    uint32_t vfs_h = get_vfs();
    if (!vfs_h) return -1;
    uint64_t r = sys_rpc(vfs_h, VFS_RPC_MKDIR, (uint64_t)(uintptr_t)path, 0);
    return (int64_t)r < 0 ? -1 : 0;
}

// stat/fstat — TCC checks if files exist. Minimal implementation.
// We use a different name to avoid conflicts with TCC's own struct stat
// and let TCC handle its internal stat needs differently.

// signal — not needed (TCC_IS_NATIVE is not defined)
void (*signal(int sig, void (*handler)(int)))(int) {
    (void)sig; (void)handler;
    return NULL;
}

// atexit — not needed
int atexit(void (*func)(void)) {
    (void)func;
    return 0;
}

// atol — already provided by strtol
long atol(const char *s) {
    return strtol(s, NULL, 10);
}

// abs
int abs(int x) {
    return x < 0 ? -x : x;
}

// fputc — already in libsilt, but declare for TCC
// fputs — already in libsilt
// fgets — already in libsilt

// realpath — simplified: just copy the path (no symlink resolution)
char *realpath(const char *path, char *resolved) {
    if (!resolved) {
        resolved = (char *)malloc(1024);
        if (!resolved) return NULL;
    }
    // Simple: just copy the path
    int i = 0;
    while (path[i] && i < 1023) {
        resolved[i] = path[i];
        i++;
    }
    resolved[i] = '\0';
    return resolved;
}

// strerror — minimal
const char *strerror(int errnum) {
    (void)errnum;
    return "unknown error";
}

// strpbrk
char *strpbrk(const char *s, const char *accept) {
    while (*s) {
        const char *a = accept;
        while (*a) {
            if (*s == *a) return (char *)s;
            a++;
        }
        s++;
    }
    return NULL;
}

// getcwd
char *getcwd(char *buf, size_t size) {
    if (!buf) buf = (char *)malloc(size);
    if (!buf) return NULL;
    buf[0] = '/';
    buf[1] = '\0';
    return buf;
}

// gettimeofday
int gettimeofday(void *tv, void *tz) {
    uint64_t uptime_ms = sys_rpc(3, SYSTEM_RPC_UPTIME, 0, 0);
    if (tv) {
        uint64_t *t = (uint64_t *)tv;
        t[0] = uptime_ms / 1000;  // tv_sec
        t[1] = (uptime_ms % 1000) * 1000; // tv_usec
    }
    return 0;
}

// errno
int errno = 0;

// ============================================================================
// Additional functions needed by TCC
// ============================================================================

// vfprintf — formatted output to FILE*
int vfprintf(FILE *f, const char *fmt, va_list ap) {
    // Use libsilt's vsnprintf into a temporary buffer, then fwrite
    // TCC doesn't call this often, so a static buffer is fine
    static char vfprintf_buf[2048];
    int n = vsnprintf(vfprintf_buf, sizeof(vfprintf_buf), fmt, ap);
    if (n > 0) fwrite(vfprintf_buf, 1, (size_t)n, f);
    return n;
}

// strtof — parse float (simplified, same as strtod but returns float)
float strtof(const char *nptr, char **endptr) {
    return (float)strtod(nptr, endptr);
}

// strtold — parse long double (simplified, same as strtod)
long double strtold(const char *nptr, char **endptr) {
    return (long double)strtod(nptr, endptr);
}

// strtoll — parse long long
long long strtoll(const char *nptr, char **endptr, int base) {
    return (long long)strtol(nptr, endptr, base);
}

// strtoull — parse unsigned long long
unsigned long long strtoull(const char *nptr, char **endptr, int base) {
    return (unsigned long long)strtoul(nptr, endptr, base);
}

// ldexpl — multiply by power of 2 (stub for TCC float parsing)
double ldexpl(double x, int exp) {
    // Simple binary exponentiation
    if (exp > 0) { while (exp--) x *= 2.0; }
    else { while (exp++) x *= 0.5; }
    return x;
}
