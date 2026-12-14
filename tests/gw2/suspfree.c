/* gw2 (jdrly/gw2-on-mac#410): a thread in a call-free tight loop still suspends cleanly without
 * any per-block doorbell poll (FEX_SUSPENDWITHOUTPOLL=1). A Win64 x86_64 program, built with
 * llvm-mingw.
 *
 * With FEX_SUSPENDWITHOUTPOLL=1, FEX emits no suspend doorbell poll at block entries, backward
 * jumps, or inlined loop headers. Wine's SIGUSR1 cooperative-suspend handshake is wrapped by
 * FEXUnixLib so a thread running JIT code is redirected to FEX's out-of-line relocator and
 * suspends at the next guest basic-block boundary.
 *
 * Cases:
 *   cond-loop       call-free tight loop closed by conditional "je", 1,000 suspends. Verifies
 *                   Rip inside the loop, Rax == *counter (proving suspend never splits the block
 *                   between inc and store), Rcx/Rdx/Xmm0 intact, counter advances after resume,
 *                   and final return value == *counter.
 *   jmp-loop        call-free tight loop closed by unconditional "jmp", 1,000 suspends, same
 *                   invariants. Runs under both stock FEX and FEX_SUSPENDWITHOUTPOLL=1.
 *   lock-loop       call-free tight loop with "lock xaddq" and conditional "je" back-edge, 1,000
 *                   suspends. Exercises LL/SC exclusive pairs; verifies zero lost increments.
 *   rep-loop        call-free tight loop running "rep movsb" over 4 KB with conditional "je"
 *                   back-edge, 1,000 suspends. Exercises internal non-safe-point blocks and
 *                   FEX_MEMCPYTAIL; verifies buffer integrity and counter invariants.
 *   cpuid-loop      call-free tight loop running "cpuid" with conditional "je" back-edge, 1,000
 *                   suspends. Checks the leaf result and counter at the dispatcher return
 *                   and the counter in RAX at the loop boundary.
 *   live-getctx     200 GetThreadContext calls on a running cond-loop thread without SuspendThread.
 *   setctx-redirect suspends a running loop, redirects Rip via SetThreadContext to a trampoline
 *                   that returns 0x5E7C7E57ULL, resumes, and checks the return value.
 *
 * GW2_SUSPFREE_EXPECT=all (with FEX_SUSPENDWITHOUTPOLL=1): runs all seven cases.
 * GW2_SUSPFREE_EXPECT=jmp-only (without it, default): runs jmp-loop and setctx-redirect on
 * jmp-loop, because stock FEX emits no poll in a call-free conditional loop.
 *
 * Ends with "gw2 test suspfree: passed". */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#define SUSPENDS 1000
#define LIVE_GETCTX 200
#define SUSPEND_LIMIT_MS 10000
#define WAIT_MS 10000
#define REP_BYTES 4096

#define XMM0_LO 0x1122334455667788ULL
#define XMM0_HI 0x99AABBCCDDEEFF00ULL
#define REDIRECT_MAGIC 0x5E7C7E57ULL

struct rep_args
{
    volatile long long *counter;
    volatile LONG *stop;
    unsigned char *dst;
    const unsigned char *src;
};

long long sf_cond_run(volatile long long *counter, volatile LONG *stop);
long long sf_jmp_run(volatile long long *counter, volatile LONG *stop);
long long sf_lock_run(volatile long long *counter, volatile LONG *stop);
long long sf_rep_run(struct rep_args *args);
long long sf_cpuid_run(volatile long long *counter, volatile LONG *stop);
extern const unsigned char sf_cond_loop[], sf_cond_end[];
extern const unsigned char sf_jmp_loop[], sf_jmp_end[];
extern const unsigned char sf_lock_loop[], sf_lock_end[];
extern const unsigned char sf_rep_loop[], sf_rep_end[];
extern const unsigned char sf_cpuid_loop[], sf_cpuid_return[], sf_cpuid_end[];
extern const unsigned char sf_redirect_target[];

__asm__(".section .rdata,\"dr\"\n"
        ".p2align 4\n"
        "sf_xmm0_const:\n"
        "  .quad 0x1122334455667788\n"
        "  .quad 0x99AABBCCDDEEFF00\n"
        ".text\n"

        /* Call-free tight loop closed by conditional je. No calls, no unconditional backward jmp. */
        ".p2align 4\n"
        ".globl sf_cond_run\n"
        "sf_cond_run:\n"
        "  movdqa sf_xmm0_const(%rip), %xmm0\n"
        "  xorl %eax, %eax\n"
        ".globl sf_cond_loop\n"
        "sf_cond_loop:\n"
        "  incq %rax\n"
        "  movq %rax, (%rcx)\n"
        "  cmpl $0, (%rdx)\n"
        "  je sf_cond_loop\n"
        ".globl sf_cond_end\n"
        "sf_cond_end:\n"
        "  ret\n"

        /* Call-free tight loop closed by unconditional jmp. */
        ".p2align 4\n"
        ".globl sf_jmp_run\n"
        "sf_jmp_run:\n"
        "  movdqa sf_xmm0_const(%rip), %xmm0\n"
        "  xorl %eax, %eax\n"
        ".globl sf_jmp_loop\n"
        "sf_jmp_loop:\n"
        "  cmpl $0, (%rdx)\n"
        "  jne sf_jmp_end\n"
        "  incq %rax\n"
        "  movq %rax, (%rcx)\n"
        "  jmp sf_jmp_loop\n"
        ".globl sf_jmp_end\n"
        "sf_jmp_end:\n"
        "  ret\n"

        /* Call-free tight loop with lock xaddq and conditional je back-edge. */
        ".p2align 4\n"
        ".globl sf_lock_run\n"
        "sf_lock_run:\n"
        "  movdqa sf_xmm0_const(%rip), %xmm0\n"
        "  xorl %eax, %eax\n"
        ".globl sf_lock_loop\n"
        "sf_lock_loop:\n"
        "  movl $1, %r8d\n"
        "  lock xaddq %r8, (%rcx)\n"
        "  incq %rax\n"
        "  cmpl $0, (%rdx)\n"
        "  je sf_lock_loop\n"
        ".globl sf_lock_end\n"
        "sf_lock_end:\n"
        "  ret\n"

        /* Call-free tight loop running rep movsb over REP_BYTES bytes per iteration. */
        ".p2align 4\n"
        ".globl sf_rep_run\n"
        "sf_rep_run:\n"
        "  pushq %rsi\n"
        "  pushq %rdi\n"
        "  movq 0(%rcx), %r10\n"
        "  movq 8(%rcx), %r11\n"
        "  movq 16(%rcx), %r8\n"
        "  movq 24(%rcx), %r9\n"
        "  movdqa sf_xmm0_const(%rip), %xmm0\n"
        "  xorl %eax, %eax\n"
        ".globl sf_rep_loop\n"
        "sf_rep_loop:\n"
        "  movq %r8, %rdi\n"
        "  movq %r9, %rsi\n"
        "  movl $4096, %ecx\n"
        "  cld\n"
        "  rep movsb\n"
        "  incq %rax\n"
        "  movq %rax, (%r10)\n"
        "  cmpl $0, (%r11)\n"
        "  je sf_rep_loop\n"
        ".globl sf_rep_end\n"
        "sf_rep_end:\n"
        "  popq %rdi\n"
        "  popq %rsi\n"
        "  ret\n"

        /* Call-free tight loop executing cpuid with conditional je. */
        ".p2align 4\n"
        ".globl sf_cpuid_run\n"
        "sf_cpuid_run:\n"
        "  pushq %rbx\n"
        "  movq %rcx, %r10\n"
        "  movq %rdx, %r11\n"
        "  movdqa sf_xmm0_const(%rip), %xmm0\n"
        "  xorl %r9d, %r9d\n"
        ".globl sf_cpuid_loop\n"
        "sf_cpuid_loop:\n"
        "  xorl %eax, %eax\n"
        "  xorl %ecx, %ecx\n"
        "  cpuid\n"
        ".globl sf_cpuid_return\n"
        "sf_cpuid_return:\n"
        "  incq %r9\n"
        "  movq %r9, (%r10)\n"
        "  movq %r9, %rax\n"
        "  cmpl $0, (%r11)\n"
        "  je sf_cpuid_loop\n"
        ".globl sf_cpuid_end\n"
        "sf_cpuid_end:\n"
        "  popq %rbx\n"
        "  ret\n"

        /* Target for SetThreadContext Rip redirection (matches sf_cond_run / sf_jmp_run stack). */
        ".p2align 4\n"
        ".globl sf_redirect_target\n"
        "sf_redirect_target:\n"
        "  movq $0x5E7C7E57, %rax\n"
        "  ret\n");

static volatile long long counter;
static volatile LONG stop;
static long long result;
static unsigned char rep_src[REP_BYTES];
static unsigned char rep_dst[REP_BYTES];
static struct rep_args g_rep_args;

enum loop_kind
{
    LOOP_COND,
    LOOP_JMP,
    LOOP_LOCK,
    LOOP_REP,
    LOOP_CPUID,
};

static enum loop_kind active_kind;

static DWORD WINAPI spinner(void *arg)
{
    (void)arg;
    switch (active_kind)
    {
    case LOOP_COND:
        result = sf_cond_run(&counter, &stop);
        break;
    case LOOP_JMP:
        result = sf_jmp_run(&counter, &stop);
        break;
    case LOOP_LOCK:
        result = sf_lock_run(&counter, &stop);
        break;
    case LOOP_REP:
        result = sf_rep_run(&g_rep_args);
        break;
    case LOOP_CPUID:
        result = sf_cpuid_run(&counter, &stop);
        break;
    }
    return 0;
}

static HANDLE target, request, done;
static BOOL request_suspend;
static CONTEXT seen;
static BOOL seen_ok;
static DWORD seen_error;

static DWORD WINAPI suspender(void *arg)
{
    (void)arg;
    for (;;)
    {
        WaitForSingleObject(request, INFINITE);
        CONTEXT ctx = {.ContextFlags = CONTEXT_FULL};
        BOOL ok;
        if (request_suspend)
            ok = SuspendThread(target) != (DWORD)-1 && GetThreadContext(target, &ctx);
        else
            ok = GetThreadContext(target, &ctx);
        seen_error = ok ? 0 : GetLastError();
        seen = ctx;
        seen_ok = ok;
        SetEvent(done);
    }
}

static int query_once(BOOL do_suspend, DWORD limit)
{
    request_suspend = do_suspend;
    SetEvent(request);
    DWORD w = WaitForSingleObject(done, limit);
    if (w == WAIT_TIMEOUT)
        return 0;
    return w == WAIT_OBJECT_0 && seen_ok ? 1 : -1;
}

static BOOL wait_counter_move(long long was)
{
    ULONGLONG start = GetTickCount64();
    while (counter == was)
    {
        if (GetTickCount64() - start > WAIT_MS)
            return FALSE;
        SwitchToThread();
    }
    return TRUE;
}

static int run_suspend_loop(const char *name, enum loop_kind kind, const unsigned char *lo, const unsigned char *hi,
                            BOOL check_rcx_rdx)
{
    counter = 0;
    stop = 0;
    result = -1;
    active_kind = kind;
    if (kind == LOOP_REP)
    {
        memset(rep_dst, 0, sizeof(rep_dst));
        g_rep_args.counter = &counter;
        g_rep_args.stop = &stop;
        g_rep_args.dst = rep_dst;
        g_rep_args.src = rep_src;
    }

    target = CreateThread(NULL, 0, spinner, NULL, 0, NULL);
    if (!target)
    {
        printf("gw2 test suspfree: %s: CreateThread failed (%lu)\n", name, GetLastError());
        return 1;
    }
    if (!wait_counter_move(0))
    {
        printf("gw2 test suspfree: %s: thread never entered loop\n", name);
        return 1;
    }

    const ULONG64 lo_addr = (ULONG64)(uintptr_t)lo;
    const ULONG64 hi_addr = (ULONG64)(uintptr_t)hi;
    int bad_rip = 0, bad_rax = 0, bad_regs = 0, bad_xmm = 0, bad_rep = 0;
    unsigned eax = 0, ebx = 0, ecx = 0, edx = 0;
    if (kind == LOOP_CPUID)
        __asm__ volatile("cpuid" : "=a"(eax), "=b"(ebx), "=c"(ecx), "=d"(edx) : "a"(0), "c"(0));

    for (int i = 0; i < SUSPENDS; i++)
    {
        int r = query_once(TRUE, SUSPEND_LIMIT_MS);
        if (r != 1)
        {
            printf("gw2 test suspfree: %s: suspend %d %s (err=%lu counter=%lld)\n", name, i,
                   r == 0 ? "timed out" : "failed", seen_error, counter);
            return 1;
        }

        const long long c = counter;
        if (seen.Rip < lo_addr || seen.Rip > hi_addr)
            bad_rip++;
        if (kind == LOOP_CPUID && seen.R9 != (ULONG64)c)
            bad_regs++;
        if (kind == LOOP_CPUID && seen.Rip == (ULONG64)(uintptr_t)sf_cpuid_return)
        {
            if (seen.Rax != eax)
                bad_rax++;
            if (seen.Rbx != ebx || seen.Rcx != ecx || seen.Rdx != edx)
                bad_regs++;
        }
        else if ((long long)seen.Rax != c)
            bad_rax++;
        if (check_rcx_rdx &&
            (seen.Rcx != (ULONG64)(uintptr_t)&counter || seen.Rdx != (ULONG64)(uintptr_t)&stop))
            bad_regs++;
        if (seen.Xmm0.Low != XMM0_LO || (ULONG64)seen.Xmm0.High != XMM0_HI)
            bad_xmm++;
        if (kind == LOOP_REP && memcmp(rep_dst, rep_src, REP_BYTES) != 0)
            bad_rep++;

        if (ResumeThread(target) == (DWORD)-1)
        {
            printf("gw2 test suspfree: %s: ResumeThread failed at %d (%lu)\n", name, i, GetLastError());
            return 1;
        }
        if (!wait_counter_move(c))
        {
            printf("gw2 test suspfree: %s: counter stuck at %lld after resume %d\n", name, c, i);
            return 1;
        }
    }

    InterlockedExchange(&stop, 1);
    if (WaitForSingleObject(target, WAIT_MS) != WAIT_OBJECT_0)
    {
        printf("gw2 test suspfree: %s: thread did not exit\n", name);
        return 1;
    }
    CloseHandle(target);
    target = NULL;

    int ok = (bad_rip == 0 && bad_rax == 0 && bad_regs == 0 && bad_xmm == 0 && bad_rep == 0 && result == counter);
    if (kind == LOOP_REP && memcmp(rep_dst, rep_src, REP_BYTES) != 0)
        ok = 0;

    printf("gw2 test suspfree: %s: %d suspends, count=%lld, result=%lld, bad_rip=%d bad_rax=%d bad_regs=%d bad_xmm=%d bad_rep=%d\n",
           name, SUSPENDS, counter, result, bad_rip, bad_rax, bad_regs, bad_xmm, bad_rep);
    fflush(stdout);
    return ok ? 0 : 1;
}

static int run_live_getctx(void)
{
    counter = 0;
    stop = 0;
    result = -1;
    active_kind = LOOP_COND;

    target = CreateThread(NULL, 0, spinner, NULL, 0, NULL);
    if (!target || !wait_counter_move(0))
    {
        printf("gw2 test suspfree: live-getctx: thread never entered loop\n");
        return 1;
    }

    const ULONG64 lo_addr = (ULONG64)(uintptr_t)sf_cond_loop;
    const ULONG64 hi_addr = (ULONG64)(uintptr_t)sf_cond_end;
    int bad_rip = 0, bad_xmm = 0;

    for (int i = 0; i < LIVE_GETCTX; i++)
    {
        int r = query_once(FALSE, SUSPEND_LIMIT_MS);
        if (r != 1)
        {
            printf("gw2 test suspfree: live-getctx: call %d %s (err=%lu)\n", i,
                   r == 0 ? "timed out" : "failed", seen_error);
            return 1;
        }
        if (seen.Rip < lo_addr || seen.Rip > hi_addr)
            bad_rip++;
        if (seen.Xmm0.Low != XMM0_LO || (ULONG64)seen.Xmm0.High != XMM0_HI)
            bad_xmm++;
    }

    InterlockedExchange(&stop, 1);
    if (WaitForSingleObject(target, WAIT_MS) != WAIT_OBJECT_0)
    {
        printf("gw2 test suspfree: live-getctx: thread did not exit\n");
        return 1;
    }
    CloseHandle(target);
    target = NULL;

    printf("gw2 test suspfree: live-getctx: %d reads, count=%lld, result=%lld, bad_rip=%d bad_xmm=%d\n",
           LIVE_GETCTX, counter, result, bad_rip, bad_xmm);
    fflush(stdout);
    return (bad_rip == 0 && bad_xmm == 0 && result == counter) ? 0 : 1;
}

static int run_setctx_redirect(enum loop_kind kind)
{
    counter = 0;
    stop = 0;
    result = -1;
    active_kind = kind;

    target = CreateThread(NULL, 0, spinner, NULL, 0, NULL);
    if (!target || !wait_counter_move(0))
    {
        printf("gw2 test suspfree: setctx-redirect: thread never entered loop\n");
        return 1;
    }

    int r = query_once(TRUE, SUSPEND_LIMIT_MS);
    if (r != 1)
    {
        printf("gw2 test suspfree: setctx-redirect: suspend %s (err=%lu)\n",
               r == 0 ? "timed out" : "failed", seen_error);
        return 1;
    }

    CONTEXT next = seen;
    next.ContextFlags = CONTEXT_CONTROL;
    next.Rip = (ULONG64)(uintptr_t)sf_redirect_target;
    if (!SetThreadContext(target, &next))
    {
        printf("gw2 test suspfree: setctx-redirect: SetThreadContext failed (%lu)\n", GetLastError());
        return 1;
    }
    if (ResumeThread(target) == (DWORD)-1)
    {
        printf("gw2 test suspfree: setctx-redirect: ResumeThread failed (%lu)\n", GetLastError());
        return 1;
    }
    if (WaitForSingleObject(target, WAIT_MS) != WAIT_OBJECT_0)
    {
        printf("gw2 test suspfree: setctx-redirect: redirected thread did not exit\n");
        return 1;
    }
    CloseHandle(target);
    target = NULL;

    printf("gw2 test suspfree: setctx-redirect: result=0x%llx (expected 0x%llx)\n",
           (unsigned long long)result, (unsigned long long)REDIRECT_MAGIC);
    fflush(stdout);
    return (unsigned long long)result == REDIRECT_MAGIC ? 0 : 1;
}

int main(void)
{
    for (size_t i = 0; i < REP_BYTES; i++)
        rep_src[i] = (unsigned char)((i * 37u + 13u) & 0xFFu);

    const char *expect = getenv("GW2_SUSPFREE_EXPECT");
    BOOL run_all = (expect && strcmp(expect, "all") == 0);

    request = CreateEventA(NULL, FALSE, FALSE, NULL);
    done = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!request || !done || !CreateThread(NULL, 0, suspender, NULL, 0, NULL))
    {
        printf("gw2 test suspfree: helper setup failed (%lu)\n", GetLastError());
        return 1;
    }

    int rc = 0;
    if (run_all)
    {
        rc |= run_suspend_loop("cond-loop", LOOP_COND, sf_cond_loop, sf_cond_end, TRUE);
        rc |= run_suspend_loop("jmp-loop", LOOP_JMP, sf_jmp_loop, sf_jmp_end, TRUE);
        rc |= run_suspend_loop("lock-loop", LOOP_LOCK, sf_lock_loop, sf_lock_end, TRUE);
        rc |= run_suspend_loop("rep-loop", LOOP_REP, sf_rep_loop, sf_rep_end, FALSE);
        rc |= run_suspend_loop("cpuid-loop", LOOP_CPUID, sf_cpuid_loop, sf_cpuid_end, FALSE);
        rc |= run_live_getctx();
        rc |= run_setctx_redirect(LOOP_COND);
    }
    else
    {
        rc |= run_suspend_loop("jmp-loop", LOOP_JMP, sf_jmp_loop, sf_jmp_end, TRUE);
        rc |= run_setctx_redirect(LOOP_JMP);
    }

    if (rc != 0)
        return 1;

    printf("gw2 test suspfree: passed\n");
    return 0;
}
