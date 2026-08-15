//
// Arm64 eager floating-point and Advanced SIMD context switching.
//

#include "fp_context.h"

void fp_context_save(NevaFpState* state) {
    uint64_t fpsr;
    uint64_t fpcr;
    __asm__ volatile(
        "stp q0, q1, [%2, #0]\n"
        "stp q2, q3, [%2, #32]\n"
        "stp q4, q5, [%2, #64]\n"
        "stp q6, q7, [%2, #96]\n"
        "stp q8, q9, [%2, #128]\n"
        "stp q10, q11, [%2, #160]\n"
        "stp q12, q13, [%2, #192]\n"
        "stp q14, q15, [%2, #224]\n"
        "stp q16, q17, [%2, #256]\n"
        "stp q18, q19, [%2, #288]\n"
        "stp q20, q21, [%2, #320]\n"
        "stp q22, q23, [%2, #352]\n"
        "stp q24, q25, [%2, #384]\n"
        "stp q26, q27, [%2, #416]\n"
        "stp q28, q29, [%2, #448]\n"
        "stp q30, q31, [%2, #480]\n"
        "mrs %0, fpsr\n"
        "mrs %1, fpcr\n"
        : "=r"(fpsr), "=r"(fpcr)
        : "r"(state->registers)
        : "memory"
    );
    state->fpsr = (uint32_t)fpsr;
    state->fpcr = (uint32_t)fpcr;
}

void fp_context_restore(const NevaFpState* state) {
    uint64_t fpsr = state->fpsr;
    uint64_t fpcr = state->fpcr;
    __asm__ volatile(
        "msr fpsr, %1\n"
        "msr fpcr, %2\n"
        "ldp q0, q1, [%0, #0]\n"
        "ldp q2, q3, [%0, #32]\n"
        "ldp q4, q5, [%0, #64]\n"
        "ldp q6, q7, [%0, #96]\n"
        "ldp q8, q9, [%0, #128]\n"
        "ldp q10, q11, [%0, #160]\n"
        "ldp q12, q13, [%0, #192]\n"
        "ldp q14, q15, [%0, #224]\n"
        "ldp q16, q17, [%0, #256]\n"
        "ldp q18, q19, [%0, #288]\n"
        "ldp q20, q21, [%0, #320]\n"
        "ldp q22, q23, [%0, #352]\n"
        "ldp q24, q25, [%0, #384]\n"
        "ldp q26, q27, [%0, #416]\n"
        "ldp q28, q29, [%0, #448]\n"
        "ldp q30, q31, [%0, #480]\n"
        :
        : "r"(state->registers), "r"(fpsr), "r"(fpcr)
        : "memory", "v0", "v1", "v2", "v3", "v4", "v5", "v6", "v7",
          "v8", "v9", "v10", "v11", "v12", "v13", "v14", "v15",
          "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23",
          "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31"
    );
}
