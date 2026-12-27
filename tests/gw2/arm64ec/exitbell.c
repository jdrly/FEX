/* gw2 (jdrly/gw2-on-mac#407): native ARM64EC functions for tests/gw2/exitbell.c, built with llvm-mingw
 * for ARM64EC as exitbell.dll. x86 code that calls one leaves the JIT through FEX's exit
 * (Source/Windows/ARM64EC/Module.S). */

/* The loop's callee: one exit and one entry a call */
__declspec(dllexport) long long gw2_exitbell_next(long long n)
{
    return n + 1;
}

typedef long long (*callback_fn)(long long);

/* Calls x86 code. When the callback jumps on to gw2_exitbell_next, that function's return goes from
 * native code to this native caller through check_target_ec. The + 1 keeps the call from becoming
 * a tail call. */
__declspec(dllexport) long long gw2_exitbell_through(callback_fn callback, long long n)
{
    return callback(n) + 1;
}
