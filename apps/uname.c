//
// uname — Print system information
//
// Usage: uname [-asnrm]
//   -a  print all information
//   -s  kernel name (default)
//   -n  network node name
//   -r  kernel release
//   -m  machine hardware name
//

#include "libneva.h"

void main(int argc, char* argv[]) {
    int flag_a = 0, flag_s = 0, flag_r = 0, flag_n = 0, flag_m = 0;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-') {
            for (int j = 1; argv[i][j]; j++) {
                if (argv[i][j] == 'a') flag_a = 1;
                else if (argv[i][j] == 's') flag_s = 1;
                else if (argv[i][j] == 'r') flag_r = 1;
                else if (argv[i][j] == 'n') flag_n = 1;
                else if (argv[i][j] == 'm') flag_m = 1;
            }
        }
    }
    // Default: print kernel name
    if (!flag_a && !flag_s && !flag_r && !flag_n && !flag_m) flag_s = 1;

    // Read /proc/version for kernel name and release
    const char* kname = "neva";
    const char* release = "0.1.0";
    static char ver_buf[128];
    uint32_t vfs_h = neva_catalog_lookup("vfs");
    if (vfs_h) {
        uint32_t fh = (uint32_t)sys_rpc(vfs_h, VFS_RPC_OPEN, (uint64_t)"/proc/version", 0);
        if (fh) {
            int n = (int)sys_rpc(fh, FILE_RPC_READ, (uint64_t)ver_buf, sizeof(ver_buf) - 1);
            sys_rpc(fh, FILE_RPC_CLOSE, 0, 0);
            if (n > 0) {
                ver_buf[n] = '\0';
                // Parse: first word = kernel name, second word = release
                int wi = 0;
                // Skip leading whitespace
                while (ver_buf[wi] == ' ') wi++;
                // First word
                int kstart = wi;
                while (ver_buf[wi] && ver_buf[wi] != ' ' && ver_buf[wi] != '\n') wi++;
                ver_buf[wi] = '\0';
                kname = &ver_buf[kstart];
                // Skip whitespace
                while (ver_buf[wi + 1] == ' ') wi++;
                wi++;
                // Second word
                int rstart = wi;
                while (ver_buf[wi] && ver_buf[wi] != ' ' && ver_buf[wi] != '\n') wi++;
                ver_buf[wi] = '\0';
                release = &ver_buf[rstart];
            }
        }
    }

    int need_space = 0;
    if (flag_a || flag_s) {
        neva_print(kname);
        need_space = 1;
    }
    if (flag_a || flag_n) {
        if (need_space) neva_print(" ");
        neva_print("neva");
        need_space = 1;
    }
    if (flag_a || flag_r) {
        if (need_space) neva_print(" ");
        neva_print(release);
        need_space = 1;
    }
    if (flag_a || flag_m) {
        if (need_space) neva_print(" ");
        neva_print("aarch64");
        need_space = 1;
    }
    neva_print("\n");

    sys_exit(0);
}
