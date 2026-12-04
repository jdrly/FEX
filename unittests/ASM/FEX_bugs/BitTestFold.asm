%ifdef CONFIG
{
  "RegData": {
    "RAX": "0xcafe"
  },
  "Env": { "FEX_BITTESTFOLD": "1" }
}
%endif

; jdrly/gw2-on-mac#454: FEX_BITTESTFOLD runtime verification.
; Covers 8/16/32/64-bit single-bit test + jz/jnz, bt/btc + jc/jnc for all bit positions 0..63,
; late register overwrite, live-flag preservation (SF/OF/CF/PF/ZF), and non-power-of-two masks.
;
; Every dead-flag test kills NZCV+PF with `xor r8d, r8d` on BOTH the taken and fall-through exits
; (including before `hlt` on error paths) so DeadFlagCalculationEliminination folds the branch.

%macro fail_dead_flags 1
  xor r8d, r8d
  mov rax, %1
  hlt
%endmacro

; Helper: test_bit <reg>, <mask>, <val_clear>, <val_set>, <err_code>
%macro test_bit 5
  mov rcx, %3
  test %1, %2
  jz %%z_ok1
  fail_dead_flags %5
%%z_ok1:
  xor r8d, r8d

  mov rcx, %4
  test %1, %2
  jz %%z_bad2
  xor r8d, r8d
  jmp %%z_done
%%z_bad2:
  fail_dead_flags (%5 + 1)
%%z_done:

  mov rcx, %4
  test %1, %2
  jnz %%nz_ok1
  fail_dead_flags (%5 + 2)
%%nz_ok1:
  xor r8d, r8d

  mov rcx, %3
  test %1, %2
  jnz %%nz_bad2
  xor r8d, r8d
  jmp %%nz_done
%%nz_bad2:
  fail_dead_flags (%5 + 3)
%%nz_done:
%endmacro

; 1. 8-bit test cl, (1<<k) for all k = 0..7 with upper bits set to 1
%assign k 0
%rep 8
  %assign m (1 << k)
  test_bit cl, m, (~m), (m | 0xffffffffffffff00), (0x1000 + k * 4)
  %assign k k + 1
%endrep

; 2. High 8-bit register ch for k = 0, 3, 7
test_bit ch, 0x01, 0xfffffffffffffeff, 0x0100, 0x1100
test_bit ch, 0x08, 0xfffffffffffff7ff, 0x0800, 0x1104
test_bit ch, 0x80, 0xffffffffffff7fff, 0x8000, 0x1108

; 3. 16-bit test cx, (1<<k) for all k = 0..15 with upper 48 bits set to 1
%assign k 0
%rep 16
  %assign m (1 << k)
  test_bit cx, m, (~m), (m | 0xffffffffffff0000), (0x2000 + k * 4)
  %assign k k + 1
%endrep

; 4. 32-bit test ecx, (1<<k) for all k = 0..31 with upper 32 bits set to 1
%assign k 0
%rep 32
  %assign m (1 << k)
  test_bit ecx, m, (~m), (m | 0xffffffff00000000), (0x3000 + k * 4)
  %assign k k + 1
%endrep

; 5. 64-bit test rcx, imm32 for k = 0..30 (positive sign-extended imm32)
%assign k 0
%rep 31
  %assign m (1 << k)
  test_bit rcx, m, (~m), m, (0x4000 + k * 4)
  %assign k k + 1
%endrep

; 6. 64-bit test rcx, rdx with rdx = (1ULL << k) for all k = 0..63
%macro test_bit64_reg 2
  mov rdx, %1
  mov rcx, ~(%1)
  test rcx, rdx
  jz %%ok1
  fail_dead_flags %2
%%ok1:
  xor r8d, r8d

  mov rdx, %1
  mov rcx, %1
  test rcx, rdx
  jnz %%ok2
  fail_dead_flags (%2 + 1)
%%ok2:
  xor r8d, r8d
%endmacro

%assign k 0
%rep 64
  %assign m (1 << k)
  test_bit64_reg m, (0x5000 + k * 4)
  %assign k k + 1
%endrep

; 7. 16-bit bt cx, k (k = 0..15 and masked k+16)
%macro bt_case_short 4
  mov rcx, ~(%2)
  bt %1, %4
  jnc %%ok1
  fail_dead_flags %3
%%ok1:
  xor r8d, r8d

  mov rcx, %2
  bt %1, (%4 & 31)
  jc %%ok2
  fail_dead_flags (%3 + 1)
%%ok2:
  xor r8d, r8d
%endmacro

%assign k 0
%rep 16
  %assign m (1 << k)
  bt_case_short cx, m, (0x6000 + k * 4), (k + 16)
  %assign k k + 1
%endrep

; 8. 32-bit bt ecx, k (k = 0..31 and masked k+32)
%assign k 0
%rep 32
  %assign m (1 << k)
  bt_case_short ecx, m, (0x7000 + k * 4), (k + 32)
  %assign k k + 1
%endrep

; 9. 64-bit bt rcx, k (k = 0..63) with both jc and jnc
%macro bt64_case 3
  mov rcx, ~(%2)
  bt rcx, %1
  jc %%bad1
  xor r8d, r8d
  jmp %%next1
%%bad1:
  fail_dead_flags %3
%%next1:

  mov rcx, %2
  bt rcx, %1
  jnc %%bad2
  xor r8d, r8d
  jmp %%next2
%%bad2:
  fail_dead_flags (%3 + 1)
%%next2:

  mov rcx, %2
  bt rcx, %1
  jc %%ok3
  fail_dead_flags (%3 + 2)
%%ok3:
  xor r8d, r8d

  mov rcx, ~(%2)
  bt rcx, %1
  jnc %%ok4
  fail_dead_flags (%3 + 3)
%%ok4:
  xor r8d, r8d
%endmacro

%assign k 0
%rep 64
  %assign m (1 << k)
  bt64_case k, m, (0x8000 + k * 4)
  %assign k k + 1
%endrep

; 10. btc rcx, 33; jc / jnc (RmifNZCV without CarryInvert, must also flip bit 33)
mov rcx, (1 << 33)
btc rcx, 33
jc .btc_ok1
fail_dead_flags 0x9001
.btc_ok1:
xor r8d, r8d
test rcx, rcx
jz .btc_ok2
fail_dead_flags 0x9002
.btc_ok2:
xor r8d, r8d
btc rcx, 33
jnc .btc_ok3
fail_dead_flags 0x9003
.btc_ok3:
xor r8d, r8d
mov rdx, (1 << 33)
cmp rcx, rdx
je .btc_ok4
fail_dead_flags 0x9004
.btc_ok4:
xor r8d, r8d

; 11. Late overwrite of tested register between test/bt and jcc
mov rcx, 0x10
mov r9d, 0
test ecx, 0x10
mov ecx, r9d
jnz .late_ok1
fail_dead_flags 0x9101
.late_ok1:
xor r8d, r8d

mov rcx, 0
mov r9d, 0x10
test ecx, 0x10
mov ecx, r9d
jz .late_ok2
fail_dead_flags 0x9102
.late_ok2:
xor r8d, r8d

mov rcx, (1 << 5)
mov r9d, 0
bt ecx, 5
mov ecx, r9d
jc .late_ok3
fail_dead_flags 0x9103
.late_ok3:
xor r8d, r8d

; 12. Live-flag preservation: SF, PF, OF, CF after test, and ZF after bt
; 12a. Live SF on fall-through: test ecx, 0x80000000 with bit 31 set sets SF=1
mov ecx, 0x80000000
test ecx, 0x80000000
jz .live_sf_bad
js .live_sf_ok
.live_sf_bad:
fail_dead_flags 0x9201
.live_sf_ok:
xor r8d, r8d

; 12b. Live SF on taken: test ecx, 0x10 with bit 31 set sets SF=0 because mask clears bit 31
mov eax, 0x80000000
test eax, eax        ; SF=1 before the bit test
mov ecx, 0x80000010
test ecx, 0x10
jnz .live_sf2_check
fail_dead_flags 0x9202
.live_sf2_check:
jns .live_sf2_ok
fail_dead_flags 0x9203
.live_sf2_ok:
xor r8d, r8d

; 12c. Live PF: 0x10 has popcount 1 (odd -> PF=0), 0x00 has popcount 0 (even -> PF=1)
mov ecx, 0x10
test ecx, 0x10
jz .live_pf_bad1
jnp .live_pf_ok1
.live_pf_bad1:
fail_dead_flags 0x9204
.live_pf_ok1:
xor r8d, r8d

mov ecx, 0x01
test cl, 0x01
jz .live_pf_bad2
jnp .live_pf_ok2
.live_pf_bad2:
fail_dead_flags 0x9205
.live_pf_ok2:
xor r8d, r8d

; 12d. Live OF and CF cleared by test
mov eax, 0x7fffffff
add eax, 1           ; sets OF=1
stc                  ; sets CF=1
mov ecx, 0x10
test ecx, 0x10
jz .live_ofcf_bad
jo .live_ofcf_bad
jc .live_ofcf_bad
jmp .live_ofcf_ok
.live_ofcf_bad:
fail_dead_flags 0x9206
.live_ofcf_ok:
xor r8d, r8d

; 12e. Live ZF preserved across bt
xor eax, eax         ; ZF=1
mov ecx, 0x20
bt ecx, 5
jnc .live_zf_bad
jz .live_zf_ok
.live_zf_bad:
fail_dead_flags 0x9207
.live_zf_ok:
xor r8d, r8d

; 13. Negative cases: non-power-of-two masks and 64-bit sign-extended 0x80000000
mov ecx, 0x02
test ecx, 0x03
jnz .neg_ok1
fail_dead_flags 0x9301
.neg_ok1:
xor r8d, r8d

mov ecx, 0x04
test cl, 0x05
jnz .neg_ok2
fail_dead_flags 0x9302
.neg_ok2:
xor r8d, r8d

; 64-bit test rcx, 0x80000000 sign-extends imm32 to 0xffffffff80000000.
; Bit 40 set (bit 31 clear) must be non-zero.
mov rcx, (1 << 40)
test rcx, 0x80000000
jnz .neg_ok3
fail_dead_flags 0x9303
.neg_ok3:
xor r8d, r8d

; Bit 30 set only must be zero.
mov rcx, (1 << 30)
test rcx, 0x80000000
jz .neg_ok4
fail_dead_flags 0x9304
.neg_ok4:
xor r8d, r8d

mov rax, 0xcafe
hlt
