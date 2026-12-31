// ARMv8 Cryptography Extensions (FEAT_SHA256) block compression loop.
//
// void arm64_sha256_ce_blocks(uint32_t state[8],
//                             const uint8_t* blocks,
//                             size_t block_count,
//                             const uint32_t k[64],
//                             uint64_t preserve_fp);
//
// Touched vector registers: v0..v9, v16..v31 (26 registers, 416 bytes).
// v10..v15 and all callee-saved general-purpose registers are untouched.

.arch armv8-a+crypto

.macro SHA256_ROUND4_SCHED w0, w1, w2, w3, kval
    add       v9.4s, \w0\().4s, \kval\().4s
    sha256su0 \w0\().4s, \w1\().4s
    mov       v8.16b, v0.16b
    sha256h   q0, q1, v9.4s
    sha256h2  q1, q8, v9.4s
    sha256su1 \w0\().4s, \w2\().4s, \w3\().4s
.endm

.macro SHA256_ROUND4_FINAL w0, kval
    add       v9.4s, \w0\().4s, \kval\().4s
    mov       v8.16b, v0.16b
    sha256h   q0, q1, v9.4s
    sha256h2  q1, q8, v9.4s
.endm

.section .text, "ax"
.align 4
.global arm64_sha256_ce_blocks
.type arm64_sha256_ce_blocks, %function
arm64_sha256_ce_blocks:
    cbz     x2, .L_done

    // Save all touched vector registers when caller FP/SIMD state may be live.
    cbz     x4, .L_load_state
    sub     sp, sp, #416
    stp     q0,  q1,  [sp, #0]
    stp     q2,  q3,  [sp, #32]
    stp     q4,  q5,  [sp, #64]
    stp     q6,  q7,  [sp, #96]
    stp     q8,  q9,  [sp, #128]
    stp     q16, q17, [sp, #160]
    stp     q18, q19, [sp, #192]
    stp     q20, q21, [sp, #224]
    stp     q22, q23, [sp, #256]
    stp     q24, q25, [sp, #288]
    stp     q26, q27, [sp, #320]
    stp     q28, q29, [sp, #352]
    stp     q30, q31, [sp, #384]

.L_load_state:
    // Load SHA-256 state {A..D}, {E..H} (4-byte alignment safe via ld1 .4s).
    ld1     {v0.4s, v1.4s}, [x0]

    // Preload all 64 round constants K[0..63] into v16..v31 once per call.
    ld1     {v16.4s, v17.4s, v18.4s, v19.4s}, [x3], #64
    ld1     {v20.4s, v21.4s, v22.4s, v23.4s}, [x3], #64
    ld1     {v24.4s, v25.4s, v26.4s, v27.4s}, [x3], #64
    ld1     {v28.4s, v29.4s, v30.4s, v31.4s}, [x3]

.L_block_loop:
    mov     v2.16b, v0.16b
    mov     v3.16b, v1.16b

    // Byte-element load handles arbitrary unaligned input pointers even with
    // strict alignment checks; rev32 converts big-endian words to little-endian.
    ld1     {v4.16b, v5.16b, v6.16b, v7.16b}, [x1], #64
    rev32   v4.16b, v4.16b
    rev32   v5.16b, v5.16b
    rev32   v6.16b, v6.16b
    rev32   v7.16b, v7.16b

    // Rounds 0..47 (with rolling message schedule expansion).
    SHA256_ROUND4_SCHED v4, v5, v6, v7, v16
    SHA256_ROUND4_SCHED v5, v6, v7, v4, v17
    SHA256_ROUND4_SCHED v6, v7, v4, v5, v18
    SHA256_ROUND4_SCHED v7, v4, v5, v6, v19
    SHA256_ROUND4_SCHED v4, v5, v6, v7, v20
    SHA256_ROUND4_SCHED v5, v6, v7, v4, v21
    SHA256_ROUND4_SCHED v6, v7, v4, v5, v22
    SHA256_ROUND4_SCHED v7, v4, v5, v6, v23
    SHA256_ROUND4_SCHED v4, v5, v6, v7, v24
    SHA256_ROUND4_SCHED v5, v6, v7, v4, v25
    SHA256_ROUND4_SCHED v6, v7, v4, v5, v26
    SHA256_ROUND4_SCHED v7, v4, v5, v6, v27

    // Rounds 48..63 (final schedule already expanded).
    SHA256_ROUND4_FINAL v4, v28
    SHA256_ROUND4_FINAL v5, v29
    SHA256_ROUND4_FINAL v6, v30
    SHA256_ROUND4_FINAL v7, v31

    // Accumulate compressed block into running hash state.
    add     v0.4s, v0.4s, v2.4s
    add     v1.4s, v1.4s, v3.4s

    subs    x2, x2, #1
    b.ne    .L_block_loop

    // Store updated SHA-256 state back to memory.
    st1     {v0.4s, v1.4s}, [x0]

    // Restore caller vector state (overwriting all hash state) or zero-wipe
    // every touched vector register before returning.
    cbz     x4, .L_zero_wipe
    ldp     q0,  q1,  [sp, #0]
    ldp     q2,  q3,  [sp, #32]
    ldp     q4,  q5,  [sp, #64]
    ldp     q6,  q7,  [sp, #96]
    ldp     q8,  q9,  [sp, #128]
    ldp     q16, q17, [sp, #160]
    ldp     q18, q19, [sp, #192]
    ldp     q20, q21, [sp, #224]
    ldp     q22, q23, [sp, #256]
    ldp     q24, q25, [sp, #288]
    ldp     q26, q27, [sp, #320]
    ldp     q28, q29, [sp, #352]
    ldp     q30, q31, [sp, #384]
    add     sp, sp, #416
    ret

.L_zero_wipe:
    eor     v0.16b, v0.16b, v0.16b
    .irp reg,1,2,3,4,5,6,7,8,9,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    mov     v\reg\().16b, v0.16b
    .endr

.L_done:
    ret
.size arm64_sha256_ce_blocks, . - arm64_sha256_ce_blocks
