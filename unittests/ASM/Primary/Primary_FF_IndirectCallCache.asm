%ifdef CONFIG
{
  "RegData": {
    "RAX": "0x0"
  }
}
%endif

; jdrly/gw2-on-mac#394: test indirect calls and jumps for FEX_INDIRECTCALLCACHE:
; - call reg (monomorphic arm + link + hit, then polymorphic miss + hit)
; - call [reg + offset] (virtual call)
; - call [rip + rel] (global function pointer)
; - jmp [reg + offset] (non-indexed memory tail jump)
; - jmp [rip + rel] (RIP-relative tail jump)
; - jmp reg (register jump table, stays uncached)
; - jmp [base + idx*8] (indexed SIB jump table, stays uncached)
; - nested indirect calls (call-return stack balance on arm, hit and miss)
; - CF/ZF preservation across arm, hit and miss

mov rsp, 0xe0004000
mov r15, 0xe0001000

; Populate target tables in scratch memory at r15:
;   [r15 + 0x00]: fn_a
;   [r15 + 0x08]: fn_b
;   [r15 + 0x10]: fn_c
;   [r15 + 0x18]: fn_flags
;   [r15 + 0x20]: jt0 .. jt3 (4 jump table entries)
lea rax, [rel fn_a]
mov [r15 + 0x00], rax
lea rax, [rel fn_b]
mov [r15 + 0x08], rax
lea rax, [rel fn_c]
mov [r15 + 0x10], rax
lea rax, [rel fn_flags]
mov [r15 + 0x18], rax

lea rax, [rel jt0]
mov [r15 + 0x20], rax
lea rax, [rel jt1]
mov [r15 + 0x28], rax
lea rax, [rel jt2]
mov [r15 + 0x30], rax
lea rax, [rel jt3]
mov [r15 + 0x38], rax

; 1. Monomorphic + polymorphic call reg (100 rounds)
xor r12, r12
.loop_call_reg:
  mov rcx, r12
  mov rax, [r15 + 0x00] ; fn_a: returns rcx + 0x100
  call .site_call_reg
  lea rdx, [r12 + 0x100]
  cmp rax, rdx
  jne .fail_1

  mov rcx, r12
  mov rax, [r15 + 0x08] ; fn_b: returns rcx + 0x200
  call .site_call_reg
  lea rdx, [r12 + 0x200]
  cmp rax, rdx
  jne .fail_1

  mov rcx, r12
  mov rax, [r15 + 0x10] ; fn_c: returns rcx + 0x300
  call .site_call_reg
  lea rdx, [r12 + 0x300]
  cmp rax, rdx
  jne .fail_1

  inc r12
  cmp r12, 100
  jb .loop_call_reg

; 2. Virtual call [reg + offset]
xor r12, r12
.loop_call_mem:
  mov rcx, r12
  lea rbx, [r15 + 0x00]
  call .site_call_mem   ; calls [rbx + 0] = fn_a
  lea rdx, [r12 + 0x100]
  cmp rax, rdx
  jne .fail_2

  mov rcx, r12
  lea rbx, [r15 + 0x08]
  call .site_call_mem   ; calls [rbx + 0] = fn_b (miss)
  lea rdx, [r12 + 0x200]
  cmp rax, rdx
  jne .fail_2

  inc r12
  cmp r12, 100
  jb .loop_call_mem

; 3. Non-indexed memory indirect jump [reg + offset]
xor r12, r12
.loop_jmp_mem:
  mov rcx, r12
  lea rbx, [r15 + 0x00]
  call .site_jmp_mem    ; jmp [rbx + 0] -> fn_a
  lea rdx, [r12 + 0x100]
  cmp rax, rdx
  jne .fail_3

  mov rcx, r12
  lea rbx, [r15 + 0x08]
  call .site_jmp_mem    ; jmp [rbx + 0] -> fn_b (miss)
  lea rdx, [r12 + 0x200]
  cmp rax, rdx
  jne .fail_3

  inc r12
  cmp r12, 100
  jb .loop_jmp_mem

; 4. Register jump table (jmp reg) and indexed SIB jump table (jmp [base + idx*8])
xor r12, r12
.loop_jt:
  mov rcx, r12
  and rcx, 3
  mov rax, [r15 + 0x20 + rcx*8]
  call .site_jmp_reg
  lea rdx, [rcx + 0x400]
  cmp rax, rdx
  jne .fail_4

  mov rcx, r12
  and rcx, 3
  call .site_jmp_sib
  lea rdx, [rcx + 0x400]
  cmp rax, rdx
  jne .fail_4

  inc r12
  cmp r12, 100
  jb .loop_jt

; 5. Nested indirect calls (tests call-return stack balance on arm, hit and miss)
xor r12, r12
.loop_nested:
  mov rcx, r12
  lea rax, [rel fn_nested]
  mov rdx, [r15 + 0x00] ; inner = fn_a
  call .site_nested_outer
  lea rbx, [r12 + 0x100 + 0x50]
  cmp rax, rbx
  jne .fail_5

  mov rcx, r12
  lea rax, [rel fn_nested]
  mov rdx, [r15 + 0x08] ; inner = fn_b (miss)
  call .site_nested_outer
  lea rbx, [r12 + 0x200 + 0x50]
  cmp rax, rbx
  jne .fail_5

  inc r12
  cmp r12, 50
  jb .loop_nested

; 6. Arithmetic flag preservation across indirect memory jump arm, hit and miss (CF/ZF).
;    Uses jmp rather than call because TestHarnessRunner enables FEX_ABIFLAGS=both in asm-cuts,
;    which intentionally leaves arithmetic flags undefined across calls and returns.
xor r12, r12
.loop_flags:
  lea rbx, [r15 + 0x18] ; [rbx+0] = fn_flags
  call .site_jmp_flags_cf1_zf1
  cmp rax, 3
  jne .fail_6

  lea rbx, [r15 + 0x18]
  call .site_jmp_flags_cf0_zf1
  cmp rax, 1
  jne .fail_6

  ; Miss to fn_flags_alt through the same armed site
  lea rax, [rel fn_flags_alt]
  mov [r15 + 0x40], rax
  lea rbx, [r15 + 0x40]
  call .site_jmp_flags_cf1_zf0
  cmp rax, 0x12
  jne .fail_6

  inc r12
  cmp r12, 20
  jb .loop_flags

xor rax, rax
hlt

.fail_1:
mov rax, 1
hlt
.fail_2:
mov rax, 2
hlt
.fail_3:
mov rax, 3
hlt
.fail_4:
mov rax, 4
hlt
.fail_5:
mov rax, 5
hlt
.fail_6:
mov rax, 6
hlt

; --- Shared indirect sites ---
.site_call_reg:
  call rax
  ret

.site_call_mem:
  call qword [rbx + 0]
  ret

.site_jmp_mem:
  jmp qword [rbx + 0]

.site_jmp_reg:
  jmp rax

.site_jmp_sib:
  jmp qword [r15 + 0x20 + rcx*8]

.site_nested_outer:
  call rax
  ret

.site_jmp_flags_cf1_zf1:
  xor eax, eax          ; ZF=1
  stc                   ; CF=1
  jmp .site_jmp_flags

.site_jmp_flags_cf0_zf1:
  xor eax, eax          ; ZF=1
  clc                   ; CF=0
  jmp .site_jmp_flags

.site_jmp_flags_cf1_zf0:
  mov eax, 1
  test eax, eax         ; ZF=0
  stc                   ; CF=1
.site_jmp_flags:
  jmp qword [rbx + 0]

; --- Callees ---
fn_a:
  lea rax, [rcx + 0x100]
  ret

fn_b:
  lea rax, [rcx + 0x200]
  ret

fn_c:
  lea rax, [rcx + 0x300]
  ret

fn_nested:
  call rdx
  add rax, 0x50
  ret

fn_flags:
  setc al
  setz dl
  movzx eax, al
  movzx edx, dl
  shl eax, 1
  or eax, edx
  ret

fn_flags_alt:
  setc al
  setz dl
  movzx eax, al
  movzx edx, dl
  shl eax, 1
  or eax, edx
  or eax, 0x10
  ret

jt0:
  mov rax, 0x400
  ret
jt1:
  mov rax, 0x401
  ret
jt2:
  mov rax, 0x402
  ret
jt3:
  mov rax, 0x403
  ret
