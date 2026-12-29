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

.global NativeLeavesEnd
NativeLeavesEnd:
