/* gw2 (jdrly/gw2-on-mac#394): indirect call and jump inline cache, for FEX_INDIRECTCALLCACHE.
 * A Win64 x86_64 program, built with llvm-mingw.
 *
 * With the switch, an indirect call or non-indexed memory indirect jump emits a pre-emitted guard
 * loading Record->GuestRIP (initialized to ~0ULL) and arms once on its first x86 target by
 * patching LookupLabel from `b arm` to `nop`. An ARM64EC target leaves Record->GuestRIP at ~0ULL
 * and patches `b arm` to `nop`, so it never arms as an x86 direct link. Each part checks that every
 * call and jump reaches the exact target it named:
 *
 *   - basic: monomorphic and polymorphic `call reg`, `call [reg + offset]`, `call [rip + global]`,
 *     `jmp [reg + offset]`, `jmp [rip + global]`, register jump table (`jmp reg`), and CF/ZF
 *     preservation across arming, hit and miss.
 *   - native: indirect call and indirect jump sites targeting native ARM64EC functions
 *     (`GetCurrentThreadId` / `GetCurrentProcessId` in kernel32.dll), first-seen native then mixed
 *     with x86, and first-seen x86 then mixed with native.
 *   - step: single-stepping (TF) across an unarmed indirect call and an armed indirect call.
 *   - stress: the stress test from INLINE-CACHE.md: two worker threads call through one shared
 *     indirect call site (and one shared indirect memory jump site) with different targets while a
 *     third thread invalidates the first target's code (page write + FlushInstructionCache),
 *     100,000 rounds per worker, plus concurrent arming races on fresh unarmed sites (x86 vs x86
 *     and x86 vs ARM64EC). Every call must return the exact value of the function it named.
 *
 * Ends with "gw2 test indirectcache: passed". */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <windows.h>

typedef uint64_t (*fn_u64)(uint64_t);

struct vtable {
    uint64_t pad;
    fn_u64 fn;
};

/* Global function pointer for [rip + disp] sites */
static fn_u64 volatile g_call_target;
static fn_u64 volatile g_jmp_target;

/* Assembly helpers with explicit indirect call/jump shapes */
uint64_t ic_call_reg(fn_u64 fn, uint64_t arg);
uint64_t ic_call_mem(const struct vtable *vt, uint64_t arg);
uint64_t ic_call_rip(uint64_t arg);
uint64_t ic_jmp_mem(const struct vtable *vt, uint64_t arg);
uint64_t ic_jmp_rip(uint64_t arg);
uint64_t ic_jmp_reg_table(uint64_t idx);
uint64_t ic_call_flags(fn_u64 fn, uint64_t set_cf, uint64_t set_zf);
uint64_t ic_jmp_flags(const struct vtable *vt, uint64_t set_cf, uint64_t set_zf);
uint64_t ic_fn_flags_a(void);
uint64_t ic_fn_flags_b(void);

/* Native ARM64EC test sites (distinct call/jump sites so each tests its own arming order) */
uint64_t ic_native_first_call(void *fn);
uint64_t ic_x86_first_call(void *fn);
uint64_t ic_native_first_jmp(void *const *slot);

/* Single-step test helper */
uint64_t ic_tf_unarmed(fn_u64 fn, uint64_t arg);
uint64_t ic_tf_armed(fn_u64 fn, uint64_t arg, uint64_t enable_tf);
uint64_t ic_tf_cold1(uint64_t arg);
uint64_t ic_tf_cold2(uint64_t arg);
void ic_tf_u_call(void), ic_tf_u_end(void), ic_tf_u_after(void);
void ic_tf_a_call(void), ic_tf_a_end(void), ic_tf_a_after(void);
void ic_tf_clear_bp(void);

/* Stress test shared sites */
uint64_t ic_stress_call(fn_u64 fn, uint64_t arg);
uint64_t ic_stress_jmp(fn_u64 const *slot, uint64_t arg);

__asm__(".text\n"
        ".globl ic_call_reg\n"
        "ic_call_reg:\n"
        "    movq %rcx, %rax\n"
        "    movq %rdx, %rcx\n"
        "    subq $40, %rsp\n"
        "    callq *%rax\n"
        "    addq $40, %rsp\n"
        "    ret\n"

        ".globl ic_call_mem\n"
        "ic_call_mem:\n"
        "    movq %rcx, %rax\n"
        "    movq %rdx, %rcx\n"
        "    subq $40, %rsp\n"
        "    callq *8(%rax)\n"
        "    addq $40, %rsp\n"
        "    ret\n"

        ".globl ic_call_rip\n"
        "ic_call_rip:\n"
        "    subq $40, %rsp\n"
        "    callq *g_call_target(%rip)\n"
        "    addq $40, %rsp\n"
        "    ret\n"

        ".globl ic_jmp_mem\n"
        "ic_jmp_mem:\n"
        "    movq %rcx, %rax\n"
        "    movq %rdx, %rcx\n"
        "    jmpq *8(%rax)\n"

        ".globl ic_jmp_rip\n"
        "ic_jmp_rip:\n"
        "    jmpq *g_jmp_target(%rip)\n"

        ".globl ic_jmp_reg_table\n"
        "ic_jmp_reg_table:\n"
        "    andl $3, %ecx\n"
        "    leaq ic_jt_targets(%rip), %rax\n"
        "    movq (%rax,%rcx,8), %rax\n"
        "    jmpq *%rax\n"
        "ic_jt0:\n"
        "    movq $0x400, %rax\n"
        "    ret\n"
        "ic_jt1:\n"
        "    movq $0x401, %rax\n"
        "    ret\n"
        "ic_jt2:\n"
        "    movq $0x402, %rax\n"
        "    ret\n"
        "ic_jt3:\n"
        "    movq $0x403, %rax\n"
        "    ret\n"

        /* Keep flag-passing sites outside .text so FEX_ABIFLAGS=both in the dev set preserves CF/ZF. */
        ".section .icflag,\"xr\"\n"
        ".globl ic_call_flags\n"
        "ic_call_flags:\n"
        "    movq %rcx, %r10\n"
        "    subq $40, %rsp\n"
        "    xorl %eax, %eax\n"
        "    testq %r8, %r8\n"
        "    jnz 1f\n"
        "    movl $1, %eax\n"
        "1:\n"
        "    testl %eax, %eax\n" /* ZF = (set_zf != 0) */
        "    btq $0, %rdx\n"     /* CF = set_cf & 1, preserves ZF */
        "    callq *%r10\n"
        "    addq $40, %rsp\n"
        "    ret\n"

        ".globl ic_jmp_flags\n"
        "ic_jmp_flags:\n"
        "    movq %rcx, %r10\n"
        "    xorl %eax, %eax\n"
        "    testq %r8, %r8\n"
        "    jnz 1f\n"
        "    movl $1, %eax\n"
        "1:\n"
        "    testl %eax, %eax\n"
        "    btq $0, %rdx\n"
        "    jmpq *8(%r10)\n"
        ".text\n"

        ".globl ic_fn_flags_a\n"
        "ic_fn_flags_a:\n"
        "    setc %al\n"
        "    setz %dl\n"
        "    movzbl %al, %eax\n"
        "    movzbl %dl, %edx\n"
        "    shll $1, %eax\n"
        "    orl %edx, %eax\n"
        "    ret\n"

        ".globl ic_fn_flags_b\n"
        "ic_fn_flags_b:\n"
        "    setc %al\n"
        "    setz %dl\n"
        "    movzbl %al, %eax\n"
        "    movzbl %dl, %edx\n"
        "    shll $1, %eax\n"
        "    orl %edx, %eax\n"
        "    orl $0x10, %eax\n"
        "    ret\n"

        ".globl ic_native_first_call\n"
        "ic_native_first_call:\n"
        "    movq %rcx, %rax\n"
        "    subq $40, %rsp\n"
        "    callq *%rax\n"
        "    addq $40, %rsp\n"
        "    ret\n"

        ".globl ic_x86_first_call\n"
        "ic_x86_first_call:\n"
        "    movq %rcx, %rax\n"
        "    subq $40, %rsp\n"
        "    callq *%rax\n"
        "    addq $40, %rsp\n"
        "    ret\n"

        ".globl ic_native_first_jmp\n"
        "ic_native_first_jmp:\n"
        "    jmpq *(%rcx)\n"

        /* Cold callees never executed outside the single-step checks (guaranteed absent from L1) */
        ".globl ic_tf_cold1\n"
        "ic_tf_cold1:\n"
        "    leaq 0x4000(%rcx), %rax\n"
        "    ret\n"

        ".globl ic_tf_cold2\n"
        "ic_tf_cold2:\n"
        "    leaq 0x5000(%rcx), %rax\n"
        "    ret\n"

        /* Single-step helpers: enable TF, run indirect call, return */
        ".globl ic_tf_unarmed\n"
        "ic_tf_unarmed:\n"
        "    movq %rcx, %rax\n"
        "    movq %rdx, %rcx\n"
        "    subq $40, %rsp\n"
        "    pushfq\n"
        "    orq $0x100, (%rsp)\n"
        "    popfq\n"
        "    nop\n"
        ".globl ic_tf_u_call\n"
        "ic_tf_u_call:\n"
        "    callq *%rax\n"
        ".globl ic_tf_u_end\n"
        "ic_tf_u_end:\n"
        "    nop\n"
        "    addq $40, %rsp\n"
        "    ret\n"
        ".globl ic_tf_u_after\n"
        "ic_tf_u_after:\n"

        ".globl ic_tf_armed\n"
        "ic_tf_armed:\n"
        "    movq %rcx, %rax\n"
        "    movq %rdx, %rcx\n"
        "    subq $40, %rsp\n"
        "    testq %r8, %r8\n"
        "    jz 1f\n"
        "    pushfq\n"
        "    orq $0x100, (%rsp)\n"
        "    popfq\n"
        "    nop\n"
        "1:\n"
        ".globl ic_tf_a_call\n"
        "ic_tf_a_call:\n"
        "    callq *%rax\n"
        ".globl ic_tf_a_end\n"
        "ic_tf_a_end:\n"
        "    nop\n"
        "    addq $40, %rsp\n"
        "    ret\n"
        ".globl ic_tf_a_after\n"
        "ic_tf_a_after:\n"

        /* Synchronous TF-clearing breakpoint: int3 always enters RaiseException -> tf_handler ->
         * SyncThreadContext, clearing State.flags[TF] to 0 regardless of L1 or call-ret prediction. */
        ".globl ic_tf_clear_bp\n"
        "ic_tf_clear_bp:\n"
        "    int3\n"
        "    ret\n"

        ".globl ic_stress_call\n"
        "ic_stress_call:\n"
        "    movq %rcx, %rax\n"
        "    movq %rdx, %rcx\n"
        "    subq $40, %rsp\n"
        "    callq *%rax\n"
        "    addq $40, %rsp\n"
        "    ret\n"

        ".globl ic_stress_jmp\n"
        "ic_stress_jmp:\n"
        "    movq %rcx, %rax\n"
        "    movq %rdx, %rcx\n"
        "    jmpq *(%rax)\n"

        ".data\n"
        ".p2align 3\n"
        "ic_jt_targets:\n"
        "    .quad ic_jt0, ic_jt1, ic_jt2, ic_jt3\n"
        ".text\n");

static uint64_t target_100(uint64_t x) { return x + 0x1000ULL; }
static uint64_t target_200(uint64_t x) { return x + 0x2000ULL; }
static uint64_t target_300(uint64_t x) { return x + 0x3000ULL; }
static uint64_t target_x86_const(void) { return 0xCAFE1234ULL; }

/* Single-step handler */
static volatile int tf_steps;
static volatile int tf_draining;
static volatile uintptr_t tf_expect_call;
static volatile uintptr_t tf_expect_callee;
static volatile uintptr_t tf_expect_end;
static volatile int tf_saw_call;
static volatile int tf_saw_callee;
static volatile int tf_saw_end;

static LONG WINAPI tf_handler(EXCEPTION_POINTERS *info)
{
    CONTEXT *ctx = info->ContextRecord;
    uintptr_t rip = (uintptr_t)ctx->Rip;

    if (info->ExceptionRecord->ExceptionCode == EXCEPTION_BREAKPOINT && rip == (uintptr_t)ic_tf_clear_bp)
    {
        ctx->EFlags &= ~0x100;
        ctx->Rip = (uintptr_t)ic_tf_clear_bp + 1;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    if (info->ExceptionRecord->ExceptionCode != EXCEPTION_SINGLE_STEP)
        return EXCEPTION_CONTINUE_SEARCH;
    if (tf_draining || rip == (uintptr_t)ic_tf_clear_bp)
    {
        ctx->EFlags &= ~0x100;
        return EXCEPTION_CONTINUE_EXECUTION;
    }
    tf_steps++;
    if (rip == tf_expect_call)
        tf_saw_call = 1;
    if (rip == tf_expect_callee)
        tf_saw_callee = 1;
    if (rip == tf_expect_end)
        tf_saw_end = 1;
    int in_u_epilogue = rip >= (uintptr_t)ic_tf_u_end && rip < (uintptr_t)ic_tf_u_after;
    int in_a_epilogue = rip >= (uintptr_t)ic_tf_a_end && rip < (uintptr_t)ic_tf_a_after;
    if (in_u_epilogue || in_a_epilogue || tf_steps > 64)
        ctx->EFlags &= ~0x100;
    else
        ctx->EFlags |= 0x100;
    return EXCEPTION_CONTINUE_EXECUTION;
}

/* Synchronously clear any pending TF state via ic_tf_clear_bp (int3) while tf_handler is installed,
 * so warm L1 return continuations (ADR 0013) cannot leak TF past RemoveVectoredExceptionHandler. */
static __attribute__((noinline)) void tf_drain(void)
{
    tf_draining = 1;
    ic_tf_clear_bp();
    tf_draining = 0;
}

/* Emit a tiny x86_64 leaf function into an RWX page:
 *   mov eax, tag (imm32)
 *   add rax, rcx
 *   ret
 * Byte 64 on the same page is the SMC invalidation scratch byte. */
static void emit_leaf_fn(uint8_t *page, uint32_t tag)
{
    uint8_t code[12] = {
        0xb8, 0, 0, 0, 0,   /* mov eax, tag */
        0x48, 0x01, 0xc8,   /* add rax, rcx */
        0xc3,               /* ret */
        0x90, 0x90, 0x90,
    };
    memcpy(code + 1, &tag, 4);
    memcpy(page, code, sizeof(code));
    FlushInstructionCache(GetCurrentProcess(), page, sizeof(code));
}

/* Emit a fresh indirect call site into an RWX buffer:
 *   uint64_t site(void *fn, uint64_t arg)
 *   mov rax, rcx; mov rcx, rdx; sub rsp, 40; call rax; add rsp, 40; ret */
static void emit_icall_site(uint8_t *buf)
{
    static const uint8_t code[] = {
        0x48, 0x89, 0xc8,       /* mov rax, rcx */
        0x48, 0x89, 0xd1,       /* mov rcx, rdx */
        0x48, 0x83, 0xec, 0x28, /* sub rsp, 40 */
        0xff, 0xd0,             /* call rax */
        0x48, 0x83, 0xc4, 0x28, /* add rsp, 40 */
        0xc3,                   /* ret */
    };
    memcpy(buf, code, sizeof(code));
}

#define STRESS_ROUNDS 100000
#define ARM_RACE_SITES 200

struct stress_ctx {
    fn_u64 fn_a;
    fn_u64 fn_b;
    uint8_t *page_a;
    volatile LONG ready;
    volatile LONG go;
    volatile LONG abort;
    volatile LONG stop_inval;
    volatile LONG errors_a;
    volatile LONG errors_b;
    volatile LONG inval_count;
};

static DWORD WINAPI worker_a(LPVOID param)
{
    struct stress_ctx *c = (struct stress_ctx *)param;
    fn_u64 slot = c->fn_a;
    InterlockedIncrement(&c->ready);
    while (!InterlockedCompareExchange(&c->go, 0, 0))
    {
        if (InterlockedCompareExchange(&c->abort, 0, 0))
            return 0;
        YieldProcessor();
    }

    LONG err = 0;
    for (uint64_t i = 0; i < STRESS_ROUNDS; i++)
    {
        uint64_t got = ic_stress_call(c->fn_a, i);
        if (got != (0x11110000ULL + i))
            err++;
        got = ic_stress_jmp(&slot, i);
        if (got != (0x11110000ULL + i))
            err++;
    }
    InterlockedExchange(&c->errors_a, err);
    return 0;
}

static DWORD WINAPI worker_b(LPVOID param)
{
    struct stress_ctx *c = (struct stress_ctx *)param;
    fn_u64 slot = c->fn_b;
    InterlockedIncrement(&c->ready);
    while (!InterlockedCompareExchange(&c->go, 0, 0))
    {
        if (InterlockedCompareExchange(&c->abort, 0, 0))
            return 0;
        YieldProcessor();
    }

    LONG err = 0;
    for (uint64_t i = 0; i < STRESS_ROUNDS; i++)
    {
        uint64_t got = ic_stress_call(c->fn_b, i);
        if (got != (0x22220000ULL + i))
            err++;
        got = ic_stress_jmp(&slot, i);
        if (got != (0x22220000ULL + i))
            err++;
    }
    InterlockedExchange(&c->errors_b, err);
    return 0;
}

static DWORD WINAPI invalidator(LPVOID param)
{
    struct stress_ctx *c = (struct stress_ctx *)param;
    InterlockedIncrement(&c->ready);
    while (!InterlockedCompareExchange(&c->go, 0, 0))
    {
        if (InterlockedCompareExchange(&c->abort, 0, 0))
            return 0;
        YieldProcessor();
    }

    LONG count = 0;
    while (!InterlockedCompareExchange(&c->stop_inval, 0, 0))
    {
        /* Write to a harmless byte on target_a's 4 KB page to trigger FEX SMC invalidation,
         * and explicitly flush instruction cache for target_a. */
        c->page_a[64] = (uint8_t)count;
        FlushInstructionCache(GetCurrentProcess(), c->page_a, 16);
        count++;
        if ((count & 0x3f) == 0)
            Sleep(0);
    }
    InterlockedExchange(&c->inval_count, count);
    return 0;
}

typedef uint64_t (*site_fn)(void *, uint64_t);

struct arm_race_ctx {
    uint8_t *sites_mem;
    void *fn_a;
    void *fn_b;
    uint64_t expect_a;
    uint64_t expect_b;
    int is_native_b;
    volatile LONG round;
    volatile LONG abort;
    volatile LONG done_a;
    volatile LONG done_b;
    volatile LONG errors;
};

static DWORD WINAPI arm_racer_a(LPVOID param)
{
    struct arm_race_ctx *c = (struct arm_race_ctx *)param;
    LONG err = 0;
    for (int r = 0; r < ARM_RACE_SITES; r++)
    {
        while (InterlockedCompareExchange(&c->round, 0, 0) < r + 1)
        {
            if (InterlockedCompareExchange(&c->abort, 0, 0))
                return 0;
            YieldProcessor();
        }
        site_fn site = (site_fn)(c->sites_mem + (size_t)r * 32);
        for (int k = 0; k < 8; k++)
        {
            uint64_t got = site(c->fn_a, (uint64_t)(r + k));
            if (got != c->expect_a + (uint64_t)(r + k))
                err++;
        }
        InterlockedExchange(&c->done_a, r + 1);
    }
    InterlockedExchangeAdd(&c->errors, err);
    return 0;
}

static DWORD WINAPI arm_racer_b(LPVOID param)
{
    struct arm_race_ctx *c = (struct arm_race_ctx *)param;
    LONG err = 0;
    DWORD my_tid = GetCurrentThreadId();
    for (int r = 0; r < ARM_RACE_SITES; r++)
    {
        while (InterlockedCompareExchange(&c->round, 0, 0) < r + 1)
        {
            if (InterlockedCompareExchange(&c->abort, 0, 0))
                return 0;
            YieldProcessor();
        }
        site_fn site = (site_fn)(c->sites_mem + (size_t)r * 32);
        for (int k = 0; k < 8; k++)
        {
            uint64_t got = site(c->fn_b, (uint64_t)(r + k));
            uint64_t want = c->is_native_b ? (uint64_t)my_tid : (c->expect_b + (uint64_t)(r + k));
            if (c->is_native_b)
                got = (uint32_t)got;
            if (got != want)
                err++;
        }
        InterlockedExchange(&c->done_b, r + 1);
    }
    InterlockedExchangeAdd(&c->errors, err);
    return 0;
}

static int run_arm_race(const char *label, uint8_t *sites_mem, void *fn_a, uint64_t expect_a, void *fn_b, uint64_t expect_b, int is_native_b)
{
    struct arm_race_ctx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.sites_mem = sites_mem;
    ctx.fn_a = fn_a;
    ctx.fn_b = fn_b;
    ctx.expect_a = expect_a;
    ctx.expect_b = expect_b;
    ctx.is_native_b = is_native_b;

    HANDLE t1 = CreateThread(NULL, 0, arm_racer_a, &ctx, 0, NULL);
    HANDLE t2 = CreateThread(NULL, 0, arm_racer_b, &ctx, 0, NULL);
    if (!t1 || !t2)
    {
        InterlockedExchange(&ctx.abort, 1);
        if (t1)
        {
            WaitForSingleObject(t1, INFINITE);
            CloseHandle(t1);
        }
        if (t2)
        {
            WaitForSingleObject(t2, INFINITE);
            CloseHandle(t2);
        }
        printf("gw2 test indirectcache: %s: CreateThread failed\n", label);
        return 0;
    }

    for (int r = 0; r < ARM_RACE_SITES; r++)
    {
        InterlockedExchange(&ctx.round, r + 1);
        while (InterlockedCompareExchange(&ctx.done_a, 0, 0) < r + 1 ||
               InterlockedCompareExchange(&ctx.done_b, 0, 0) < r + 1)
            YieldProcessor();
    }

    WaitForSingleObject(t1, INFINITE);
    WaitForSingleObject(t2, INFINITE);
    CloseHandle(t1);
    CloseHandle(t2);

    printf("gw2 test indirectcache: %s: %d fresh sites, %ld errors\n", label, ARM_RACE_SITES, (long)ctx.errors);
    return ctx.errors == 0;
}

int main(void)
{
    int ok = 1;
    int wrong = 0;
    struct vtable vt_a = {0, target_100};
    struct vtable vt_b = {0, target_200};

    setvbuf(stdout, NULL, _IONBF, 0);

    /* 1. Basic monomorphic + polymorphic call/jump forms */
    for (uint64_t i = 0; i < 1000; i++)
    {
        wrong += ic_call_reg(target_100, i) != i + 0x1000ULL;
        wrong += ic_call_reg(target_200, i) != i + 0x2000ULL;
        wrong += ic_call_reg(target_300, i) != i + 0x3000ULL;
        wrong += ic_call_mem(&vt_a, i) != i + 0x1000ULL;
        wrong += ic_call_mem(&vt_b, i) != i + 0x2000ULL;
        g_call_target = (i & 1) ? target_200 : target_100;
        wrong += ic_call_rip(i) != i + ((i & 1) ? 0x2000ULL : 0x1000ULL);
        wrong += ic_jmp_mem(&vt_a, i) != i + 0x1000ULL;
        wrong += ic_jmp_mem(&vt_b, i) != i + 0x2000ULL;
        g_jmp_target = (i & 1) ? target_200 : target_100;
        wrong += ic_jmp_rip(i) != i + ((i & 1) ? 0x2000ULL : 0x1000ULL);
        wrong += ic_jmp_reg_table(i) != 0x400ULL + (i & 3);
    }

    /* Arithmetic flag preservation */
    struct vtable vt_fa = {0, (fn_u64)(void *)ic_fn_flags_a};
    struct vtable vt_fb = {0, (fn_u64)(void *)ic_fn_flags_b};
    for (int i = 0; i < 50; i++)
    {
        uint64_t cf = (uint64_t)(i & 1);
        uint64_t zf = (uint64_t)((i >> 1) & 1);
        uint64_t want = (cf << 1) | zf;
        wrong += ic_call_flags((fn_u64)(void *)ic_fn_flags_a, cf, zf) != want;
        wrong += ic_call_flags((fn_u64)(void *)ic_fn_flags_b, cf, zf) != (0x10ULL | want);
        wrong += ic_jmp_flags(&vt_fa, cf, zf) != want;
        wrong += ic_jmp_flags(&vt_fb, cf, zf) != (0x10ULL | want);
    }
    printf("gw2 test indirectcache: basic: %d errors\n", wrong);
    ok &= wrong == 0;

    /* 2. Native ARM64EC targets (never arm as x86 direct links) */
    HMODULE k32 = GetModuleHandleA("kernel32.dll");
    void *native_tid = k32 ? (void *)GetProcAddress(k32, "GetCurrentThreadId") : NULL;
    void *native_pid = k32 ? (void *)GetProcAddress(k32, "GetCurrentProcessId") : NULL;
    if (!native_tid || !native_pid)
    {
        printf("gw2 test indirectcache: kernel32 lookup failed\n");
        return 1;
    }
    DWORD my_tid = GetCurrentThreadId();
    DWORD my_pid = GetCurrentProcessId();
    int native_wrong = 0;
    void *jmp_slot = native_tid;
    for (int i = 0; i < 5000; i++)
    {
        /* Site 1: sees native first (must route to lookup, never arm as x86), then x86, then native */
        native_wrong += (DWORD)ic_native_first_call(native_tid) != my_tid;
        native_wrong += (DWORD)ic_native_first_call(native_pid) != my_pid;
        if (i == 100 || i == 2500)
            native_wrong += ic_native_first_call((void *)target_x86_const) != 0xCAFE1234ULL;

        /* Site 2: sees x86 first (arms for x86), then misses cleanly to native */
        native_wrong += ic_x86_first_call((void *)target_x86_const) != 0xCAFE1234ULL;
        native_wrong += (DWORD)ic_x86_first_call(native_tid) != my_tid;

        /* Site 3: indirect memory jump targeting native */
        jmp_slot = (i & 1) ? native_pid : native_tid;
        native_wrong += (DWORD)ic_native_first_jmp(&jmp_slot) != ((i & 1) ? my_pid : my_tid);
    }
    printf("gw2 test indirectcache: native: 5000 rounds (tid %lu pid %lu), %d errors\n",
           (unsigned long)my_tid, (unsigned long)my_pid, native_wrong);
    ok &= native_wrong == 0;

    /* 3. Single-step (TF) on unarmed and armed indirect call sites.
     * Cold targets (ic_tf_cold1, ic_tf_cold2) and cold return continuation (ic_tf_u_end) are absent
     * from L1, so they must go through DispatcherLoopTop and trap under both FEXes. Warm targets
     * (target_100, ic_tf_a_end) can hit non-TF blocks in L1 on the engine baseline (ADR 0013,
     * tests/gw2/singlestep.c), so the warm check asserts the call-site trap and exact result while
     * reporting callee/end traps for diagnostics. */
    PVOID veh = AddVectoredExceptionHandler(1, tf_handler);
    if (!veh)
    {
        printf("gw2 test indirectcache: AddVectoredExceptionHandler failed\n");
        return 1;
    }
    int tf_wrong = 0;

    /* 3a. Unarmed site with cold callee + cold return continuation */
    tf_steps = 0;
    tf_saw_call = 0;
    tf_saw_callee = 0;
    tf_saw_end = 0;
    tf_expect_call = (uintptr_t)ic_tf_u_call;
    tf_expect_callee = (uintptr_t)ic_tf_cold1;
    tf_expect_end = (uintptr_t)ic_tf_u_end;
    tf_wrong += ic_tf_unarmed(ic_tf_cold1, 7) != 0x4007ULL;
    tf_drain();
    int steps_unarmed = tf_steps;
    int ok_unarmed = tf_saw_call && tf_saw_callee && tf_saw_end;

    /* 3b. Warm ic_tf_armed without TF so it arms and links to target_100 */
    for (int i = 0; i < 10; i++)
        tf_wrong += ic_tf_armed(target_100, (uint64_t)i, 0) != 0x1000ULL + (uint64_t)i;

    /* 3c. Single-step armed site with cold callee (must trap at call site and callee entry) */
    tf_steps = 0;
    tf_saw_call = 0;
    tf_saw_callee = 0;
    tf_saw_end = 0;
    tf_expect_call = (uintptr_t)ic_tf_a_call;
    tf_expect_callee = (uintptr_t)ic_tf_cold2;
    tf_expect_end = (uintptr_t)ic_tf_a_end;
    tf_wrong += ic_tf_armed(ic_tf_cold2, 11, 1) != 0x500bULL;
    tf_drain();
    int steps_armed_cold = tf_steps;
    int ok_armed_cold = tf_saw_call && tf_saw_callee;

    /* 3d. Single-step armed site with warm target_100 (assert call-site trap + exact result;
     * log callee/end traps without rejecting baseline L1 behavior per ADR 0013) */
    tf_steps = 0;
    tf_saw_call = 0;
    tf_saw_callee = 0;
    tf_saw_end = 0;
    tf_expect_call = (uintptr_t)ic_tf_a_call;
    tf_expect_callee = (uintptr_t)target_100;
    tf_expect_end = (uintptr_t)ic_tf_a_end;
    tf_wrong += ic_tf_armed(target_100, 9, 1) != 0x1009ULL;
    tf_drain();
    int steps_armed_warm = tf_steps;
    int ok_armed_warm = tf_saw_call;
    int warm_callee_trapped = tf_saw_callee;
    int warm_end_trapped = tf_saw_end;

    /* 3e. Verify armed site still runs cleanly with TF off */
    tf_wrong += ic_tf_armed(target_100, 12, 0) != 0x100cULL;

    RemoveVectoredExceptionHandler(veh);
    printf("gw2 test indirectcache: step: unarmed=%d(%d) armed-cold=%d(%d) armed-warm=%d(call=%d callee=%d end=%d), %d errors\n",
           steps_unarmed, ok_unarmed, steps_armed_cold, ok_armed_cold,
           steps_armed_warm, ok_armed_warm, warm_callee_trapped, warm_end_trapped, tf_wrong);
    ok &= tf_wrong == 0 && ok_unarmed && ok_armed_cold && ok_armed_warm;

    /* 4. Three-thread stress test: 2 callers (different targets) + 1 invalidator, 100,000 rounds */
    uint8_t *page_a = (uint8_t *)VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    uint8_t *page_b = (uint8_t *)VirtualAlloc(NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!page_a || !page_b)
    {
        printf("gw2 test indirectcache: VirtualAlloc failed\n");
        return 1;
    }
    emit_leaf_fn(page_a, 0x11110000U);
    emit_leaf_fn(page_b, 0x22220000U);

    struct stress_ctx sc;
    memset(&sc, 0, sizeof(sc));
    sc.fn_a = (fn_u64)(void *)page_a;
    sc.fn_b = (fn_u64)(void *)page_b;
    sc.page_a = page_a;

    /* Warm both stress sites with fn_a so they arm and directly link to fn_a before the race starts. */
    fn_u64 warm_slot_a = sc.fn_a;
    int warm_wrong = 0;
    for (uint64_t k = 0; k < 4; k++)
    {
        warm_wrong += ic_stress_call(sc.fn_a, k) != (0x11110000ULL + k);
        warm_wrong += ic_stress_jmp(&warm_slot_a, k) != (0x11110000ULL + k);
    }

    HANDLE th_a = CreateThread(NULL, 0, worker_a, &sc, 0, NULL);
    HANDLE th_b = CreateThread(NULL, 0, worker_b, &sc, 0, NULL);
    HANDLE th_i = CreateThread(NULL, 0, invalidator, &sc, 0, NULL);
    if (!th_a || !th_b || !th_i)
    {
        InterlockedExchange(&sc.abort, 1);
        if (th_a)
        {
            WaitForSingleObject(th_a, INFINITE);
            CloseHandle(th_a);
        }
        if (th_b)
        {
            WaitForSingleObject(th_b, INFINITE);
            CloseHandle(th_b);
        }
        if (th_i)
        {
            WaitForSingleObject(th_i, INFINITE);
            CloseHandle(th_i);
        }
        printf("gw2 test indirectcache: CreateThread failed\n");
        return 1;
    }
    while (InterlockedCompareExchange(&sc.ready, 0, 0) < 3)
        YieldProcessor();
    InterlockedExchange(&sc.go, 1);

    WaitForSingleObject(th_a, INFINITE);
    WaitForSingleObject(th_b, INFINITE);
    InterlockedExchange(&sc.stop_inval, 1);
    WaitForSingleObject(th_i, INFINITE);
    CloseHandle(th_a);
    CloseHandle(th_b);
    CloseHandle(th_i);

    /* Rewrite page_a with a new constant and flush; verify neither site executes a stale translation. */
    emit_leaf_fn(page_a, 0x33330000U);
    int post_flush_wrong = 0;
    post_flush_wrong += ic_stress_call(sc.fn_a, 0x42ULL) != 0x33330042ULL;
    post_flush_wrong += ic_stress_jmp(&warm_slot_a, 0x42ULL) != 0x33330042ULL;
    /* Restore page_a's original constant for the arm-race check below. */
    emit_leaf_fn(page_a, 0x11110000U);

    printf("gw2 test indirectcache: stress: %d rounds x 2 sites x 2 threads, %ld invalidations, warm=%d a=%ld b=%ld post-flush=%d\n",
           STRESS_ROUNDS, (long)sc.inval_count, warm_wrong, (long)sc.errors_a, (long)sc.errors_b, post_flush_wrong);
    ok &= warm_wrong == 0 && sc.errors_a == 0 && sc.errors_b == 0 && post_flush_wrong == 0 && sc.inval_count > 0;

    /* 5. Concurrent arming races on fresh unarmed sites: x86 vs x86 and x86 vs native ARM64EC */
    uint8_t *sites_x86 = (uint8_t *)VirtualAlloc(NULL, ARM_RACE_SITES * 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    uint8_t *sites_ec = (uint8_t *)VirtualAlloc(NULL, ARM_RACE_SITES * 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!sites_x86 || !sites_ec)
    {
        printf("gw2 test indirectcache: VirtualAlloc for arm race failed\n");
        return 1;
    }
    for (int r = 0; r < ARM_RACE_SITES; r++)
    {
        emit_icall_site(sites_x86 + (size_t)r * 32);
        emit_icall_site(sites_ec + (size_t)r * 32);
    }
    FlushInstructionCache(GetCurrentProcess(), sites_x86, ARM_RACE_SITES * 32);
    FlushInstructionCache(GetCurrentProcess(), sites_ec, ARM_RACE_SITES * 32);

    ok &= run_arm_race("arm-race-x86", sites_x86, (void *)page_a, 0x11110000ULL, (void *)page_b, 0x22220000ULL, 0);
    ok &= run_arm_race("arm-race-ec", sites_ec, (void *)page_a, 0x11110000ULL, native_tid, 0, 1);

    VirtualFree(sites_ec, 0, MEM_RELEASE);
    VirtualFree(sites_x86, 0, MEM_RELEASE);
    VirtualFree(page_b, 0, MEM_RELEASE);
    VirtualFree(page_a, 0, MEM_RELEASE);

    if (!ok)
        return 1;
    printf("gw2 test indirectcache: passed\n");
    return 0;
}
