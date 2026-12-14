%ifdef CONFIG
{
  "RegData": {
    "RAX": "0x1122334455667788",
    "RBX": "0x0102030405060708",
    "RCX": "0x0000000005060708",
    "RDX": "0x0000000005060708",
    "RSI": "0x0102030405060708",
    "RDI": "0x1122334455667788",
    "R8":  "0xdeadbeefcafebabe",
    "R9":  "0x122436485a6c7e90",
    "R10": "0x5555666677778888",
    "R11": "0x1111222233334444",
    "R12": "0x5555666677778889",
    "R13": "0x1111222233334446",
    "R14": "0x11223344556677ff",
    "R15": "0x112233445566abcd",
    "XMM0":  ["0x2222222211111111", "0x4444444433333333"],
    "XMM1":  ["0x1111111111111111", "0x1111111111111111"],
    "XMM2":  ["0x2222222222222222", "0x2222222222222222"],
    "XMM3":  ["0x3333333333333333", "0x3333333333333333"],
    "XMM4":  ["0x4444444444444444", "0x4444444444444444"],
    "XMM5":  ["0x1111111111111111", "0x2222222222222222"],
    "XMM6":  ["0xaaac0002aaab0001", "0xaaae0004aaad0003"],
    "XMM8":  ["0xaaaa0002aaaa0002", "0xaaac0002aaac0002"],
    "XMM9":  ["0x2222222222222222", "0x2222222222222222"],
    "XMM10": ["0x3333333322222222", "0x5555555544444444"],
    "XMM11": ["0x4040000040000000", "0x40a0000040800000"],
    "XMM12": ["0x4040000040800000", "0x40a0000040800000"]
  },
  "Env": { "FEX_COPYPROP": "1" }
}
%endif

; jdrly/gw2-on-mac#455: exercises FEX_COPYPROP across shufps broadcasts
; (0x00/0x55/0xAA/0xFF), non-broadcast and modified-source shufps,
; GPR/FPR copy chains, xchg swap, partial-width writes, scalar-insert
; after copy, and memory barriers.

movaps xmm0, [rel .vec_base]
movaps xmm6, [rel .vec_a]
movaps xmm7, [rel .vec_b]
movaps xmm11, [rel .vec_flt]

; 1. Multi-broadcast movaps + shufps (0x00, 0x55, 0xAA, 0xFF) preserving xmm0.
movaps xmm1, xmm0
movaps xmm2, xmm0
movaps xmm3, xmm0
movaps xmm4, xmm0
shufps xmm1, xmm0, 0x00
shufps xmm2, xmm0, 0x55
shufps xmm3, xmm0, 0xAA
shufps xmm4, xmm0, 0xFF

; 2. Non-broadcast shufps after movaps (mismatched lane indices).
movaps xmm5, xmm0
shufps xmm5, xmm0, 0x50

; 3. Source modified between movaps and shufps: must not collapse.
movaps xmm8, xmm6
paddd xmm6, xmm7
shufps xmm8, xmm6, 0x55

; 4. Transitive FPR copy chain and dead copy store elimination.
movaps xmm9, xmm0
movaps xmm10, xmm9
paddd xmm10, xmm1
movaps xmm9, xmm2

; 5. Scalar insert after copy (must preserve upper 96 bits of xmm12).
movaps xmm12, xmm11
mulss xmm12, xmm11

; 6. GPR copy chain and dead copy store elimination.
mov rax, 0x1122334455667788
mov rbx, 0x0102030405060708
mov r8, rax
mov r9, r8
add r9, rbx
mov r8, 0xdeadbeefcafebabe

; 7. xchg swap: must not record a stale copy alias after the first store.
mov r10, 0x1111222233334444
mov r11, 0x5555666677778888
xchg r10, r11
mov r12, r10
add r12, 1
mov r13, r11
add r13, 2

; 8. Partial-width writes (8-bit, 16-bit, 32-bit zero-extending).
mov r14, rax
mov r14b, 0xff
mov r15, rax
mov r15w, 0xabcd
mov rcx, rax
mov ecx, ebx
mov rdx, rcx

; 9. Memory barrier between copy and overwrite.
mov rsi, rax
mov qword [rel .scratch], rsi
mov rdi, qword [rel .scratch]
mov rsi, rbx

hlt

align 16
.vec_base:
dd 0x11111111, 0x22222222, 0x33333333, 0x44444444
.vec_a:
dd 0xaaaa0001, 0xaaaa0002, 0xaaaa0003, 0xaaaa0004
.vec_b:
dd 0x00010000, 0x00020000, 0x00030000, 0x00040000
.vec_flt:
dd 0x40000000, 0x40400000, 0x40800000, 0x40a00000
.scratch:
dq 0
