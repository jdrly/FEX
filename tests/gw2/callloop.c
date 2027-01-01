/* gw2 (jdrly/gw2-on-mac#389): a thread in a loop that calls a function can still be suspended
 * when the block the call returns to doesn't poll the suspend doorbell
 * (FEX_SKIPRETURNSITESUSPENDCHECK=1). A Win64 x86_64 program, built with llvm-mingw.
 *
 * On Windows FEX polls the doorbell at every entry point of a unit and before an unconditional
 * backward jump. Since Mach9 v0.9.0 it also polls on the taken path of a conditional one. Each loop
 * below calls a leaf function in a unit of its own and closes with "je" back. So the loop polls at
 * three places an iteration: the leaf's entry, the block after the call, which is an entry point of
 * the loop's unit, and the je. With the switch the block after the call doesn't:
 *
 *   direct    call cl_leaf
 *   indirect  call *%r8, with r8 holding cl_leaf, which takes the L1 lookup
 *
 * The leaf counts in rax and stores the count, so at each poll rax equals the counter in memory.
 * A helper thread calls SuspendThread and GetThreadContext, and the main thread waits for it with a
 * time limit, so a suspend that never comes ends the attempt instead of the run.
 *
 * Each loop is suspended 1,000 times, within 10 s each time. Each time the context has to show
 * Rip at a poll, rax equal to the counter in memory, and rcx, rdx and r8 the loop's pointers. After
 * each resume the counter has to move on. At the end the thread returns its register, which has to
 * equal the counter.
 *
 * GW2_CALLLOOP_EXPECT=leaf (with FEX_SKIPRETURNSITESUSPENDCHECK): every suspend is at the leaf's entry
 * or the je, and none after the call.
 * GW2_CALLLOOP_EXPECT=both (without it): every suspend is at the leaf's entry, after the call or at
 * the je, and the first two have some each. That shows the test can tell the two apart.
 * GW2_CALLLOOP_EXPECT=any (with FEX_SUSPENDWITHOUTPOLL): every suspend is at the leaf's entry,
 * the loop's top, or after the call, without requiring every place to be hit.
 *
 * Prints a line per loop and ends with "gw2 test callloop: passed". */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

#include "suspend.h"

typedef long long (*loop_fn)(volatile long long *counter, volatile LONG *stop, void *leaf);
long long cl_direct(volatile long long *counter, volatile LONG *stop, void *leaf);
long long cl_indirect(volatile long long *counter, volatile LONG *stop, void *leaf);
extern const unsigned char cl_leaf[], cl_direct_loop[], cl_direct_ret[], cl_indirect_loop[], cl_indirect_ret[];
extern const unsigned char cl_direct_je[], cl_indirect_je[];

/* cl_leaf sits after a ret, where no unit decodes into it, so it is a unit of its own */
__asm__(".text\n"
        ".globl cl_direct\n"
        "cl_direct:\n"
        "  xorl %eax, %eax\n"
        ".globl cl_direct_loop\n"
        "cl_direct_loop:\n"
        "  call cl_leaf\n"
        ".globl cl_direct_ret\n"
        "cl_direct_ret:\n"
        "  cmpl $0, (%rdx)\n"
        ".globl cl_direct_je\n"
        "cl_direct_je:\n"
        "  je cl_direct_loop\n"
        "  ret\n"

        ".globl cl_indirect\n"
        "cl_indirect:\n"
        "  xorl %eax, %eax\n"
        ".globl cl_indirect_loop\n"
        "cl_indirect_loop:\n"
        "  call *%r8\n"
        ".globl cl_indirect_ret\n"
        "cl_indirect_ret:\n"
        "  cmpl $0, (%rdx)\n"
        ".globl cl_indirect_je\n"
        "cl_indirect_je:\n"
        "  je cl_indirect_loop\n"
        "  ret\n"

        ".p2align 4\n"
        ".globl cl_leaf\n"
        "cl_leaf:\n"
        "  incq %rax\n"
        "  movq %rax, (%rcx)\n"
        "  ret\n");

struct loop
{
    const char *name;
    loop_fn fn;
    const unsigned char *loop_top;
    const unsigned char *ret;
    const unsigned char *je;
};

static const struct loop loops[] = {
    {"direct", cl_direct, cl_direct_loop, cl_direct_ret, cl_direct_je},
    {"indirect", cl_indirect, cl_indirect_loop, cl_indirect_ret, cl_indirect_je},
};

#define SUSPENDS 1000
#define SUSPEND_LIMIT_MS 10000
#define WAIT_MS 10000

static volatile long long counter;
static volatile LONG stop;
static loop_fn running;
static long long result;

static DWORD WINAPI spinner(void *arg)
{
    (void)arg;
    result = running(&counter, &stop, (void *)cl_leaf);
    return 0;
}

static int failed;

/* Starts the loop on a new thread and waits until it has counted to 1,000. */
static HANDLE start_loop(const struct loop *l)
{
    counter = 0;
    stop = 0;
    running = l->fn;
    HANDLE t = CreateThread(NULL, 0, spinner, NULL, 0, NULL);
    if (!t)
    {
        printf("gw2 test callloop: %s FAILED: CreateThread error %lu\n", l->name, GetLastError());
        failed = 1;
        return NULL;
    }
    ULONGLONG deadline = GetTickCount64() + WAIT_MS;
    while (counter < 1000 && GetTickCount64() < deadline)
        Sleep(1);
    if (counter < 1000)
    {
        printf("gw2 test callloop: %s FAILED: the loop counted to %lld in %d ms\n", l->name, counter, WAIT_MS);
        failed = 1;
        return NULL;
    }
    target = t;
    return t;
}

/* Stops the loop. The thread has to end and return the counter. */
static void end_loop(const struct loop *l, HANDLE t)
{
    stop = 1;
    if (WaitForSingleObject(t, WAIT_MS) != WAIT_OBJECT_0)
    {
        printf("gw2 test callloop: %s FAILED: the thread didn't end\n", l->name);
        failed = 1;
        return;
    }
    CloseHandle(t);
    if (result != counter)
    {
        printf("gw2 test callloop: %s FAILED: the thread returned %lld, the counter is %lld\n", l->name, result, counter);
        failed = 1;
    }
}

enum expect_mode
{
    EXPECT_LEAF,
    EXPECT_BOTH,
    EXPECT_ANY,
};

static void suspend_loop(const struct loop *l, enum expect_mode mode)
{
    HANDLE t = start_loop(l);
    if (!t)
        return;
    ULONGLONG longest = 0;
    int at_leaf = 0, at_ret = 0, at_top = 0, at_je = 0;
    for (int i = 1; i <= SUSPENDS; i++)
    {
        ULONGLONG start = GetTickCount64();
        int r = suspend_once(SUSPEND_LIMIT_MS);
        ULONGLONG took = GetTickCount64() - start;
        if (took > longest)
            longest = took;
        if (r <= 0)
        {
            if (r == 0)
                printf("gw2 test callloop: %s FAILED at %d: not suspended within %d ms\n", l->name, i, SUSPEND_LIMIT_MS);
            else
                printf("gw2 test callloop: %s FAILED at %d: error %lu\n", l->name, i, seen_error);
            failed = 1;
            return;
        }
        long long memory = counter;
        long long reg = (long long)seen.Rax;
        int leaf = seen.Rip == (DWORD64)cl_leaf;
        int ret = seen.Rip == (DWORD64)l->ret;
        int top = seen.Rip == (DWORD64)l->loop_top;
        int je = seen.Rip == (DWORD64)l->je;
        at_leaf += leaf;
        at_ret += ret;
        at_top += top;
        at_je += je;
        int rip_ok = leaf || (ret && mode != EXPECT_LEAF) || (top && mode == EXPECT_ANY) || (je && mode != EXPECT_ANY);
        if (!rip_ok || reg != memory || seen.Rcx != (DWORD64)&counter || seen.Rdx != (DWORD64)&stop ||
            seen.R8 != (DWORD64)cl_leaf)
        {
            printf("gw2 test callloop: %s FAILED at %d: rip %p (leaf %p, top %p, after the call %p, je %p), rax %lld, counter %lld, "
                   "rcx %p, rdx %p, r8 %p\n",
                   l->name, i, (void *)seen.Rip, (const void *)cl_leaf, (const void *)l->loop_top, (const void *)l->ret,
                   (const void *)l->je, reg, memory, (void *)seen.Rcx, (void *)seen.Rdx, (void *)seen.R8);
            failed = 1;
            ResumeThread(t);
            return;
        }
        if (ResumeThread(t) == (DWORD)-1)
        {
            printf("gw2 test callloop: %s FAILED at %d: ResumeThread error %lu\n", l->name, i, GetLastError());
            failed = 1;
            return;
        }
        ULONGLONG deadline = GetTickCount64() + WAIT_MS;
        while (counter == memory && GetTickCount64() < deadline)
            SwitchToThread();
        if (counter == memory)
        {
            DWORD ended = WaitForSingleObject(t, 0) == WAIT_OBJECT_0;
            printf("gw2 test callloop: %s FAILED at %d: the counter stayed at %lld after the resume%s\n", l->name, i, memory,
                   ended ? ", the thread left the loop" : "");
            failed = 1;
            return;
        }
    }
    end_loop(l, t);
    if (failed)
        return;
    printf("gw2 test callloop: %s suspended %d times, %d at the leaf's entry, %d at the loop top, %d after the call and %d at the je, "
           "counter %lld, longest suspend %llu ms\n",
           l->name, SUSPENDS, at_leaf, at_top, at_ret, at_je, counter, longest);
    if (mode == EXPECT_BOTH && (at_leaf == 0 || at_ret == 0))
    {
        printf("gw2 test callloop: %s FAILED: without the switch the leaf's entry and the block after the call have to poll\n", l->name);
        failed = 1;
    }
}

int main(void)
{
    const char *expect = getenv("GW2_CALLLOOP_EXPECT");
    enum expect_mode mode;
    if (expect && !strcmp(expect, "leaf"))
        mode = EXPECT_LEAF;
    else if (expect && !strcmp(expect, "both"))
        mode = EXPECT_BOTH;
    else if (expect && !strcmp(expect, "any"))
        mode = EXPECT_ANY;
    else
    {
        printf("gw2 test callloop: FAILED: GW2_CALLLOOP_EXPECT has to be leaf, both or any\n");
        return 1;
    }
    if (!start_suspender())
    {
        printf("gw2 test callloop: FAILED: setup error %lu\n", GetLastError());
        return 1;
    }
    for (size_t i = 0; i < sizeof(loops) / sizeof(loops[0]) && !failed; i++)
        suspend_loop(&loops[i], mode);
    if (failed)
        return 1;
    printf("gw2 test callloop: passed\n");
    return 0;
}
