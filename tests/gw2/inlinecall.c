/* gw2 (jdrly/gw2-on-mac#408, #456): direct calls that FEX_INLINECALLS compiles into the caller's unit,
 * with and without FEX_INLINERETELIDE, keep suspend, exceptions and returns working. A Win64 x86_64
 * program, built with llvm-mingw.
 *
 * An inlined call pushes its return address and jumps, and the callee's ret compares and jumps
 * back. With FEX_INLINERETELIDE=1 a single-site read-only leaf keeps the call's push (preserving
 * stack guard faults, #UD and Windows x64 SEH unwinding) and skips the pop, compare and miss exit.
 * Neither touches the call-return stack, and the callee's entry, which polled the suspend
 * doorbell, is gone. So:
 *
 *   suspend   three loops whose only call is to a 3-instruction leaf, closed by "je" back, which
 *             polls when it is taken since Mach9 v0.9.0. Two leaves write memory (one above the
 *             loop's function, one below it, where the unit's guest offsets are negative, neither
 *             elided by FEX_INLINERETELIDE) and one is a pure register-only leaf (elided with its
 *             push kept). Each loop is suspended 1,000 times, within 10 s each time. Inlined, the
 *             header of the loop polls too: every suspend has to be at the loop's top or the je,
 *             with rax equal to the counter in memory and the flags the loop's compare left, though
 *             each leaf writes them before it reads any. Not inlined, at the leaf's entry, after the
 *             call or at the je, as in tests/gw2/callloop.c, with the compare's flags at the je. A fourth
 *             loop calls one leaf twice. Inlined once for both calls, the leaf is the header of a loop of
 *             its own and polls. With a copy for each call (FEX_INLINECALLS_CLONELEAF) none does.
 *   catch     a function calls a 2-instruction read-only callee (elided with its push kept) that
 *             loads through its argument, 1,000 times with a valid pointer and 1,000 times with
 *             NULL. A vectored handler takes the access violation, which has to name the callee's
 *             load with rsp at ex_b_rsp - 8 and the caller's return address at [rsp], and sends
 *             the thread to a landing pad in the caller with the caller's stack pointer, as a catch
 *             there would. Each call has to return what it should. One callee lies above the
 *             caller, one below.
 *   resume    the same, but the handler gives the load a value and resumes in the callee after
 *             it. The callee's ret then runs outside the unit its call was compiled into and pops
 *             the pushed return address.
 *   seh       a caller with real Windows x64 .pdata/.xdata unwind info (.seh_proc and .seh_handler)
 *             calls a 2-instruction read-only leaf (elided with its push kept) that faults on NULL.
 *             No VEH handles it: Windows itself unwinds through the leaf into the caller, invokes
 *             the caller's SEH handler (which checks ExceptionAddress and ControlPc), and unwinds
 *             to the caller's landing pad via RtlUnwindEx.
 *   elide     a caller calls a pure leaf, a read-only leaf and a pure ret $8 leaf, checking exact
 *             results and balanced rsp; another calls two callees that overwrite the return address
 *             on the stack (one directly through [rsp], one through an argument pointer aliasing
 *             [rsp_at_entry]), neither of which may be elided and both of which must jump to the
 *             overwritten address.
 *
 * Each case prints its count, and the program prints the return address of each call FEX_INLINECALLS
 * inlines here ("site <name> <address> <offset from the image base>"), for tests/gw2/cases.zsh to
 * find in FEX's log and to write a call-site list from.
 *
 * GW2_INLINECALL_EXPECT=inlined (with FEX_INLINECALLS at 8 or more): every suspend at the loop's top or
 * the je. Leaves out the fourth loop.
 * GW2_INLINECALL_EXPECT=cloned (with FEX_INLINECALLS_CLONELEAF as well): the same in all four loops.
 * GW2_INLINECALL_EXPECT=off: every suspend at the leaf's entry, after the call or at the je.
 * GW2_INLINECALL_EXPECT=any (with FEX_SUSPENDWITHOUTPOLL=1): every suspend at the loop's top,
 * the leaf's entry or after the call, checking the compare's flags at the top and leaf.
 * The catch, resume and elide cases check the same in all four.
 *
 * Ends with "gw2 test inlinecall: passed". */
#include <excpt.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include "suspend.h"

typedef long long (*loop_fn)(volatile long long *counter, volatile LONG *stop);
long long il_loop_above(volatile long long *counter, volatile LONG *stop);
long long il_loop_below(volatile long long *counter, volatile LONG *stop);
long long el_loop_pure(volatile long long *counter, volatile LONG *stop);
long long il_loop_twice(volatile long long *counter, volatile LONG *stop);
extern const unsigned char il_leaf_above[], il_leaf_below[], el_leaf_pure[], il_leaf_twice[];
extern const unsigned char il_loop_above_top[], il_loop_below_top[], el_loop_pure_top[], il_loop_twice_top[];
extern const unsigned char il_loop_above_ret[], il_loop_below_ret[], el_loop_pure_ret[], il_loop_twice_ret[], il_loop_twice_ret2[];
extern const unsigned char il_loop_above_je[], il_loop_below_je[], el_loop_pure_je[], il_loop_twice_je[];

typedef int (*ex_fn)(const int *p, int value);
int ex_b_above(const int *p, int value);
int ex_b_below(const int *p, int value);
extern const unsigned char ex_c_above[], ex_c_below[], ex_b_above_ret[], ex_b_below_ret[];
extern const unsigned char ex_b_above_landing[], ex_b_below_landing[];
/* the caller's stack pointer before its call, for the handler's catch and SEH slot check */
unsigned long long ex_b_rsp;

typedef int (*safe_fn)(const int *p, int x);
typedef int (*rop_fn)(int mode);
int el_safe_caller(const int *p, int x);
int el_rop_caller(int mode);
int el_shared_caller(int x);
int seh_caller(const int *p, int value);
extern const unsigned char el_safe_pure_ret[], el_safe_ro_ret[], el_safe_ret8_ret[];
extern const unsigned char el_rop_write_rsp_ret[], el_rop_write_ptr_ret[];
extern const unsigned char ex_c_seh[], seh_caller_ret[], seh_caller_landing[];
EXCEPTION_DISPOSITION seh_filter(EXCEPTION_RECORD *rec, void *frame, CONTEXT *ctx, DISPATCHER_CONTEXT *dc);

/* Each leaf and callee sits after a ret or before its caller's entry, where no unit decodes into it
 * through a fallthrough: compiled on its own, it is a unit of its own. The callers have more than 8
 * instructions, so with FEX_INLINECALLS=8 the C code that calls them doesn't inline them. */
__asm__(".text\n"
        ".p2align 4\n"
        ".globl il_leaf_below\n"
        "il_leaf_below:\n"
        "  incq %rax\n"
        "  movq %rax, (%rcx)\n"
        "  ret\n"

        ".p2align 4\n"
        ".globl ex_c_below\n"
        "ex_c_below:\n"
        "  movl (%rcx), %eax\n"
        "  ret\n"

        ".p2align 4\n"
        ".globl il_loop_below\n"
        "il_loop_below:\n"
        "  xorl %eax, %eax\n"
        ".globl il_loop_below_top\n"
        "il_loop_below_top:\n"
        "  call il_leaf_below\n"
        ".globl il_loop_below_ret\n"
        "il_loop_below_ret:\n"
        "  cmpl $0, (%rdx)\n"
        ".globl il_loop_below_je\n"
        "il_loop_below_je:\n"
        "  je il_loop_below_top\n"
        "  ret\n"

        ".p2align 4\n"
        ".globl il_loop_above\n"
        "il_loop_above:\n"
        "  xorl %eax, %eax\n"
        ".globl il_loop_above_top\n"
        "il_loop_above_top:\n"
        "  call il_leaf_above\n"
        ".globl il_loop_above_ret\n"
        "il_loop_above_ret:\n"
        "  cmpl $0, (%rdx)\n"
        ".globl il_loop_above_je\n"
        "il_loop_above_je:\n"
        "  je il_loop_above_top\n"
        "  ret\n"

        ".p2align 4\n"
        ".globl il_loop_twice\n"
        "il_loop_twice:\n"
        "  xorl %eax, %eax\n"
        ".globl il_loop_twice_top\n"
        "il_loop_twice_top:\n"
        "  call il_leaf_twice\n"
        ".globl il_loop_twice_ret\n"
        "il_loop_twice_ret:\n"
        "  call il_leaf_twice\n"
        ".globl il_loop_twice_ret2\n"
        "il_loop_twice_ret2:\n"
        "  cmpl $0, (%rdx)\n"
        ".globl il_loop_twice_je\n"
        "il_loop_twice_je:\n"
        "  je il_loop_twice_top\n"
        "  ret\n"
        ".globl il_leaf_twice\n"
        "il_leaf_twice:\n"
        "  incq %rax\n"
        "  movq %rax, (%rcx)\n"
        "  ret\n"

        ".p2align 4\n"
        ".globl il_leaf_above\n"
        "il_leaf_above:\n"
        "  incq %rax\n"
        "  movq %rax, (%rcx)\n"
        "  ret\n"

        /* ex_b_<where>(p, value): *p + value, or value - 1 through the landing pad after a catch */
        ".p2align 4\n"
        ".globl ex_b_below\n"
        "ex_b_below:\n"
        "  pushq %rbx\n"
        "  pushq %rsi\n"
        "  pushq %rdi\n"
        "  subq $0x20, %rsp\n"
        "  movq %rsp, ex_b_rsp(%rip)\n"
        "  movl %edx, %ebx\n"
        "  movl $1, %esi\n"
        "  movl $2, %edi\n"
        "  call ex_c_below\n"
        ".globl ex_b_below_ret\n"
        "ex_b_below_ret:\n"
        "  addl %ebx, %eax\n"
        "  addq $0x20, %rsp\n"
        "  popq %rdi\n"
        "  popq %rsi\n"
        "  popq %rbx\n"
        "  ret\n"
        ".globl ex_b_below_landing\n"
        "ex_b_below_landing:\n"
        "  leal -1(%rbx), %eax\n"
        "  addq $0x20, %rsp\n"
        "  popq %rdi\n"
        "  popq %rsi\n"
        "  popq %rbx\n"
        "  ret\n"

        ".p2align 4\n"
        ".globl ex_b_above\n"
        "ex_b_above:\n"
        "  pushq %rbx\n"
        "  pushq %rsi\n"
        "  pushq %rdi\n"
        "  subq $0x20, %rsp\n"
        "  movq %rsp, ex_b_rsp(%rip)\n"
        "  movl %edx, %ebx\n"
        "  movl $1, %esi\n"
        "  movl $2, %edi\n"
        "  call ex_c_above\n"
        ".globl ex_b_above_ret\n"
        "ex_b_above_ret:\n"
        "  addl %ebx, %eax\n"
        "  addq $0x20, %rsp\n"
        "  popq %rdi\n"
        "  popq %rsi\n"
        "  popq %rbx\n"
        "  ret\n"
        ".globl ex_b_above_landing\n"
        "ex_b_above_landing:\n"
        "  leal -1(%rbx), %eax\n"
        "  addq $0x20, %rsp\n"
        "  popq %rdi\n"
        "  popq %rsi\n"
        "  popq %rbx\n"
        "  ret\n"

        ".p2align 4\n"
        ".globl ex_c_above\n"
        "ex_c_above:\n"
        "  movl (%rcx), %eax\n"
        "  ret\n"

        /* pure register-only leaf for the third suspend loop (elided with its push kept) */
        ".p2align 4\n"
        ".globl el_leaf_pure\n"
        "el_leaf_pure:\n"
        "  leaq 1(%rax), %r8\n"
        "  testl %r8d, %r8d\n"
        "  ret\n"

        ".p2align 4\n"
        ".globl el_loop_pure\n"
        "el_loop_pure:\n"
        "  xorl %eax, %eax\n"
        ".globl el_loop_pure_top\n"
        "el_loop_pure_top:\n"
        "  call el_leaf_pure\n"
        ".globl el_loop_pure_ret\n"
        "el_loop_pure_ret:\n"
        "  movq %r8, %rax\n"
        "  movq %rax, (%rcx)\n"
        "  cmpl $0, (%rdx)\n"
        ".globl el_loop_pure_je\n"
        "el_loop_pure_je:\n"
        "  je el_loop_pure_top\n"
        "  ret\n"

        /* safe leaves: pure register leaf, read-only leaf with cmp [mem], and pure ret $8 leaf */
        ".p2align 4\n"
        ".globl el_pure_leaf\n"
        "el_pure_leaf:\n"
        "  imull $3, %ecx, %eax\n"
        "  addl $7, %eax\n"
        "  ret\n"

        ".p2align 4\n"
        ".globl el_ro_leaf\n"
        "el_ro_leaf:\n"
        "  cmpl $0, (%rcx)\n"
        "  je 1f\n"
        "  addl (%rcx), %edx\n"
        "1:\n"
        "  movl %edx, %eax\n"
        "  ret\n"

        ".p2align 4\n"
        ".globl el_ret8_leaf\n"
        "el_ret8_leaf:\n"
        "  leal 5(%rcx), %eax\n"
        "  ret $8\n"

        /* el_safe_caller(p, x): ((3*x + 7) + (*p ? *p : 0)) + 5, or -1 if rsp moved */
        ".p2align 4\n"
        ".globl el_safe_caller\n"
        "el_safe_caller:\n"
        "  movq %rsp, %r10\n"
        "  movq %rcx, %r9\n"
        "  movl %edx, %ecx\n"
        "  call el_pure_leaf\n"
        ".globl el_safe_pure_ret\n"
        "el_safe_pure_ret:\n"
        "  movq %r9, %rcx\n"
        "  movl %eax, %edx\n"
        "  call el_ro_leaf\n"
        ".globl el_safe_ro_ret\n"
        "el_safe_ro_ret:\n"
        "  movl %eax, %ecx\n"
        "  pushq $0x1234\n"
        "  call el_ret8_leaf\n"
        ".globl el_safe_ret8_ret\n"
        "el_safe_ret8_ret:\n"
        "  cmpq %r10, %rsp\n"
        "  je 1f\n"
        "  movl $-1, %eax\n"
        "1:\n"
        "  ret\n"

        ".globl el_shared_caller\n"
        "el_shared_caller:\n"
        "  movl %ecx, %eax\n"
        "  call el_shared_leaf\n"
        "  addl %eax, %eax\n"
        "  call el_shared_leaf\n"
        "  ret\n"
        "el_shared_leaf:\n"
        "  incl %eax\n"
        "  ret\n"

        /* [rsp]-modifying callees: neither may be elided */
        ".p2align 4\n"
        ".globl el_write_rsp\n"
        "el_write_rsp:\n"
        "  movq %rdx, (%rsp)\n"
        "  ret\n"

        ".p2align 4\n"
        ".globl el_write_ptr\n"
        "el_write_ptr:\n"
        "  movq %rdx, (%rcx)\n"
        "  ret\n"

        /* el_rop_caller(mode): 0 overwrites [rsp] directly -> 111; 1 aliases [rsp] via rcx -> 222; -1 if elided */
        ".p2align 4\n"
        ".globl el_rop_caller\n"
        "el_rop_caller:\n"
        "  testl %ecx, %ecx\n"
        "  jne 1f\n"
        "  leaq el_rop_alt_direct(%rip), %rdx\n"
        "  call el_write_rsp\n"
        ".globl el_rop_write_rsp_ret\n"
        "el_rop_write_rsp_ret:\n"
        "  movl $-1, %eax\n"
        "  ret\n"
        "1:\n"
        "  leaq -8(%rsp), %rcx\n"
        "  leaq el_rop_alt_ptr(%rip), %rdx\n"
        "  call el_write_ptr\n"
        ".globl el_rop_write_ptr_ret\n"
        "el_rop_write_ptr_ret:\n"
        "  movl $-1, %eax\n"
        "  ret\n"
        "el_rop_alt_direct:\n"
        "  movl $111, %eax\n"
        "  ret\n"
        "el_rop_alt_ptr:\n"
        "  movl $222, %eax\n"
        "  ret\n"

        /* real Windows x64 SEH unwind through an elided faulting leaf into its caller */
        ".p2align 4\n"
        ".globl ex_c_seh\n"
        "ex_c_seh:\n"
        "  movl (%rcx), %eax\n"
        "  ret\n"

        ".p2align 4\n"
        ".globl seh_caller\n"
        ".seh_proc seh_caller\n"
        "seh_caller:\n"
        "  pushq %rbx\n"
        "  .seh_pushreg %rbx\n"
        "  subq $0x20, %rsp\n"
        "  .seh_stackalloc 0x20\n"
        "  .seh_endprologue\n"
        "  movl %edx, %ebx\n"
        "  call ex_c_seh\n"
        ".globl seh_caller_ret\n"
        "seh_caller_ret:\n"
        "  addl %ebx, %eax\n"
        "  addq $0x20, %rsp\n"
        "  popq %rbx\n"
        "  ret\n"
        ".globl seh_caller_landing\n"
        "seh_caller_landing:\n"
        "  addl %ebx, %eax\n"
        "  addq $0x20, %rsp\n"
        "  popq %rbx\n"
        "  ret\n"
        "  .seh_handler seh_filter, @except\n"
        ".seh_endproc\n");

static int failed;

/* ---- suspend ---- */

struct loop
{
    const char *name;
    loop_fn fn;
    const unsigned char *leaf, *ret, *top, *je;
    /* after the second call of a loop with two */
    const unsigned char *ret2;
};

static const struct loop loops[] = {
    {"above", il_loop_above, il_leaf_above, il_loop_above_ret, il_loop_above_top, il_loop_above_je, NULL},
    {"below", il_loop_below, il_leaf_below, il_loop_below_ret, il_loop_below_top, il_loop_below_je, NULL},
    {"pure", el_loop_pure, el_leaf_pure, el_loop_pure_ret, el_loop_pure_top, el_loop_pure_je, NULL},
    {"twice", il_loop_twice, il_leaf_twice, il_loop_twice_ret, il_loop_twice_top, il_loop_twice_je, il_loop_twice_ret2},
};

#define SUSPENDS 1000
#define LIMIT_MS 10000
/* CF, PF, AF, ZF, SF and OF, and what cmpl $0, (%rdx) leaves them at while stop is 0: PF and ZF set */
#define ARITH_FLAGS 0x8d5
#define CMP_EQUAL_FLAGS 0x44

static volatile long long counter;
static volatile LONG stop;
static loop_fn running;
static long long result;

static DWORD WINAPI spinner(void *arg)
{
    (void)arg;
    result = running(&counter, &stop);
    return 0;
}

enum expect_mode
{
    EXPECT_OFF,
    EXPECT_INLINED,
    EXPECT_ANY,
};

static void suspend_loop(const struct loop *l, enum expect_mode mode)
{
    counter = 0;
    stop = 0;
    running = l->fn;
    HANDLE t = CreateThread(NULL, 0, spinner, NULL, 0, NULL);
    if (!t)
    {
        printf("gw2 test inlinecall: suspend %s FAILED: CreateThread error %lu\n", l->name, GetLastError());
        failed = 1;
        return;
    }
    ULONGLONG deadline = GetTickCount64() + LIMIT_MS;
    while (counter < 1000 && GetTickCount64() < deadline)
        Sleep(1);
    if (counter < 1000)
    {
        printf("gw2 test inlinecall: suspend %s FAILED: the loop counted to %lld in %d ms\n", l->name, counter, LIMIT_MS);
        failed = 1;
        return;
    }
    target = t;
    ULONGLONG longest = 0;
    int at_top = 0, at_leaf = 0, at_ret = 0, at_je = 0;
    for (int i = 1; i <= SUSPENDS; i++)
    {
        ULONGLONG start = GetTickCount64();
        int r = suspend_once(LIMIT_MS);
        ULONGLONG took = GetTickCount64() - start;
        if (took > longest)
            longest = took;
        if (r <= 0)
        {
            if (r == 0)
                printf("gw2 test inlinecall: suspend %s FAILED at %d: not suspended within %d ms\n", l->name, i, LIMIT_MS);
            else
                printf("gw2 test inlinecall: suspend %s FAILED at %d: error %lu\n", l->name, i, seen_error);
            failed = 1;
            return;
        }
        long long memory = counter;
        int top = seen.Rip == (DWORD64)l->top, leaf = seen.Rip == (DWORD64)l->leaf;
        int ret = seen.Rip == (DWORD64)l->ret || (l->ret2 && seen.Rip == (DWORD64)l->ret2);
        int je = seen.Rip == (DWORD64)l->je;
        at_top += top;
        at_leaf += leaf;
        at_ret += ret;
        at_je += je;
        int rip_ok = mode == EXPECT_INLINED ? (top || je) : mode == EXPECT_ANY ? (top || leaf || ret) : (leaf || ret || je);
        /* the second call's leaf finds the flags of the first's */
        int check_flags = mode == EXPECT_INLINED || je || (mode == EXPECT_ANY && (top || (leaf && !l->ret2)));
        if (!rip_ok || (long long)seen.Rax != memory || seen.Rcx != (DWORD64)&counter ||
            seen.Rdx != (DWORD64)&stop || (check_flags && (seen.EFlags & ARITH_FLAGS) != CMP_EQUAL_FLAGS))
        {
            printf("gw2 test inlinecall: suspend %s FAILED at %d: rip %p (top %p, leaf %p, after the call %p, je %p), rax %lld, "
                   "counter %lld, rcx %p, rdx %p, eflags %#lx\n",
                   l->name, i, (void *)seen.Rip, (const void *)l->top, (const void *)l->leaf, (const void *)l->ret,
                   (const void *)l->je, (long long)seen.Rax, memory, (void *)seen.Rcx, (void *)seen.Rdx, (unsigned long)seen.EFlags);
            failed = 1;
            ResumeThread(t);
            return;
        }
        if (ResumeThread(t) == (DWORD)-1)
        {
            printf("gw2 test inlinecall: suspend %s FAILED at %d: ResumeThread error %lu\n", l->name, i, GetLastError());
            failed = 1;
            return;
        }
        deadline = GetTickCount64() + LIMIT_MS;
        while (counter == memory && GetTickCount64() < deadline)
            SwitchToThread();
        if (counter == memory)
        {
            printf("gw2 test inlinecall: suspend %s FAILED at %d: the counter stayed at %lld after the resume\n", l->name, i, memory);
            failed = 1;
            return;
        }
    }
    stop = 1;
    if (WaitForSingleObject(t, LIMIT_MS) != WAIT_OBJECT_0)
    {
        printf("gw2 test inlinecall: suspend %s FAILED: the thread didn't end\n", l->name);
        failed = 1;
        return;
    }
    CloseHandle(t);
    if (result != counter)
    {
        printf("gw2 test inlinecall: suspend %s FAILED: the thread returned %lld, the counter is %lld\n", l->name, result, counter);
        failed = 1;
        return;
    }
    printf("gw2 test inlinecall: suspend %s: %d times, %d at the loop's top, %d at the leaf's entry, %d after the call, "
           "%d at the je, longest %llu ms\n",
           l->name, SUSPENDS, at_top, at_leaf, at_ret, at_je, longest);
}

/* ---- catch and resume ---- */

struct caller
{
    const char *name;
    ex_fn fn;
    const unsigned char *callee, *ret, *landing;
};

static const struct caller callers[] = {
    {"above", ex_b_above, ex_c_above, ex_b_above_ret, ex_b_above_landing},
    {"below", ex_b_below, ex_c_below, ex_b_below_ret, ex_b_below_landing},
};

#define ROUNDS 1000
#define RESUMED 42

static volatile LONG resume;
static const struct caller *current;
static volatile LONG faults, wrong_address, wrong_frame;

static LONG CALLBACK handler(EXCEPTION_POINTERS *e)
{
    if (!current || e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
        return EXCEPTION_CONTINUE_SEARCH;
    faults++;
    if (e->ContextRecord->Rip != (DWORD64)current->callee || e->ExceptionRecord->ExceptionAddress != (void *)current->callee)
    {
        wrong_address++;
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (e->ContextRecord->Rsp != ex_b_rsp - 8 || *(const DWORD64 *)(uintptr_t)e->ContextRecord->Rsp != (DWORD64)current->ret)
    {
        wrong_frame++;
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (resume)
    {
        /* movl (%rcx), %eax is 2 bytes */
        e->ContextRecord->Rax = RESUMED;
        e->ContextRecord->Rip += 2;
    }
    else
    {
        e->ContextRecord->Rip = (DWORD64)current->landing;
        e->ContextRecord->Rsp = ex_b_rsp;
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}

static void exceptions(const struct caller *c, int resuming)
{
    const char *mode = resuming ? "resume" : "catch";
    static const int value = 1000;
    current = c;
    resume = resuming;
    faults = wrong_address = wrong_frame = 0;
    int good = 0;
    for (int i = 0; i < ROUNDS; i++)
    {
        int ok = c->fn(&value, i);
        int bad = c->fn(NULL, i);
        int want_bad = resuming ? RESUMED + i : i - 1;
        if (ok != value + i || bad != want_bad)
        {
            printf("gw2 test inlinecall: %s %s FAILED at %d: returned %d and %d, wanted %d and %d\n", mode, c->name, i, ok, bad,
                   value + i, want_bad);
            failed = 1;
            break;
        }
        good++;
    }
    current = NULL;
    if (wrong_address || wrong_frame || (!failed && faults != ROUNDS))
    {
        printf("gw2 test inlinecall: %s %s FAILED: %ld faults, %ld wrong address, %ld wrong frame at %p\n", mode, c->name, faults,
               wrong_address, wrong_frame, (const void *)c->callee);
        failed = 1;
        return;
    }
    if (!failed)
        printf("gw2 test inlinecall: %s %s: %d rounds, %ld faults at the callee's load with caller return slot intact\n", mode, c->name,
               good, faults);
}

/* ---- real Windows x64 SEH unwind through an elided faulting leaf ---- */

#define SEH_CAUGHT 0x5E41
static volatile LONG seh_unwinds, seh_wrong;

EXCEPTION_DISPOSITION seh_filter(EXCEPTION_RECORD *rec, void *frame, CONTEXT *ctx, DISPATCHER_CONTEXT *dc)
{
    (void)ctx;
    /* ignore unwind phase flags (EXCEPTION_UNWINDING | EXIT_UNWIND | TARGET_UNWIND | COLLIDED_UNWIND = 0x66) */
    if ((rec->ExceptionFlags & 0x66) || rec->ExceptionCode != EXCEPTION_ACCESS_VIOLATION)
        return ExceptionContinueSearch;
    seh_unwinds++;
    if (rec->ExceptionAddress != (void *)ex_c_seh || dc->ControlPc != (DWORD64)seh_caller_ret)
    {
        seh_wrong++;
        return ExceptionContinueSearch;
    }
    CONTEXT unwind_ctx;
    RtlUnwindEx(frame, (void *)(uintptr_t)seh_caller_landing, rec, (void *)(uintptr_t)SEH_CAUGHT, &unwind_ctx,
                dc->HistoryTable);
    return ExceptionContinueSearch;
}

static void seh_unwind_case(void)
{
    static volatile ex_fn call_seh = seh_caller;
    static const int value = 1000;
    seh_unwinds = seh_wrong = 0;
    int good = 0;
    for (int i = 0; i < ROUNDS; i++)
    {
        int ok = call_seh(&value, i);
        int bad = call_seh(NULL, i);
        if (ok != value + i || bad != SEH_CAUGHT + i)
        {
            printf("gw2 test inlinecall: seh FAILED at %d: returned %d and %d, wanted %d and %d\n", i, ok, bad, value + i,
                   SEH_CAUGHT + i);
            failed = 1;
            break;
        }
        good++;
    }
    if (seh_wrong || (!failed && seh_unwinds != ROUNDS))
    {
        printf("gw2 test inlinecall: seh FAILED: %ld unwinds, %ld wrong address/controlpc\n", seh_unwinds, seh_wrong);
        failed = 1;
        return;
    }
    if (!failed)
        printf("gw2 test inlinecall: seh: %d rounds, %ld Windows x64 SEH unwinds through elided leaf\n", good, seh_unwinds);
}

/* ---- safe leaves and [rsp]-modifying callees ---- */

static void ret_elide_cases(void)
{
    static volatile safe_fn call_safe = el_safe_caller;
    static volatile rop_fn call_shared = el_shared_caller;
    static volatile rop_fn call_rop = el_rop_caller;
    int nonzero = 100, zero = 0;
    for (int i = 0; i < ROUNDS; i++)
    {
        int a = call_safe(&nonzero, i);
        int b = call_safe(&zero, i);
        int want_a = 3 * i + 7 + nonzero + 5;
        int want_b = 3 * i + 7 + 5;
        if (a != want_a || b != want_b)
        {
            printf("gw2 test inlinecall: elide safe FAILED at %d: returned %d and %d, wanted %d and %d\n", i, a, b, want_a, want_b);
            failed = 1;
            return;
        }
        int shared = call_shared(i);
        if (shared != 2 * i + 3)
        {
            printf("gw2 test inlinecall: shared leaf FAILED at %d: returned %d\n", i, shared);
            failed = 1;
            return;
        }
        int r0 = call_rop(0);
        int r1 = call_rop(1);
        if (r0 != 111 || r1 != 222)
        {
            printf("gw2 test inlinecall: elide rop FAILED at %d: returned %d and %d, wanted 111 and 222\n", i, r0, r1);
            failed = 1;
            return;
        }
    }
    printf("gw2 test inlinecall: elide: %d rounds, safe leaves and [rsp] overwrites passed\n", ROUNDS);
}

int main(void)
{
    const char *expect = getenv("GW2_INLINECALL_EXPECT");
    enum expect_mode mode;
    const int cloned = expect && !strcmp(expect, "cloned");
    if (cloned || (expect && !strcmp(expect, "inlined")))
        mode = EXPECT_INLINED;
    else if (expect && !strcmp(expect, "off"))
        mode = EXPECT_OFF;
    else if (expect && !strcmp(expect, "any"))
        mode = EXPECT_ANY;
    else
    {
        printf("gw2 test inlinecall: FAILED: GW2_INLINECALL_EXPECT has to be inlined, cloned, off or any\n");
        return 1;
    }
    const unsigned char *base = (const unsigned char *)GetModuleHandleW(NULL);
    const struct
    {
        const char *name;
        const unsigned char *ret;
    } sites[] = {
        {"loop-above", il_loop_above_ret},
        {"loop-below", il_loop_below_ret},
        {"loop-pure", el_loop_pure_ret},
        {"catch-above", ex_b_above_ret},
        {"catch-below", ex_b_below_ret},
        {"seh-catch", seh_caller_ret},
        {"pure", el_safe_pure_ret},
        {"ro", el_safe_ro_ret},
        {"ret8", el_safe_ret8_ret},
        {"write-rsp", el_rop_write_rsp_ret},
        {"write-ptr", el_rop_write_ptr_ret},
    };
    for (size_t i = 0; i < sizeof(sites) / sizeof(sites[0]); i++)
        printf("gw2 test inlinecall: site %s %llx %llx\n", sites[i].name, (unsigned long long)sites[i].ret,
               (unsigned long long)(sites[i].ret - base));
    fflush(stdout);

    if (!start_suspender() || !AddVectoredExceptionHandler(1, handler))
    {
        printf("gw2 test inlinecall: FAILED: setup error %lu\n", GetLastError());
        return 1;
    }
    for (size_t i = 0; i < sizeof(loops) / sizeof(loops[0]) && !failed; i++)
        if (mode != EXPECT_INLINED || cloned || !loops[i].ret2)
            suspend_loop(&loops[i], mode);
    for (int resuming = 0; resuming < 2 && !failed; resuming++)
        for (size_t i = 0; i < sizeof(callers) / sizeof(callers[0]) && !failed; i++)
            exceptions(&callers[i], resuming);
    if (!failed)
        seh_unwind_case();
    if (!failed)
        ret_elide_cases();
    if (failed)
        return 1;
    printf("gw2 test inlinecall: passed\n");
    return 0;
}
