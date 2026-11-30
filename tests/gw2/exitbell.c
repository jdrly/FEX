/* gw2 (jdrly/gw2-on-mac#407): exits from JIT code into native code still answer a suspend, and a
 * native function still returns to a native caller through check_target_ec, for
 * FEX_EXITDOORBELLFROMFRAME. A Win64 x86_64 program, built with llvm-mingw, next to exitbell.dll
 * (tests/gw2/arm64ec/exitbell.c, ARM64EC).
 *
 *   exitbell.exe
 *
 * through  gw2_exitbell_through (native) calls eb_tail (x86 code here), which jumps on to
 *          gw2_exitbell_next (native). That function's return goes from native code to its native
 *          caller through check_target_ec. 1,000 calls, each has to return n + 2.
 * suspend  a thread calls gw2_exitbell_next in a loop, each call an exit from JIT code and its
 *          return an entry, and stores the count. A helper thread calls SuspendThread and
 *          GetThreadContext 1,000 times, each within 10 s, and after each resume the count has to
 *          move on. The program prints how many suspends found Rip in each module. One in FEX's
 *          DLL stopped in its exit or entry code, which is where a suspend that the exit's doorbell
 *          check takes resumes. At the end the thread returns its count, which has to equal the one
 *          in memory.
 *
 * Ends with "gw2 test exitbell: passed". */
#include <stdio.h>
#include <string.h>
#include <windows.h>

typedef long long (*next_fn)(long long);
typedef long long (*through_fn)(next_fn, long long);

long long eb_tail(long long n);
void *eb_target;

__asm__(".text\n"
        ".globl eb_tail\n"
        "eb_tail:\n"
        "  jmp *eb_target(%rip)\n");

#define CALLS 1000
#define SUSPENDS 1000
#define SUSPEND_LIMIT_MS 10000
#define WAIT_MS 10000

static next_fn volatile next;
static volatile long long counter;
static volatile LONG stop;
static long long result;

static DWORD WINAPI caller(void *arg)
{
    (void)arg;
    long long n = 0;
    while (!stop)
    {
        n = next(n);
        counter = n;
    }
    result = n;
    return 0;
}

/* The helper: on each request, suspends the target and reads its context. */
static HANDLE target, request, done;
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
        BOOL ok = SuspendThread(target) != (DWORD)-1 && GetThreadContext(target, &ctx);
        seen_error = ok ? 0 : GetLastError();
        seen = ctx;
        seen_ok = ok;
        SetEvent(done);
    }
}

/* 1 when the target was suspended within limit and seen holds its context, 0 when the limit ran
 * out first, -1 on an error */
static int suspend_once(DWORD limit)
{
    SetEvent(request);
    DWORD w = WaitForSingleObject(done, limit);
    if (w == WAIT_TIMEOUT)
        return 0;
    return w == WAIT_OBJECT_0 && seen_ok ? 1 : -1;
}

enum
{
    IN_EXE,
    IN_DLL,
    IN_NTDLL,
    IN_FEX,
    IN_OTHER,
    IN_NONE,
    PLACES
};
static const char *const place_names[PLACES] = {"exitbell.exe", "exitbell.dll", "ntdll.dll", "FEX's DLL", "another module",
                                                 "no module"};
static HMODULE exe, dll, ntdll, fex;

static int place_of(DWORD64 rip)
{
    HMODULE m;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            (LPCWSTR)(ULONG_PTR)rip, &m))
        return IN_NONE;
    return m == exe ? IN_EXE : m == dll ? IN_DLL : m == ntdll ? IN_NTDLL : fex && m == fex ? IN_FEX : IN_OTHER;
}

static int through(through_fn f)
{
    for (long long i = 0; i < CALLS; i++)
    {
        long long r = f(eb_tail, i);
        if (r != i + 2)
        {
            printf("gw2 test exitbell: through FAILED at %lld: returned %lld\n", i, r);
            return 0;
        }
    }
    printf("gw2 test exitbell: through: %d calls returned to their native caller\n", CALLS);
    return 1;
}

static int suspend(void)
{
    counter = 0;
    stop = 0;
    HANDLE t = CreateThread(NULL, 0, caller, NULL, 0, NULL);
    if (!t)
    {
        printf("gw2 test exitbell: suspend FAILED: CreateThread error %lu\n", GetLastError());
        return 0;
    }
    ULONGLONG deadline = GetTickCount64() + WAIT_MS;
    while (counter < 1000 && GetTickCount64() < deadline)
        Sleep(1);
    if (counter < 1000)
    {
        printf("gw2 test exitbell: suspend FAILED: the loop counted to %lld in %d ms\n", counter, WAIT_MS);
        return 0;
    }
    target = t;
    int places[PLACES] = {0};
    ULONGLONG longest = 0;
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
                printf("gw2 test exitbell: suspend FAILED at %d: not suspended within %d ms\n", i, SUSPEND_LIMIT_MS);
            else
                printf("gw2 test exitbell: suspend FAILED at %d: error %lu\n", i, seen_error);
            return 0;
        }
        places[place_of(seen.Rip)]++;
        long long memory = counter;
        if (ResumeThread(t) == (DWORD)-1)
        {
            printf("gw2 test exitbell: suspend FAILED at %d: ResumeThread error %lu\n", i, GetLastError());
            return 0;
        }
        deadline = GetTickCount64() + WAIT_MS;
        while (counter == memory && GetTickCount64() < deadline)
            SwitchToThread();
        if (counter == memory)
        {
            printf("gw2 test exitbell: suspend FAILED at %d: the count stayed at %lld after the resume\n", i, memory);
            return 0;
        }
    }
    stop = 1;
    if (WaitForSingleObject(t, WAIT_MS) != WAIT_OBJECT_0)
    {
        printf("gw2 test exitbell: suspend FAILED: the thread didn't end\n");
        return 0;
    }
    CloseHandle(t);
    if (result != counter)
    {
        printf("gw2 test exitbell: suspend FAILED: the thread returned %lld, the count is %lld\n", result, counter);
        return 0;
    }
    printf("gw2 test exitbell: suspended %d times, count %lld, longest suspend %llu ms\n", SUSPENDS, counter, longest);
    for (int p = 0; p < PLACES; p++)
        printf("gw2 test exitbell: suspends in %s: %d\n", place_names[p], places[p]);
    return 1;
}

int main(void)
{
    exe = GetModuleHandleW(NULL);
    ntdll = GetModuleHandleW(L"ntdll.dll");
    fex = GetModuleHandleW(L"xtajit64.dll");
    if (!fex)
        fex = GetModuleHandleW(L"libarm64ecfex.dll");
    dll = LoadLibraryA("exitbell.dll");
    if (!dll)
    {
        printf("gw2 test exitbell: can't load exitbell.dll (error %lu)\n", GetLastError());
        return 1;
    }
    next = (next_fn)GetProcAddress(dll, "gw2_exitbell_next");
    through_fn f = (through_fn)GetProcAddress(dll, "gw2_exitbell_through");
    if (!next || !f)
    {
        printf("gw2 test exitbell: exitbell.dll has no gw2_exitbell_next or gw2_exitbell_through\n");
        return 1;
    }
    eb_target = (void *)next;
    printf("gw2 test exitbell: FEX's DLL is %s\n", fex ? "loaded" : "not found");
    request = CreateEventW(NULL, FALSE, FALSE, NULL);
    done = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!request || !done || !CreateThread(NULL, 0, suspender, NULL, 0, NULL))
    {
        printf("gw2 test exitbell: FAILED: setup error %lu\n", GetLastError());
        return 1;
    }
    if (!through(f) || !suspend())
        return 1;
    printf("gw2 test exitbell: passed\n");
    return 0;
}
