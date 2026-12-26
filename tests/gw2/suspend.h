/* gw2 (jdrly/gw2-on-mac#698): a helper thread that suspends the thread in target, or only reads its
 * context, while the caller waits with a time limit. A suspend that never comes then ends the
 * attempt instead of the run. */
#ifndef GW2_SUSPEND_H
#define GW2_SUSPEND_H

#include <windows.h>

static HANDLE target, request, done;
static BOOL request_suspend;
static CONTEXT seen;
static BOOL seen_ok;
static DWORD seen_error;

static inline DWORD WINAPI suspender(void *arg)
{
    (void)arg;
    for (;;)
    {
        WaitForSingleObject(request, INFINITE);
        CONTEXT ctx = {.ContextFlags = CONTEXT_FULL};
        BOOL ok = (!request_suspend || SuspendThread(target) != (DWORD)-1) && GetThreadContext(target, &ctx);
        seen_error = ok ? 0 : GetLastError();
        seen = ctx;
        seen_ok = ok;
        SetEvent(done);
    }
}

/* FALSE, with GetLastError, when the helper can't start */
static inline BOOL start_suspender(void)
{
    request = CreateEventW(NULL, FALSE, FALSE, NULL);
    done = CreateEventW(NULL, FALSE, FALSE, NULL);
    return request && done && CreateThread(NULL, 0, suspender, NULL, 0, NULL);
}

/* 1 when seen holds the target's context, which is suspended if suspend is set, 0 when the limit
 * ran out first (the helper still waits), -1 on an error */
static inline int query_once(BOOL suspend, DWORD limit)
{
    request_suspend = suspend;
    SetEvent(request);
    DWORD w = WaitForSingleObject(done, limit);
    if (w == WAIT_TIMEOUT)
        return 0;
    return w == WAIT_OBJECT_0 && seen_ok ? 1 : -1;
}

static inline int suspend_once(DWORD limit)
{
    return query_once(TRUE, limit);
}

#endif
