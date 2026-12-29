%ifdef CONFIG
{
  "RegData": {
    "XMM8": ["0x01086a77311de423", "0x4a6d6db410cef12a"],
    "XMM9": ["0xddffa6e0dbbafcef", "0xfb15a596b87af12a"],
    "XMM10": ["0x0cffa6e040bafcef", "0x7215a596ed7af12a"],
    "XMM11": ["0x836370c00fd46262", "0x7c6f0532de9bee0a"],
    "XMM12": ["0xfe6000003f700000", "0x40900000c0700000"],
    "XMM13": ["0x0138000001100000", "0xc198000042700000"],
    "XMM14": ["0x404000003fa00000", "0xc114000040f00000"]
  },
  "Env": { "FEX_SCALARUPPER": "1" }
}
%endif

; FEX_SCALARUPPER: a scalar operation on a register that is zero above the element, and the same where it isn't.
; The expected values come from an x86 CPU.

; Folds the register into the accumulator: 3 times what it held, a lane further, plus the register. A plain xor would let
; the same wrong lanes of several operations cancel out.
%macro ACC 2
  pshufd %1, %1, 0x93
  movdqa xmm15, %1
  paddd %1, xmm15
  paddd %1, xmm15
  paddd %1, %2
%endmacro

; The operation on an xmm that is zero above 32 bits, zero above 64 bits, and not zero, into three accumulators
%macro EACH 2+
  movss xmm0, [rel .vec_a]
  %1 xmm0, %2
  ACC xmm8, xmm0
  movsd xmm0, [rel .vec_a]
  %1 xmm0, %2
  ACC xmm9, xmm0
  movaps xmm0, [rel .vec_a]
  %1 xmm0, %2
  ACC xmm10, xmm0
%endmacro

pxor xmm8, xmm8
pxor xmm9, xmm9
pxor xmm10, xmm10
movaps xmm7, [rel .vec_b]
mov eax, -7
mov rcx, 0x123456789

EACH addss, xmm7
EACH subss, xmm7
EACH mulss, xmm7
EACH divss, xmm7
EACH minss, xmm7
EACH maxss, xmm7
EACH sqrtss, xmm7
EACH cvtsd2ss, xmm7
EACH cvtsi2ss, eax
EACH cvtsi2ss, rcx
EACH roundss, xmm7, 1
EACH cmpss, xmm7, 0
EACH cmpss, xmm7, 1
EACH cmpss, xmm7, 2
EACH cmpss, xmm7, 3
EACH cmpss, xmm7, 4
EACH cmpss, xmm7, 7
EACH addsd, xmm7
EACH subsd, xmm7
EACH mulsd, xmm7
EACH divsd, xmm7
EACH minsd, xmm7
EACH maxsd, xmm7
EACH sqrtsd, xmm7
EACH cvtss2sd, xmm7
EACH cvtsi2sd, eax
EACH cvtsi2sd, rcx
EACH roundsd, xmm7, 2
EACH cmpsd, xmm7, 0
EACH cmpsd, xmm7, 1
EACH cmpsd, xmm7, 2
EACH cmpsd, xmm7, 4

; The operations that give or keep zeroes, each before a scalar one
pxor xmm11, xmm11
%macro AFTER 1-2
  %1
  %2
  addss xmm0, xmm7
  ACC xmm11, xmm0
  %1
  %2
  addsd xmm0, xmm7
  ACC xmm11, xmm0
%endmacro
AFTER {movd xmm0, eax}
AFTER {movq xmm0, rcx}
AFTER {movq xmm0, xmm7}
AFTER {xorps xmm0, xmm0}
AFTER {movaps xmm0, [rel .vec_a]}
AFTER {pcmpeqd xmm0, xmm0}
movss xmm1, [rel .vec_a]
movsd xmm2, [rel .vec_a]
AFTER {movaps xmm0, xmm1}
AFTER {movaps xmm0, xmm7}, {movss xmm0, xmm1}
AFTER {movaps xmm0, xmm7}, {movsd xmm0, xmm2}
AFTER {movaps xmm0, xmm2}, {movss xmm0, xmm7}
AFTER {movaps xmm0, xmm1}, {movsd xmm0, xmm7}
AFTER {movaps xmm0, xmm7}, {andps xmm0, xmm1}
AFTER {movaps xmm0, xmm7}, {andps xmm0, xmm2}
AFTER {movaps xmm0, xmm7}, {orps xmm0, xmm1}
AFTER {movaps xmm0, xmm2}, {xorps xmm0, xmm1}
AFTER {movaps xmm0, xmm1}, {xorps xmm0, xmm7}
AFTER {cvtdq2ps xmm0, xmm1}
AFTER {cvtdq2ps xmm0, xmm7}
AFTER {cvtps2pd xmm0, xmm1}
AFTER {cvtps2pd xmm0, xmm2}
AFTER {cvtpd2ps xmm0, xmm7}
AFTER {cvtss2sd xmm0, xmm7}
AFTER {movaps xmm0, xmm1}, {shufps xmm0, xmm0, 0}
AFTER {movaps xmm0, xmm1}, {unpcklps xmm0, xmm7}
AFTER {movaps xmm0, xmm1}, {movhps xmm0, [rel .vec_b]}
AFTER {movaps xmm0, xmm1}, {pinsrd xmm0, eax, 2}

; A join where one side knows and the other doesn't, entered from each
pxor xmm12, xmm12
mov ebx, 2
.join_again:
movss xmm0, [rel .vec_a]
cmp ebx, 1
jne .join
movaps xmm0, [rel .vec_a]
.join:
mulss xmm0, xmm7
ACC xmm12, xmm0
dec ebx
jnz .join_again

; A loop whose register is zero above the element until the second turn
pxor xmm13, xmm13
movss xmm0, [rel .vec_a]
mov ebx, 4
.loop:
addss xmm0, xmm7
ACC xmm13, xmm0
cmp ebx, 3
jne .loop_next
pshufd xmm0, xmm0, 0
.loop_next:
dec ebx
jnz .loop

; A call whose callee fills a register the caller knew to be zero
pxor xmm14, xmm14
mov rsp, 0xe000_1000
movss xmm0, [rel .vec_a]
addss xmm0, xmm7
call .fill
addss xmm0, xmm7
ACC xmm14, xmm0

jmp .done
.fill:
movaps xmm0, [rel .vec_b]
ret
.done:
pxor xmm0, xmm0
pxor xmm1, xmm1
pxor xmm2, xmm2
hlt

align 16
.vec_a: dd 1.5, 2.25, -3.75, 4.5
.vec_b: dd 0.625, 3.0, 7.5, -9.25
