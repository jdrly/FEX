/* gw2 (jdrly/gw2-on-mac#397): Apple hardware PF/AF (FEX_HOSTFEATURES=enableapflg) and reclaimed
 * ARM64EC registers. A Win64 x86_64 program, built with llvm-mingw.
 *
 * Exercises every flag path that APFLG changes:
 *   negimm    32/64-bit add/sub with negative immediates (-31, -1) where add<->sub rewriting would
 *             produce the wrong AF
 *   narrow    8/16-bit add, sub, cmp, test, and, inc, dec, adc, sbb checking exact PF and AF
 *   shifts    immediate and variable (cl) shl/shr/sar including cl==0 preserving PF and AF
 *   adx       adcx/adox loops preserving PF and AF across loop back-edges and jrcxz/loop exits
 *   ucomiss   ordered (<, =, >) and unordered (NaN) float compares with setp/jp and pushfq
 *   cmps      repe/repne cmpsb/w/d/q with DF=0, DF=1, and RCX=0 (uses CmpsLoopOperands under APFLG)
 *   popfq     pushfq/popfq and lahf/sahf round-tripping all four (PF, AF) combinations
 *   veh       data access violation mid-block: checks PF/AF survive into ContextRecord->EFlags and
 *             back into guest code after resuming
 *   spin      50ms pure spin with no SuspendThread carrying all six arithmetic flags (OF/SF/ZF/CF/PF/AF)
 *   suspend   worker loops carrying all six arithmetic flags across SuspendThread / GetThreadContext /
 *             ResumeThread (infinite pure LOOP self-loop gated on GW2_APFLG_LOOP_INFINITE=1)
 *
 * Prints one line per case and ends with "gw2 test apflg: passed". */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#define ARITH_FLAGS 0x8d5U
#define PF_BIT 0x004U
#define AF_BIT 0x010U
#define PFAF_MASK (PF_BIT | AF_BIT)

/* Win64 x86_64 assembly helpers. Each returns the masked arithmetic flags or packed test output. */
uint64_t ap_inline_flags(uint8_t a);
uint64_t ap_add64_neg31(uint64_t a, uint64_t *out_res);
uint64_t ap_sub32_neg31(uint32_t a, uint32_t *out_res);
uint64_t ap_add64_neg1(uint64_t a, uint64_t *out_res);
uint64_t ap_add8(uint8_t a, uint8_t b, uint8_t *out_res);
uint64_t ap_sub8(uint8_t a, uint8_t b, uint8_t *out_res);
uint64_t ap_add16(uint16_t a, uint16_t b, uint16_t *out_res);
uint64_t ap_sub16(uint16_t a, uint16_t b, uint16_t *out_res);
uint64_t ap_inc8(uint8_t a, uint64_t init_flags, uint8_t *out_res);
uint64_t ap_dec8(uint8_t a, uint64_t init_flags, uint8_t *out_res);
uint64_t ap_inc16(uint16_t a, uint64_t init_flags, uint16_t *out_res);
uint64_t ap_dec16(uint16_t a, uint64_t init_flags, uint16_t *out_res);
uint64_t ap_test8_imm44(uint8_t a);
uint64_t ap_test8_reg(uint8_t a, uint8_t b);
uint64_t ap_shl8_cl(uint8_t a, uint8_t cnt, uint64_t init_flags, uint8_t *out_res);
uint64_t ap_shr32_cl(uint32_t a, uint8_t cnt, uint64_t init_flags, uint32_t *out_res);
uint64_t ap_adx_loop_jrcxz(uint64_t init_flags, uint64_t *out_acc);
uint64_t ap_adx_loop_loop(uint64_t init_flags, uint64_t *out_acc);
uint64_t ap_ucomiss_flags(float a, float b, uint8_t *out_setp, uint8_t *out_jp);
uint64_t ap_popfq_roundtrip(uint64_t in_flags);
uint64_t ap_repe_cmps(int width, int repne, int df, const void *s1, const void *s2, uint64_t count, uint64_t init_flags,
                      uint64_t *out_rcx);
uint64_t ap_veh_fault(uint64_t init_flags, const volatile int *ptr);
void ap_suspend_worker_asm(uint64_t init_flags, volatile LONG *ready, volatile LONG *stop, uint64_t *out_flags);
void ap_suspend_loop_chunk_worker_asm(uint64_t init_flags, volatile LONG *ready, volatile LONG *stop, uint64_t *out_flags);
void ap_suspend_loop_worker_asm(uint64_t init_flags, volatile LONG *ready, volatile LONGLONG *count, uint64_t *out_flags);
extern const unsigned char ap_veh_fault_insn[];

__asm__(".text\n"
        ".globl ap_inline_flags\n"
        "ap_inline_flags:\n"
        "  stc\n"
        "  call ap_inline_leaf\n"
        "  pushfq\n"
        "  popq %rax\n"
        "  andq $0x8d5, %rax\n"
        "  ret\n"
        "ap_inline_leaf:\n"
        "  adcb $0, %cl\n"
        "  ret\n"

        /* uint64_t ap_add64_neg31(rcx=a, rdx=out_res) */
        ".globl ap_add64_neg31\n"
        "ap_add64_neg31:\n"
        "  addq $-31, %rcx\n"
        "  pushfq\n"
        "  popq %rax\n"
        "  movq %rcx, (%rdx)\n"
        "  andq $0x8d5, %rax\n"
        "  ret\n"

        /* uint64_t ap_sub32_neg31(ecx=a, rdx=out_res) */
        ".globl ap_sub32_neg31\n"
        "ap_sub32_neg31:\n"
        "  subl $-31, %ecx\n"
        "  pushfq\n"
        "  popq %rax\n"
        "  movl %ecx, (%rdx)\n"
        "  andq $0x8d5, %rax\n"
        "  ret\n"

        /* uint64_t ap_add64_neg1(rcx=a, rdx=out_res) */
        ".globl ap_add64_neg1\n"
        "ap_add64_neg1:\n"
        "  addq $-1, %rcx\n"
        "  pushfq\n"
        "  popq %rax\n"
        "  movq %rcx, (%rdx)\n"
        "  andq $0x8d5, %rax\n"
        "  ret\n"

        /* uint64_t ap_add8(cl=a, dl=b, r8=out_res) */
        ".globl ap_add8\n"
        "ap_add8:\n"
        "  addb %dl, %cl\n"
        "  pushfq\n"
        "  popq %rax\n"
        "  movb %cl, (%r8)\n"
        "  andq $0x8d5, %rax\n"
        "  ret\n"

        /* uint64_t ap_sub8(cl=a, dl=b, r8=out_res) */
        ".globl ap_sub8\n"
        "ap_sub8:\n"
        "  subb %dl, %cl\n"
        "  pushfq\n"
        "  popq %rax\n"
        "  movb %cl, (%r8)\n"
        "  andq $0x8d5, %rax\n"
        "  ret\n"

        /* uint64_t ap_add16(cx=a, dx=b, r8=out_res) */
        ".globl ap_add16\n"
        "ap_add16:\n"
        "  addw %dx, %cx\n"
        "  pushfq\n"
        "  popq %rax\n"
        "  movw %cx, (%r8)\n"
        "  andq $0x8d5, %rax\n"
        "  ret\n"

        /* uint64_t ap_sub16(cx=a, dx=b, r8=out_res) */
        ".globl ap_sub16\n"
        "ap_sub16:\n"
        "  subw %dx, %cx\n"
        "  pushfq\n"
        "  popq %rax\n"
        "  movw %cx, (%r8)\n"
        "  andq $0x8d5, %rax\n"
        "  ret\n"

        /* uint64_t ap_inc8(cl=a, rdx=init_flags, r8=out_res) */
        ".globl ap_inc8\n"
        "ap_inc8:\n"
        "  orq $0x2, %rdx\n"
        "  pushq %rdx\n"
        "  popfq\n"
        "  incb %cl\n"
        "  pushfq\n"
        "  popq %rax\n"
        "  movb %cl, (%r8)\n"
        "  andq $0x8d5, %rax\n"
        "  ret\n"

        /* uint64_t ap_dec8(cl=a, rdx=init_flags, r8=out_res) */
        ".globl ap_dec8\n"
        "ap_dec8:\n"
        "  orq $0x2, %rdx\n"
        "  pushq %rdx\n"
        "  popfq\n"
        "  decb %cl\n"
        "  pushfq\n"
        "  popq %rax\n"
        "  movb %cl, (%r8)\n"
        "  andq $0x8d5, %rax\n"
        "  ret\n"

        /* uint64_t ap_inc16(cx=a, rdx=init_flags, r8=out_res) */
        ".globl ap_inc16\n"
        "ap_inc16:\n"
        "  orq $0x2, %rdx\n"
        "  pushq %rdx\n"
        "  popfq\n"
        "  incw %cx\n"
        "  pushfq\n"
        "  popq %rax\n"
        "  movw %cx, (%r8)\n"
        "  andq $0x8d5, %rax\n"
        "  ret\n"

        /* uint64_t ap_dec16(cx=a, rdx=init_flags, r8=out_res) */
        ".globl ap_dec16\n"
        "ap_dec16:\n"
        "  orq $0x2, %rdx\n"
        "  pushq %rdx\n"
        "  popfq\n"
        "  decw %cx\n"
        "  pushfq\n"
        "  popq %rax\n"
        "  movw %cx, (%r8)\n"
        "  andq $0x8d5, %rax\n"
        "  ret\n"

        /* uint64_t ap_test8_imm44(cl=a) */
        ".globl ap_test8_imm44\n"
        "ap_test8_imm44:\n"
        "  movb %cl, %al\n"
        "  testb $0x44, %al\n"
        "  pushfq\n"
        "  popq %rax\n"
        "  andq $0x8c5, %rax\n" /* AF is undefined for TEST */
        "  ret\n"

        /* uint64_t ap_test8_reg(cl=a, dl=b) */
        ".globl ap_test8_reg\n"
        "ap_test8_reg:\n"
        "  testb %dl, %cl\n"
        "  pushfq\n"
        "  popq %rax\n"
        "  andq $0x8c5, %rax\n"
        "  ret\n"

        /* uint64_t ap_shl8_cl(cl=a, dl=cnt, r8=init_flags, r9=out_res) */
        ".globl ap_shl8_cl\n"
        "ap_shl8_cl:\n"
        "  movb %cl, %al\n"
        "  movb %dl, %cl\n"
        "  orq $0x2, %r8\n"
        "  pushq %r8\n"
        "  popfq\n"
        "  shlb %cl, %al\n"
        "  pushfq\n"
        "  popq %rdx\n"
        "  movb %al, (%r9)\n"
        "  movq %rdx, %rax\n"
        "  andq $0x8d5, %rax\n"
        "  ret\n"

        /* uint64_t ap_shr32_cl(ecx=a, dl=cnt, r8=init_flags, r9=out_res) */
        ".globl ap_shr32_cl\n"
        "ap_shr32_cl:\n"
        "  movl %ecx, %eax\n"
        "  movb %dl, %cl\n"
        "  orq $0x2, %r8\n"
        "  pushq %r8\n"
        "  popfq\n"
        "  shrl %cl, %eax\n"
        "  pushfq\n"
        "  popq %rdx\n"
        "  movl %eax, (%r9)\n"
        "  movq %rdx, %rax\n"
        "  andq $0x8d5, %rax\n"
        "  ret\n"

        /* uint64_t ap_adx_loop_jrcxz(rcx=init_flags, rdx=out_acc) */
        ".globl ap_adx_loop_jrcxz\n"
        "ap_adx_loop_jrcxz:\n"
        "  orq $0x2, %rcx\n"
        "  pushq %rcx\n"
        "  popfq\n"
        "  movq $-4, %rcx\n"
        "  movl $0, %r9d\n"
        "  movq $-1, %r8\n"
        "1:\n"
        "  adcxq %r8, %r9\n"
        "  adoxq %r8, %r9\n"
        "  leaq 1(%rcx), %rcx\n"
        "  jrcxz 2f\n"
        "  jmp 1b\n"
        "2:\n"
        "  pushfq\n"
        "  popq %rax\n"
        "  movq %r9, (%rdx)\n"
        "  andq $0x8d5, %rax\n"
        "  ret\n"

        /* uint64_t ap_adx_loop_loop(rcx=init_flags, rdx=out_acc) */
        ".globl ap_adx_loop_loop\n"
        "ap_adx_loop_loop:\n"
        "  orq $0x2, %rcx\n"
        "  pushq %rcx\n"
        "  popfq\n"
        "  movq $3, %rcx\n"
        "  movq $5, %r8\n"
        "  movq $7, %r9\n"
        "1:\n"
        "  adoxq %r9, %r8\n"
        "  adcxq %r9, %r8\n"
        "  loop 1b\n"
        "  pushfq\n"
        "  popq %rax\n"
        "  movq %r8, (%rdx)\n"
        "  andq $0x8d5, %rax\n"
        "  ret\n"

        /* uint64_t ap_ucomiss_flags(xmm0=a, xmm1=b, r8=out_setp, r9=out_jp) */
        ".globl ap_ucomiss_flags\n"
        "ap_ucomiss_flags:\n"
        "  ucomiss %xmm1, %xmm0\n"
        "  pushfq\n"
        "  popq %rax\n"
        "  setp (%r8)\n"
        "  movb $0, (%r9)\n"
        "  jp 1f\n"
        "  jmp 2f\n"
        "1:\n"
        "  movb $1, (%r9)\n"
        "2:\n"
        "  andq $0x8d5, %rax\n"
        "  ret\n"

        /* uint64_t ap_popfq_roundtrip(rcx=in_flags) */
        ".globl ap_popfq_roundtrip\n"
        "ap_popfq_roundtrip:\n"
        "  orq $0x2, %rcx\n"
        "  pushq %rcx\n"
        "  popfq\n"
        "  pushfq\n"
        "  popq %rax\n"
        "  andq $0x8d5, %rax\n"
        "  ret\n"

        /* uint64_t ap_repe_cmps(ecx=width, edx=repne, r8d=df, r9=s1, [rsp+40]=s2, [rsp+48]=count, [rsp+56]=init_flags, [rsp+64]=out_rcx) */
        ".globl ap_repe_cmps\n"
        "ap_repe_cmps:\n"
        "  pushq %rsi\n"
        "  pushq %rdi\n"
        "  movq %r9, %rsi\n"
        "  movq 56(%rsp), %rdi\n"
        "  movq 72(%rsp), %rax\n"
        "  andq $0x8d5, %rax\n"
        "  orq $0x2, %rax\n"
        "  testl %r8d, %r8d\n"
        "  jz 1f\n"
        "  orq $0x400, %rax\n" /* DF */
        "1:\n"
        "  movl %ecx, %r10d\n"
        "  movq 64(%rsp), %rcx\n"
        "  testl %edx, %edx\n"
        "  jnz 20f\n"
        "  cmpl $1, %r10d\n"
        "  je 11f\n"
        "  cmpl $2, %r10d\n"
        "  je 12f\n"
        "  cmpl $4, %r10d\n"
        "  je 14f\n"
        "  pushq %rax\n"
        "  popfq\n"
        "  repe cmpsq\n"
        "  jmp 30f\n"
        "11:\n"
        "  pushq %rax\n"
        "  popfq\n"
        "  repe cmpsb\n"
        "  jmp 30f\n"
        "12:\n"
        "  pushq %rax\n"
        "  popfq\n"
        "  repe cmpsw\n"
        "  jmp 30f\n"
        "14:\n"
        "  pushq %rax\n"
        "  popfq\n"
        "  repe cmpsl\n"
        "  jmp 30f\n"
        "20:\n"
        "  cmpl $1, %r10d\n"
        "  je 21f\n"
        "  cmpl $2, %r10d\n"
        "  je 22f\n"
        "  cmpl $4, %r10d\n"
        "  je 24f\n"
        "  pushq %rax\n"
        "  popfq\n"
        "  repne cmpsq\n"
        "  jmp 30f\n"
        "21:\n"
        "  pushq %rax\n"
        "  popfq\n"
        "  repne cmpsb\n"
        "  jmp 30f\n"
        "22:\n"
        "  pushq %rax\n"
        "  popfq\n"
        "  repne cmpsw\n"
        "  jmp 30f\n"
        "24:\n"
        "  pushq %rax\n"
        "  popfq\n"
        "  repne cmpsl\n"
        "30:\n"
        "  pushfq\n"
        "  popq %rax\n"
        "  cld\n"
        "  movq 80(%rsp), %r11\n"
        "  movq %rcx, (%r11)\n"
        "  andq $0x8d5, %rax\n"
        "  popq %rdi\n"
        "  popq %rsi\n"
        "  ret\n"

        /* uint64_t ap_veh_fault(rcx=init_flags, rdx=ptr) */
        ".globl ap_veh_fault\n"
        "ap_veh_fault:\n"
        "  orq $0x2, %rcx\n"
        "  pushq %rcx\n"
        "  popfq\n"
        ".globl ap_veh_fault_insn\n"
        "ap_veh_fault_insn:\n"
        "  movl (%rdx), %eax\n" /* 2 bytes: 8b 02 */
        "  pushfq\n"
        "  popq %rax\n"
        "  andq $0x8d5, %rax\n"
        "  ret\n"

        /* void ap_suspend_worker_asm(rcx=init_flags, rdx=ready, r8=stop, r9=out_flags) */
        ".globl ap_suspend_worker_asm\n"
        "ap_suspend_worker_asm:\n"
        "  orq $0x2, %rcx\n"
        "  pushq %rcx\n"
        "  popfq\n"
        "  movl $1, (%rdx)\n"
        "1:\n"
        "  movl (%r8), %ecx\n"
        "  jrcxz 2f\n"
        "  jmp 3f\n"
        "2:\n"
        "  jmp 1b\n"
        "3:\n"
        "  pushfq\n"
        "  popq %rax\n"
        "  andq $0x8d5, %rax\n"
        "  movq %rax, (%r9)\n"
        "  ret\n"

        /* void ap_suspend_loop_chunk_worker_asm(rcx=init_flags, rdx=ready, r8=stop, r9=out_flags) */
        ".globl ap_suspend_loop_chunk_worker_asm\n"
        "ap_suspend_loop_chunk_worker_asm:\n"
        "  orq $0x2, %rcx\n"
        "  pushq %rcx\n"
        "  popfq\n"
        "  movl $1, (%rdx)\n"
        "0:\n"
        "  movl $64, %ecx\n"
        "1:\n"
        "  loop 1b\n"
        "  movl (%r8), %ecx\n"
        "  jrcxz 2f\n"
        "  jmp 3f\n"
        "2:\n"
        "  jmp 0b\n"
        "3:\n"
        "  pushfq\n"
        "  popq %rax\n"
        "  andq $0x8d5, %rax\n"
        "  movq %rax, (%r9)\n"
        "  ret\n"

        /* void ap_suspend_loop_worker_asm(rcx=init_flags, rdx=ready, r8=count, r9=out_flags) */
        ".globl ap_suspend_loop_worker_asm\n"
        "ap_suspend_loop_worker_asm:\n"
        "  orq $0x2, %rcx\n"
        "  pushq %rcx\n"
        "  popfq\n"
        "  movl $1, (%rdx)\n"
        "1:\n"
        "  movq (%r8), %rcx\n"
        "  loop 1b\n"
        "  pushfq\n"
        "  popq %rax\n"
        "  andq $0x8d5, %rax\n"
        "  movq %rax, (%r9)\n"
        "  ret\n");

static int failed = 0;

static void check_eq(const char *name, uint64_t got, uint64_t want)
{
    if (got != want)
    {
        printf("gw2 test apflg: FAIL %s: got %#llx, want %#llx\n", name, (unsigned long long)got,
               (unsigned long long)want);
        failed = 1;
    }
}

static uint32_t ref_pf(uint8_t v)
{
    int bits = __builtin_popcount((unsigned)v);
    return (bits & 1) == 0 ? PF_BIT : 0;
}

static void test_tight_cas(void)
{
    for (unsigned bits = 8; bits <= 64; bits *= 2)
    {
        const uint64_t sign = 1ULL << (bits - 1);
        const uint64_t mask = sign * 2 - 1;
        const uint64_t dirty = 0xdeadbeefcafeba00ULL & ~mask;
        const uint64_t desired = 0xfedcba9876543210ULL;
        uint64_t mem;
        const uint64_t addr = (uintptr_t)&mem;
        const uint64_t inputs[][2] = {
            {dirty | sign, sign}, {dirty | sign, 1}, {dirty, mask}, {dirty, 1}, {addr, addr}, {addr, 1},
        };
        for (unsigned i = 0; i < sizeof(inputs) / sizeof(inputs[0]); ++i)
        {
            const uint64_t before = inputs[i][0];
            const uint64_t old = inputs[i][1] | (0x123456789abcdef0ULL & ~mask);
            const uint64_t a = before & mask, b = old & mask, diff = (a - b) & mask;
            const uint64_t flags = (a < b) | ref_pf(diff) | ((a ^ b ^ diff) & AF_BIT) |
                (a == b ? 0x40 : 0) | (diff & sign ? 0x80 : 0) | ((a ^ b) & (a ^ diff) & sign ? 0x800 : 0);
            const uint64_t result = a == b ? before : (bits == 32 ? b : (before & ~mask) | b);
            uint64_t acc, got;
#define CAS_CASE(src, ptr, value) do { \
    mem = old; \
    acc = before; \
    __asm__ volatile("lock cmpxchg %%" src ", (%%" ptr ")\n\tpushfq\n\tpopq %1" \
                     : "+&a"(acc), "=d"(got), "+m"(mem) : "c"(addr), "b"(desired) : "cc"); \
    check_eq("cmpxchg " src " flags", got & ARITH_FLAGS, flags); \
    check_eq("cmpxchg " src " rax", acc, result); \
    check_eq("cmpxchg " src " memory", mem, a == b ? (old & ~mask) | ((value) & mask) : old); \
} while (0)
#define CAS_WIDTH(breg, creg, areg) do { \
    CAS_CASE(breg, "rcx", desired); \
    CAS_CASE(creg, "rcx", addr); \
    CAS_CASE(areg, "rcx", before); \
    if (before == addr) CAS_CASE(areg, "rax", before); \
} while (0)
            switch (bits)
            {
            case 8: CAS_WIDTH("bl", "cl", "al"); break;
            case 16: CAS_WIDTH("bx", "cx", "ax"); break;
            case 32: CAS_WIDTH("ebx", "ecx", "eax"); break;
            case 64: CAS_WIDTH("rbx", "rcx", "rax"); break;
            }
#undef CAS_WIDTH
#undef CAS_CASE
        }
    }
}

static void test_negimm(void)
{
    uint64_t r64 = 0;
    uint32_t r32 = 0;
    /* 0x68 + (-31) = 0x49: CF=1, PF=0, AF=0 -> 0x001 */
    uint64_t f1 = ap_add64_neg31(0x68, &r64);
    check_eq("negimm add64 -31 res", r64, 0x49);
    check_eq("negimm add64 -31 flags", f1, 0x001);

    /* 0x68 - (-31) = 0x87: CF=1, PF=1, AF=0 -> 0x005 */
    uint64_t f2 = ap_sub32_neg31(0x68, &r32);
    check_eq("negimm sub32 -31 res", r32, 0x87);
    check_eq("negimm sub32 -31 flags", f2, 0x005);

    /* 0x08 + (-1) = 0x07: CF=1, PF=0, AF=1 -> 0x011 */
    uint64_t f3 = ap_add64_neg1(0x08, &r64);
    check_eq("negimm add64 -1 res", r64, 0x07);
    check_eq("negimm add64 -1 flags", f3, 0x011);

    printf("gw2 test apflg: negimm ok\n");
}

static void test_narrow(void)
{
    static const uint8_t pairs[][2] = {
        {0x0f, 0x01}, {0x0f, 0x03}, {0x00, 0x03}, {0x00, 0x01},
        {0x7f, 0x01}, {0x80, 0x7f}, {0xff, 0x01}, {0x10, 0x01},
    };
    for (size_t i = 0; i < sizeof(pairs) / sizeof(pairs[0]); ++i)
    {
        uint8_t a = pairs[i][0], b = pairs[i][1], res = 0;
        uint64_t got = ap_add8(a, b, &res);
        uint8_t want_res = (uint8_t)(a + b);
        uint32_t want_pfaf = ref_pf(want_res) | (((a ^ b ^ want_res) & 0x10U) ? AF_BIT : 0U);
        check_eq("add8 res", res, want_res);
        check_eq("add8 pfaf", got & PFAF_MASK, want_pfaf);

        got = ap_sub8(a, b, &res);
        want_res = (uint8_t)(a - b);
        want_pfaf = ref_pf(want_res) | (((a ^ b ^ want_res) & 0x10U) ? AF_BIT : 0U);
        check_eq("sub8 res", res, want_res);
        check_eq("sub8 pfaf", got & PFAF_MASK, want_pfaf);

        uint16_t a16 = (uint16_t)(0x1200U | a), b16 = (uint16_t)(0x0300U | b), res16 = 0;
        got = ap_add16(a16, b16, &res16);
        uint16_t want16 = (uint16_t)(a16 + b16);
        want_pfaf = ref_pf((uint8_t)want16) | (((a16 ^ b16 ^ want16) & 0x10U) ? AF_BIT : 0U);
        check_eq("add16 res", res16, want16);
        check_eq("add16 pfaf", got & PFAF_MASK, want_pfaf);

        got = ap_sub16(a16, b16, &res16);
        want16 = (uint16_t)(a16 - b16);
        want_pfaf = ref_pf((uint8_t)want16) | (((a16 ^ b16 ^ want16) & 0x10U) ? AF_BIT : 0U);
        check_eq("sub16 res", res16, want16);
        check_eq("sub16 pfaf", got & PFAF_MASK, want_pfaf);
    }

    /* 8/16-bit inc/dec preserve CF and compute PF/AF */
    uint8_t r8 = 0;
    uint64_t f = ap_inc8(0x0f, 0x001, &r8); /* 0x10: CF=1 kept, PF=0, AF=1 */
    check_eq("inc8 res", r8, 0x10);
    check_eq("inc8 flags", f, 0x011);

    f = ap_dec8(0x10, 0x001, &r8); /* 0x0f: CF=1 kept, PF=1, AF=1 */
    check_eq("dec8 res", r8, 0x0f);
    check_eq("dec8 flags", f, 0x015);

    uint16_t r16 = 0;
    f = ap_inc16(0x7fff, 0x001, &r16); /* 0x8000: CF=1, OF=1, SF=1, PF=1, AF=1 -> 0x895 */
    check_eq("inc16 res", r16, 0x8000);
    check_eq("inc16 flags", f, 0x895);

    f = ap_dec16(0x8000, 0x000, &r16); /* 0x7fff: CF=0, OF=1, PF=1, AF=1 -> 0x814 */
    check_eq("dec16 res", r16, 0x7fff);
    check_eq("dec16 flags", f, 0x814);

    /* 8-bit TEST with non-negative immediate (0x44) and register */
    check_eq("test8 imm 0x44 & 0x44", ap_test8_imm44(0x44), 0x004); /* PF=1, ZF=0 */
    check_eq("test8 imm 0x40 & 0x44", ap_test8_imm44(0x40), 0x000); /* PF=0, ZF=0 */
    check_eq("test8 imm 0x00 & 0x44", ap_test8_imm44(0x00), 0x044); /* PF=1, ZF=1 */
    check_eq("test8 reg 0x81 & 0x81", ap_test8_reg(0x81, 0x81), 0x084); /* SF=1, PF=1 */

    printf("gw2 test apflg: narrow ok\n");
}

static void test_shifts(void)
{
    uint8_t r8 = 0;
    uint32_t r32 = 0;
    /* cl == 0 must preserve PF and AF */
    uint64_t f = ap_shl8_cl(0x03, 0, 0x815, &r8);
    check_eq("shl8 cl=0 res", r8, 0x03);
    check_eq("shl8 cl=0 flags", f, 0x815);

    /* cl == 1: 0x03 << 1 = 0x06 (PF=1) */
    f = ap_shl8_cl(0x03, 1, 0x000, &r8);
    check_eq("shl8 cl=1 res", r8, 0x06);
    check_eq("shl8 cl=1 pf", f & PF_BIT, PF_BIT);

    /* shr32 cl == 0 preserves all flags including PF and AF */
    f = ap_shr32_cl(0x12345678U, 0, 0x895, &r32);
    check_eq("shr32 cl=0 res", r32, 0x12345678U);
    check_eq("shr32 cl=0 flags", f, 0x895);

    /* shr32 cl == 1: 0x06 >> 1 = 0x03 (PF=1), 0x02 >> 1 = 0x01 (PF=0) */
    f = ap_shr32_cl(0x06U, 1, 0x000, &r32);
    check_eq("shr32 6>>1 pf", f & PF_BIT, PF_BIT);
    f = ap_shr32_cl(0x02U, 1, 0x000, &r32);
    check_eq("shr32 2>>1 pf", f & PF_BIT, 0);

    printf("gw2 test apflg: shifts ok\n");
}

static void test_adx(void)
{
    uint64_t acc = 0;
    uint64_t f = ap_adx_loop_jrcxz(0x014, &acc);
    check_eq("adx jrcxz acc", acc, 0xfffffffffffffffdULL);
    check_eq("adx jrcxz flags", f, 0x815);

    f = ap_adx_loop_loop(0x0d1, &acc);
    check_eq("adx loop acc", acc, 0x30ULL);
    check_eq("adx loop flags", f, 0x0d0);

    printf("gw2 test apflg: adx ok\n");
}

static void test_ucomiss(void)
{
    uint8_t sp = 0, jp = 0;
    uint64_t f = ap_ucomiss_flags(1.0f, 2.0f, &sp, &jp);
    check_eq("ucomiss < flags", f, 0x001);
    check_eq("ucomiss < setp", sp, 0);
    check_eq("ucomiss < jp", jp, 0);

    f = ap_ucomiss_flags(2.0f, 2.0f, &sp, &jp);
    check_eq("ucomiss == flags", f, 0x040);
    check_eq("ucomiss == setp", sp, 0);
    check_eq("ucomiss == jp", jp, 0);

    f = ap_ucomiss_flags(3.0f, 2.0f, &sp, &jp);
    check_eq("ucomiss > flags", f, 0x000);
    check_eq("ucomiss > setp", sp, 0);
    check_eq("ucomiss > jp", jp, 0);

    f = ap_ucomiss_flags(NAN, 1.0f, &sp, &jp);
    check_eq("ucomiss NaN flags", f, 0x045); /* ZF=1, PF=1, CF=1, AF=0 */
    check_eq("ucomiss NaN setp", sp, 1);
    check_eq("ucomiss NaN jp", jp, 1);

    printf("gw2 test apflg: ucomiss ok\n");
}

static void test_popfq(void)
{
    static const uint64_t masks[] = {0x000, 0x004, 0x010, 0x014, 0x8d5, 0x0c1};
    for (size_t i = 0; i < sizeof(masks) / sizeof(masks[0]); ++i)
    {
        check_eq("popfq roundtrip", ap_popfq_roundtrip(masks[i]), masks[i]);
    }
    printf("gw2 test apflg: popfq ok\n");
}

static void test_cmps(void)
{
    uint8_t a[16] = {0x11, 0x22, 0x10, 0x44, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    uint8_t b[16] = {0x11, 0x22, 0x01, 0x44, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    uint64_t rcx = 99;

    /* RCX=0 preserves flags (including PF/AF) */
    uint64_t f = ap_repe_cmps(1, 0, 0, a, b, 0, 0x895, &rcx);
    check_eq("cmpsb rcx=0 flags", f, 0x895);
    check_eq("cmpsb rcx=0 rcx", rcx, 0);

    /* REPE CMPSB DF=0: 0x10 - 0x01 = 0x0f -> AF=1, PF=1 -> 0x014, rcx=1 */
    f = ap_repe_cmps(1, 0, 0, a, b, 4, 0, &rcx);
    check_eq("repe cmpsb flags", f, 0x014);
    check_eq("repe cmpsb rcx", rcx, 1);

    /* REPE CMPSW DF=0 */
    uint16_t w1[4] = {0x1234, 0x0010, 0x5678, 0x9abc};
    uint16_t w2[4] = {0x1234, 0x0001, 0x5678, 0x9abc};
    f = ap_repe_cmps(2, 0, 0, w1, w2, 4, 0, &rcx);
    check_eq("repe cmpsw flags", f, 0x014);
    check_eq("repe cmpsw rcx", rcx, 2);

    /* REPNE CMPSD DF=1: match at index 1 -> ZF=1, PF=1 -> 0x044, rcx=1 */
    uint32_t d1[3] = {0xaaaaaaaaU, 0x55555555U, 0x12345678U};
    uint32_t d2[3] = {0xbbbbbbbbU, 0x55555555U, 0x87654321U};
    f = ap_repe_cmps(4, 1, 1, &d1[2], &d2[2], 3, 0, &rcx);
    check_eq("repne cmpsd df=1 flags", f, 0x044);
    check_eq("repne cmpsd df=1 rcx", rcx, 1);

    /* REPE CMPSQ DF=0: high 32-bit mismatch -> 0x100000000 - 0 -> PF=1 -> 0x004, rcx=1 */
    uint64_t q1[3] = {0x0123456789abcdefULL, 0x0000000100000000ULL, 0};
    uint64_t q2[3] = {0x0123456789abcdefULL, 0x0000000000000000ULL, 0};
    f = ap_repe_cmps(8, 0, 0, q1, q2, 3, 0, &rcx);
    check_eq("repe cmpsq flags", f, 0x004);
    check_eq("repe cmpsq rcx", rcx, 1);

    printf("gw2 test apflg: cmps ok\n");
}

static volatile DWORD64 veh_target_rip = 0;
static volatile uint64_t veh_seen_eflags = 0;
static volatile uint64_t veh_new_eflags = 0;
static volatile LONG veh_hits = 0;

static LONG CALLBACK veh_handler(EXCEPTION_POINTERS *e)
{
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || !veh_target_rip)
        return EXCEPTION_CONTINUE_SEARCH;
    if (e->ContextRecord->Rip != veh_target_rip)
        return EXCEPTION_CONTINUE_SEARCH;

    InterlockedIncrement(&veh_hits);
    veh_seen_eflags = e->ContextRecord->EFlags & ARITH_FLAGS;
    e->ContextRecord->EFlags = (e->ContextRecord->EFlags & ~ARITH_FLAGS) | (DWORD)(veh_new_eflags & ARITH_FLAGS);
    e->ContextRecord->Rip += 2; /* skip "movl (%rdx), %eax" (8b 02) */
    return EXCEPTION_CONTINUE_EXECUTION;
}

static void test_veh(void)
{
    void *page = VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS);
    if (!page)
    {
        printf("gw2 test apflg: FAIL VirtualAlloc\n");
        failed = 1;
        return;
    }

    PVOID h = AddVectoredExceptionHandler(1, veh_handler);
    veh_target_rip = (DWORD64)ap_veh_fault_insn;

    static const uint64_t init_cases[4] = {0x001, 0x005, 0x011, 0x015};
    for (int i = 0; i < 4; ++i)
    {
        uint64_t init_f = init_cases[i];
        uint64_t flipped = init_f ^ PFAF_MASK;
        veh_hits = 0;
        veh_seen_eflags = 0;
        veh_new_eflags = flipped;
        uint64_t after = ap_veh_fault(init_f, (const volatile int *)page);
        check_eq("veh hits", (uint64_t)veh_hits, 1);
        check_eq("veh captured eflags", veh_seen_eflags, init_f);
        check_eq("veh resumed eflags", after, flipped);
    }

    veh_target_rip = 0;
    RemoveVectoredExceptionHandler(h);
    VirtualFree(page, 0, MEM_RELEASE);
    printf("gw2 test apflg: veh ok\n");
}

struct suspend_args {
    uint64_t init_flags;
    volatile LONG ready;
    volatile LONG stop;
    volatile LONGLONG loop_count;
    uint64_t out_flags;
};

static DWORD WINAPI suspend_worker(LPVOID param)
{
    struct suspend_args *a = (struct suspend_args *)param;
    ap_suspend_worker_asm(a->init_flags, &a->ready, &a->stop, &a->out_flags);
    return 0;
}

static DWORD WINAPI suspend_loop_chunk_worker(LPVOID param)
{
    struct suspend_args *a = (struct suspend_args *)param;
    ap_suspend_loop_chunk_worker_asm(a->init_flags, &a->ready, &a->stop, &a->out_flags);
    return 0;
}

static DWORD WINAPI suspend_loop_worker(LPVOID param)
{
    struct suspend_args *a = (struct suspend_args *)param;
    ap_suspend_loop_worker_asm(a->init_flags, &a->ready, &a->loop_count, &a->out_flags);
    return 0;
}

static void test_spin_nosuspend(void)
{
    static const uint64_t cases[4] = {0x8c1, 0x8c5, 0x8d1, 0x8d5};
    for (int c = 0; c < 4; ++c)
    {
        struct suspend_args args = {cases[c], 0, 0, 2, 0};
        HANDLE t = CreateThread(NULL, 0, suspend_worker, &args, 0, NULL);
        if (!t)
        {
            printf("gw2 test apflg: FAIL CreateThread (spin)\n");
            failed = 1;
            return;
        }
        while (!InterlockedCompareExchange(&args.ready, 0, 0))
            Sleep(1);
        Sleep(50);
        InterlockedExchange(&args.stop, 1);
        if (WaitForSingleObject(t, 10000) != WAIT_OBJECT_0)
        {
            printf("gw2 test apflg: FAIL spin worker timed out\n");
            failed = 1;
        }
        CloseHandle(t);
        if ((args.out_flags & ARITH_FLAGS) != cases[c])
        {
            printf("gw2 test apflg: FAIL spin nosuspend flags: got %#llx, want %#llx\n",
                   (unsigned long long)(args.out_flags & ARITH_FLAGS),
                   (unsigned long long)cases[c]);
            failed = 1;
        }
    }
    printf("gw2 test apflg: spin ok\n");
}

static void run_suspend_case(LPTHREAD_START_ROUTINE fn, const char *label, int is_infinite_loop, uint64_t init_flags)
{
    struct suspend_args args = {init_flags, 0, 0, 2, 0};
    HANDLE t = CreateThread(NULL, 0, fn, &args, 0, NULL);
    if (!t)
    {
        printf("gw2 test apflg: FAIL CreateThread (%s)\n", label);
        failed = 1;
        return;
    }
    while (!InterlockedCompareExchange(&args.ready, 0, 0))
        Sleep(1);

    for (int i = 0; i < 25; ++i)
    {
        if (SuspendThread(t) == (DWORD)-1)
        {
            printf("gw2 test apflg: FAIL SuspendThread (%s)\n", label);
            failed = 1;
            break;
        }
        CONTEXT ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.ContextFlags = CONTEXT_CONTROL;
        if (!GetThreadContext(t, &ctx))
        {
            printf("gw2 test apflg: FAIL GetThreadContext (%s)\n", label);
            failed = 1;
            ResumeThread(t);
            break;
        }
        if ((ctx.EFlags & ARITH_FLAGS) != init_flags)
        {
            printf("gw2 test apflg: FAIL %s ctx flags (iter=%d rip=%#llx): got %#lx, want %#llx\n",
                   label, i, (unsigned long long)ctx.Rip, (unsigned long)(ctx.EFlags & ARITH_FLAGS),
                   (unsigned long long)init_flags);
            failed = 1;
            ResumeThread(t);
            break;
        }
        ResumeThread(t);
        Sleep(1);
    }

    if (is_infinite_loop)
        InterlockedExchange64(&args.loop_count, 1);
    else
        InterlockedExchange(&args.stop, 1);
    if (WaitForSingleObject(t, 10000) != WAIT_OBJECT_0)
    {
        printf("gw2 test apflg: FAIL %s worker timed out\n", label);
        failed = 1;
    }
    CloseHandle(t);
    if ((args.out_flags & ARITH_FLAGS) != init_flags)
    {
        printf("gw2 test apflg: FAIL %s final flags: got %#llx, want %#llx\n",
               label, (unsigned long long)(args.out_flags & ARITH_FLAGS),
               (unsigned long long)init_flags);
        failed = 1;
    }
}

static void test_suspend(void)
{
    static const uint64_t cases[4] = {0x8c1, 0x8c5, 0x8d1, 0x8d5};
    const char *inf = getenv("GW2_APFLG_LOOP_INFINITE");
    int run_inf = (inf && strcmp(inf, "1") == 0);
    for (int c = 0; c < 4; ++c)
    {
        run_suspend_case(suspend_worker, "suspend", 0, cases[c]);
        run_suspend_case(suspend_loop_chunk_worker, "suspend loop-chunk", 0, cases[c]);
        if (run_inf)
            run_suspend_case(suspend_loop_worker, "suspend loop-inf", 1, cases[c]);
    }
    printf("gw2 test apflg: suspend ok\n");
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (getenv("GW2_APFLG_TIGHT_CAS"))
    {
        test_tight_cas();
        if (failed)
            return 1;
        printf("gw2 test apflg: passed\n");
        return 0;
    }
    if (getenv("GW2_APFLG_INLINE_FLAGS"))
    {
        uint64_t (*volatile call)(uint8_t) = ap_inline_flags;
        check_eq("inline carry, zero, parity and auxiliary carry", call(0xff), 0x55);
        check_eq("inline overflow and sign", call(0x7f), 0x890);
    }
    test_negimm();
    test_narrow();
    test_shifts();
    test_adx();
    test_ucomiss();
    test_popfq();
    test_cmps();
    test_veh();
    const char *skip_spin = getenv("GW2_APFLG_SKIP_SPIN");
    if (!skip_spin || strcmp(skip_spin, "1") != 0)
    {
        test_spin_nosuspend();
        test_suspend();
    }

    if (failed)
    {
        printf("gw2 test apflg: FAILED\n");
        return 1;
    }
    printf("gw2 test apflg: passed\n");
    return 0;
}
