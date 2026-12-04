/* gw2 (jdrly/gw2-on-mac#454): single-bit test + jz/jnz (8/16/32/64-bit) and constant-bit
 * bt/btc + jc/jnc folded into tbz/tbnz under FEX_BITTESTFOLD, plus live-flag preservation,
 * late register overwrites, and non-power-of-two negative cases.
 * A Win64 x86_64 program, built with llvm-mingw.
 *
 * Each folding function tests a bit, branches, and on both exits loads from the pointer in %rdx
 * then kills every flag with xor before returning (1 on fall-through, 2 on taken), so flags are
 * dead on both exits and FEX may fold. Each runs with a readable pointer and three times with a
 * pointer into a no-access page, verifying that ExceptionAddress and ContextRecord->Rip name the
 * load on the exit x86 takes.
 *
 * Live-flag functions read SF, PF, OF, CF or ZF after the branch and verify the exact x86 flag
 * value, ensuring FEX does not fold away flag generation while another flag is live.
 *
 * Prints a line per group and ends with "gw2 test bittestfold: passed". */
#include <stdint.h>
#include <stdio.h>
#include <windows.h>

typedef int (*bit_fn)(uint64_t value, const volatile int *p, uint64_t unused, uint64_t late);
typedef int (*flag_fn)(uint64_t value);

/* Every exit's first instruction is "movl (%rdx), %eax" (2 bytes: 8b 02). */
#define BIT_FN(name, test_op, jump)        \
    ".globl bt_" name "\n"                 \
    "bt_" name ":\n"                       \
    "  " test_op "\n"                      \
    "  " jump " 1f\n"                      \
    ".globl bt_" name "_fall\n"            \
    "bt_" name "_fall:\n"                  \
    "  movl (%rdx), %eax\n"                \
    "  xorl %eax, %eax\n"                  \
    "  incl %eax\n"                        \
    "  ret\n"                              \
    "1:\n"                                 \
    ".globl bt_" name "_taken\n"           \
    "bt_" name "_taken:\n"                 \
    "  movl (%rdx), %eax\n"                \
    "  xorl %eax, %eax\n"                  \
    "  addl $2, %eax\n"                    \
    "  ret\n"

__asm__(".text\n"
        BIT_FN("t8_lo", "testb $0x01, %cl", "jz")
        BIT_FN("t8_hi", "testb $0x80, %cl", "jnz")
        BIT_FN("t8_ch", "testb $0x80, %ch", "jz")
        BIT_FN("t16_lo", "testw $0x4000, %cx", "jz")
        BIT_FN("t16_hi", "testw $0x8000, %cx", "jnz")
        BIT_FN("t32_4", "testl $0x10, %ecx", "jz")
        BIT_FN("t32_31", "testl $0x80000000, %ecx", "jnz")
        BIT_FN("t64_30", "testq $0x40000000, %rcx", "jz")
        BIT_FN("bt32_5", "btl $5, %ecx", "jc")
        BIT_FN("bt64_45", "btq $45, %rcx", "jnc")
        BIT_FN("bt64_63", "btq $63, %rcx", "jc")
        BIT_FN("btc64_33", "btcq $33, %rcx", "jc")
        BIT_FN("late_test", "testl $0x10, %ecx\n  movl %r9d, %ecx", "jz")
        BIT_FN("late_bt", "btl $5, %ecx\n  movl %r9d, %ecx", "jc")
        BIT_FN("neg_pow2", "testl $0x03, %ecx", "jz")
        BIT_FN("neg_sext", "testq $0xffffffff80000000, %rcx", "jz")

        /* Live-flag preservation: return (branch_taken << 4) | flag_bits */
        ".globl bt_live_sf\n"
        "bt_live_sf:\n"
        "  movl $0x80000000, %eax\n"
        "  testl %eax, %eax\n" /* SF=1 before the bit test */
        "  testl $0x80000000, %ecx\n"
        "  jz 1f\n"
        "  sets %al\n"
        "  movzbl %al, %eax\n"
        "  ret\n"
        "1:\n"
        "  sets %al\n"
        "  movzbl %al, %eax\n"
        "  orl $0x10, %eax\n"
        "  ret\n"

        ".globl bt_live_pf\n"
        "bt_live_pf:\n"
        "  testl $0x10, %ecx\n"
        "  jz 1f\n"
        "  setp %al\n"
        "  movzbl %al, %eax\n"
        "  ret\n"
        "1:\n"
        "  setp %al\n"
        "  movzbl %al, %eax\n"
        "  orl $0x10, %eax\n"
        "  ret\n"

        ".globl bt_live_ofcf\n"
        "bt_live_ofcf:\n"
        "  movl $0x7fffffff, %eax\n"
        "  addl $1, %eax\n" /* OF=1 */
        "  stc\n"           /* CF=1 */
        "  testl $0x10, %ecx\n"
        "  jz 1f\n"
        "  seto %al\n"
        "  setc %dl\n"
        "  shlb $1, %dl\n"
        "  orb %dl, %al\n"
        "  movzbl %al, %eax\n"
        "  ret\n"
        "1:\n"
        "  seto %al\n"
        "  setc %dl\n"
        "  shlb $1, %dl\n"
        "  orb %dl, %al\n"
        "  movzbl %al, %eax\n"
        "  orl $0x10, %eax\n"
        "  ret\n"

        ".globl bt_live_zf_bt\n"
        "bt_live_zf_bt:\n"
        "  xorl %eax, %eax\n" /* ZF=1 */
        "  btl $5, %ecx\n"
        "  jc 1f\n"
        "  setz %al\n"
        "  movzbl %al, %eax\n"
        "  ret\n"
        "1:\n"
        "  setz %al\n"
        "  movzbl %al, %eax\n"
        "  orl $0x10, %eax\n"
        "  ret\n");

#define DECLARE(name)                                                       \
    int bt_##name(uint64_t, const volatile int *, uint64_t, uint64_t);      \
    extern const unsigned char bt_##name##_fall[], bt_##name##_taken[];

DECLARE(t8_lo)
DECLARE(t8_hi)
DECLARE(t8_ch)
DECLARE(t16_lo)
DECLARE(t16_hi)
DECLARE(t32_4)
DECLARE(t32_31)
DECLARE(t64_30)
DECLARE(bt32_5)
DECLARE(bt64_45)
DECLARE(bt64_63)
DECLARE(btc64_33)
DECLARE(late_test)
DECLARE(late_bt)
DECLARE(neg_pow2)
DECLARE(neg_sext)

int bt_live_sf(uint64_t);
int bt_live_pf(uint64_t);
int bt_live_ofcf(uint64_t);
int bt_live_zf_bt(uint64_t);

static volatile DWORD64 expected_rip;
static volatile LONG faults, wrong_faults;
static volatile DWORD64 wrong_address, wrong_rip;
static volatile int *nowhere;

static LONG CALLBACK on_fault(EXCEPTION_POINTERS *e)
{
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || !expected_rip)
        return EXCEPTION_CONTINUE_SEARCH;
    if (e->ExceptionRecord->NumberParameters < 2 || e->ExceptionRecord->ExceptionInformation[0] != 0 ||
        e->ExceptionRecord->ExceptionInformation[1] != (ULONG_PTR)nowhere)
        return EXCEPTION_CONTINUE_SEARCH;
    DWORD64 address = (DWORD64)e->ExceptionRecord->ExceptionAddress, rip = e->ContextRecord->Rip;
    InterlockedIncrement(&faults);
    if (address != expected_rip || rip != expected_rip)
    {
        InterlockedIncrement(&wrong_faults);
        wrong_address = address;
        wrong_rip = rip;
    }
    e->ContextRecord->Rip = expected_rip + 2;
    return EXCEPTION_CONTINUE_EXECUTION;
}

static int failed;
static volatile int readable = 7;

static void check_one(const char *name, const char *input, bit_fn fn, uint64_t value, uint64_t late,
                      const unsigned char *fall, const unsigned char *taken, int want)
{
    int got = fn(value, &readable, 0, late);
    if (got != want)
    {
        printf("gw2 test bittestfold: %s %s FAILED: returned %d, wanted %d\n", name, input, got, want);
        failed = 1;
        return;
    }
    const unsigned char *load = want == 2 ? taken : fall;
    for (int round = 1; round <= 3; round++)
    {
        faults = wrong_faults = 0;
        expected_rip = (DWORD64)load;
        got = fn(value, nowhere, 0, late);
        expected_rip = 0;
        if (faults != 1 || wrong_faults || got != want)
        {
            printf("gw2 test bittestfold: %s %s round %d FAILED: %ld faults, %ld wrong (address %p, rip %p, wanted %p), "
                   "returned %d, wanted %d\n",
                   name, input, round, faults, wrong_faults, (void *)wrong_address, (void *)wrong_rip,
                   (const void *)load, got, want);
            failed = 1;
            return;
        }
    }
}

static void check_pair(const char *name, bit_fn fn, const unsigned char *fall, const unsigned char *taken,
                       uint64_t clear_val, uint64_t set_val, int taken_when_set)
{
    int before = failed;
    check_one(name, "clear", fn, clear_val, 0, fall, taken, taken_when_set ? 1 : 2);
    check_one(name, "set", fn, set_val, 0, fall, taken, taken_when_set ? 2 : 1);
    if (failed == before)
        printf("gw2 test bittestfold: %s took both exits and faulted at their loads\n", name);
}

static void check_flag(const char *name, flag_fn fn, uint64_t value, int want)
{
    int got = fn(value);
    if (got != want)
    {
        printf("gw2 test bittestfold: %s(0x%llx) FAILED: got 0x%x, wanted 0x%x\n", name, (unsigned long long)value, got,
               want);
        failed = 1;
    }
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);

    nowhere = VirtualAlloc(NULL, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_NOACCESS);
    if (!nowhere)
    {
        printf("gw2 test bittestfold: no no-access page (error %lu)\n", GetLastError());
        return 1;
    }
    if (!AddVectoredExceptionHandler(1, on_fault))
    {
        printf("gw2 test bittestfold: no vectored handler\n");
        return 1;
    }

    check_pair("t8_lo", bt_t8_lo, bt_t8_lo_fall, bt_t8_lo_taken, ~1ULL, 0xffffffffffffff01ULL, 0);
    check_pair("t8_hi", bt_t8_hi, bt_t8_hi_fall, bt_t8_hi_taken, ~0x80ULL, 0xffffffffffffff80ULL, 1);
    check_pair("t8_ch", bt_t8_ch, bt_t8_ch_fall, bt_t8_ch_taken, ~0x8000ULL, 0x8000ULL, 0);
    check_pair("t16_lo", bt_t16_lo, bt_t16_lo_fall, bt_t16_lo_taken, ~0x4000ULL, 0xffffffffffff4000ULL, 0);
    check_pair("t16_hi", bt_t16_hi, bt_t16_hi_fall, bt_t16_hi_taken, ~0x8000ULL, 0xffffffffffff8000ULL, 1);
    check_pair("t32_4", bt_t32_4, bt_t32_4_fall, bt_t32_4_taken, ~0x10ULL, 0xffffffff00000010ULL, 0);
    check_pair("t32_31", bt_t32_31, bt_t32_31_fall, bt_t32_31_taken, ~0x80000000ULL, 0xffffffff80000000ULL, 1);
    check_pair("t64_30", bt_t64_30, bt_t64_30_fall, bt_t64_30_taken, ~0x40000000ULL, 0x40000000ULL, 0);
    check_pair("bt32_5", bt_bt32_5, bt_bt32_5_fall, bt_bt32_5_taken, ~(1ULL << 5), 0xffffffff00000020ULL, 1);
    check_pair("bt64_45", bt_bt64_45, bt_bt64_45_fall, bt_bt64_45_taken, ~(1ULL << 45), 1ULL << 45, 0);
    check_pair("bt64_63", bt_bt64_63, bt_bt64_63_fall, bt_bt64_63_taken, ~(1ULL << 63), 1ULL << 63, 1);
    check_pair("btc64_33", bt_btc64_33, bt_btc64_33_fall, bt_btc64_33_taken, ~(1ULL << 33), 1ULL << 33, 1);

    /* Late overwrites: branch must see the register value from before the mov */
    int before = failed;
    check_one("late_test", "0 then 0x10", bt_late_test, 0, 0x10, bt_late_test_fall, bt_late_test_taken, 2);
    check_one("late_test", "0x10 then 0", bt_late_test, 0x10, 0, bt_late_test_fall, bt_late_test_taken, 1);
    check_one("late_bt", "0 then 0x20", bt_late_bt, 0, 0x20, bt_late_bt_fall, bt_late_bt_taken, 1);
    check_one("late_bt", "0x20 then 0", bt_late_bt, 0x20, 0, bt_late_bt_fall, bt_late_bt_taken, 2);
    if (failed == before)
        printf("gw2 test bittestfold: late overwrites went by the pre-mov register\n");

    /* Negative cases: non-power-of-two and 64-bit sign-extended 0x80000000 */
    before = failed;
    check_one("neg_pow2", "0x02", bt_neg_pow2, 0x02, 0, bt_neg_pow2_fall, bt_neg_pow2_taken, 1);
    check_one("neg_pow2", "0x04", bt_neg_pow2, 0x04, 0, bt_neg_pow2_fall, bt_neg_pow2_taken, 2);
    check_one("neg_sext", "1<<40", bt_neg_sext, 1ULL << 40, 0, bt_neg_sext_fall, bt_neg_sext_taken, 1);
    check_one("neg_sext", "1<<30", bt_neg_sext, 1ULL << 30, 0, bt_neg_sext_fall, bt_neg_sext_taken, 2);
    if (failed == before)
        printf("gw2 test bittestfold: negative cases stayed exact\n");

    /* Live-flag preservation */
    before = failed;
    check_flag("live_sf", bt_live_sf, 0x80000000ULL, 0x01); /* fall-through, SF=1 */
    check_flag("live_sf", bt_live_sf, 0x00000000ULL, 0x10); /* taken (jz), SF=0 */
    check_flag("live_pf", bt_live_pf, 0x10ULL, 0x00);       /* fall-through, popcount(0x10)=1 -> PF=0 */
    check_flag("live_pf", bt_live_pf, 0x00ULL, 0x11);       /* taken (jz), popcount(0)=0 -> PF=1 */
    check_flag("live_ofcf", bt_live_ofcf, 0x10ULL, 0x00);   /* fall-through, OF=0 CF=0 */
    check_flag("live_ofcf", bt_live_ofcf, 0x00ULL, 0x10);   /* taken (jz), OF=0 CF=0 */
    check_flag("live_zf_bt", bt_live_zf_bt, 0x20ULL, 0x11); /* taken (jc), ZF=1 preserved */
    check_flag("live_zf_bt", bt_live_zf_bt, 0x00ULL, 0x01); /* fall-through, ZF=1 preserved */
    if (failed == before)
        printf("gw2 test bittestfold: live SF, PF, OF, CF and ZF preserved\n");

    if (failed)
        return 1;
    printf("gw2 test bittestfold: passed\n");
    return 0;
}
