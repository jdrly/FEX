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

%macro check_xadd 6
  inc r15
  mov r8, %1
  mov [rcx], r8
  mov rax, %2
  mov r10, rax
  mov r13, r8
  mov [rcx + 8], r8
  add %3, %4
  pushfq
  pop r11
  mov [rcx + 8], %3
  mov r9, [rcx + 8]
  mov %5, %6
  lock xadd [rcx], %4
  pushfq
  pop r12
  xor r12, r11
  test r12, 0x8d5
  jnz failed
  cmp rax, r10
  jne failed
  cmp [rcx], r9
  jne failed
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

; lock xadd with dirty upper bits across 8/16/32/64 bits
check_xadd 0xdeadbeef0000007f, 0xfedcba9876543201, r8b, al, r10b, r13b
check_xadd 0xdeadbeef000000ff, 0xfedcba9876543281, r8b, al, r10b, r13b
check_xadd 0xdeadbeef00007fff, 0xfedcba9876540001, r8w, ax, r10w, r13w
check_xadd 0xdeadbeef0000ffff, 0xfedcba9876548001, r8w, ax, r10w, r13w
check_xadd 0xdeadbeef7fffffff, 0xfedcba9800000001, r8d, eax, r10d, r13d
check_xadd 0xdeadbeefffffffff, 0xfedcba9880000001, r8d, eax, r10d, r13d
check_xadd 0x7fffffffffffffff, 0x0000000000000001, r8, rax, r10, r13
check_xadd 0xffffffffffffffff, 0x8000000000000001, r8, rax, r10, r13

; 64-bit lock cmpxchg16b: match (ZF=1, preserves other flags, keeps RAX/RDX, updates memory)
inc r15
mov rdi, 0x100008080
mov rax, 0x1122334455667788
mov rdx, 0x99aabbccddeeff00
mov [rdi], rax
mov [rdi + 8], rdx
mov rbx, 0xdeadbeefcafebabe
mov rcx, 0x0123456789abcdef
push 0x895
popfq
lock cmpxchg16b [rdi]
pushfq
pop r12
and r12, 0x8d5
cmp r12, 0x8d5
jne failed
mov r8, 0x1122334455667788
mov r9, 0x99aabbccddeeff00
cmp rax, r8
jne failed
cmp rdx, r9
jne failed
cmp [rdi], rbx
jne failed
cmp [rdi + 8], rcx
jne failed

; 64-bit lock cmpxchg16b: mismatch on high qword (ZF=0, preserves other flags, loads old pair)
inc r15
mov rax, 0xdeadbeefcafebabe
mov rdx, 0x0123456789abcdee
mov rbx, 0x5555555555555555
mov rcx, 0xaaaaaaaaaaaaaaaa
push 0x40
popfq
lock cmpxchg16b [rdi]
pushfq
pop r12
and r12, 0x8d5
test r12, r12
jnz failed
mov r8, 0xdeadbeefcafebabe
mov r9, 0x0123456789abcdef
cmp rax, r8
jne failed
cmp rdx, r9
jne failed
cmp [rdi], r8
jne failed
cmp [rdi + 8], r9
jne failed

; 32-bit lock cmpxchg8b: match preserves upper 32 bits of RAX/RDX; mismatch zero-extends them
inc r15
mov r8, 0x2222222211111111
mov [rdi], r8
mov rax, 0xaaaaaaa011111111
mov rdx, 0xbbbbbbb022222222
mov ebx, 0x33333333
mov ecx, 0x44444444
lock cmpxchg8b [rdi]
jne failed
mov r9, 0xaaaaaaa011111111
mov r10, 0xbbbbbbb022222222
cmp rax, r9
jne failed
cmp rdx, r10
jne failed
mov r11, 0x4444444433333333
cmp [rdi], r11
jne failed

inc r15
mov rax, 0xaaaaaaa011111111
mov rdx, 0xbbbbbbb022222222
lock cmpxchg8b [rdi]
je failed
mov r9, 0x0000000033333333
mov r10, 0x0000000044444444
cmp rax, r9
jne failed
cmp rdx, r10
jne failed
cmp [rdi], r11
jne failed

xor r15, r15
failed:
hlt
