/* gw2 (jdrly/gw2-on-mac#455): intra-block copy propagation and one-source shufps collapse
 * under FEX_COPYPROP. A Win64 x86_64 program, built with llvm-mingw.
 *
 * Covers:
 *   shufps     movaps + shufps broadcasts (0x00, 0x55, 0xAA, 0xFF) preserving live XMMs
 *   edge       non-broadcast shufps (0x50), source-modified shufps, and scalar mulss after movaps
 *   gpr        transitive GPR copy chains, xchg swap (no stale alias), and 8/16/32-bit partial writes
 *   fault-gpr  faulting load between a GPR copy and its overwrite: handler sees the copy, mutates it,
 *              and post-fault code sees the mutation
 *   fault-fpr  faulting load between movaps and shufps: handler sees the copied XMM, mutates it,
 *              and post-fault shufps reads the mutated lane rather than collapsing across the fault
 *
 * Prints a line per check and ends with "gw2 test copyprop: passed". */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <windows.h>

extern void cp_shufps_broadcast(const uint32_t *in, uint32_t *out);
extern void cp_shufps_edge(const uint32_t *in, uint32_t *out);
extern void cp_gpr_chain(uint64_t a, uint64_t b, uint64_t c, uint64_t *out);
extern uint64_t cp_fault_gpr(uint64_t src, uint64_t overwrite, const volatile int *ptr, uint64_t *post_read);
extern void cp_fault_fpr(const uint32_t *src_vec, const volatile int *ptr, uint32_t *out);

extern const unsigned char cp_fault_gpr_load[], cp_fault_gpr_after[];
extern const unsigned char cp_fault_fpr_load[], cp_fault_fpr_after[];

__asm__(
    ".text\n"

    /* void cp_shufps_broadcast(const uint32_t *in [rcx], uint32_t *out [rdx]) */
    ".globl cp_shufps_broadcast\n"
    "cp_shufps_broadcast:\n"
    "  movups (%rcx), %xmm0\n"
    "  movups 16(%rcx), %xmm5\n"
    "  movaps %xmm0, %xmm1\n"
    "  movaps %xmm0, %xmm2\n"
    "  movaps %xmm0, %xmm3\n"
    "  movaps %xmm0, %xmm4\n"
    "  shufps $0x00, %xmm0, %xmm1\n"
    "  shufps $0x55, %xmm0, %xmm2\n"
    "  shufps $0xAA, %xmm0, %xmm3\n"
    "  shufps $0xFF, %xmm0, %xmm4\n"
    "  movups %xmm0, (%rdx)\n"
    "  movups %xmm1, 16(%rdx)\n"
    "  movups %xmm2, 32(%rdx)\n"
    "  movups %xmm3, 48(%rdx)\n"
    "  movups %xmm4, 64(%rdx)\n"
    "  movups %xmm5, 80(%rdx)\n"
    "  ret\n"

    /* void cp_shufps_edge(const uint32_t *in [rcx], uint32_t *out [rdx])
     * in[0..3]=base, in[4..7]=delta, in[8..11]=floats */
    ".globl cp_shufps_edge\n"
    "cp_shufps_edge:\n"
    "  movups (%rcx), %xmm0\n"
    "  movups 16(%rcx), %xmm3\n"
    "  movups 32(%rcx), %xmm5\n"
    "  movaps %xmm0, %xmm1\n"
    "  shufps $0x50, %xmm0, %xmm1\n"
    "  movaps %xmm0, %xmm2\n"
    "  paddd %xmm3, %xmm0\n"
    "  shufps $0x55, %xmm0, %xmm2\n"
    "  movaps %xmm5, %xmm4\n"
    "  mulss %xmm5, %xmm4\n"
    "  movups %xmm1, (%rdx)\n"
    "  movups %xmm2, 16(%rdx)\n"
    "  movups %xmm4, 32(%rdx)\n"
    "  ret\n"

    /* void cp_gpr_chain(uint64_t a [rcx], uint64_t b [rdx], uint64_t c [r8], uint64_t *out [r9]) */
    ".globl cp_gpr_chain\n"
    "cp_gpr_chain:\n"
    /* Transitive copy chain + dead store overwrite */
    "  movq %rcx, %r10\n"
    "  movq %r10, %r11\n"
    "  addq %rdx, %r11\n"
    "  movq %r8, %r10\n"
    "  movq %r10, (%r9)\n"
    "  movq %r11, 8(%r9)\n"
    /* xchg swap: must not record a stale alias */
    "  movq %rcx, %rax\n"
    "  movq %r8, %r10\n"
    "  xchgq %rax, %r10\n"
    "  movq %rax, %r11\n"
    "  addq $1, %r11\n"
    "  movq %r11, 16(%r9)\n"
    "  movq %r10, %r11\n"
    "  addq $2, %r11\n"
    "  movq %r11, 24(%r9)\n"
    /* Partial-width writes: 8-bit, 16-bit, and 32-bit zero-extending */
    "  movq %rcx, %rax\n"
    "  movb $0xff, %al\n"
    "  movq %rax, 32(%r9)\n"
    "  movq %rcx, %r10\n"
    "  movw $0xabcd, %r10w\n"
    "  movq %r10, 40(%r9)\n"
    "  movq %rcx, %r11\n"
    "  movl %edx, %r11d\n"
    "  movq %r11, %rax\n"
    "  movq %rax, 48(%r9)\n"
    "  ret\n"

    /* uint64_t cp_fault_gpr(uint64_t src [rcx], uint64_t overwrite [rdx],
     *                       const volatile int *ptr [r8], uint64_t *post_read [r9]) */
    ".globl cp_fault_gpr\n"
    "cp_fault_gpr:\n"
    "  movq %rcx, %r10\n"
    ".globl cp_fault_gpr_load\n"
    "cp_fault_gpr_load:\n"
    "  movl (%r8), %eax\n"
    ".globl cp_fault_gpr_after\n"
    "cp_fault_gpr_after:\n"
    /* Capture r10 in a scratch register and overwrite r10 BEFORE storing to memory,
     * so no StoreMem barrier sits between the faulting load and the overwrite. */
    "  movq %r10, %r11\n"
    "  movq %rdx, %r10\n"
    "  movq %r11, (%r9)\n"
    "  movq %r10, %rax\n"
    "  ret\n"

    /* void cp_fault_fpr(const uint32_t *src_vec [rcx], const volatile int *ptr [rdx], uint32_t *out [r8]) */
    ".globl cp_fault_fpr\n"
    "cp_fault_fpr:\n"
    "  movups (%rcx), %xmm0\n"
    "  movaps %xmm0, %xmm1\n"
    ".globl cp_fault_fpr_load\n"
    "cp_fault_fpr_load:\n"
    "  movups (%rdx), %xmm2\n"
    ".globl cp_fault_fpr_after\n"
    "cp_fault_fpr_after:\n"
    "  shufps $0x55, %xmm0, %xmm1\n"
    "  movups %xmm1, (%r8)\n"
    "  ret\n");

static int failed;
static volatile DWORD64 expected_rip, resume_rip;
static volatile LONG faults, wrong_faults;
static volatile DWORD64 wrong_address, wrong_rip;
static volatile int fault_mode; /* 1 = gpr, 2 = fpr */
static volatile uint64_t seen_r10, mutate_r10;
static volatile uint64_t seen_xmm1_lo, seen_xmm1_hi;
static volatile uint64_t mutate_xmm1_lo, mutate_xmm1_hi;

static LONG CALLBACK on_fault(EXCEPTION_POINTERS *e)
{
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || !expected_rip)
        return EXCEPTION_CONTINUE_SEARCH;
    DWORD64 address = (DWORD64)e->ExceptionRecord->ExceptionAddress;
    DWORD64 rip = e->ContextRecord->Rip;
    InterlockedIncrement(&faults);
    if (address != expected_rip || rip != expected_rip)
    {
        InterlockedIncrement(&wrong_faults);
        wrong_address = address;
        wrong_rip = rip;
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (fault_mode == 1)
    {
        seen_r10 = e->ContextRecord->R10;
        e->ContextRecord->R10 = mutate_r10;
    }
    else if (fault_mode == 2)
    {
        seen_xmm1_lo = e->ContextRecord->Xmm1.Low;
        seen_xmm1_hi = (uint64_t)e->ContextRecord->Xmm1.High;
        e->ContextRecord->Xmm1.Low = mutate_xmm1_lo;
        e->ContextRecord->Xmm1.High = (LONGLONG)mutate_xmm1_hi;
    }
    e->ContextRecord->Rip = resume_rip;
    return EXCEPTION_CONTINUE_EXECUTION;
}

static void check_vec(const char *name, const uint32_t got[4], const uint32_t want[4])
{
    if (memcmp(got, want, 16) != 0)
    {
        printf("gw2 test copyprop: %s FAILED: got [%08x %08x %08x %08x], wanted [%08x %08x %08x %08x]\n",
               name, got[0], got[1], got[2], got[3], want[0], want[1], want[2], want[3]);
        failed = 1;
    }
}

static void check_u64(const char *name, uint64_t got, uint64_t want)
{
    if (got != want)
    {
        printf("gw2 test copyprop: %s FAILED: got 0x%016llx, wanted 0x%016llx\n",
               name, (unsigned long long)got, (unsigned long long)want);
        failed = 1;
    }
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);

    /* 1. movaps + shufps broadcasts (0x00, 0x55, 0xAA, 0xFF) and live vector preservation. */
    {
        const uint32_t in[8] = {
            0x11111111u, 0x22222222u, 0x33333333u, 0x44444444u,
            0xdead0001u, 0xdead0002u, 0xdead0003u, 0xdead0004u,
        };
        uint32_t out[24] = {0};
        cp_shufps_broadcast(in, out);
        const uint32_t w0[4] = {0x11111111u, 0x11111111u, 0x11111111u, 0x11111111u};
        const uint32_t w1[4] = {0x22222222u, 0x22222222u, 0x22222222u, 0x22222222u};
        const uint32_t w2[4] = {0x33333333u, 0x33333333u, 0x33333333u, 0x33333333u};
        const uint32_t w3[4] = {0x44444444u, 0x44444444u, 0x44444444u, 0x44444444u};
        check_vec("shufps-xmm0-live", &out[0], &in[0]);
        check_vec("shufps-0x00", &out[4], w0);
        check_vec("shufps-0x55", &out[8], w1);
        check_vec("shufps-0xAA", &out[12], w2);
        check_vec("shufps-0xFF", &out[16], w3);
        check_vec("shufps-xmm5-live", &out[20], &in[4]);
        if (!failed)
            printf("gw2 test copyprop: shufps broadcasts 0x00/0x55/0xAA/0xFF and live XMMs ok\n");
    }

    /* 2. Non-broadcast shufps, modified-source shufps, and scalar insert after copy. */
    {
        const uint32_t in[12] = {
            0xaaaa0001u, 0xaaaa0002u, 0xaaaa0003u, 0xaaaa0004u,
            0x00010000u, 0x00020000u, 0x00030000u, 0x00040000u,
            0x40000000u, 0x40400000u, 0x40800000u, 0x40a00000u, /* 2.0f, 3.0f, 4.0f, 5.0f */
        };
        uint32_t out[12] = {0};
        cp_shufps_edge(in, out);
        const uint32_t w_nonbcast[4] = {0xaaaa0001u, 0xaaaa0001u, 0xaaaa0002u, 0xaaaa0002u};
        const uint32_t w_modsrc[4] = {0xaaaa0002u, 0xaaaa0002u, 0xaaac0002u, 0xaaac0002u};
        const uint32_t w_mulss[4] = {0x40800000u, 0x40400000u, 0x40800000u, 0x40a00000u}; /* 4.0f, 3.0f, 4.0f, 5.0f */
        check_vec("shufps-0x50", &out[0], w_nonbcast);
        check_vec("shufps-modified-src", &out[4], w_modsrc);
        check_vec("mulss-after-movaps", &out[8], w_mulss);
        if (!failed)
            printf("gw2 test copyprop: non-broadcast, modified-source shufps and scalar insert ok\n");
    }

    /* 3. GPR copy chain, xchg swap, and partial-width writes. */
    {
        const uint64_t a = 0x1122334455667788ULL;
        const uint64_t b = 0x0102030405060708ULL;
        const uint64_t c = 0xdeadbeefcafebabeULL;
        uint64_t out[7] = {0};
        cp_gpr_chain(a, b, c, out);
        check_u64("gpr-overwrite", out[0], c);
        check_u64("gpr-chain-sum", out[1], a + b);
        check_u64("xchg-rax", out[2], c + 1);
        check_u64("xchg-r10", out[3], a + 2);
        check_u64("partial-8bit", out[4], 0x11223344556677ffULL);
        check_u64("partial-16bit", out[5], 0x112233445566abcdULL);
        check_u64("partial-32bit", out[6], 0x0000000005060708ULL);
        if (!failed)
            printf("gw2 test copyprop: GPR chains, xchg and partial-width writes ok\n");
    }

    /* 4 & 5. Faulting-instruction barriers for GPR and FPR copies. */
    volatile int *nowhere = VirtualAlloc(NULL, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_NOACCESS);
    if (!nowhere)
    {
        printf("gw2 test copyprop: no no-access page (error %lu)\n", GetLastError());
        return 1;
    }
    PVOID handler = AddVectoredExceptionHandler(1, on_fault);
    if (!handler)
    {
        printf("gw2 test copyprop: no vectored handler\n");
        return 1;
    }

    /* 4. GPR fault barrier: readable run, then 3 faulting runs. */
    {
        static const volatile int readable = 7;
        const uint64_t src = 0x123456789abcdef0ULL;
        const uint64_t overwrite = 0xfedcba9876543210ULL;
        const uint64_t sentinel = 0x0badc0de55aa1122ULL;
        uint64_t post = 0;
        uint64_t ret = cp_fault_gpr(src, overwrite, &readable, &post);
        check_u64("fault-gpr-readable-post", post, src);
        check_u64("fault-gpr-readable-ret", ret, overwrite);

        for (int round = 1; round <= 3; round++)
        {
            faults = wrong_faults = 0;
            seen_r10 = 0;
            mutate_r10 = sentinel;
            fault_mode = 1;
            expected_rip = (DWORD64)cp_fault_gpr_load;
            resume_rip = (DWORD64)cp_fault_gpr_after;
            post = 0;
            ret = cp_fault_gpr(src, overwrite, nowhere, &post);
            expected_rip = 0;
            if (faults != 1 || wrong_faults || seen_r10 != src || post != sentinel || ret != overwrite)
            {
                printf("gw2 test copyprop: fault-gpr round %d FAILED: faults=%ld wrong=%ld (addr %p rip %p) "
                       "seen_r10=0x%016llx (want 0x%016llx) post=0x%016llx (want 0x%016llx) ret=0x%016llx\n",
                       round, faults, wrong_faults, (void *)wrong_address, (void *)wrong_rip,
                       (unsigned long long)seen_r10, (unsigned long long)src,
                       (unsigned long long)post, (unsigned long long)sentinel, (unsigned long long)ret);
                failed = 1;
                break;
            }
        }
        if (!failed)
            printf("gw2 test copyprop: GPR fault barrier preserved copy and post-fault mutation\n");
    }

    /* 5. FPR fault barrier: readable run, then 3 faulting runs. */
    {
        static const volatile int readable_vec[4] = {1, 2, 3, 4};
        const uint32_t src_vec[4] = {0x10101010u, 0x20202020u, 0x30303030u, 0x40404040u};
        const uint32_t alt_vec[4] = {0x91919191u, 0x92929292u, 0x93939393u, 0x94949494u};
        const uint64_t want_lo = (uint64_t)src_vec[0] | ((uint64_t)src_vec[1] << 32);
        const uint64_t want_hi = (uint64_t)src_vec[2] | ((uint64_t)src_vec[3] << 32);
        const uint64_t alt_lo = (uint64_t)alt_vec[0] | ((uint64_t)alt_vec[1] << 32);
        const uint64_t alt_hi = (uint64_t)alt_vec[2] | ((uint64_t)alt_vec[3] << 32);
        const uint32_t want_readable[4] = {0x20202020u, 0x20202020u, 0x20202020u, 0x20202020u};
        const uint32_t want_mutated[4] = {0x92929292u, 0x92929292u, 0x20202020u, 0x20202020u};
        uint32_t out[4] = {0};

        cp_fault_fpr(src_vec, readable_vec, out);
        check_vec("fault-fpr-readable", out, want_readable);

        for (int round = 1; round <= 3; round++)
        {
            faults = wrong_faults = 0;
            seen_xmm1_lo = seen_xmm1_hi = 0;
            mutate_xmm1_lo = alt_lo;
            mutate_xmm1_hi = alt_hi;
            fault_mode = 2;
            expected_rip = (DWORD64)cp_fault_fpr_load;
            resume_rip = (DWORD64)cp_fault_fpr_after;
            memset(out, 0, sizeof(out));
            cp_fault_fpr(src_vec, nowhere, out);
            expected_rip = 0;
            if (faults != 1 || wrong_faults || seen_xmm1_lo != want_lo || seen_xmm1_hi != want_hi ||
                memcmp(out, want_mutated, 16) != 0)
            {
                printf("gw2 test copyprop: fault-fpr round %d FAILED: faults=%ld wrong=%ld (addr %p rip %p) "
                       "seen_xmm1=(0x%016llx,0x%016llx) out=[%08x %08x %08x %08x]\n",
                       round, faults, wrong_faults, (void *)wrong_address, (void *)wrong_rip,
                       (unsigned long long)seen_xmm1_lo, (unsigned long long)seen_xmm1_hi,
                       out[0], out[1], out[2], out[3]);
                failed = 1;
                break;
            }
        }
        if (!failed)
            printf("gw2 test copyprop: FPR fault barrier preserved movaps and post-fault shufps\n");
    }

    RemoveVectoredExceptionHandler(handler);
    VirtualFree((void *)nowhere, 0, MEM_RELEASE);

    if (failed)
        return 1;
    printf("gw2 test copyprop: passed\n");
    return 0;
}
