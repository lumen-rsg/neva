//
// libsilt — Formatted I/O and file I/O wrappers
//

#include "libsilt.h"
#include "../libneva.h"

// ============================================================================
// Internal: VFS handle caching
// ============================================================================

static uint32_t get_vfs_handle(void) {
    static uint32_t cached = 0;
    if (!cached) cached = neva_catalog_lookup("vfs");
    return cached;
}

// ============================================================================
// Standard streams
// ============================================================================

static FILE _stdin_data  = { .file_handle = 0, .pos = 0, .size = 0,
                             .flags = O_RDONLY, .eof = 0, .error = 0,
                             .ungetbuf = 0, .has_unget = 0 };
static FILE _stdout_data = { .file_handle = 0, .pos = 0, .size = 0,
                             .flags = O_WRONLY, .eof = 0, .error = 0,
                             .ungetbuf = 0, .has_unget = 0 };
static FILE _stderr_data = { .file_handle = 0, .pos = 0, .size = 0,
                             .flags = O_WRONLY, .eof = 0, .error = 0,
                             .ungetbuf = 0, .has_unget = 0 };

FILE* stdin  = &_stdin_data;
FILE* stdout = &_stdout_data;
FILE* stderr = &_stderr_data;

// ============================================================================
// Formatted output engine
// ============================================================================

// Callback type: write a character somewhere
typedef void (*putchar_fn)(int c, void* ctx);

// Context for writing to a buffer (sprintf/snprintf)
typedef struct {
    char*  buf;
    size_t size;
    size_t pos;
} BufCtx;

// Context for writing to a FILE*
typedef struct {
    FILE* f;
} FileCtx;

static void buf_putchar(int c, void* ctx) {
    BufCtx* b = (BufCtx*)ctx;
    if (b->pos < b->size - 1) {
        b->buf[b->pos++] = (char)c;
    }
}

static void file_putchar(int c, void* ctx) {
    FileCtx* fc = (FileCtx*)ctx;
    char ch = (char)c;
    if (fc->f == stdout || fc->f == stderr) {
        neva_putc(ch);
    } else {
        fwrite(&ch, 1, 1, fc->f);
    }
}

// Core format engine
static int _vformat(putchar_fn putc_fn, void* ctx, const char* fmt, va_list ap) {
    int count = 0;

    while (*fmt) {
        if (*fmt != '%') {
            putc_fn(*fmt, ctx);
            count++;
            fmt++;
            continue;
        }
        fmt++; // skip '%'

        // Flags
        int left_justify = 0;
        int zero_pad = 0;
        int width = 0;
        int has_long = 0;

        // Parse flags
        while (*fmt == '-' || *fmt == '0' || *fmt == ' ' || *fmt == '+' || *fmt == '#') {
            if (*fmt == '-') left_justify = 1;
            if (*fmt == '0') zero_pad = 1;
            fmt++;
        }

        // Parse width
        if (*fmt == '*') {
            width = va_arg(ap, int);
            if (width < 0) { left_justify = 1; width = -width; }
            fmt++;
        } else {
            while (*fmt >= '0' && *fmt <= '9') {
                width = width * 10 + (*fmt - '0');
                fmt++;
            }
        }

        // Parse length modifier
        if (*fmt == 'l') {
            has_long = 1;
            fmt++;
            if (*fmt == 'l') fmt++; // 'll' treated same as 'l' for 64-bit
        }

        // Format specifier
        char spec = *fmt++;
        if (!spec) break;

        switch (spec) {
        case '%':
            putc_fn('%', ctx);
            count++;
            break;

        case 'c': {
            int c = va_arg(ap, int);
            if (!left_justify) {
                for (int i = 1; i < width; i++) { putc_fn(' ', ctx); count++; }
            }
            putc_fn(c, ctx);
            count++;
            if (left_justify) {
                for (int i = 1; i < width; i++) { putc_fn(' ', ctx); count++; }
            }
            break;
        }

        case 's': {
            const char* s = va_arg(ap, const char*);
            if (!s) s = "(null)";
            int slen = 0;
            while (s[slen]) slen++;
            int pad = (width > slen) ? width - slen : 0;
            if (!left_justify) {
                for (int i = 0; i < pad; i++) { putc_fn(' ', ctx); count++; }
            }
            for (int i = 0; i < slen; i++) { putc_fn(s[i], ctx); count++; }
            if (left_justify) {
                for (int i = 0; i < pad; i++) { putc_fn(' ', ctx); count++; }
            }
            break;
        }

        case 'd':
        case 'i': {
            long val;
            if (has_long) val = va_arg(ap, long);
            else val = (long)va_arg(ap, int);

            if (val < 0) {
                putc_fn('-', ctx); count++;
                // Handle INT_MIN edge case carefully
                unsigned long uval;
                if (val == (long)(-9223372036854775807LL - 1)) {
                    uval = (unsigned long)9223372036854775808ULL;
                } else {
                    uval = (unsigned long)(-val);
                }
                char buf[21];
                int pos = 0;
                if (uval == 0) { buf[pos++] = '0'; }
                else { while (uval) { buf[pos++] = '0' + (char)(uval % 10); uval /= 10; } }
                int pad = (width > pos) ? width - pos : 0;
                if (zero_pad) { for (int i = 0; i < pad; i++) { putc_fn('0', ctx); count++; } }
                else if (!left_justify) { for (int i = 0; i < pad; i++) { putc_fn(' ', ctx); count++; } }
                for (int i = pos - 1; i >= 0; i--) { putc_fn(buf[i], ctx); count++; }
                if (left_justify) { for (int i = 0; i < pad; i++) { putc_fn(' ', ctx); count++; } }
            } else {
                char buf[21];
                int pos = 0;
                unsigned long uval = (unsigned long)val;
                if (uval == 0) buf[pos++] = '0';
                else { while (uval) { buf[pos++] = '0' + (char)(uval % 10); uval /= 10; } }
                int pad = (width > pos) ? width - pos : 0;
                if (zero_pad) { for (int i = 0; i < pad; i++) { putc_fn('0', ctx); count++; } }
                else if (!left_justify) { for (int i = 0; i < pad; i++) { putc_fn(' ', ctx); count++; } }
                for (int i = pos - 1; i >= 0; i--) { putc_fn(buf[i], ctx); count++; }
                if (left_justify) { for (int i = 0; i < pad; i++) { putc_fn(' ', ctx); count++; } }
            }
            break;
        }

        case 'u':
        case 'x':
        case 'X':
        case 'o':
        case 'p': {
            unsigned long val;
            int base;
            int upper = 0;
            int is_ptr = 0;

            if (spec == 'p') {
                val = (unsigned long)(uintptr_t)va_arg(ap, void*);
                base = 16;
                is_ptr = 1;
            } else {
                if (has_long) val = va_arg(ap, unsigned long);
                else val = (unsigned long)va_arg(ap, unsigned int);
                switch (spec) {
                case 'u': base = 10; break;
                case 'x': base = 16; break;
                case 'X': base = 16; upper = 1; break;
                case 'o': base = 8;  break;
                default:  base = 10; break;
                }
            }

            // For %p, prefix with "0x"
            if (is_ptr) {
                putc_fn('0', ctx); putc_fn('x', ctx); count += 2;
            }

            char buf[21];
            int pos = 0;
            if (val == 0) {
                buf[pos++] = '0';
            } else {
                while (val) {
                    int d = (int)(val % (unsigned long)base);
                    if (d < 10) buf[pos] = '0' + d;
                    else buf[pos] = (upper ? 'A' : 'a') + d - 10;
                    val /= (unsigned long)base;
                    pos++;
                }
            }
            int pad = (width > pos) ? width - pos : 0;
            if (zero_pad) { for (int i = 0; i < pad; i++) { putc_fn('0', ctx); count++; } }
            else if (!left_justify) { for (int i = 0; i < pad; i++) { putc_fn(' ', ctx); count++; } }
            for (int i = pos - 1; i >= 0; i--) { putc_fn(buf[i], ctx); count++; }
            if (left_justify) { for (int i = 0; i < pad; i++) { putc_fn(' ', ctx); count++; } }
            break;
        }

        default:
            // Unknown specifier, output as-is
            putc_fn('%', ctx); count++;
            putc_fn(spec, ctx); count++;
            break;
        }
    }
    return count;
}

// ============================================================================
// Public formatted output APIs
// ============================================================================

int vsnprintf(char* buf, size_t size, const char* fmt, va_list ap) {
    if (!buf || size == 0) return 0;
    BufCtx ctx = { .buf = buf, .size = size, .pos = 0 };
    int count = _vformat(buf_putchar, &ctx, fmt, ap);
    if (ctx.pos < size) ctx.buf[ctx.pos] = '\0';
    else ctx.buf[size - 1] = '\0';
    return count;
}

int snprintf(char* buf, size_t size, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return r;
}

int sprintf(char* buf, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(buf, 65536, fmt, ap);
    va_end(ap);
    return r;
}

int printf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    FileCtx ctx = { .f = stdout };
    int r = _vformat(file_putchar, &ctx, fmt, ap);
    va_end(ap);
    return r;
}

int fprintf(FILE* f, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    FileCtx ctx = { .f = f };
    int r = _vformat(file_putchar, &ctx, fmt, ap);
    va_end(ap);
    return r;
}

// ============================================================================
// File I/O
// ============================================================================

FILE* fopen(const char* path, const char* mode) {
    uint32_t vfs_h = get_vfs_handle();
    if (!vfs_h) return NULL;

    int flags = 0;
    uint64_t file_h;

    if (mode[0] == 'r') {
        flags = O_RDONLY;
        file_h = sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)(uintptr_t)path, 0);
    } else if (mode[0] == 'w') {
        flags = O_WRONLY | O_CREAT | O_TRUNC;
        file_h = sys_rpc(vfs_h, VFS_RPC_CREATE, (uint64_t)(uintptr_t)path, 0);
    } else if (mode[0] == 'a') {
        flags = O_WRONLY | O_CREAT | O_APPEND;
        file_h = sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)(uintptr_t)path, 0);
        if (file_h == 0 || file_h == (uint64_t)-1) {
            file_h = sys_rpc(vfs_h, VFS_RPC_CREATE, (uint64_t)(uintptr_t)path, 0);
        }
    } else {
        return NULL;
    }

    if (file_h == 0 || file_h == (uint64_t)-1) return NULL;

    if (sys_handle_set_flags((uint32_t)file_h, HANDLE_FLAG_CLOEXEC)
        != NEVA_STATUS_OK) {
        sys_rpc((uint32_t)file_h, FILE_RPC_CLOSE, 0, 0);
        sys_handle_close((uint32_t)file_h);
        return NULL;
    }

    FILE* f = (FILE*)malloc(sizeof(FILE));
    if (!f) {
        sys_rpc((uint32_t)file_h, FILE_RPC_CLOSE, 0, 0);
        sys_handle_close((uint32_t)file_h);
        return NULL;
    }

    f->file_handle = (uint32_t)file_h;
    f->flags = flags;
    f->eof = 0;
    f->error = 0;
    f->has_unget = 0;

    // Cache file size
    uint64_t sz = sys_rpc((uint32_t)file_h, FILE_RPC_SIZE, 0, 0);
    f->size = (int)sz;

    // For append mode, seek to end
    if (flags & O_APPEND) {
        f->pos = f->size;
    } else {
        f->pos = 0;
    }

    return f;
}

int fclose(FILE* f) {
    if (!f) return EOF;
    if (f == stdin || f == stdout || f == stderr) return 0;
    sys_rpc(f->file_handle, FILE_RPC_CLOSE, 0, 0);
    sys_handle_close(f->file_handle);
    free(f);
    return 0;
}

size_t fread(void* buf, size_t size, size_t nmemb, FILE* f) {
    if (!f || !buf || size == 0 || nmemb == 0) return 0;
    if (nmemb > SIZE_MAX / size) { f->error = 1; return 0; }
    if (f == stdin) {
        // Read from console character by character
        char* p = (char*)buf;
        size_t total = size * nmemb;
        size_t count = 0;
        while (count < total) {
            char c = neva_getc();
            if (c == 0 || c == '\n') {
                if (c == '\n' && count < total) { p[count++] = c; }
                break;
            }
            p[count++] = c;
        }
        return count / size;
    }

    size_t total = size * nmemb;
    size_t completed = 0;
    while (completed < total) {
        size_t chunk = total - completed;
        if (chunk > FILE_RPC_IO_MAX) chunk = FILE_RPC_IO_MAX;
        uint64_t rd = sys_rpc(f->file_handle, FILE_RPC_READ,
                              (uint64_t)(uintptr_t)((uint8_t*)buf + completed),
                              chunk);
        if ((int64_t)rd < 0) { f->error = 1; break; }
        if (rd > chunk) { f->error = 1; break; }
        if (rd == 0) { f->eof = 1; break; }
        completed += (size_t)rd;
        f->pos += (int)rd;
        if (rd < chunk) { f->eof = 1; break; }
    }
    return completed / size;
}

size_t fwrite(const void* buf, size_t size, size_t nmemb, FILE* f) {
    if (!f || !buf || size == 0 || nmemb == 0) return 0;
    if (nmemb > SIZE_MAX / size) { f->error = 1; return 0; }
    if (f == stdout || f == stderr) {
        const char* p = (const char*)buf;
        size_t total = size * nmemb;
        for (size_t i = 0; i < total; i++) neva_putc(p[i]);
        return nmemb;
    }

    size_t total = size * nmemb;
    size_t completed = 0;
    while (completed < total) {
        size_t chunk = total - completed;
        if (chunk > FILE_RPC_IO_MAX) chunk = FILE_RPC_IO_MAX;
        uint64_t wr = sys_rpc(f->file_handle, FILE_RPC_WRITE,
                              (uint64_t)(uintptr_t)((const uint8_t*)buf + completed),
                              chunk);
        if ((int64_t)wr < 0 || wr == 0 || wr > chunk) {
            f->error = 1;
            break;
        }
        completed += (size_t)wr;
        f->pos += (int)wr;
    }
    return completed / size;
}

int fseek(FILE* f, long offset, int whence) {
    if (!f) return -1;
    if (f == stdin || f == stdout || f == stderr) return -1;

    int new_pos;
    switch (whence) {
    case SEEK_SET: new_pos = (int)offset; break;
    case SEEK_CUR: new_pos = f->pos + (int)offset; break;
    case SEEK_END: new_pos = f->size + (int)offset; break;
    default: return -1;
    }

    // Use the kernel's seek RPC for actual position change
    uint64_t result = sys_rpc(f->file_handle, FILE_RPC_SEEK, (uint64_t)new_pos, 0);
    if ((int64_t)result < 0) return -1;
    f->pos = (int)result;
    f->eof = 0;
    return 0;
}

long ftell(FILE* f) {
    if (!f) return -1;
    return (long)f->pos;
}

void rewind(FILE* f) {
    fseek(f, 0, SEEK_SET);
}

int feof(FILE* f) {
    if (!f) return 0;
    return f->eof;
}

int ferror(FILE* f) {
    if (!f) return 0;
    return f->error;
}

int fgetc(FILE* f) {
    if (!f) return EOF;
    if (f->has_unget) {
        f->has_unget = 0;
        return (unsigned char)f->ungetbuf;
    }
    unsigned char c;
    size_t rd = fread(&c, 1, 1, f);
    if (rd == 0) return EOF;
    return c;
}

int fputc(int c, FILE* f) {
    unsigned char ch = (unsigned char)c;
    if (fwrite(&ch, 1, 1, f) != 1) return EOF;
    return c;
}

char* fgets(char* buf, int size, FILE* f) {
    if (!buf || size <= 0 || !f) return NULL;
    int i = 0;
    while (i < size - 1) {
        int c = fgetc(f);
        if (c == EOF) break;
        buf[i++] = (char)c;
        if (c == '\n') break;
    }
    buf[i] = '\0';
    return (i > 0) ? buf : NULL;
}

int fputs(const char* s, FILE* f) {
    size_t len = strlen(s);
    if (fwrite(s, 1, len, f) != len) return EOF;
    return 0;
}

int ungetc(int c, FILE* f) {
    if (!f || c == EOF) return EOF;
    f->ungetbuf = (char)c;
    f->has_unget = 1;
    f->eof = 0;
    return (unsigned char)c;
}

int remove(const char* path) {
    uint32_t vfs_h = get_vfs_handle();
    if (!vfs_h) return -1;
    uint64_t r = sys_rpc(vfs_h, VFS_RPC_UNLINK, (uint64_t)(uintptr_t)path, 0);
    return (int64_t)r < 0 ? -1 : 0;
}
