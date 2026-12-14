%ifdef CONFIG
{
  "Env": { "FEX_TIGHT_CAS": "1" },
  "MemoryRegions": { "0x100008000": "4096" },
  "RegData": { "R15": "0" }
}
%endif

%macro check_cas 6
  inc r15
  mov rax, %1
  mov r8, %2
  mov [rcx], r8
  mov r9, rax
  mov r10, r8
  cmp %3, %4
  pushfq
  pop r11
  jne %%mismatch
  mov [rcx + 8], r8
  mov [rcx + 8], %6
  mov r10, [rcx + 8]
  jmp %%ready
%%mismatch:
  mov %3, %4
%%ready:
  lock cmpxchg [%5], %6
  pushfq
  pop r12
  xor r12, r11
  test r12, 0x8d5
  jnz failed
  cmp rax, r9
  jne failed
  cmp [rcx], r10
  jne failed
%endmacro

%macro width 6
  check_cas rdx, rsi, %1, %2, rcx, %3
  check_cas rdx, 1, %1, %2, rcx, %3
  check_cas 0, -1, %1, %2, rcx, %3
  check_cas %6, 1, %1, %2, rcx, %3
  check_cas rdx, rsi, %1, %2, rcx, %4
  check_cas rdx, 1, %1, %2, rcx, %4
  check_cas rdx, rsi, %1, %2, rcx, %5
  check_cas rdx, 1, %1, %2, rcx, %5
  check_cas rcx, rcx, %1, %2, rax, %5
  check_cas rcx, 1, %1, %2, rax, %5
%endmacro

xor r15, r15
mov rcx, 0x100008080
lea rsp, [rcx + 0x100]
mov rbx, 0xfedcba9876543210
mov rdx, 0xdeadbeefcabbee00
mov rsi, 0xcafefeedcabbee00
width r9b, r10b, bl, cl, al, 0xdeadbeef00000080
width r9w, r10w, bx, cx, ax, 0xdeadbeef00008000
width r9d, r10d, ebx, ecx, eax, 0xdeadbeef80000000
mov rsi, rdx
width r9, r10, rbx, rcx, rax, 0x8000000000000000
xor r15, r15
failed:
hlt
