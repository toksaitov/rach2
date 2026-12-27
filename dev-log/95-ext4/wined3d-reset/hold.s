# hold.s: patches GE-Proton11-12's wined3d.dll to time, or hold open, the gap
# between the two stores of device_context_add at a device reset. It was put in
# the zero bytes behind .text, at 0x1800e6a80, with as --defsym hold=CYCLES and
# ld -Ttext, and three jumps lead to it: from 0x18001c9c0 to _start, from
# 0x18001c97b to entry and from 0x18001c634 to writer. They come back at
# 0x18001c9c7 (back), 0x18001c987 (eback) and 0x18001c645 (wback). `last` is a
# word behind .data, at 0x1800e7f00, `channel` is __wine_dbch_d3d at 0x1800e70b0
# and `dbglog` is wine_dbg_log at 0x180066530. gap.txt has what it printed. For
# the times alone the loop at 4 was left out, and for the deaths on Debian the
# jump to _start.

# The reader of device_invalidate_state: a list that is null while the count
# is not is waited for, at most 2e9 cycles, and reported by wine_dbg_log.
	.text
	.globl _start
_start:
	mov 0x25c0(%rbx), %rdx
	test %rdx, %rdx
	je 1f
	jmp back
1:	push %rax
	push %rcx
	push %rsi
	push %rdi
	push %rbp
	mov %rsp, %rbp
	push %r8
	rdtsc
	shl $32, %rdx
	or %rdx, %rax
	mov %rax, %rsi
2:	pause
	mov 0x25c0(%rbx), %rdi
	rdtsc
	shl $32, %rdx
	or %rdx, %rax
	sub %rsi, %rax
	test %rdi, %rdi
	jne 3f
	cmp $2000000000, %rax
	jb 2b
3:	sub $0x48, %rsp
	and $-16, %rsp
	mov %rax, 0x20(%rsp)
	mov %rdi, 0x28(%rsp)
	mov 0x25c8(%rbx), %eax
	mov %rax, 0x30(%rsp)
	lea fmt(%rip), %r9
	lea func(%rip), %r8
	lea channel(%rip), %rdx
	mov $1, %ecx
	call dbglog
	mov %rdi, %rdx
	mov -8(%rbp), %r8
	mov %rbp, %rsp
	pop %rbp
	pop %rdi
	pop %rsi
	pop %rcx
	pop %rax
	jmp back
# The writer, device_context_add: the cycles from before the count's store
# until both stores are seen by all, and how long before it the reader ran.
	.globl writer
writer:	mov %rax, %r8
	mov %rdx, %r9
	mov %rcx, %r11
	lfence
	rdtsc
	shl $32, %rdx
	or %rdx, %rax
	mov %rax, %r10
	mov %r11d, 0x25c8(%rbx)
4:	pause
	rdtsc
	shl $32, %rdx
	or %rdx, %rax
	sub %r10, %rax
	cmp $hold, %rax
	jb 4b
	mov %rsi, (%r8,%r9,8)
	mov %r8, 0x25c0(%rbx)
	mfence
	lfence
	rdtsc
	shl $32, %rdx
	or %rdx, %rax
	push %rbp
	mov %rsp, %rbp
	sub $0x48, %rsp
	and $-16, %rsp
	mov %rax, %rcx
	sub %r10, %rcx
	mov %rcx, 0x20(%rsp)
	mov last(%rip), %rcx
	sub %r10, %rcx
	mov %rcx, 0x28(%rsp)
	mov %r11, 0x30(%rsp)
	lea wfmt(%rip), %r9
	lea wfunc(%rip), %r8
	lea channel(%rip), %rdx
	mov $1, %ecx
	call dbglog
	mov %rbp, %rsp
	pop %rbp
	jmp wback
# The reader's entry: the time of its last call.
	.globl entry
entry:	rdtsc
	shl $32, %rdx
	or %rdx, %rax
	mov %rax, last(%rip)
	lea -0x17d(%rdi), %edx
	mov 0x25c8(%rbx), %eax
	jmp eback
wfunc:	.asciz "device_context_add"
wfmt:	.asciz "@add window %I64u reader %I64d count %u\n"
func:	.asciz "device_invalidate_state"
fmt:	.asciz "@null for %I64u cycles, then %p, count %u\n"
