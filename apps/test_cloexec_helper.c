//
// Verify the process-local handle table after a successful exec commit.
//

#include "libneva.h"

static uint32_t parse_uint(const char* text) {
    uint32_t value = 0;
    if (!text || *text == '\0') return UINT32_MAX;
    while (*text) {
        if (*text < '0' || *text > '9') return UINT32_MAX;
        value = value * 10U + (uint32_t)(*text - '0');
        text++;
    }
    return value;
}

void main(int argc, char* argv[]) {
    if (argc != 3) {
        neva_println("CLOEXEC_TEST: FAIL arguments");
        sys_exit(1);
    }

    uint32_t closed = parse_uint(argv[1]);
    uint32_t retained = parse_uint(argv[2]);
    if (closed == UINT32_MAX || retained == UINT32_MAX
        || sys_handle_get_flags(closed) != NEVA_STATUS_BAD_HANDLE
        || sys_handle_close(closed) != -1
        || sys_handle_get_flags(retained) != 0
        || sys_rpc(retained, FILE_RPC_SIZE, 0, 0) == (uint64_t)-1
        || sys_handle_set_flags(retained, HANDLE_FLAG_CLOEXEC)
            != NEVA_STATUS_OK
        || sys_handle_get_flags(retained) != HANDLE_FLAG_CLOEXEC
        || sys_handle_set_flags(retained, 0) != NEVA_STATUS_OK
        || sys_rpc(retained, FILE_RPC_CLOSE, 0, 0) == (uint64_t)-1
        || sys_handle_close(retained) != 0) {
        neva_println("CLOEXEC_TEST: FAIL state");
        sys_exit(1);
    }

    neva_println("CLOEXEC_TEST: PASS");
    sys_exit(0);
}
