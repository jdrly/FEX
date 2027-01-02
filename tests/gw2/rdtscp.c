/* gw2 (jdrly/gw2-on-mac#739): rdtscp and rdpid with FEX_RDTSCP, which takes the CPU's index from the
 * register where macOS keeps it. A Win64 x86_64 program, built with llvm-mingw.
 *
 * GW2_RDTSCP_EXPECT=off: neither CPUID nor Windows offers the two.
 * GW2_RDTSCP_EXPECT=on: both do, and
 *
 *   index   a thread for each CPU, all at the same time, compares the index both instructions give with
 *           GetCurrentProcessorNumber, for which Wine asks macOS. A thread can move to another CPU and back
 *           between two calls of it that agree, so one comparison in 1,000 may differ.
 *   order   two threads, 1,000,000 times each: load the last time the other one wrote, read the time, write
 *           it. rdtscp waits for the load, so its time may not be below the one loaded. rdtsc runs ahead now
 *           and then, and the case prints how often, to show that it would notice.
 *
 * Ends with "gw2 test rdtscp: passed". */
#include <cpuid.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <x86intrin.h>

static uint64_t rdtscp(uint32_t *cpu)
{
    uint32_t low, high;
    __asm__ volatile("rdtscp" : "=a"(low), "=d"(high), "=c"(*cpu));
    return (uint64_t)high << 32 | low;
}

static uint32_t rdpid(void)
{
    uint64_t cpu;
    __asm__ volatile("rdpid %0" : "=r"(cpu));
    return (uint32_t)cpu;
}

static HANDLE go;

/* runs that many threads at the same time */
static int run_threads(const char *name, LPTHREAD_START_ROUTINE fn, DWORD count)
{
    HANDLE threads[MAXIMUM_WAIT_OBJECTS];
    go = CreateEventW(NULL, TRUE, FALSE, NULL);
    for (size_t i = 0; i < count; i++)
        threads[i] = CreateThread(NULL, 0, fn, (void *)i, 0, NULL);
    SetEvent(go);
    if (WaitForMultipleObjects(count, threads, TRUE, 25000) == WAIT_OBJECT_0)
        return 1;
    printf("gw2 test rdtscp: %s FAILED: the %lu threads didn't end, error %lu\n", name, count, GetLastError());
    return 0;
}

/* ---- index ---- */

#define INDEX_MS 200

static volatile LONG compared, different;
/* a bit for each CPU a comparison ran on */
static volatile LONG64 seen;

static DWORD WINAPI compare_index(void *arg)
{
    (void)arg;
    WaitForSingleObject(go, INFINITE);
    const ULONGLONG end = GetTickCount64() + INDEX_MS;
    do
    {
        uint32_t cpu;
        const DWORD before = GetCurrentProcessorNumber();
        rdtscp(&cpu);
        const uint32_t pid = rdpid();
        if (GetCurrentProcessorNumber() != before)
            continue;
        InterlockedIncrement(&compared);
        InterlockedOr64(&seen, 1ll << (before & 63));
        if (cpu != before || pid != before)
            InterlockedIncrement(&different);
    } while (GetTickCount64() < end);
    return 0;
}

static int index_case(void)
{
    const DWORD cpus = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    if (!run_threads("index", compare_index, cpus < MAXIMUM_WAIT_OBJECTS ? cpus : MAXIMUM_WAIT_OBJECTS))
        return 0;
    const int on = __builtin_popcountll(seen);
    printf("gw2 test rdtscp: index: %ld comparisons on %d of %lu CPUs, %ld differ\n", compared, on, cpus, different);
    return compared >= 1000 && different <= compared / 1000 && (on > 1 || cpus == 1);
}

/* ---- order ---- */

#define ROUNDS 1000000

/* the last time each thread read, in a cache line of its own */
static __attribute__((aligned(128))) struct
{
    volatile uint64_t time;
    char pad[120];
} written[2];
static int with_rdtscp;
static volatile LONG later, news;

static DWORD WINAPI compare_times(void *arg)
{
    const size_t me = (size_t)arg;
    uint64_t before = 0;
    LONG above = 0, changed = 0;
    WaitForSingleObject(go, INFINITE);
    for (int i = 0; i < ROUNDS; i++)
    {
        uint32_t cpu;
        const uint64_t other = written[!me].time;
        const uint64_t now = with_rdtscp ? rdtscp(&cpu) : __rdtsc();
        written[me].time = now;
        above += other > now;
        changed += other != before;
        before = other;
        /* another distance between the two threads each time */
        for (volatile int wait = i % 400; wait; wait--)
            ;
    }
    InterlockedExchangeAdd(&later, above);
    InterlockedExchangeAdd(&news, changed);
    return 0;
}

static int order_case(void)
{
    for (with_rdtscp = 0; with_rdtscp < 2; with_rdtscp++)
    {
        written[0].time = written[1].time = 0;
        later = news = 0;
        if (!run_threads("order", compare_times, 2))
            return 0;
        printf("gw2 test rdtscp: order: %ld of %ld times from the other thread were later than the %s after them\n",
               later, news, with_rdtscp ? "rdtscp" : "rdtsc");
    }
    return !later && news > ROUNDS / 10;
}

int main(void)
{
    const char *expect = getenv("GW2_RDTSCP_EXPECT");
    if (!expect || (strcmp(expect, "on") && strcmp(expect, "off")))
    {
        printf("gw2 test rdtscp: FAILED: GW2_RDTSCP_EXPECT has to be on or off\n");
        return 1;
    }
    const unsigned want = !strcmp(expect, "on");
    unsigned a, b, c, d;
    __cpuid(0x80000001, a, b, c, d);
    const unsigned has_rdtscp = d >> 27 & 1;
    __cpuid_count(7, 0, a, b, c, d);
    const unsigned has_rdpid = c >> 22 & 1;
    const unsigned windows = IsProcessorFeaturePresent(PF_RDTSCP_INSTRUCTION_AVAILABLE) != 0;
    printf("gw2 test rdtscp: CPUID has rdtscp %u and rdpid %u, Windows has rdtscp %u, wanted %u\n", has_rdtscp, has_rdpid,
           windows, want);
    if (has_rdtscp != want || has_rdpid != want || windows != want || (want && !(index_case() && order_case())))
    {
        printf("gw2 test rdtscp: FAILED\n");
        return 1;
    }
    printf("gw2 test rdtscp: passed\n");
    return 0;
}
