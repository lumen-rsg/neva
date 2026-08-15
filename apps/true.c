//
// true — Exit with success
//

#include "libneva.h"

// The Pager integration probe finds this position-independent leaf in the file
// image, then invokes it through a fresh RX VMO mapping. Keep the instructions
// fixed so locating the leaf never requires symbol-table authority in EL0.
__asm__(
    ".pushsection .text.pager_exec_probe, \"ax\"\n"
    ".balign 16\n"
    ".global pager_exec_probe\n"
    ".type pager_exec_probe, %function\n"
    "pager_exec_probe:\n"
    ".inst 0xd298dc20\n" // movz x0, #0xc6e1
    ".inst 0xf2ab47a0\n" // movk x0, #0x5a3d, lsl #16
    ".inst 0xd65f03c0\n" // ret
    ".size pager_exec_probe, . - pager_exec_probe\n"
    ".popsection\n"
);

void main(void) {
    uint64_t low;
    uint64_t high;
    uint64_t fpcr;
    uint64_t fpsr;
    __asm__ volatile(
        "umov %0, v31.d[0]\n"
        "umov %1, v31.d[1]\n"
        "mrs %2, fpcr\n"
        "mrs %3, fpsr\n"
        : "=r"(low), "=r"(high), "=r"(fpcr), "=r"(fpsr)
    );
    sys_exit(low == 0 && high == 0 && fpcr == 0 && fpsr == 0 ? 0 : 125);
}
