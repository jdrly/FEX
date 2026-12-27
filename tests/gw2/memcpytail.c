/* gw2 (jdrly/gw2-on-mac#393): rep movsb with FEX_MEMCPYTAIL, which replaces the byte-by-byte tail
 * loop after the 32-byte loop with a 16/8/4/2/1 ladder in both directions while keeping the byte
 * loop for overlapping copies (|dst - src| < 32). A Win64 x86_64 program, built with llvm-mingw.
 *
 * Tests forward and backward rep movsb across:
 *   - every distance d in 0..64, both dst = src + d and dst = src - d, and every count n in 0..130
 *   - disjoint copies (d = 256) across all source/destination alignments 0..15 and counts 0..65
 *   - guard bytes around the region, final rdi/rsi/rcx, and preservation of arithmetic flags and DF
 *   - MSVC's ERMS memcpy stub shape (0x1418eb290 in Gw2-64.exe)
 *   - rep movsw, rep movsd, rep movsq (both directions, overlapping and disjoint) and rep stosb
 *
 * Prints a summary and ends with "gw2 test memcpytail: passed". */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* x86 arithmetic flags: CF, PF, AF, ZF, SF, OF */
#define ARITH_FLAGS 0x8d5ULL
#define DF_FLAG     0x400ULL

struct copy_result {
    uint64_t rdi;
    uint64_t rsi;
    uint64_t rcx;
    uint64_t flags;
};

#define MOVS_FN(name, inst, set_df)      \
    ".globl " name "\n"                  \
    name ":\n"                           \
    "  pushq %rdi\n"                     \
    "  pushq %rsi\n"                     \
    "  movq %rcx, %rdi\n"                \
    "  movq %rdx, %rsi\n"                \
    "  movq %r8, %rcx\n"                 \
    "  pushfq\n"                         \
    "  popq %rax\n"                      \
    "  andq $-3286, %rax\n"              /* ~0xcd5: clear ARITH_FLAGS | DF_FLAG */ \
    "  orq 24(%r9), %rax\n"              \
    set_df                               \
    "  pushq %rax\n"                     \
    "  popfq\n"                          \
    "  " inst "\n"                       \
    "  pushfq\n"                         \
    "  popq %rax\n"                      \
    "  cld\n"                            \
    "  movq %rdi, 0(%r9)\n"              \
    "  movq %rsi, 8(%r9)\n"              \
    "  movq %rcx, 16(%r9)\n"             \
    "  movq %rax, 24(%r9)\n"             \
    "  popq %rsi\n"                      \
    "  popq %rdi\n"                      \
    "  ret\n"

#define STOSB_FN(name, set_df)           \
    ".globl " name "\n"                  \
    name ":\n"                           \
    "  pushq %rdi\n"                     \
    "  movq %rcx, %rdi\n"                \
    "  movq %r8, %rcx\n"                 \
    "  pushfq\n"                         \
    "  popq %rax\n"                      \
    "  andq $-3286, %rax\n"              /* ~0xcd5: clear ARITH_FLAGS | DF_FLAG */ \
    "  orq 24(%r9), %rax\n"              \
    set_df                               \
    "  pushq %rax\n"                     \
    "  popfq\n"                          \
    "  movq %rdx, %rax\n"                \
    "  rep stosb\n"                      \
    "  pushfq\n"                         \
    "  popq %rax\n"                      \
    "  cld\n"                            \
    "  movq %rdi, 0(%r9)\n"              \
    "  movq %rcx, 16(%r9)\n"             \
    "  movq %rax, 24(%r9)\n"             \
    "  popq %rdi\n"                      \
    "  ret\n"

__asm__(".text\n"
        MOVS_FN("run_movsb_fwd", "rep movsb", "")
        MOVS_FN("run_movsb_bwd", "rep movsb", "  orq $0x400, %rax\n")
        MOVS_FN("run_movsw_fwd", "rep movsw", "")
        MOVS_FN("run_movsw_bwd", "rep movsw", "  orq $0x400, %rax\n")
        MOVS_FN("run_movsd_fwd", "rep movsl", "")
        MOVS_FN("run_movsd_bwd", "rep movsl", "  orq $0x400, %rax\n")
        MOVS_FN("run_movsq_fwd", "rep movsq", "")
        MOVS_FN("run_movsq_bwd", "rep movsq", "  orq $0x400, %rax\n")
        STOSB_FN("run_stosb_fwd", "")
        STOSB_FN("run_stosb_bwd", "  orq $0x400, %rax\n")
        /* Exact MSVC ERMS memcpy stub shape from Gw2-64.exe 0x1418eb290 */
        ".globl run_erms_stub\n"
        "run_erms_stub:\n"
        "  pushq %rdi\n"
        "  pushq %rsi\n"
        "  movq %rcx, %rdi\n"
        "  movq %rdx, %rsi\n"
        "  movq %r8, %rcx\n"
        "  rep movsb\n"
        "  popq %rsi\n"
        "  popq %rdi\n"
        "  ret\n");

typedef void (*movs_fn)(void *dst, const void *src, size_t count, struct copy_result *res);

void run_movsb_fwd(void *dst, const void *src, size_t count, struct copy_result *res);
void run_movsb_bwd(void *dst, const void *src, size_t count, struct copy_result *res);
void run_movsw_fwd(void *dst, const void *src, size_t count, struct copy_result *res);
void run_movsw_bwd(void *dst, const void *src, size_t count, struct copy_result *res);
void run_movsd_fwd(void *dst, const void *src, size_t count, struct copy_result *res);
void run_movsd_bwd(void *dst, const void *src, size_t count, struct copy_result *res);
void run_movsq_fwd(void *dst, const void *src, size_t count, struct copy_result *res);
void run_movsq_bwd(void *dst, const void *src, size_t count, struct copy_result *res);
void run_stosb_fwd(void *dst, uint64_t val, size_t count, struct copy_result *res);
void run_stosb_bwd(void *dst, uint64_t val, size_t count, struct copy_result *res);
void run_erms_stub(void *dst, const void *src, size_t count);

#define BUF_SIZE 1024

static void fill_pattern(uint8_t *buf, size_t len, uint32_t seed)
{
    for (size_t i = 0; i < len; ++i)
        buf[i] = (uint8_t)((i * 37u + 13u + seed) ^ (i >> 3));
}

static void fail_bytes(const char *tag, int dir, int delta, size_t count,
                       const uint8_t *actual, const uint8_t *expect, size_t len)
{
    for (size_t i = 0; i < len; ++i) {
        if (actual[i] != expect[i]) {
            fprintf(stderr, "FAIL %s dir=%d delta=%d count=%llu: byte %llu got 0x%02x want 0x%02x\n",
                    tag, dir, delta, (unsigned long long)count, (unsigned long long)i, actual[i], expect[i]);
            exit(1);
        }
    }
    fprintf(stderr, "FAIL %s dir=%d delta=%d count=%llu: mismatch\n", tag, dir, delta, (unsigned long long)count);
    exit(1);
}

static void check_movs_case(const char *tag, movs_fn fn, size_t elem_size, int dir,
                            size_t src_off, size_t dst_off, size_t count, uint64_t flags_in,
                            uint32_t seed)
{
    uint8_t actual[BUF_SIZE], expect[BUF_SIZE];
    fill_pattern(actual, BUF_SIZE, seed);
    memcpy(expect, actual, BUF_SIZE);

    for (size_t i = 0; i < count; ++i) {
        size_t s = (size_t)((intptr_t)src_off + (intptr_t)dir * (intptr_t)(i * elem_size));
        size_t d = (size_t)((intptr_t)dst_off + (intptr_t)dir * (intptr_t)(i * elem_size));
        uint8_t tmp[8];
        memcpy(tmp, expect + s, elem_size);
        memcpy(expect + d, tmp, elem_size);
    }

    struct copy_result res = {0, 0, 0, flags_in & ARITH_FLAGS};
    fn(actual + dst_off, actual + src_off, count, &res);

    if (memcmp(actual, expect, BUF_SIZE) != 0)
        fail_bytes(tag, dir, (int)((intptr_t)dst_off - (intptr_t)src_off), count, actual, expect, BUF_SIZE);

    uint64_t want_rdi = (uint64_t)(uintptr_t)(actual + dst_off) + (uint64_t)((int64_t)dir * (int64_t)(count * elem_size));
    uint64_t want_rsi = (uint64_t)(uintptr_t)(actual + src_off) + (uint64_t)((int64_t)dir * (int64_t)(count * elem_size));
    if (res.rdi != want_rdi || res.rsi != want_rsi || res.rcx != 0) {
        fprintf(stderr, "FAIL %s dir=%d delta=%d count=%llu: regs rdi=0x%llx(want 0x%llx) rsi=0x%llx(want 0x%llx) rcx=%llu\n",
                tag, dir, (int)((intptr_t)dst_off - (intptr_t)src_off), (unsigned long long)count,
                (unsigned long long)res.rdi, (unsigned long long)want_rdi,
                (unsigned long long)res.rsi, (unsigned long long)want_rsi,
                (unsigned long long)res.rcx);
        exit(1);
    }

    uint64_t want_df = dir < 0 ? DF_FLAG : 0;
    if ((res.flags & (ARITH_FLAGS | DF_FLAG)) != ((flags_in & ARITH_FLAGS) | want_df)) {
        fprintf(stderr, "FAIL %s dir=%d delta=%d count=%llu: flags=0x%llx want=0x%llx\n",
                tag, dir, (int)((intptr_t)dst_off - (intptr_t)src_off), (unsigned long long)count,
                (unsigned long long)(res.flags & (ARITH_FLAGS | DF_FLAG)),
                (unsigned long long)((flags_in & ARITH_FLAGS) | want_df));
        exit(1);
    }
}

int main(void)
{
    uint64_t total = 0;

    /* 1. Exhaustive rep movsb: both directions, delta in -64..+64, counts 0..130 */
    const uint64_t flag_sets[2] = {0ULL, ARITH_FLAGS};
    for (int dir_idx = 0; dir_idx < 2; ++dir_idx) {
        int dir = dir_idx == 0 ? 1 : -1;
        movs_fn fn = dir > 0 ? run_movsb_fwd : run_movsb_bwd;
        size_t base_src = dir > 0 ? 256 : 768;
        for (int delta = -64; delta <= 64; ++delta) {
            size_t dst_off = (size_t)((intptr_t)base_src + delta);
            for (size_t count = 0; count <= 130; ++count) {
                uint64_t flags = flag_sets[(count + (size_t)(delta + 64)) & 1];
                check_movs_case("movsb", fn, 1, dir, base_src, dst_off, count, flags, (uint32_t)(count + delta));
                ++total;
            }
        }
    }

    /* 2. Disjoint rep movsb across all source/dest mod-16 alignments and counts 0..65 */
    for (int dir_idx = 0; dir_idx < 2; ++dir_idx) {
        int dir = dir_idx == 0 ? 1 : -1;
        movs_fn fn = dir > 0 ? run_movsb_fwd : run_movsb_bwd;
        for (size_t sa = 0; sa < 16; ++sa) {
            for (size_t da = 0; da < 16; ++da) {
                size_t src_off = (dir > 0 ? 64 : 320) + sa;
                size_t dst_off = (dir > 0 ? 512 : 768) + da;
                for (size_t count = 0; count <= 65; ++count) {
                    check_movs_case("movsb-align", fn, 1, dir, src_off, dst_off, count,
                                    flag_sets[(sa + da + count) & 1], (uint32_t)(sa * 17 + da * 31 + count));
                    ++total;
                }
            }
        }
    }

    /* 3. MSVC ERMS stub shape (0x1418eb290) across distances -64..64 and counts 0..130 */
    for (int delta = -64; delta <= 64; ++delta) {
        size_t src_off = 256;
        size_t dst_off = (size_t)((intptr_t)src_off + delta);
        for (size_t count = 0; count <= 130; ++count) {
            uint8_t actual[BUF_SIZE], expect[BUF_SIZE];
            fill_pattern(actual, BUF_SIZE, (uint32_t)(delta * 7 + count));
            memcpy(expect, actual, BUF_SIZE);
            for (size_t i = 0; i < count; ++i)
                expect[dst_off + i] = expect[src_off + i];
            run_erms_stub(actual + dst_off, actual + src_off, count);
            if (memcmp(actual, expect, BUF_SIZE) != 0)
                fail_bytes("erms-stub", 1, delta, count, actual, expect, BUF_SIZE);
            ++total;
        }
    }

    /* 4. Sibling string ops: rep movsw/d/q and rep stosb stay unchanged */
    const int deltas[] = {-64, -33, -32, -31, -8, -4, -2, -1, 0, 1, 2, 4, 8, 31, 32, 33, 64};
    struct {
        const char *name;
        movs_fn fwd, bwd;
        size_t elem;
    } siblings[] = {
        {"movsw", run_movsw_fwd, run_movsw_bwd, 2},
        {"movsd", run_movsd_fwd, run_movsd_bwd, 4},
        {"movsq", run_movsq_fwd, run_movsq_bwd, 8},
    };
    for (size_t s = 0; s < sizeof(siblings) / sizeof(siblings[0]); ++s) {
        size_t elem = siblings[s].elem;
        for (int dir_idx = 0; dir_idx < 2; ++dir_idx) {
            int dir = dir_idx == 0 ? 1 : -1;
            movs_fn fn = dir > 0 ? siblings[s].fwd : siblings[s].bwd;
            size_t base_src = dir > 0 ? 256 : 768;
            for (size_t di = 0; di < sizeof(deltas) / sizeof(deltas[0]); ++di) {
                size_t dst_off = (size_t)((intptr_t)base_src + deltas[di]);
                for (size_t count = 0; count <= 35; ++count) {
                    check_movs_case(siblings[s].name, fn, elem, dir, base_src, dst_off, count,
                                    flag_sets[count & 1], (uint32_t)(s * 100 + di * 13 + count));
                    ++total;
                }
            }
        }
    }

    for (int dir_idx = 0; dir_idx < 2; ++dir_idx) {
        int dir = dir_idx == 0 ? 1 : -1;
        size_t dst_off = dir > 0 ? 256 : 768;
        for (size_t count = 0; count <= 130; ++count) {
            uint8_t actual[BUF_SIZE], expect[BUF_SIZE];
            fill_pattern(actual, BUF_SIZE, (uint32_t)(count + 55));
            memcpy(expect, actual, BUF_SIZE);
            uint8_t val = (uint8_t)(0xa5u ^ count);
            for (size_t i = 0; i < count; ++i)
                expect[(size_t)((intptr_t)dst_off + (intptr_t)dir * (intptr_t)i)] = val;
            struct copy_result res = {0, 0, 0, flag_sets[count & 1]};
            if (dir > 0)
                run_stosb_fwd(actual + dst_off, val, count, &res);
            else
                run_stosb_bwd(actual + dst_off, val, count, &res);
            if (memcmp(actual, expect, BUF_SIZE) != 0)
                fail_bytes("stosb", dir, 0, count, actual, expect, BUF_SIZE);
            uint64_t want_rdi = (uint64_t)(uintptr_t)(actual + dst_off) + (uint64_t)((int64_t)dir * (int64_t)count);
            uint64_t want_df = dir < 0 ? DF_FLAG : 0;
            if (res.rdi != want_rdi || res.rcx != 0 ||
                (res.flags & (ARITH_FLAGS | DF_FLAG)) != (flag_sets[count & 1] | want_df)) {
                fprintf(stderr, "FAIL stosb dir=%d count=%llu: rdi=0x%llx(want 0x%llx) rcx=%llu flags=0x%llx\n",
                        dir, (unsigned long long)count, (unsigned long long)res.rdi, (unsigned long long)want_rdi,
                        (unsigned long long)res.rcx, (unsigned long long)(res.flags & (ARITH_FLAGS | DF_FLAG)));
                exit(1);
            }
            ++total;
        }
    }

    printf("gw2 test memcpytail: %llu cases checked\n", (unsigned long long)total);
    printf("gw2 test memcpytail: passed\n");
    return 0;
}
