  // FEX_NATIVELEAFCALLS (docs/gw2/adr/0033): short bodies the JIT calls with blr in place of a trip to the export they
  // stand in for (NativeLeaves.cpp).
  //
  // Arguments are where the ARM64EC JIT keeps the guest's: x0-x3 for rcx, rdx, r8 and r9, v0-v3 for xmm0-xmm3. The result
  // goes to x8 (rax) or v0. A body may change x0-x5, x8, x10-x12, v0-v5, v16-v31 and NZCV, and no other register, sp and
  // FPCR included. x18 is the TEB.
  //
  // A fault is reported at the guest's call, which may then run again. So x0-x3 and v0-v3 keep the arguments up to the last
  // instruction that can fault, and a body that can fault after its first store gives the same result from the start.
  //
  // A body that can refuse returns with Z set when it is done. With Z clear the ordinary call follows, and the body changed
  // no memory and nothing but x10-x12, v16-v31 and NZCV.
.arch_extension lse
.text
.balign 64

.global NativeLeavesBegin
NativeLeavesBegin:

.macro LEAF name
.balign 16
.global NativeLeaf_\name
NativeLeaf_\name:
.endm

.macro DONE
  cmp xzr, xzr
  ret
.endm

.macro REFUSE
  cmp sp, #0
  ret
.endm

  // floor and ceil: frintm and frintp but for what Wine's C code does on the bits. A NaN stays as it is, and a denormal is
  // rounded even when FPCR.FZ has the instruction see a zero.
LEAF floorf
  fmov w10, s0
  tst w10, #0x7f800000
  b.eq 1f
  frintm s16, s0
  fcmp s0, s0
  fcsel s0, s0, s16, vs
  ret
1:
  tbnz w10, #31, 2f
  fmov s0, wzr
  ret
2:
  lsl w10, w10, #1
  cbz w10, 3f
  fmov s0, #-1.0
3:
  ret

LEAF floor
  fmov x10, d0
  tst x10, #0x7ff0000000000000
  b.eq 1f
  frintm d16, d0
  fcmp d0, d0
  fcsel d0, d0, d16, vs
  ret
1:
  tbnz x10, #63, 2f
  fmov d0, xzr
  ret
2:
  lsl x10, x10, #1
  cbz x10, 3f
  fmov d0, #-1.0
3:
  ret

LEAF ceilf
  fmov w10, s0
  tst w10, #0x7f800000
  b.eq 1f
  frintp s16, s0
  fcmp s0, s0
  fcsel s0, s0, s16, vs
  ret
1:
  tbnz w10, #31, 2f
  cbz w10, 3f
  fmov s0, #1.0
  ret
2:
  and w10, w10, #0x80000000
  fmov s0, w10
3:
  ret

LEAF ceil
  fmov x10, d0
  tst x10, #0x7ff0000000000000
  b.eq 1f
  frintp d16, d0
  fcmp d0, d0
  fcsel d0, d0, d16, vs
  ret
1:
  tbnz x10, #63, 2f
  cbz x10, 3f
  fmov d0, #1.0
  ret
2:
  and x10, x10, #0x8000000000000000
  fmov d0, x10
3:
  ret

  // Refuses a NaN and anything with the sign bit set, for which the function reports an error or returns its argument
LEAF sqrtf
  fmov w10, s0
  mov w11, #0x7f800000
  cmp w10, w11
  b.hi 1f
  fsqrt s0, s0
  DONE
1:
  REFUSE

LEAF sqrt
  fmov x10, d0
  mov x11, #0x7ff0000000000000
  cmp x10, x11
  b.hi 1f
  fsqrt d0, d0
  DONE
1:
  REFUSE

LEAF GetCurrentThreadId
  ldr w8, [x18, #0x48] // TEB->ClientId.UniqueThread
  ret

LEAF GetLastError
  ldr w8, [x18, #0x68] // TEB->LastErrorValue
  ret

  // memcpy too, which is memmove in Wine. Refuses overlapping buffers over 128 bytes, or with a destination that isn't
  // on one page: a fault after the first store couldn't start again from a source that has changed.
LEAF memmove
  sub x10, x0, x1
  sub x11, x1, x0
  cmp x10, x2
  ccmp x11, x2, #0, hs
  b.lo 9f
1:
  add x4, x1, x2
  add x5, x0, x2
  cmp x2, #128
  b.hi 7f
  // Every load comes before the first store
  cmp x2, #32
  b.hi 5f
  cmp x2, #16
  b.lo 2f
  ldr q16, [x1]
  ldr q17, [x4, #-16]
  str q16, [x0]
  str q17, [x5, #-16]
  b 8f
2:
  tbz x2, #3, 3f
  ldr x10, [x1]
  ldr x11, [x4, #-8]
  str x10, [x0]
  str x11, [x5, #-8]
  b 8f
3:
  tbz x2, #2, 4f
  ldr w10, [x1]
  ldr w11, [x4, #-4]
  str w10, [x0]
  str w11, [x5, #-4]
  b 8f
4:
  cbz x2, 8f
  lsr x12, x2, #1
  ldrb w10, [x1]
  ldrb w11, [x4, #-1]
  ldrb w4, [x1, x12]
  strb w10, [x0]
  strb w4, [x0, x12]
  strb w11, [x5, #-1]
  b 8f
5:
  ldp q16, q17, [x1]
  ldp q18, q19, [x4, #-32]
  cmp x2, #64
  b.hi 6f
  stp q16, q17, [x0]
  stp q18, q19, [x5, #-32]
  b 8f
6:
  ldp q20, q21, [x1, #32]
  ldp q22, q23, [x4, #-64]
  stp q16, q17, [x0]
  stp q20, q21, [x0, #32]
  stp q22, q23, [x5, #-64]
  stp q18, q19, [x5, #-32]
  b 8f
7:
  // 16 bytes, then 64 at a time to an aligned destination, then the last 64 from the end. x11 is the destination and x12
  // the source of the round before, x10 what is left from there, less the 144 bytes the code around the loop copies.
  ldr q19, [x1]
  and x10, x0, #15
  and x11, x0, #-16
  sub x12, x1, x10
  add x10, x2, x10
  ldp q16, q17, [x12, #16]
  str q19, [x0]
  ldp q18, q19, [x12, #48]
  subs x10, x10, #144
  b.ls 72f
.balign 16
71:
  stp q16, q17, [x11, #16]
  ldp q16, q17, [x12, #80]
  stp q18, q19, [x11, #48]
  ldp q18, q19, [x12, #112]
  add x12, x12, #64
  add x11, x11, #64
  subs x10, x10, #64
  b.hi 71b
72:
  ldp q20, q21, [x4, #-64]
  stp q16, q17, [x11, #16]
  ldp q16, q17, [x4, #-32]
  stp q18, q19, [x11, #48]
  stp q20, q21, [x5, #-64]
  stp q16, q17, [x5, #-32]
8:
  mov x8, x0
  DONE
9:
  cmp x2, #128
  b.hi 10f
  and x10, x0, #0xfff
  add x10, x10, x2
  cmp x10, #1, lsl #12
  b.ls 1b
10:
  REFUSE

LEAF memset
  dup v16.16b, w1
  add x4, x0, x2
  cmp x2, #16
  b.lo 2f
  str q16, [x0]
  str q16, [x4, #-16]
  cmp x2, #32
  b.ls 1f
  str q16, [x0, #16]
  str q16, [x4, #-32]
  cmp x2, #64
  b.hi 5f
1:
  mov x8, x0
  ret
2:
  fmov x10, d16
  tbz x2, #3, 3f
  str x10, [x0]
  str x10, [x4, #-8]
  b 1b
3:
  tbz x2, #2, 4f
  str w10, [x0]
  str w10, [x4, #-4]
  b 1b
4:
  cbz x2, 1b
  strb w10, [x0]
  tbz x2, #1, 1b
  strh w10, [x4, #-2]
  b 1b
5:
  // The first and last 32 bytes are set. x10 is 16-byte aligned from here on.
  and x10, x0, #-16
  add x10, x10, #32
  sub x11, x4, #32
6:
  stp q16, q16, [x10], #32
  cmp x10, x11
  b.lo 6b
  b 1b

  // -1, 0 or 1. The order of Wine's loads: a buffer may end before n if it differs before that. Past the first 8 bytes
  // each load is one Wine's code makes too, 8 bytes where the first buffer is aligned and single bytes at the end.
  // Refuses when the first 8 bytes of a buffer lie on two pages.
LEAF memcmp
  mov x12, xzr
  cmp x2, #8
  b.lo 3f
  and x10, x0, #0xfff
  and x11, x1, #0xfff
  cmp x10, #0xff8
  b.hi 7f
  cmp x11, #0xff8
  b.hi 7f
  ldr x10, [x0]
  ldr x11, [x1]
  cmp x10, x11
  b.ne 5f
  and x12, x0, #7
  neg x12, x12
  add x12, x12, #8
  sub x4, x2, #8
  b 2f
1:
  ldr x10, [x0, x12]
  ldr x11, [x1, x12]
  cmp x10, x11
  b.ne 5f
  add x12, x12, #8
2:
  cmp x12, x4
  b.ls 1b
3:
  cmp x12, x2
  b.eq 4f
  ldrb w10, [x0, x12]
  ldrb w11, [x1, x12]
  add x12, x12, #1
  cmp w10, w11
  b.eq 3b
  b 6f
4:
  mov w8, wzr
  DONE
5:
  rev x10, x10
  rev x11, x11
  cmp x10, x11
6:
  mov w8, #1
  cneg w8, w8, lo
  DONE
7:
  REFUSE

  // -1, 0 or 1. Reads 8 bytes at a time while they lie on one page in both strings, and single bytes otherwise.
LEAF strcmp
  mov x4, xzr
1:
  add x10, x0, x4
  add x11, x1, x4
  and x12, x10, #0xfff
  cmp x12, #0xff8
  b.hi 3f
  and x12, x11, #0xfff
  cmp x12, #0xff8
  b.hi 3f
  ldr d16, [x10]
  ldr d17, [x11]
  add x4, x4, #8
  // 0xff for each byte that is the same in both and not the end
  cmeq v18.8b, v16.8b, v17.8b
  cmtst v19.8b, v16.8b, v16.8b
  and v18.8b, v18.8b, v19.8b
  fmov x12, d18
  cmn x12, #1
  b.eq 1b
  fmov x10, d16
  fmov x11, d17
  mvn x12, x12
  rbit x12, x12
  clz x12, x12
  lsr x10, x10, x12
  lsr x11, x11, x12
  and w10, w10, #0xff
  and w11, w11, #0xff
2:
  cmp w10, w11
  cset w8, hi
  csinv w8, w8, wzr, hs
  ret
3:
  ldrb w10, [x10]
  ldrb w11, [x11]
  add x4, x4, #1
  cbz w10, 2b
  cmp w10, w11
  b.eq 1b
  b 2b

  // Each element is a product of m1's second column, then fused with the first, the third and the fourth, and each product
  // has m1's element first: the order the compiler gave Wine's C code, for the same rounding and the same NaN.
  // Refuses when the output isn't on one page, as it may be an input too.
LEAF D3DXMatrixMultiply
  and x10, x0, #0xfff
  cmp x10, #0xfc0
  b.hi 1f
  ldp q16, q17, [x1]
  ldp q18, q19, [x1, #32]
  ldp q20, q21, [x2]
  ldp q22, q23, [x2, #32]
.irp row, 16, 17, 18, 19
  dup v28.4s, v\row\().s[0]
  dup v29.4s, v\row\().s[1]
  dup v30.4s, v\row\().s[2]
  dup v31.4s, v\row\().s[3]
  fmul v24.4s, v29.4s, v21.4s
  fmla v24.4s, v28.4s, v20.4s
  fmla v24.4s, v30.4s, v22.4s
  fmla v24.4s, v31.4s, v23.4s
  mov v\row\().16b, v24.16b
.endr
  stp q16, q17, [x0]
  stp q18, q19, [x0, #32]
  mov x8, x0
  DONE
1:
  REFUSE

  // The y product, fused with the x and the z ones, then the fourth row added, all by the w column. As above, but with the
  // matrix's element first. Refuses when the output isn't on one page.
LEAF D3DXVec3TransformCoord
  and x10, x0, #0xfff
  cmp x10, #0xff4
  b.hi 1f
  ldr d16, [x1]
  ldr s17, [x1, #8]
  ldp q20, q21, [x2]
  ldp q22, q23, [x2, #32]
  fmul v24.4s, v21.4s, v16.s[1]
  fmla v24.4s, v20.4s, v16.s[0]
  fmla v24.4s, v22.4s, v17.s[0]
  fadd v24.4s, v24.4s, v23.4s
  dup v25.4s, v24.s[3]
  fdiv v24.4s, v24.4s, v25.4s
  add x10, x0, #8
  str d24, [x0]
  st1 {v24.s}[2], [x10]
  mov x8, x0
  DONE
1:
  REFUSE

  // RTL_CRITICAL_SECTION: LockCount at 8, RecursionCount at 0xc, OwningThread at 0x10. Both bodies refuse one that isn't
  // aligned or whose fields aren't on one page: past the first store nothing may fault.
.macro CHECK_CRITICAL_SECTION refuse
  tst x0, #7
  b.ne \refuse
  and x10, x0, #0xfff
  cmp x10, #0xfe8
  b.hi \refuse
  add x12, x0, #8
.endm

  // Free, or already this thread's
LEAF EnterCriticalSection
  CHECK_CRITICAL_SECTION 2f
  ldr w11, [x18, #0x48] // TEB->ClientId.UniqueThread
  mov w10, #-1
  casal w10, wzr, [x12]
  cmn w10, #1
  b.ne 1f
  str x11, [x0, #0x10]
  mov w10, #1
  str w10, [x0, #0xc]
  mov w8, wzr
  DONE
1:
  ldr x10, [x0, #0x10]
  cmp x10, x11
  b.ne 2f
  mov w10, #1
  ldaddal w10, w10, [x12]
  ldr w10, [x0, #0xc]
  add w10, w10, #1
  str w10, [x0, #0xc]
  mov w8, wzr
  DONE
2:
  REFUSE

  // Held more than once, or once with nobody waiting. The release fails if a waiter raised LockCount after it was read. This
  // thread is still the owner then, and puts back what it cleared for the next one.
LEAF LeaveCriticalSection
  CHECK_CRITICAL_SECTION 3f
  ldr w10, [x0, #0xc]
  cmp w10, #1
  b.lt 3f
  b.gt 2f
  ldr w11, [x12]
  cbnz w11, 3f
  ldr d16, [x0, #0x10]
  str xzr, [x0, #0x10]
  str wzr, [x0, #0xc]
  mov w10, #-1
  casal w11, w10, [x12]
  cbnz w11, 1f
  mov w8, wzr
  DONE
1:
  mov w10, #1
  str w10, [x0, #0xc]
  str d16, [x0, #0x10]
  REFUSE
2:
  sub w10, w10, #1
  str w10, [x0, #0xc]
  mov w10, #-1
  ldaddal w10, w10, [x12]
  mov w8, wzr
  DONE
3:
  REFUSE

  // The case-insensitive compares. ASCII folds as A-Z to a-z in every locale, which is all these bodies do. They refuse a
  // null pointer, and the first character from 0x80 on that is reached before the strings differ or end.
  // 16 bytes at a time while they lie on one page in both strings, otherwise one character at a time, each loaded in the
  // order of Wine's loads. x10 and x11 are where the strings go on.
.macro FOLD_CASE reg, lanes
  sub v19.\lanes, \reg\().\lanes, v20.\lanes
  cmhi v19.\lanes, v21.\lanes, v19.\lanes
  and v19.16b, v19.16b, v22.16b
  orr \reg\().16b, \reg\().16b, v19.16b
.endm

.macro COMPARE_NO_CASE lanes, size, load
  cbz x0, 5f
  cbz x1, 5f
  // A refusal puts these back
  fmov d30, x4
  fmov d31, x5
  mov x10, x0
  mov x11, x1
  movi v20.\lanes, #'A'
  movi v21.\lanes, #26
  movi v22.\lanes, #0x20
  movi v23.\lanes, #0x80
1:
  and x12, x10, #0xfff
  cmp x12, #0xff0
  b.hi 2f
  and x12, x11, #0xfff
  cmp x12, #0xff0
  b.hi 2f
  ldr q16, [x10]
  ldr q17, [x11]
  // All ones in each lane that is ASCII in both, the same but for its case and not the end
  orr v18.16b, v16.16b, v17.16b
  cmhi v18.\lanes, v23.\lanes, v18.\lanes
  cmtst v19.\lanes, v16.\lanes, v16.\lanes
  and v18.16b, v18.16b, v19.16b
  FOLD_CASE v16, \lanes
  FOLD_CASE v17, \lanes
  cmeq v19.\lanes, v16.\lanes, v17.\lanes
  and v18.16b, v18.16b, v19.16b
  // Four bits for each byte of the strings
  shrn v18.8b, v18.8h, #4
  fmov x12, d18
  mvn x12, x12
  cbz x12, 4f
  rbit x12, x12
  clz x12, x12
  add x10, x10, x12, lsr #2
  add x11, x11, x12, lsr #2
2:
  \load w4, [x10], #\size
  \load w5, [x11], #\size
  orr w12, w4, w5
  cmp w12, #0x7f
  b.hi 3f
.irp char, w4, w5
  sub w12, \char, #'A'
  cmp w12, #26
  cset w12, lo
  orr \char, \char, w12, lsl #5
.endr
  cmp w4, #0
  ccmp w4, w5, #0, ne
  b.eq 1b
  sub w8, w4, w5
  DONE
3:
  fmov x4, d30
  fmov x5, d31
  REFUSE
4:
  add x10, x10, #16
  add x11, x11, #16
  b 1b
5:
  REFUSE
.endm

LEAF wcsicmp
  COMPARE_NO_CASE 8h, 2, ldrh

LEAF stricmp
  COMPARE_NO_CASE 16b, 1, ldrb

  // Wine's are musl's: double arithmetic on an angle reduced to [-pi/4, pi/4], and the sine or the cosine by its quadrant.
  // The operations, their order and which of them are fused are those of the engine's compiled code, for the same bits.
  // Both refuse an infinity, a NaN and what musl reduces with a table of pi's digits, from 2^28 * pi/2 on.
.macro CHECK_ANGLE refuse
  fmov w12, s0
  and w10, w12, #0x7fffffff
  mov w11, #0x0fda
  movk w11, #0x4dc9, lsl #16
  cmp w10, w11
  b.hi \refuse
  lsr w11, w10, #23
  cmp w11, #0x72
.endm

  // Under 2^-12 the sine is the angle and the cosine 1
LEAF sinf
  CHECK_ANGLE 9f
  mov w11, #0
  b.hi 1f
  DONE

LEAF cosf
  CHECK_ANGLE 9f
  mov w11, #1
  b.hi 1f
  fmov s0, #1.0
  DONE

  // The sine of s0 plus w11 quadrants. w12 has s0's bits and w10 those of its absolute value.
1:
  fcvt d16, s0
  mov w4, #0x0fda // pi/4
  movk w4, #0x3f49, lsl #16
  cmp w10, w4
  b.ls 5f
  mov w4, #0x31d5 // 9 * pi/4
  movk w4, #0x40e2, lsl #16
  cmp w10, w4
  b.hi 3f

  // One to four quadrants, whose angle is added or subtracted whole
  mov w5, #1
.irp high, 0x4016cbe3, 0x407b53d1, 0x40afeddf // 3, 5 and 7 * pi/4
  mov w4, #(\high & 0xffff)
  movk w4, #(\high >> 16), lsl #16
  cmp w10, w4
  cinc w5, w5, hi
.endr
  adr x4, Quadrants - 8
  ldr d17, [x4, x5, lsl #3]
  tbnz w12, #31, 2f
  fsub d16, d16, d17
  add w11, w11, w5
  b 5f
2:
  fadd d16, d16, d17
  sub w11, w11, w5
  b 5f

  // The nearest number of quadrants, whose angle is subtracted in two parts. In another rounding mode it can be one off.
3:
  ldr d17, TwoOverPi
  mov x4, #0x4338000000000000 // 0x1.8p52
  fmov d18, x4
  fmadd d17, d16, d17, d18
  fsub d17, d17, d18
  ldr d18, HalfPiHigh
  ldr d19, HalfPiLow
  fmsub d20, d18, d17, d16
  fcvtzs w5, d17
  fmsub d20, d19, d17, d20
  add w11, w11, w5
  ldr d21, QuarterPi
  fneg d22, d21
  fcmp d20, d22
  b.mi 31f
  fcmp d20, d21
  b.le 4f
  fmov d21, #1.0
  add w11, w11, #1
  b 32f
31:
  fmov d21, #-1.0
  sub w11, w11, #1
32:
  fadd d17, d17, d21
  fmsub d20, d18, d17, d16
  fmsub d20, d19, d17, d20
4:
  fmov d16, d20

  // The sine or the cosine of d16, or its negative
5:
  fmul d17, d16, d16
  tbnz w11, #0, 7f
  tbz w11, #1, 6f
  fneg d16, d16
6:
  ldr d18, SineShort
  fabs d19, d16
  fcmp d19, d18
  ldr d20, Sine1
  b.ge 61f
  fmov d21, #1.0
  fmadd d17, d20, d17, d21
  fmul d0, d16, d17
  fcvt s0, d0
  DONE
61:
  ldr d21, Sine2
  ldr d22, Sine3
  ldr d23, Sine4
  fmul d18, d17, d17
  fmul d19, d17, d16
  fmadd d20, d17, d21, d20
  fmul d18, d19, d18
  fmadd d17, d17, d23, d22
  fmadd d16, d19, d20, d16
  fmadd d0, d18, d17, d16
  fcvt s0, d0
  DONE
7:
  ldr d18, CosineShort
  fabs d19, d16
  fcmp d19, d18
  fmov d18, #1.0
  fmov d19, #-0.5
  b.ge 71f
  fmadd d0, d19, d17, d18
  b 8f
71:
  ldr d20, Cosine4
  ldr d21, Cosine3
  ldr d22, Cosine2
  ldr d23, Cosine1
  fmadd d20, d17, d20, d21
  fmadd d20, d17, d20, d22
  fmadd d20, d17, d20, d23
  fmadd d20, d17, d20, d19
  fmadd d0, d17, d20, d18
8:
  fcvt s0, d0
  tbz w11, #1, 81f
  fneg s0, s0
81:
  DONE
9:
  REFUSE

  // No code from here on
.balign 8
.global NativeLeavesConstants
NativeLeavesConstants:
Quadrants: // 1 to 4 times pi/2
  .quad 0x3ff921fb54442d18, 0x400921fb54442d18, 0x4012d97c7f3321d2, 0x401921fb54442d18
TwoOverPi:
  .quad 0x3fe45f306dc9c883
HalfPiHigh: // pi/2's first 25 bits, and the rest
  .quad 0x3ff921fb50000000
HalfPiLow:
  .quad 0x3e5110b4611a6263
QuarterPi:
  .quad 0x3fe921fb60000000
SineShort: // Below it, and CosineShort, one term is enough
  .quad 0x3f8002aa40000000
Sine1:
  .quad 0xbfc5555555555555
Sine2:
  .quad 0x3f81111111111111
Sine3:
  .quad 0xbf2a01a01a01a01a
Sine4:
  .quad 0x3ec71de3a556c734
CosineShort:
  .quad 0x3f80020000000000
Cosine1:
  .quad 0x3fa5555555555555
Cosine2:
  .quad 0xbf56c16c16c16c17
Cosine3:
  .quad 0x3efa01a01a01a01a
Cosine4:
  .quad 0xbe927e4fb7789f5c

.global NativeLeavesEnd
NativeLeavesEnd:
