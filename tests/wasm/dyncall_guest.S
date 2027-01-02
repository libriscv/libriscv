# Dyncalls in loops: inline with counts, and through a stub as compilers call them.
#define INLINE(idx, in, out, fp) .word ((idx) << 20 | (0x18 | (fp) << 2 | (out)) << 15 | 7 << 12 | (0x10 | (in)) << 7 | 0x5b)
.option norelax
.text
.globl _start
_start:
	li a0, 0
	.insn i 0x73, 0, x0, x0, 0x7ff

# a0 = rounds. Returns a mix of registers that live across the calls.
.macro WORK name, call
.globl \name
.type \name, @function
\name:
	addi sp, sp, -64
	sd ra, 0(sp)
	sd s0, 8(sp)
	sd s1, 16(sp)
	fsd fs0, 24(sp)
	mv s0, a0
	li s1, 0
	li t3, 11
	fmv.d.x fs0, zero
	fmv.d.x fa0, zero
	li a0, 0
1:	addi t3, t3, 3
	sd t3, 40(sp)
	li a1, 2
	\call
	add s1, s1, a0
	fadd.d fs0, fs0, fa0
	ld t4, 40(sp)
	xor s1, s1, t4
	add s1, s1, t3
	addi s0, s0, -1
	bnez s0, 1b
	fmv.x.d a1, fs0
	add a0, s1, a1
	ld ra, 0(sp)
	ld s0, 8(sp)
	ld s1, 16(sp)
	fld fs0, 24(sp)
	addi sp, sp, 64
	ret
.endm
.macro CALL_INLINE
	INLINE(7, 2, 1, 1)
.endm
.macro CALL_INTEGER
	INLINE(6, 2, 1, 0)
.endm
.macro CALL_STUB
	jal ra, stub
.endm
.macro CALL_FALLBACK
	INLINE(950, 2, 1, 1)
.endm
WORK work_inline, CALL_INLINE
WORK work_integer, CALL_INTEGER
WORK work_stub, CALL_STUB
WORK work_fallback, CALL_FALLBACK

.globl stub
.type stub, @function
stub:
	.insn i 0b1011011, 0, x0, x0, 7
	ret

.globl callback
.type callback, @function
callback:
	addi sp, sp, -32
	li t1, -1
	sd t1, 8(sp)
	li t3, -1
	li a0, -1
	li a1, -1
	li s0, -1
	fmv.d.x fa0, t1
	addi sp, sp, 32
	ret
