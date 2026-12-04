%ifdef CONFIG
{
  "RegData": {
    "RAX": "0xcafe"
  },
  "Env": { "FEX_BITTESTFOLD": "1", "FEX_MAXINST": "5000", "FEX_MULTIBLOCK": "1", "FEX_TSOENABLED": "0" }
}
%endif

; jdrly/gw2-on-mac#454: folded tbz/tbnz past ARM64's +-32 KB immediate range must restart
; compilation with far jumps (tbz_OrRestart / tbnz_OrRestart) and branch cleanly.
;
; Each fall-through path is reachable (no hlt before the padding) and stays under the frontend's
; 16 KiB forward-branch decode limit (~4.8 KB guest), while expanding to > 36 KB of ARM64 code
; (1200 x shld r8, r9, cl). Both exits kill flags immediately so the bit test folds into tbnz/tbz.

mov ecx, 0x10
test ecx, 0x10
jnz .far_taken
xor r9d, r9d
mov rax, 0xdead0001
%rep 1200
  shld r8, r9, cl
%endrep
hlt

.far_taken:
xor r9d, r9d
mov rcx, (1 << 45)
bt rcx, 45
jc .far_bt_taken
xor r9d, r9d
mov rax, 0xdead0002
%rep 1200
  shld r8, r9, cl
%endrep
hlt

.far_bt_taken:
xor r9d, r9d
mov rax, 0xcafe
hlt
