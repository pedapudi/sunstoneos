// SHA-256 compression of whole 64-byte blocks with the ARMv8 Cryptographic Extension (SHA256H, SHA256H2, SHA256SU0,
// SHA256SU1), for a core whose ID_AA64ISAR0_EL1.SHA2 field is nonzero; storage_digest_extensions.c is the caller.
//   void storage_sha256_ce(uint32_t h[8], const uint8_t *p, size_t blocks);
// h holds the state a..h as host words. p must be a multiple of 8: the blocks load as 64-bit elements, and with the MMU
// off every data access is Device memory, where an access that is not aligned to its element size faults. A 64-bit
// element is also one single-copy atomic access, so a block costs at most eight Device reads (a byte-element load may
// cost 64). The 64 round constants (storage_sha256_k, the table of storage_digest.c) load once per call into v16-v31,
// so a block makes no other data access: stage 2 hashes with the data cache off, where each load of a constant would be
// a DRAM round trip. Uses v0-v9 and v16-v31; d8 and d9 are saved on the stack. No memory but h, the blocks, the
// constants and those 16 stack bytes.
    .arch armv8-a+crypto
    .text
    .global storage_sha256_ce
    .type storage_sha256_ce, %function
    .align 4
// Four rounds: W[i..i+3] + K[i..i+3], then the two halves of the state. SHA256H2 takes a..d from before SHA256H.
    .macro  quad words, constants
    add     v3.4s, \words, \constants
    mov     v2.16b, v0.16b
    sha256h  q0, q1, v3.4s
    sha256h2 q1, q2, v3.4s
    .endm
// The next four schedule words, W[i+16..i+19], from W[i..i+15] in four registers.
    .macro  schedule words, next, third, fourth
    sha256su0 \words, \next
    sha256su1 \words, \third, \fourth
    .endm
storage_sha256_ce:
    cbz     x2, 9f
    stp     d8, d9, [sp, #-16]!
    adrp    x3, storage_sha256_k
    add     x3, x3, :lo12:storage_sha256_k
    ld1     {v16.4s-v19.4s}, [x3], #64
    ld1     {v20.4s-v23.4s}, [x3], #64
    ld1     {v24.4s-v27.4s}, [x3], #64
    ld1     {v28.4s-v31.4s}, [x3]
    ld1     {v0.4s, v1.4s}, [x0]
1:  ld1     {v4.2d-v7.2d}, [x1], #64
    mov     v8.16b, v0.16b
    mov     v9.16b, v1.16b
    rev32   v4.16b, v4.16b
    rev32   v5.16b, v5.16b
    rev32   v6.16b, v6.16b
    rev32   v7.16b, v7.16b
    quad    v4.4s, v16.4s
    quad    v5.4s, v17.4s
    quad    v6.4s, v18.4s
    quad    v7.4s, v19.4s
    schedule v4.4s, v5.4s, v6.4s, v7.4s
    quad    v4.4s, v20.4s
    schedule v5.4s, v6.4s, v7.4s, v4.4s
    quad    v5.4s, v21.4s
    schedule v6.4s, v7.4s, v4.4s, v5.4s
    quad    v6.4s, v22.4s
    schedule v7.4s, v4.4s, v5.4s, v6.4s
    quad    v7.4s, v23.4s
    schedule v4.4s, v5.4s, v6.4s, v7.4s
    quad    v4.4s, v24.4s
    schedule v5.4s, v6.4s, v7.4s, v4.4s
    quad    v5.4s, v25.4s
    schedule v6.4s, v7.4s, v4.4s, v5.4s
    quad    v6.4s, v26.4s
    schedule v7.4s, v4.4s, v5.4s, v6.4s
    quad    v7.4s, v27.4s
    schedule v4.4s, v5.4s, v6.4s, v7.4s
    quad    v4.4s, v28.4s
    schedule v5.4s, v6.4s, v7.4s, v4.4s
    quad    v5.4s, v29.4s
    schedule v6.4s, v7.4s, v4.4s, v5.4s
    quad    v6.4s, v30.4s
    schedule v7.4s, v4.4s, v5.4s, v6.4s
    quad    v7.4s, v31.4s
    add     v0.4s, v0.4s, v8.4s
    add     v1.4s, v1.4s, v9.4s
    subs    x2, x2, #1
    b.ne    1b
    st1     {v0.4s, v1.4s}, [x0]
    ldp     d8, d9, [sp], #16
9:  ret
    .size storage_sha256_ce, . - storage_sha256_ce
