/* Control Flow Guard's dispatch slot, for FEX_FOLDCFGDISPATCH. A Win64 x86_64 program, built with
 * llvm-mingw, whose load config names __guard_dispatch_icall_fptr, a slot in .rdata that points to a
 * `jmp *%rax`, as in a binary MSVC built with /guard:cf.
 *
 * With the switch, `call *slot(%rip)` and `jmp *slot(%rip)` go straight to rax while the slot holds
 * that thunk. Each part checks where they arrive:
 *
 *   - targets: x86 functions that take turns, and native ARM64EC ones (kernel32.dll) first and
 *     mixed with x86, at a call and at a jump.
 *   - fault: a target that isn't mapped faults with its address as Rip, and with the return address
 *     on the stack.
 *   - step: single-stepping a call stops at the thunk, also after the same slot folded elsewhere.
 *   - slot: another pointer in the slot takes effect at the next call. This goes before the thunk's
 *     part, which drops the callers.
 *   - thunk: other code in the thunk's place does too.
 *
 * Ends with "gw2 test cfgdispatch: passed". */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <windows.h>

typedef uint64_t (*site)(void *target, uint64_t arg);

extern void *__guard_dispatch_icall_fptr;
extern const IMAGE_LOAD_CONFIG_DIRECTORY64 _load_config_used;

uint64_t cfg_call(void *target, uint64_t arg);
uint64_t cfg_jump(void *target, uint64_t arg);
uint64_t cfg_native_first(void *target, uint64_t arg);
uint64_t cfg_step(void *target, uint64_t arg);
void cfg_call_return(void), cfg_step_return(void), cfg_count(void);
volatile LONG64 cfg_counter;

__asm__(".text\n"
        ".globl cfg_call\n"
        "cfg_call:\n"
        "    movq %rcx, %rax\n"
        "    movq %rdx, %rcx\n"
        "    subq $40, %rsp\n"
        "    callq *__guard_dispatch_icall_fptr(%rip)\n"
        ".globl cfg_call_return\n"
        "cfg_call_return:\n"
        "    addq $40, %rsp\n"
        "    ret\n"

        ".globl cfg_jump\n"
        "cfg_jump:\n"
        "    movq %rcx, %rax\n"
        "    movq %rdx, %rcx\n"
        "    jmpq *__guard_dispatch_icall_fptr(%rip)\n"

        ".globl cfg_native_first\n"
        "cfg_native_first:\n"
        "    movq %rcx, %rax\n"
        "    movq %rdx, %rcx\n"
        "    subq $40, %rsp\n"
        "    callq *__guard_dispatch_icall_fptr(%rip)\n"
        "    addq $40, %rsp\n"
        "    ret\n"

        ".globl cfg_step\n"
        "cfg_step:\n"
        "    movq %rcx, %rax\n"
        "    movq %rdx, %rcx\n"
        "    subq $40, %rsp\n"
        "    pushfq\n"
        "    orq $0x100, (%rsp)\n"
        "    popfq\n"
        "    nop\n"
        "    callq *__guard_dispatch_icall_fptr(%rip)\n"
        ".globl cfg_step_return\n"
        "cfg_step_return:\n"
        "    nop\n"
        "    addq $40, %rsp\n"
        "    ret\n"

        ".globl cfg_count\n"
        "cfg_count:\n"
        "    lock incq cfg_counter(%rip)\n"
        "    jmpq *%rax\n");

static uint64_t add_1(uint64_t x) { return x + 1; }
static uint64_t add_2(uint64_t x) { return x + 2; }

static int failed;

static void check(int ok, const char *what)
{
    if (!ok)
    {
        printf("gw2 test cfgdispatch: FAILED: %s\n", what);
        failed = 1;
    }
}

static uint8_t *thunk;
static volatile DWORD64 fault_rip, fault_return, bad_target;
static volatile int stepping, saw_thunk, steps;

static LONG CALLBACK handler(EXCEPTION_POINTERS *e)
{
    CONTEXT *c = e->ContextRecord;
    const DWORD code = e->ExceptionRecord->ExceptionCode;
    if (code == EXCEPTION_ACCESS_VIOLATION && bad_target)
    {
        /* return 0 to the caller, as the target would have */
        bad_target = 0;
        fault_rip = c->Rip;
        fault_return = *(DWORD64 *)c->Rsp;
        c->Rax = 0;
        c->Rip = fault_return;
        c->Rsp += 8;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (code == EXCEPTION_SINGLE_STEP)
    {
        /* TF can outlive cfg_step, as a block FEX already has runs without steps (ADR 0013) */
        saw_thunk |= c->Rip == (DWORD64)thunk;
        if (!stepping || c->Rip == (DWORD64)cfg_step_return || ++steps > 64)
            c->EFlags &= ~0x100;
        else
            c->EFlags |= 0x100;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

static int put(void *to, const void *from, size_t size, DWORD protect)
{
    DWORD old;
    if (!VirtualProtect(to, size, protect, &old))
        return 0;
    memcpy(to, from, size);
    return VirtualProtect(to, size, old, &old) && FlushInstructionCache(GetCurrentProcess(), to, size);
}

int main(void)
{
    const site sites[] = {cfg_call, cfg_jump};
    void **const slot = (void **)_load_config_used.GuardCFDispatchFunctionPointer;
    void *const count = (void *)cfg_count;
    const HMODULE kernel = GetModuleHandleA("kernel32.dll");
    void *const native = (void *)GetProcAddress(kernel, "GetCurrentThreadId");
    const DWORD id = GetCurrentThreadId();

    check(slot == &__guard_dispatch_icall_fptr, "the load config names another slot");
    thunk = __guard_dispatch_icall_fptr;
    if (failed || !native || thunk[0] != 0xff || thunk[1] != 0xe0)
    {
        printf("gw2 test cfgdispatch: no jmp *%%rax in the slot\n");
        return 1;
    }
    AddVectoredExceptionHandler(1, handler);

    for (int i = 0; i < 1000; i++)
    {
        for (int s = 0; s < 2; s++)
        {
            check(sites[s](i & 1 ? add_2 : add_1, i) == (uint64_t)i + 1 + (i & 1), "an x86 target");
            if (i % 10 == 9)
                check((DWORD)sites[s](native, 0) == id, "a native target after x86 ones");
        }
        check((DWORD)cfg_native_first(native, 0) == id, "a native target first");
        if (i % 10 == 9)
            check(cfg_native_first(add_1, i) == (uint64_t)i + 1, "an x86 target after native ones");
    }

    uint8_t *const page = VirtualAlloc(NULL, 4096, MEM_RESERVE, PAGE_NOACCESS);
    for (int s = 0; s < 2; s++)
    {
        bad_target = (DWORD64)page;
        check(sites[s](page, 0) == 0 && fault_rip == (DWORD64)page, "the fault's Rip");
        check((fault_return == (DWORD64)cfg_call_return) == (s == 0), "the return address at the fault");
    }

    /* so FEX has no block of the thunk to run without a step */
    FlushInstructionCache(GetCurrentProcess(), thunk, 2);
    stepping = 1;
    check(cfg_step(add_1, 7) == 8, "the call while stepping");
    stepping = 0;
    check(saw_thunk, "the step at the thunk");

    check(put(slot, &count, sizeof(count), PAGE_READWRITE), "the write to the slot");
    for (int s = 0; s < 2; s++)
        check(sites[s](add_1, 1) == 2, "a call through another slot value");
    check(cfg_counter == 2, "the slot's new code didn't run");
    check(put(slot, &thunk, sizeof(thunk), PAGE_READWRITE), "the write back to the slot");
    for (int s = 0; s < 2; s++)
        check(sites[s](add_1, 1) == 2, "a call through the old slot value");
    check(cfg_counter == 2, "the slot's new code still ran");

    uint8_t jump[5] = {0xe9};
    const int32_t rel = (int32_t)((uint8_t *)count - (thunk + sizeof(jump)));
    memcpy(jump + 1, &rel, sizeof(rel));
    uint8_t before[sizeof(jump)];
    memcpy(before, thunk, sizeof(before));
    check(put(thunk, jump, sizeof(jump), PAGE_EXECUTE_READWRITE), "the write to the thunk");
    for (int s = 0; s < 2; s++)
        check(sites[s](add_1, 1) == 2, "a call through the patched thunk");
    check(cfg_counter == 4, "the patched thunk didn't run");
    check(put(thunk, before, sizeof(before), PAGE_EXECUTE_READWRITE), "the write back to the thunk");
    for (int s = 0; s < 2; s++)
        check(sites[s](add_1, 1) == 2, "a call through the old thunk");
    check(cfg_counter == 4, "the patched thunk still ran");

    if (failed)
        return 1;
    printf("gw2 test cfgdispatch: passed\n");
    return 0;
}
