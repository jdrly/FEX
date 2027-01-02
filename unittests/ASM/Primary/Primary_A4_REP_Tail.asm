%ifdef CONFIG
{
  "RegData": {
    "RAX": "0x0"
  }
}
%endif

; jdrly/gw2-on-mac#393: test forward and backward rep movsb across every
; distance delta in -64..+64 and every count in 0..130, checking every byte
; (including guard bytes) against a byte-by-byte reference loop and verifying
; final rdi, rsi and rcx.
;
; Memory layout at r15 = 0xe0000000:
;   [r15 + 0x000 .. 0x1ff]: actual buffer (512 bytes)
;   [r15 + 0x200 .. 0x3ff]: expected buffer (512 bytes)
;   [r15 + 0x400 .. 0x5ff]: initial pattern (512 bytes)
;
; src_off = 256, dst_off = 256 + delta (192..320), count = 0..130.
; Touched offsets lie in [63..449]; active check window is [48..464) (416 bytes,
; 26 16-byte chunks) with >= 14 guard bytes on each side.

mov r15, 0xe0000000

; Fill buf_init[0..511] with a non-repeating pattern: (i * 37 + 13) ^ (i >> 3)
xor rcx, rcx
.init_pattern:
  mov rax, rcx
  imul eax, eax, 37
  add eax, 13
  mov rdx, rcx
  shr rdx, 3
  xor eax, edx
  mov [r15 + 0x400 + rcx], al
  inc rcx
  cmp rcx, 512
  jb .init_pattern

; r12 = direction (+1 forward, then -1 backward)
mov r12, 1
.dir_loop:
  ; r13 = delta (-64 .. +64)
  mov r13, -64
.delta_loop:
    ; r14 = count (0 .. 130)
    xor r14, r14
.count_loop:
      ; Copy [48..464) from buf_init into buf_actual and buf_expect (26 * 16B)
      mov rcx, 48
.reset_loop:
      movdqa xmm0, [r15 + 0x400 + rcx]
      movdqa [r15 + rcx], xmm0
      movdqa [r15 + 0x200 + rcx], xmm0
      add rcx, 16
      cmp rcx, 464
      jb .reset_loop

      ; Reference byte-by-byte copy on buf_expect
      test r14, r14
      jz .ref_done
      lea r10, [r15 + 0x200 + 256]        ; ref src
      lea r11, [r15 + 0x200 + 256 + r13]  ; ref dst
      mov rcx, r14
.ref_loop:
      mov al, [r10]
      mov [r11], al
      add r10, r12
      add r11, r12
      dec rcx
      jnz .ref_loop
.ref_done:

      ; Run rep movsb on buf_actual
      lea rsi, [r15 + 256]
      lea rdi, [r15 + 256 + r13]
      mov rcx, r14
      cmp r12, 1
      je .do_fwd
      std
      jmp .do_movsb
.do_fwd:
      cld
.do_movsb:
      rep movsb
      cld

      ; Check rcx == 0
      test rcx, rcx
      jnz .fail_rcx

      ; Compute signed byte delta = r12 * r14 in rbx
      mov rbx, r14
      cmp r12, 1
      je .pos_step
      neg rbx
.pos_step:
      ; Check rsi == r15 + 256 + rbx
      lea rax, [r15 + 256 + rbx]
      cmp rsi, rax
      jne .fail_rsi

      ; Check rdi == r15 + 256 + r13 + rbx
      lea rax, [r15 + 256 + r13]
      add rax, rbx
      cmp rdi, rax
      jne .fail_rdi

      ; Compare buf_actual[48..464) vs buf_expect[48..464) using 16B SSE2
      mov rcx, 48
.cmp_loop:
      movdqa xmm0, [r15 + rcx]
      pcmpeqb xmm0, [r15 + 0x200 + rcx]
      pmovmskb eax, xmm0
      cmp eax, 0xffff
      jne .fail_mem
      add rcx, 16
      cmp rcx, 464
      jb .cmp_loop

      inc r14
      cmp r14, 130
      jle .count_loop

    inc r13
    cmp r13, 64
    jle .delta_loop

  cmp r12, 1
  jne .all_done
  mov r12, -1
  jmp .dir_loop

.all_done:
xor rax, rax
hlt

.fail_rcx:
mov rax, 1
jmp .fail_pack
.fail_rsi:
mov rax, 2
jmp .fail_pack
.fail_rdi:
mov rax, 3
jmp .fail_pack
.fail_mem:
mov rax, 4
.fail_pack:
; Pack diagnostic: (err << 24) | ((delta + 64) << 16) | (count << 8) | (dir & 0xff)
shl rax, 24
lea rdx, [r13 + 64]
shl rdx, 16
or rax, rdx
mov rdx, r14
shl rdx, 8
or rax, rdx
mov rdx, r12
and rdx, 0xff
or rax, rdx
hlt
