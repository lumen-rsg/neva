//
// apps/libc/format.c — Number formatting and hex encoding/decoding
//

#include "libneva.h"

// Convert uint64_t to decimal string. Writes into caller-provided buffer.
void int_to_str_buf(uint64_t val, char* buf, int bufsize) {
    if (bufsize < 2) return;
    if (val == 0) {
        buf[0] = '0';
        buf[1] = '\0';
        return;
    }
    char tmp[20];
    int pos = 0;
    while (val > 0 && pos < 20) {
        tmp[pos++] = '0' + (val % 10);
        val /= 10;
    }
    int len = (pos < bufsize - 1) ? pos : bufsize - 1;
    for (int i = 0; i < len; i++) {
        buf[i] = tmp[len - 1 - i];
    }
    buf[len] = '\0';
}

void neva_print_int(uint64_t val) {
    char buf[21];
    int_to_str_buf(val, buf, sizeof(buf));
    neva_print(buf);
}

static const char hex_chars[] = "0123456789abcdef";

void bytes_to_hex(const uint8_t* data, size_t len, char* out) {
    for (size_t i = 0; i < len; i++) {
        out[i * 2]     = hex_chars[(data[i] >> 4) & 0x0F];
        out[i * 2 + 1] = hex_chars[data[i] & 0x0F];
    }
    out[len * 2] = '\0';
}

int hex_to_bytes(const char* hex, uint8_t* out, size_t out_max) {
    size_t hlen = strlen(hex);
    if (hlen % 2 != 0) return -1;
    size_t blen = hlen / 2;
    if (blen > out_max) return -1;
    for (size_t i = 0; i < blen; i++) {
        uint8_t hi = 0, lo = 0;
        char ch = hex[i * 2];
        if (ch >= '0' && ch <= '9') hi = ch - '0';
        else if (ch >= 'a' && ch <= 'f') hi = ch - 'a' + 10;
        else if (ch >= 'A' && ch <= 'F') hi = ch - 'A' + 10;
        else return -1;
        ch = hex[i * 2 + 1];
        if (ch >= '0' && ch <= '9') lo = ch - '0';
        else if (ch >= 'a' && ch <= 'f') lo = ch - 'a' + 10;
        else if (ch >= 'A' && ch <= 'F') lo = ch - 'A' + 10;
        else return -1;
        out[i] = (hi << 4) | lo;
    }
    return (int)blen;
}
