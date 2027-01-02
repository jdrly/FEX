%ifdef CONFIG
{
  "RegData": {
    "RAX": "0x1111",
    "RBX": "0x2222",
    "RCX": "0x3333",
    "RDX": "0x4444",
    "R8":  "0x5555",
    "R9":  "0x6666",
    "R10": "0x7777"
  }
}
%endif

; GW2 on Mac (jdrly/gw2-on-mac#456): calls of the shapes FEX_INLINERETELIDE tells apart return to
; the right place: pure leaves, read-only leaves, ret imm16, and return-address overwrites (direct
; [rsp], indirect pointer aliasing [rsp], and pop/push). The asm-inline pass compiles the callees
; into their caller (FEX_INLINECALLS=64).
; The elision itself acts on ARM64EC only, so it never runs here: CodeSizeValidation's "Inline ret"
; probes and tests/gw2/inlinecall.c cover it. Nor is any flag checked across a call or a return,
; which FEX_ABIFLAGS=both leaves undefined in asm-cuts and asm-inline.
mov rsp, 0xe0000100
mov rsi, 0xe0000200
mov qword [rsi], 0x2000

; 1. Pure leaf (arithmetic + cmp + setcc inside leaf)
mov rdi, 0x1100
call leaf_pure
mov rax, rdi

; 2. Read-only leaf (cmp [rsi] + mov [rsi])
call leaf_ro
mov rbx, rdi

; 3. Pure leaf with ret 8
push qword 0x1234
call leaf_ret8
mov rcx, rdi

; 4. Direct [rsp]-overwriting callee must jump to .alt_direct
lea r11, [rel .alt_direct]
call callee_write_rsp
jmp .fail
.alt_direct:
mov rdx, 0x4444

; 5. Indirect pointer [rdi]-overwriting callee aliasing [rsp_at_entry]
lea rdi, [rsp - 8]
lea r11, [rel .alt_alias]
call callee_write_ptr
jmp .fail
.alt_alias:
mov r8, 0x5555

; 6. pop/push return-address swap must jump to .alt_poppush
lea r11, [rel .alt_poppush]
call callee_poppush
jmp .fail
.alt_poppush:
mov r9, 0x6666

; 7. Verify balanced RSP
mov r15, 0xe0000100
cmp rsp, r15
jne .fail
mov r10, 0x7777
hlt

.fail:
mov rax, 0xbad
hlt
nop

align 16
leaf_pure:
  cmp rdi, 0x1100
  sete r12b
  movzx r12d, r12b
  add rdi, 0x10
  add rdi, r12
  ret

align 16
leaf_ro:
  cmp qword [rsi], 0x2000
  jne .ro_bad
  mov rdi, [rsi]
  add rdi, 0x222
  ret
.ro_bad:
  xor rdi, rdi
  ret

align 16
leaf_ret8:
  mov rdi, 0x3333
  ret 8

align 16
callee_write_rsp:
  mov [rsp], r11
  ret

align 16
callee_write_ptr:
  mov [rdi], r11
  ret

align 16
callee_poppush:
  pop r12
  push r11
  ret
