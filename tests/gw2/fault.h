/* gw2 (jdrly/gw2-on-mac#698): a vectored handler for access violations at a known instruction. While
 * expected_rip is set, it counts each one, checks that ExceptionAddress and the context's Rip are
 * expected_rip, and resumes fault_length bytes after it. */
#ifndef GW2_FAULT_H
#define GW2_FAULT_H

#include <windows.h>

/* x86's arithmetic flags: CF, PF, AF, ZF, SF, OF */
#define ARITH_FLAGS 0x8d5

static volatile DWORD64 expected_rip, fault_length;
/* when set, only a read of this address counts, and any other fault goes to the next handler */
static volatile DWORD64 expected_read;
static volatile LONG faults, wrong_faults;
static volatile DWORD64 wrong_address, wrong_rip, seen_flags;

static inline LONG CALLBACK on_fault(EXCEPTION_POINTERS *e)
{
    const EXCEPTION_RECORD *r = e->ExceptionRecord;
    if (r->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || !expected_rip)
        return EXCEPTION_CONTINUE_SEARCH;
    if (expected_read &&
        (r->NumberParameters < 2 || r->ExceptionInformation[0] != 0 || r->ExceptionInformation[1] != expected_read))
        return EXCEPTION_CONTINUE_SEARCH;
    DWORD64 address = (DWORD64)r->ExceptionAddress, rip = e->ContextRecord->Rip;
    InterlockedIncrement(&faults);
    seen_flags = e->ContextRecord->EFlags & ARITH_FLAGS;
    if (address != expected_rip || rip != expected_rip)
    {
        InterlockedIncrement(&wrong_faults);
        wrong_address = address;
        wrong_rip = rip;
    }
    /* past the faulting instruction, also after a wrong answer, so the case can report it */
    e->ContextRecord->Rip = expected_rip + fault_length;
    return EXCEPTION_CONTINUE_EXECUTION;
}

#endif
