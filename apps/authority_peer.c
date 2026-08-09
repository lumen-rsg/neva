#include "libneva.h"

void main(void) {
    uint32_t endpoint = sys_ipc_endpoint_create();
    if (endpoint == 0
        || sys_ipc_call(NEVA_PARENT_ENDPOINT, 1, 0, 0, endpoint)
            == (uint64_t)-1) {
        sys_exit(1);
    }
    sys_exit(0);
}
