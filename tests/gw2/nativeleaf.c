/* Calls to short functions of the engine's DLLs, for FEX_NATIVELEAFCALLS. A Win64 x86_64 program,
 * built with llvm-mingw. It calls through slots of its own on a page of .rdata, as through an import
 * address table, so that it can say which function each one names.
 *
 *   - results: memcpy, sqrt, GetCurrentThreadId and the critical section functions do what they should,
 *     and sqrt of -1, which a body refuses, too.
 *   - fault: memcpy to a page that isn't there. The handler maps it and the copy goes on. Rip is the
 *     call with GW2_NATIVELEAF_EXPECT=on, which says that a body ran, and in the function without.
 *   - lock: four threads add to a counter under one critical section, so that they wait and wake.
 *   - suspend: a thread that only copies is suspended, asked for its context and resumed.
 *   - slot: another function in the slot takes effect at the next call.
 *
 * Ends with "gw2 test nativeleaf: passed". */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

enum { MEMCPY, SQRT, THREAD_ID, ENTER, LEAVE, SLOTS };
extern void *leaf_slots[SLOTS];

void *leaf_memcpy(void *to, const void *from, size_t size);
double leaf_sqrt(double x);
DWORD leaf_thread_id(void);
void leaf_enter(CRITICAL_SECTION *section), leaf_leave(CRITICAL_SECTION *section);
void leaf_memcpy_call(void);

#define CALLER(name, slot)                          \
    ".globl " name "\n" name ":\n"                  \
    "    subq $40, %rsp\n"                          \
    ".globl " name "_call\n" name "_call:\n"        \
    "    callq *leaf_slots+8*" slot "(%rip)\n"      \
    "    addq $40, %rsp\n"                          \
    "    ret\n"

__asm__(".section .rdata,\"dr\"\n"
        ".balign 4096\n"
        ".globl leaf_slots\n"
        "leaf_slots:\n"
        "    .fill 4096, 1, 0\n"
        ".text\n"
        CALLER("leaf_memcpy", "0") CALLER("leaf_sqrt", "1") CALLER("leaf_thread_id", "2")
        CALLER("leaf_enter", "3") CALLER("leaf_leave", "4"));

static int failed;

static void check(int ok, const char *what)
{
    if (!ok)
    {
        printf("gw2 test nativeleaf: FAILED: %s\n", what);
        failed = 1;
    }
}

static uint8_t *volatile missing;
static volatile DWORD64 fault_rip;

static LONG CALLBACK handler(EXCEPTION_POINTERS *e)
{
    DWORD old;
    uint8_t *const page = missing;
    if (e->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || !page)
        return EXCEPTION_CONTINUE_SEARCH;
    missing = NULL;
    fault_rip = e->ContextRecord->Rip;
    return VirtualProtect(page, 4096, PAGE_READWRITE, &old) ? EXCEPTION_CONTINUE_EXECUTION : EXCEPTION_CONTINUE_SEARCH;
}

static int set_slot(int slot, void *function)
{
    DWORD old;
    if (!VirtualProtect(leaf_slots, 4096, PAGE_READWRITE, &old))
        return 0;
    leaf_slots[slot] = function;
    return VirtualProtect(leaf_slots, 4096, PAGE_READONLY, &old);
}

static CRITICAL_SECTION section;
static uint64_t counter;

static DWORD WINAPI add(void *arg)
{
    for (int i = 0; i < 100000; i++)
    {
        leaf_enter(&section);
        leaf_enter(&section);
        counter++;
        leaf_leave(&section);
        leaf_leave(&section);
    }
    return 0;
}

static uint8_t from[4096], to[4096];
static volatile LONG stop, copies, bad_copies;

static DWORD WINAPI copy(void *arg)
{
    while (!stop)
    {
        const size_t size = 1 + (size_t)copies * 37 % sizeof(to);
        to[size - 1] = ~from[size - 1];
        if (leaf_memcpy(to, from, size) != to || memcmp(to, from, size))
            bad_copies++;
        copies++;
    }
    return 0;
}

static void *no_copy(void *a, const void *b, size_t size) { return NULL; }

int main(void)
{
    const char *const expect = getenv("GW2_NATIVELEAF_EXPECT");
    const HMODULE crt = LoadLibraryA("ucrtbase.dll"), kernel = GetModuleHandleA("kernel32.dll");
    void *const functions[SLOTS] = {
        (void *)GetProcAddress(crt, "memcpy"), (void *)GetProcAddress(crt, "sqrt"),
        (void *)GetProcAddress(kernel, "GetCurrentThreadId"), (void *)GetProcAddress(kernel, "EnterCriticalSection"),
        (void *)GetProcAddress(kernel, "LeaveCriticalSection")};
    for (int i = 0; i < SLOTS; i++)
        check(functions[i] && set_slot(i, functions[i]), "a slot");
    if (failed)
        return 1;
    AddVectoredExceptionHandler(1, handler);
    InitializeCriticalSection(&section);
    for (size_t i = 0; i < sizeof(from); i++)
        from[i] = (uint8_t)(i * 7 + (i >> 8));

    for (int i = 0; i < 1000; i++)
    {
        check(leaf_memcpy(to, from + i, i) == to && !memcmp(to, from + i, i), "memcpy");
        check(leaf_sqrt((double)i * i) == i, "sqrt");
        check(isnan(leaf_sqrt(-1.0)), "sqrt of -1");
        check(leaf_thread_id() == GetCurrentThreadId(), "GetCurrentThreadId");
        leaf_enter(&section);
        leaf_enter(&section);
        check(section.RecursionCount == 2 && section.OwningThread == (HANDLE)(ULONG_PTR)GetCurrentThreadId(), "a held lock");
        leaf_leave(&section);
        leaf_leave(&section);
        check(section.LockCount == -1 && !section.RecursionCount && !section.OwningThread, "a free lock");
    }

    uint8_t *const pages = VirtualAlloc(NULL, 8192, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    for (size_t size = 41; size <= 2000; size = size * 3 / 2)
    {
        DWORD old;
        uint8_t *const at = pages + 4096 - 40;
        memset(pages, 0, 8192);
        VirtualProtect(pages + 4096, 4096, PAGE_NOACCESS, &old);
        fault_rip = 0;
        missing = pages + 4096;
        check(leaf_memcpy(at, from, size) == at && !memcmp(at, from, size) && !at[size], "the copy after a fault");
        check((fault_rip == (DWORD64)leaf_memcpy_call) == (expect != NULL), "the fault's Rip");
    }

    HANDLE threads[4];
    for (int i = 0; i < 4; i++)
        threads[i] = CreateThread(NULL, 0, add, NULL, 0, NULL);
    WaitForMultipleObjects(4, threads, TRUE, INFINITE);
    check(counter == 400000, "the counter under the lock");

    const HANDLE copier = CreateThread(NULL, 0, copy, NULL, 0, NULL);
    for (int i = 0; i < 2000; i++)
    {
        CONTEXT context = {.ContextFlags = CONTEXT_FULL};
        check(SuspendThread(copier) != (DWORD)-1, "SuspendThread");
        check(GetThreadContext(copier, &context) && context.Rip, "GetThreadContext");
        check(ResumeThread(copier) != (DWORD)-1, "ResumeThread");
    }
    stop = 1;
    WaitForSingleObject(copier, INFINITE);
    check(copies && !bad_copies, "the copies of a suspended thread");

    check(set_slot(MEMCPY, (void *)no_copy) && !leaf_memcpy(to, from, 8), "a call through another slot value");
    check(set_slot(MEMCPY, functions[MEMCPY]) && leaf_memcpy(to, from, 8) == to, "a call through the old slot value");

    if (failed)
        return 1;
    printf("gw2 test nativeleaf: passed\n");
    return 0;
}
