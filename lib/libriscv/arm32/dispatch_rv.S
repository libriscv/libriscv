// RV32 and RV64 dispatch for libriscv, 32-bit ARM (AAPCS, ELF, ARM state).
//
// The ARMv7 counterpart of arm64/dispatch_rv.S: the same decoder entries, the
// same dispatch table filled in by C++ (amd64/asm_dispatch.cpp), the same
// context, exit codes and calls into C++ (asm_dispatch_glue.hpp). Assemble once
// per register width and mode, through the C preprocessor:
//   cc -c -x assembler-with-cpp -DXLEN=32|64 -DCOUNTING=0|1 -DCOMPRESSED=0|1
//      -DARENA_BITS=0|N
// COUNTING=0 is CPU::simulate_inaccurate (symbols prefixed rv32asm_/rv64asm_),
// COUNTING=1 counts instructions like cpu_dispatch.cpp (rv32asmc_/rv64asmc_).
// See dispatch_rv.nasm for the decoder entry layouts and the semantics, which
// this file follows exactly. RV64 is described under "RV64" below.
//
// Requires ARMv7-A and VFPv3 (the armeabi-v7a baseline). The handlers that use
// SDIV/UDIV (ARMv7VE, every ARMv8 core in AArch32) and VFMA (VFPv4) are only
// put in the table by C++ when the CPU has them (AT_HWCAP).
//
// Differences from AArch64, besides the narrower register file:
//  - Every handler is ARM state, and is entered with an indirect call
//    (LDR LR, [table, bytecode, LSL #2]; BLX LR) that never returns: in
//    AArch32 the Cortex-A55 predicts BLX, but not LDR PC or BX, and the
//    difference is ~30% of the run time there. See JUMP_TABLE.
//  - Straight-line handlers load the next bytecode and operands (PRE) as soon
//    as they have taken their own operands, and do their work after that
//    (software pipelining), which hides the load latency on in-order cores
//    (Cortex-A53/A55). The first entry of a block is loaded whole with LDRD.
//  - Each handler exists in NCOPIES copies, one per dispatch table, so that
//    the A75's indirect predictor depends less on where the handlers are.
//  - Register indices are < 32, so when byte 6 of the operands is a register
//    index, bits 22 and 23 are zero, and r1 LSR #22 is 4 x the register index
//    in byte 7: REG(byte 7) is one LDR or STR with a shifted register offset.
//  - The 64-bit instruction counter does not fit in a register. COUNTING keeps
//    a 32-bit count of the instructions that are left, see "Counting" below.
//  - Decoder entries are 2x (or 4x) the size of the code, so pc << PC2DEC
//    can overflow 32 bits. Every pc <-> decoder conversion is therefore made
//    relative to the beginning of the execute segment.
//  - VLDR/VSTR fault on unaligned addresses, so FP loads and stores of guest
//    memory are integer loads and stores (a bit copy either way).
//  - Shifts by a register use its low byte, not the low 5 bits as RISC-V does.

#ifndef XLEN
#define XLEN 32
#endif
#ifndef COMPRESSED
#define COMPRESSED 0
#endif
#ifndef COUNTING
#define COUNTING 0
#endif
#ifndef ARENA_BITS
#define ARENA_BITS 0
#endif
#if XLEN != 32 && XLEN != 64
#error "XLEN must be 32 or 64"
#endif
#if ARENA_BITS != 0 && (ARENA_BITS < 12 || ARENA_BITS > 31)
#error "ARENA_BITS must be 0 or 12..31 on a 32-bit host"
#endif

#define CAT_(a, b) a##b
#define CAT(a, b) CAT_(a, b)
#if COUNTING
#define PFX CAT(CAT(rv, XLEN), asmc_)
#else
#define PFX CAT(CAT(rv, XLEN), asm_)
#endif
#define SYM(name) CAT(PFX, name)

#if XLEN == 64
#define FPOFF 272   // offsetof(Registers<8>, m_regfl)
#else
#define FPOFF 136   // offsetof(Registers<4>, m_regfl)
#endif

#if COMPRESSED
#define SHIFT 1
#else
#define SHIFT 2
#endif
// One decoder entry (8 bytes) per 2^SHIFT bytes of code
#define I4      (8 * (4 >> SHIFT))  // decoder bytes for a 4-byte instruction
#define I2      8                   // decoder bytes for a 2-byte instruction
#define PC2DEC  (3 - SHIFT)         // decoder offset = pc << PC2DEC

// Pinned state, all in callee-saved registers, so that it survives calls
// into C++ without saving anything:
//   r4  decoder entry pointer (current instruction)
//   r5  register file: x0..x31 (XLEN/8 bytes each), then pc, fcsr, f0..f31
//   r6  NCOPIES == 1: decoder entry of the first instruction of the segment
//       NCOPIES >= 2: the dispatch table of color 1 (r8 + 1024)
//   r7  flat arena base
//   r8  dispatch tables (NCOPIES x 256 x 4-byte absolute addresses)
//   r9  arena read boundary   (addr - 0x1000 < r9 is readable)
//   r10 initial rodata end
//   r11 arena write boundary  (addr - r10 < r11 is writable)
//       With ARENA_BITS there are no boundaries, and r9..r11 are unused.
//   r12 !COUNTING: execute segment begin. COUNTING: instructions left.
//       r12 is caller-saved, so it is reloaded after every call into C++.
// Every handler is entered with the operands (bytes 4..7) of the decoder
// entry at r4 in r1, ROPS below. When it was entered through DISPATCH or
// DISPATCH_BLOCK, r0 also has bytes 0..3 (bytecode, handler, idxend or
// idxend + icount); after PRE it does not.
// Scratch: r0..r3, lr (the bytecode in the dispatch), s0..s3/d0..d3.
#define RENT   r4
#define RREGS  r5
// Handler copies: see handler replication below
#ifndef NCOPIES
#define NCOPIES 2
#endif
#if NCOPIES >= 2
// The table of color 1 (RTAB + 256 entries): the decoder entry of the
// segment begin moves to the frame (F_DECB)
#define RTAB1  r6
#else
#define RDECB  r6
#endif
#define RARENA r7
#define RTAB   r8
#define RRB    r9
#define RROD   r10
#define RWB    r11
#if COUNTING
#define RLEFT  r12
#else
#define RBEGIN r12
#endif
#define ROPS   r1

// Stack frame: r4..r11 and lr pushed (36 bytes), then the locals below,
// for a total of 72 bytes: sp stays 8-byte aligned at calls.
#define F_CTX     0    // AsmDispatchContext*
#define F_BEGIN   4    // execute segment begin
#define F_LENGTH  8    // execute segment length
#define F_LIMIT   12   // COUNTING: instructions left when F_BASE was taken
#define F_BASE    16   // COUNTING: the 64-bit counter at that point
#define F_RET     24   // return address of call_common
#define F_DECB    28   // NCOPIES >= 2: the decoder entry of the segment begin
#define F_BEGINHI 32   // RV64: the high word of the execute segment begin
#define LOCALS    36

// Must match AsmDispatchContext (asm_dispatch_glue.hpp) with 4-byte
// pointers and 8-byte aligned uint64_t members (static_assert in C++)
#define CTX_REGS     0
#define CTX_DECODER  4
#define CTX_BEGIN    8
#define CTX_LENGTH   16
#define CTX_ARENA    24
#define CTX_RBOUND   32
#define CTX_RODATA   40
#define CTX_WBOUND   48
#define CTX_TABLE    56
#define CTX_PC       64
#define CTX_CPU      72
#define CTX_COUNTER  80
#define CTX_MAX      88
#define CTX_ENTER_COUNT 96

#define EXIT_STOP      0
#define EXIT_REENTER   1
#define EXIT_JUMP      2
#define EXIT_EXCEPTION 3
#define CALL_NEXT      4
#define CALL_GOTO      5
#define EXIT_OVERFLOW  6

#define KIND_FUNCTION   0
#define KIND_C_FUNCTION 1
#define KIND_SYSCALL    2
#define KIND_DYNCALL    3
#define KIND_SYSTEM     4
#define KIND_FUNCBLOCK  5
#define KIND_STEP       6
#define KIND_INVALID    7
#define KIND_TRANSLATOR 8
#define KIND_ASMJIT     9
#define KIND_LIVEPATCH  10
#define KIND_C_STEP     11

#define RWREAD_BEGIN 0x1000

// Counting. The counter is 64 bits, which on this host would take two
// registers and an add-with-carry per block. Instead r12 (RLEFT) counts down
// the instructions that are left: at every sync with C++ (entry, and after
// every call) F_BASE = ctx->counter and F_LIMIT = RLEFT = min(max - counter,
// LIMIT_MAX), or 0 when the counter has already reached the max. The counter
// is then F_BASE + F_LIMIT - RLEFT, and counter >= max is RLEFT <= 0, except
// when F_LIMIT was clamped: exit_overflow compares the real 64-bit values,
// and simply re-enters when there are instructions left. LIMIT_MAX leaves
// room for RLEFT to go negative by a lot of straight-line code before the
// next check.
#define LIMIT_MAX 0x40000000

	.syntax unified
	.arm
	.arch armv7-a
	.arch_extension idiv
	.fpu vfpv4

// -== Operand fields of the current entry, from r1 (ROPS) ==-
.macro F_B4 r            // byte 4
	uxtb \r, ROPS
.endm
.macro F_B5 r            // byte 5
	ubfx \r, ROPS, #8, #8
.endm
.macro F_B6 r            // byte 6
	ubfx \r, ROPS, #16, #8
.endm
.macro F_B7 r            // byte 7
	lsr \r, ROPS, #24
.endm
.macro F_S4 r            // signed 16 bits at 4
	sxth \r, ROPS
.endm
.macro F_U4 r            // unsigned 16 bits at 4
	uxth \r, ROPS
.endm
.macro F_S6 r            // signed 16 bits at 6
	asr \r, ROPS, #16
.endm

// Guest integer register: \r = / from REG(\idx), \idx a register
.macro LDREG r, idx
	ldr \r, [RREGS, \idx, lsl #2]
.endm
.macro STREG r, idx
	str \r, [RREGS, \idx, lsl #2]
.endm
// REG(byte 7), only where byte 6 is a register index (see above)
.macro LDREG7 r
	ldr \r, [RREGS, ROPS, lsr #22]
.endm
.macro STREG7 r
	str \r, [RREGS, ROPS, lsr #22]
.endm
// \dst = address of FREG(\idx) - FPOFF
.macro FREG_ADDR dst, idx
	add \dst, RREGS, \idx, lsl #3
.endm
// \dst = address of FREG(byte 7) - FPOFF, where byte 6 is a register index
.macro FREG7_ADDR dst
	add \dst, RREGS, ROPS, lsr #21
.endm

// CSDB: consumption of speculative data barrier (a hint on older cores)
.macro CSDB
	.inst 0xe320f014
.endm

// -== Dispatch ==-

// Handler replication. Every handler is emitted NCOPIES times, and each
// copy dispatches through one of NCOPIES tables (its color, CUR_COLOR, set by
// HANDLER). C++ fills table[color * 256 + bytecode] with copy `color` of the
// handler for that bytecode, so the copy that runs a guest instruction is
// selected by the handler that ran before it. The color is the class of the
// handler (CLS_* below): control flow, ALU, or memory and everything else.
// See handler replication in amd64/dispatch_rv.nasm for the reasoning.
// On the Cortex-A75 the indirect predictor is very sensitive to the
// addresses of the dispatch branches: replication gives every dispatch site
// fewer successors to predict, which makes it far less dependent on layout.
#if NCOPIES == 1
#define COPY_LIST 0
#elif NCOPIES == 2
#define COPY_LIST 0,1
#elif NCOPIES == 3
#define COPY_LIST 0,1,2
#else
#error "NCOPIES must be 1..3"
#endif
	.set CUR_COLOR, 0

// Jump to the handler for the bytecode in lr, with an indirect CALL that
// never returns. The Cortex-A55 (in AArch32) predicts BLX, but not LDR PC,
// MOV PC or BX: an indirect jump costs it a full redirect (~12 cycles) even
// when its target never changes, and an indirect call ~5. The A75 predicts
// all of them equally well. The return addresses BLX pushes are never popped:
// the return stack is circular, and nothing in here returns through it.
.macro JUMP_TABLE bc
#if NCOPIES >= 2
	.if CUR_COLOR == 1
	ldr lr, [RTAB1, \bc, lsl #2]
	.else
	.if CUR_COLOR
	add \bc, \bc, #(CUR_COLOR * 256)
	.endif
	ldr lr, [RTAB, \bc, lsl #2]
	.endif
#else
	ldr lr, [RTAB, \bc, lsl #2]
#endif
	blx lr
.endm
// Jump to the handler of the entry in r0:r1 (r0 = bytes 0..3)
.macro GO_TABLE
	uxtb lr, r0
	JUMP_TABLE lr
.endm
// The straight-line continuation of a handler, after PRE: the bytecode of
// the entry at r4 is in lr and its operands in r1 (r0 is not loaded).
// Redefined for fused pairs (see FUSED).
.macro GO
	JUMP_TABLE lr
.endm
// Advance the decoder pointer by \n bytes and load the entry there. The
// bytecode is loaded on its own so that the jump depends on a load only:
// in-order cores need an address operand earlier than an ALU operand.
// Straight-line handlers do this as soon as they have taken their operands
// from r1, before using the values they loaded (software pipelining), which
// hides the load latencies on in-order cores (A53/A55). After PRE, r1 and
// lr belong to the next entry.
.macro PRE n
	ldrb lr, [RENT, #\n]!
	ldr r1, [RENT, #4]
.endm
.macro PRE_INSTR
	PRE I4
.endm
.macro PRE_C_INSTR
	PRE I2
.endm
.macro NEXT_INSTR
	PRE I4
	GO
.endm
.macro NEXT_C_INSTR
	PRE I2
	GO
.endm
.macro DISPATCH
	ldrd r0, r1, [RENT]
	GO_TABLE
.endm

// COUNTING: count the block whose entry is in r0 (r4 points at it)
.macro COUNT_BLOCK
#if COUNTING && COMPRESSED
	sub RLEFT, RLEFT, r0, lsr #24   // icount: the instructions to the block end
#elif COUNTING
	sub RLEFT, RLEFT, r0, lsr #16   // idxend: the instructions after this one
	sub RLEFT, RLEFT, #1
#endif
.endm
// Dispatch the decoder entry at r4, which begins a block. COUNTING: count it.
.macro DISPATCH_BLOCK
	ldrd r0, r1, [RENT]
	COUNT_BLOCK
	GO_TABLE
.endm
// Advance by \n bytes to the next block (no overflow check)
.macro NEXT_BLOCK n
	ldrd r0, r1, [RENT, #\n]!
	COUNT_BLOCK
	GO_TABLE
.endm
.macro NEXT_BLOCK_INSTR
	NEXT_BLOCK I4
.endm
.macro NEXT_BLOCK_C_INSTR
	NEXT_BLOCK I2
.endm

// COUNTING: leave the dispatch when the counter has reached the max, at the
// pc of the decoder entry in r4 (_RBX) or at the guest address in r0 (_EAX)
.macro CHECK_OVERFLOW_RBX
#if COUNTING
	cmp RLEFT, #0
	ble exit_overflow_rbx
#endif
.endm
.macro CHECK_OVERFLOW_EAX
#if COUNTING
	cmp RLEFT, #0
	ble exit_overflow
#endif
.endm

// The high word of a 64-bit guest address (pc, jump target) in r0. RV32 has
// none, and only uses it as a scratch register.
#if XLEN == 64
#define PC_HI r3
#else
#define PC_HI r2
#endif
// \dst = the pc of the current instruction (\tmp is clobbered, != \dst).
// RV64: \dst:\tmp = the 64-bit pc (low word, high word).
.macro RECONSTRUCT_PC dst, tmp
#ifdef RDECB
	sub \tmp, RENT, RDECB
#else
	ldr \tmp, [sp, #F_DECB]
	sub \tmp, RENT, \tmp
#endif
#if XLEN == 64
#if COUNTING
	ldr \dst, [sp, #F_BEGIN]
	adds \dst, \dst, \tmp, lsr #PC2DEC
#else
	adds \dst, RBEGIN, \tmp, lsr #PC2DEC
#endif
	ldr \tmp, [sp, #F_BEGINHI]
	adc \tmp, \tmp, #0
#elif COUNTING
	ldr \dst, [sp, #F_BEGIN]
	add \dst, \dst, \tmp, lsr #PC2DEC
#else
	add \dst, RBEGIN, \tmp, lsr #PC2DEC
#endif
.endm

// Branch by the signed 16-bit byte offset in the operands.
// \check = 1: the branch may go backwards, so check the counter first
.macro TAKE_BRANCH check
	lsl r0, ROPS, #16
	add RENT, RENT, r0, asr #(16 - PC2DEC)
.if \check
	CHECK_OVERFLOW_RBX
.endif
	DISPATCH_BLOCK
.endm

// Jump to the guest address in r0 (RV64: r0:r3): within the segment it is
// just a new decoder pointer, otherwise C++ has to find the segment.
// Spectre v1: the guest controls every bit of r0, so on a mispredicted bhs
// r4 would point at arbitrary host memory, and the predicted handler would
// take its operands from there. The movhs clamps the offset to the segment
// begin; it never executes architecturally (C=0 here), and CSDB stops the
// condition from being predicted.
.macro JUMP_TO_EAX
	CHECK_OVERFLOW_EAX
#if XLEN == 64
	// The 64-bit offset from the segment begin: inside the segment when its
	// high word is 0 and its low word is below the length. When the high
	// word is not 0, cmp leaves C=1 (hs) and cmpeq does not execute.
	ldr lr, [sp, #F_BEGINHI]
#if COUNTING
	ldr r2, [sp, #F_BEGIN]
	subs r2, r0, r2
#else
	subs r2, r0, RBEGIN
#endif
	sbc lr, r3, lr
	ldr r1, [sp, #F_LENGTH]
	cmp lr, #0
	cmpeq r2, r1
#else
	ldr r3, [sp, #F_LENGTH]
#if COUNTING
	ldr r2, [sp, #F_BEGIN]
	sub r2, r0, r2
#else
	sub r2, r0, RBEGIN
#endif
	cmp r2, r3
#endif
	bhs exit_jump
	movhs r2, #0
	CSDB
#ifdef RDECB
	add RENT, RDECB, r2, lsl #PC2DEC
#else
	ldr r1, [sp, #F_DECB]
	add RENT, r1, r2, lsl #PC2DEC
#endif
	DISPATCH_BLOCK
.endm

// Load the arena boundaries from the context in \ctx
.macro LOAD_ARENA_BOUNDS ctx
#if ARENA_BITS == 0
	ldr RRB,  [\ctx, #CTX_RBOUND]
	ldr RROD, [\ctx, #CTX_RODATA]
	ldr RWB,  [\ctx, #CTX_WBOUND]
#endif
.endm

// COUNTING: take a new base from ctx->counter and ctx->max_counter, and
// set RLEFT. \ctx = r1. Clobbers r2, r3, lr. Keeps r0 and r1.
.macro SYNC_IN
#if COUNTING
	ldrd r2, r3, [r1, #CTX_COUNTER]
	strd r2, r3, [sp, #F_BASE]
	ldr RLEFT, [r1, #CTX_MAX]
	ldr lr, [r1, #CTX_MAX + 4]
	subs RLEFT, RLEFT, r2   // max - counter, 64 bits
	sbcs lr, lr, r3
	movlo RLEFT, #0         // max < counter: nothing left
	blo 1f
	cmp lr, #0
	movne RLEFT, #LIMIT_MAX
	cmp RLEFT, #LIMIT_MAX
	movhi RLEFT, #LIMIT_MAX
1:	str RLEFT, [sp, #F_LIMIT]
#endif
.endm
// r1 = ctx. COUNTING: ctx->counter = r2:r3 = the current counter.
// Clobbers lr. Keeps r0.
.macro SYNC_OUT
	ldr r1, [sp, #F_CTX]
#if COUNTING
	ldr lr, [sp, #F_LIMIT]
	ldrd r2, r3, [sp, #F_BASE]
	sub lr, lr, RLEFT
	adds r2, r2, lr
	adc r3, r3, #0
	strd r2, r3, [r1, #CTX_COUNTER]
#endif
.endm

// Execute the current decoder entry in C++, see <prefix>call.
// \kind = KIND_*, \next = the macro that continues with the next instruction
.macro CALL_CPP kind, next
	mov r0, #\kind
	bl call_common
	cmp r0, #CALL_NEXT
	bne 1f
	\next
1:	bhi call_goto
	b exit_dispatch         // r0 = exit code, ctx->pc written by C++
.endm

// r0 = guest address \base + imm16 (\base a register), or go to \fallback
// when it is not readable (\write = 0) or writable (\write = 1) in the flat
// arena. Clobbers \tmp, which must not be r0 or \base.
// With an encompassing arena (ARENA_BITS) the address is masked instead, so
// it is always inside the arena: no checks and no fallback. Masking is a data
// dependency, so even a mispredicted branch cannot take a load or store
// outside the arena (Spectre v1 and v1.1).
.macro GUEST_ADDRESS base, tmp, write, fallback
	sxth \tmp, ROPS
	add r0, \base, \tmp
#if ARENA_BITS != 0
	ubfx r0, r0, #0, #ARENA_BITS
#else
.if \write
	sub \tmp, r0, RROD
	cmp \tmp, RWB
.else
	sub \tmp, r0, #RWREAD_BEGIN
	cmp \tmp, RRB
.endif
	bhs \fallback
#endif
.endm

// FasterFloatType: func @4 (bit 0: double), rd @5, rs2 @6, rs1 @7
// Without NaN-boxing a single-precision result only writes the low half.
.macro FP_ARITH op
	F_B6 r2
	F_B5 r3
	FREG7_ADDR r0
	FREG_ADDR r2, r2
	FREG_ADDR r3, r3
	tst ROPS, #1
	bne 1f
	vldr s0, [r0, #FPOFF]
	vldr s1, [r2, #FPOFF]
	\op\().f32 s0, s0, s1
	vstr s0, [r3, #FPOFF]
	NEXT_INSTR
1:	vldr d0, [r0, #FPOFF]
	vldr d1, [r2, #FPOFF]
	\op\().f64 d0, d0, d1
	vstr d0, [r3, #FPOFF]
	NEXT_INSTR
.endm

#if XLEN == 32
// FasterItype: imm16 @4, rs2 (base) @6, rs1 (dst) @7
// \op r3, [RARENA, r0] loads the value. Unaligned integer accesses are
// allowed on ARMv7 (SCTLR.A = 0 in every Linux user space).
.macro LOAD op, pre=PRE_INSTR, fallback=do_fallback
	F_B6 r2
	LDREG r2, r2
	GUEST_ADDRESS r2, r3, 0, \fallback
	F_B7 r2
	\op r3, [RARENA, r0]
	\pre
	STREG r3, r2
	GO
.endm
// FasterItype: imm16 @4, rs2 (value) @6, rs1 (base) @7
.macro STORE op, pre=PRE_INSTR, fallback=do_fallback
	F_B6 r3
	LDREG7 r2
	LDREG r3, r3
	GUEST_ADDRESS r2, lr, 1, \fallback
	\op r3, [RARENA, r0]
	\pre
	GO
.endm
// Floating point, a bit copy through integer registers. \dbl = 0: 4 bytes,
// 1: 8 bytes. Without NaN-boxing: C++ maps FLW only without it, and a
// single-precision load only writes the low half.
.macro FLOAD dbl, next=NEXT_INSTR, fallback=do_fallback
	F_B6 r2
	LDREG r2, r2
	GUEST_ADDRESS r2, r3, 0, \fallback
	add r0, RARENA, r0
	FREG7_ADDR lr
	ldr r2, [r0]
.if \dbl
	ldr r3, [r0, #4]
	strd r2, r3, [lr, #FPOFF]
.else
	str r2, [lr, #FPOFF]
.endif
	\next
.endm
.macro FSTORE dbl, next=NEXT_INSTR, fallback=do_fallback
	F_B6 lr
	LDREG7 r2
	GUEST_ADDRESS r2, r3, 1, \fallback
	add r0, RARENA, r0
	FREG_ADDR lr, lr
.if \dbl
	ldrd r2, r3, [lr, #FPOFF]
	str r2, [r0]
	str r3, [r0, #4]
.else
	ldr r2, [lr, #FPOFF]
	str r2, [r0]
.endif
	\next
.endm

// ITYPE: r2 = REG(src @6), r3 = imm field (\signed: sign-extended),
// r0 = dst @7. The operands are no longer needed after this, so the
// caller can load the next entry (PRE_INSTR) before using the values:
// software pipelining, which in-order cores (A53/A55) need to hide the
// load latencies.
.macro ITYPE signed=1
	F_B6 r2
.if \signed
	F_S4 r3
.else
	F_U4 r3
.endif
	F_B7 r0
	LDREG r2, r2
.endm
// OP: r2 = REG(rs1 @7), r3 = REG(rs2 @6), r0 = rd16 @4 (< 32)
// (Like ITYPE, the operands are no longer needed after this)
.macro OPTYPE
	F_B6 r3
	LDREG7 r2
	F_B4 r0
	LDREG r3, r3
.endm
// REG(rd) = REG(rs1) \op REG(rs2)
.macro OP_ARITH op
	OPTYPE
	PRE_INSTR
	\op r2, r2, r3
	STREG r2, r0
	GO
.endm
// Shifts by REG(rs2) mod 32
.macro OP_SHIFT op
	OPTYPE
	PRE_INSTR
	and r3, r3, #31
	\op r2, r2, r3
	STREG r2, r0
	GO
.endm
// REG(dst) = REG(src) \op imm
.macro IMM_ARITH op, signed=1
	ITYPE \signed
	PRE_INSTR
	\op r2, r2, r3
	STREG r2, r0
	GO
.endm
.macro BRANCH cond, check
	F_B6 r3
	LDREG7 r2
	LDREG r3, r3
	cmp r2, r3
	b\cond 1f
	NEXT_BLOCK_INSTR
1:	TAKE_BRANCH \check
.endm
// RVC: REG(dst @7) = REG(dst) \op REG(src @6)
.macro C_ARITH op
	F_B6 r3
	LDREG7 r2
	LDREG r3, r3
	\op r2, r2, r3
	STREG7 r2
	NEXT_C_INSTR
.endm
// RVC: REG(dst @7) = REG(dst) \op imm16 (@4). Byte 6 is not always set.
.macro C_IMM op, signed=1
	F_B7 r0
.if \signed
	F_S4 r3
.else
	F_U4 r3
.endif
	LDREG r2, r0
	\op r2, r2, r3
	STREG r2, r0
	NEXT_C_INSTR
.endm
#else // XLEN == 64
// -== RV64 ==-
// A guest register is 8 bytes, x0..x31 at RREGS + 8 x index, the low word
// first. A 64-bit value is kept in a register pair, r2:r3 or r0:r1, so that
// LDRD/STRD can move it (they need an even/odd pair and a word-aligned
// address, which the register file always is). Guest memory is accessed with
// LDR/STR, which allow unaligned addresses, LDRD/STRD do not. The pc is 64
// bits (RECONSTRUCT_PC), and so are jump targets (r0:r3, see JUMP_TO_EAX).
// The decoder cache and the arena are host memory, so offsets into them, the
// execute segment length and the arena boundaries are 32 bits.
// There are not enough scratch registers to load the next entry (PRE) before
// most of the work, as RV32 does: a 64-bit result in r2:r3 is written back
// from r0 (WRITEBACK) after PRE, which overlaps at least the store.

// \dst = the address of REG(byte 6), of REG(byte 7) where byte 6 is a
// register index (see LDREG7), of REG(byte 7) where byte 6 can be anything,
// and of REG(byte 4) (< 32)
.macro REG6_ADDR dst
	ubfx \dst, ROPS, #16, #8
	add \dst, RREGS, \dst, lsl #3
.endm
.macro REG7_ADDR dst
	add \dst, RREGS, ROPS, lsr #21
.endm
.macro REG7_ADDR_ANY dst
	lsr \dst, ROPS, #24
	add \dst, RREGS, \dst, lsl #3
.endm
.macro REG4_ADDR dst
	uxtb \dst, ROPS
	add \dst, RREGS, \dst, lsl #3
.endm
// Store r2:r3 in the register at r0, after loading the next entry (\pre)
.macro WRITEBACK pre=PRE_INSTR
	\pre
	strd r2, r3, [r0]
	GO
.endm

// r0 = the guest address r2:r3 + imm16 (its low word, r3 is clobbered), or
// go to \fallback when it is not readable (\write = 0) or writable (\write =
// 1) in the flat arena. Clobbers \tmp. The arena is below 4 GB, so the 64-bit
// check address - begin < boundary is: the high word of the address is 0,
// and the 32-bit check of the low word. With a high word of 0, a low word
// below begin wraps around to at least 2^32 - begin, which is not below the
// boundary (begin + boundary <= the arena size), and any other high word is
// at least 2^32 - begin away. When the high word is not 0, cmp leaves C=1
// (hs) and cmpeq does not execute.
// With an encompassing arena (ARENA_BITS <= 31) only the low word matters.
.macro GUEST_ADDRESS64 tmp, write, fallback
	sxth \tmp, ROPS
#if ARENA_BITS != 0
	add r0, r2, \tmp
	ubfx r0, r0, #0, #ARENA_BITS
#else
	adds r0, r2, \tmp
	adc r3, r3, \tmp, asr #31
.if \write
	sub \tmp, r0, RROD
	cmp r3, #0
	cmpeq \tmp, RWB
.else
	sub \tmp, r0, #RWREAD_BEGIN
	cmp r3, #0
	cmpeq \tmp, RRB
.endif
	bhs \fallback
#endif
.endm

// FasterItype: imm16 @4, rs2 (base) @6, rs1 (dst) @7. \op loads the low
// word, which \ext extends: sign, zero, or dword (an 8-byte load).
.macro LOAD op, ext, pre=PRE_INSTR, fallback=do_fallback
	REG6_ADDR r2
	ldrd r2, r3, [r2]
	GUEST_ADDRESS64 lr, 0, \fallback
.ifc \ext, dword
	add lr, RARENA, r0
	ldr r2, [lr]
	ldr r3, [lr, #4]
.else
	\op r2, [RARENA, r0]
.ifc \ext, sign
	asr r3, r2, #31
.else
	mov r3, #0
.endif
.endif
	REG7_ADDR r0
	WRITEBACK \pre
.endm
// FasterItype: imm16 @4, rs2 (value) @6, rs1 (base) @7. \op stores the low
// word, \dword = 1: both words.
.macro STORE op, dword=0, pre=PRE_INSTR, fallback=do_fallback
	REG7_ADDR r2
	ldrd r2, r3, [r2]
	GUEST_ADDRESS64 lr, 1, \fallback
	REG6_ADDR r3
.if \dword
	ldrd r2, r3, [r3]
	add r0, RARENA, r0
	str r2, [r0]
	str r3, [r0, #4]
.else
	ldr r3, [r3]
	\op r3, [RARENA, r0]
.endif
	\pre
	GO
.endm
// Floating point, a bit copy through integer registers, see the RV32 ones.
// FPOFF + 4 does not fit in the offset of LDRD/STRD.
.macro FLOAD dbl, next=NEXT_INSTR, fallback=do_fallback
	REG6_ADDR r2
	ldrd r2, r3, [r2]
	GUEST_ADDRESS64 lr, 0, \fallback
	add r0, RARENA, r0
	FREG7_ADDR lr
	ldr r2, [r0]
.if \dbl
	ldr r3, [r0, #4]
	str r2, [lr, #FPOFF]
	str r3, [lr, #FPOFF + 4]
.else
	str r2, [lr, #FPOFF]
.endif
	\next
.endm
.macro FSTORE dbl, next=NEXT_INSTR, fallback=do_fallback
	REG7_ADDR r2
	ldrd r2, r3, [r2]
	GUEST_ADDRESS64 lr, 1, \fallback
	add r0, RARENA, r0
	F_B6 lr
	FREG_ADDR lr, lr
	ldr r2, [lr, #FPOFF]
	str r2, [r0]
.if \dbl
	ldr r3, [lr, #FPOFF + 4]
	str r3, [r0, #4]
.endif
	\next
.endm

// ITYPE: r2:r3 = REG(src @6), \imm = imm16 (\signed: sign-extended)
.macro ITYPE imm, signed=1
	REG6_ADDR r2
.if \signed
	F_S4 \imm
.else
	F_U4 \imm
.endif
	ldrd r2, r3, [r2]
.endm
// REG(dst @7) = REG(src @6) op sext(imm): \opl for the low words, \oph for
// the high words, with the sign of imm as its high word
.macro IMM_ARITH opl, oph, pre=PRE_INSTR
	ITYPE r0
	\opl r2, r2, r0
	\oph r3, r3, r0, asr #31
	REG7_ADDR r0
	WRITEBACK \pre
.endm
// REG(dst @7) = REG(src @6) < sext(imm) ? 1 : 0, \lt = lt or lo
.macro IMM_SET lt, ge
	ITYPE r0
	cmp r2, r0
	sbcs r3, r3, r0, asr #31    // the flags of a 64-bit compare
	mov\lt r2, #1
	mov\ge r2, #0
	mov r3, #0
	REG7_ADDR r0
	WRITEBACK
.endm

// r2:r3 = r2:r3 \op r0 (lsl, lsr or asr by 0..63), clobbers r1. A shift by
// a register uses its low byte: by 32..255 it gives 0 (all sign bits for
// asr), and a negative amount -32..-1 is a shift by 224..255.
.macro SHIFT64 op
.ifc \op, lsl
	sub r1, r0, #32
	lsl r3, r3, r0
	orr r3, r3, r2, lsl r1      // r0 >= 32
	rsb r1, r1, #0
	orr r3, r3, r2, lsr r1      // r0 < 32: the bits out of the low word
	lsl r2, r2, r0
.else
.ifc \op, lsr
	sub r1, r0, #32
	lsr r2, r2, r0
	orr r2, r2, r3, lsr r1      // r0 >= 32
	rsb r1, r1, #0
	orr r2, r2, r3, lsl r1      // r0 < 32: the bits out of the high word
	lsr r3, r3, r0
.else
	rsb r1, r0, #32
	lsr r2, r2, r0
	orr r2, r2, r3, lsl r1      // r0 < 32: the bits out of the high word
	subs r1, r0, #32
	orrpl r2, r2, r3, asr r1    // r0 >= 32 (asr by 224..255 is not 0)
	asr r3, r3, r0
.endif
.endif
.endm
// REG(dst @7) = REG(src @6) \op imm (0..63)
.macro IMM_SHIFT op
	ITYPE r0, 0
	REG7_ADDR lr
	SHIFT64 \op
	strd r2, r3, [lr]
	NEXT_INSTR
.endm
// RV64 W-shifts: REG(dst @7) = sext32(low word of REG(src @6) \op imm)
// (imm 0..31)
.macro IMM_SHIFTW op
	F_B6 r2
	F_U4 r3
	ldr r2, [RREGS, r2, lsl #3]
	REG7_ADDR r0
	PRE_INSTR
	\op r2, r2, r3
	asr r3, r2, #31
	strd r2, r3, [r0]
	GO
.endm
// REG(dst @7) = sext32(low word of REG(src @6) + imm16)
.macro ADDIW pre
	F_B6 r2
	F_S4 r3
	ldr r2, [RREGS, r2, lsl #3]
	REG7_ADDR r0
	\pre
	add r2, r2, r3
	asr r3, r2, #31
	strd r2, r3, [r0]
	GO
.endm
// REG(dst @7) = sext(low byte or half of REG(src @6))
.macro SEXT op
	F_B6 r2
	REG7_ADDR r0
	ldr r2, [RREGS, r2, lsl #3]
	\op r2, r2
	asr r3, r2, #31
	WRITEBACK
.endm

// OP: r2:r3 = REG(rs1 @7), r0:r1 = REG(rs2 @6), lr = the address of
// REG(rd @4). ROPS is gone after this.
.macro OPTYPE
	REG6_ADDR r0
	REG7_ADDR r2
	REG4_ADDR lr
	ldrd r2, r3, [r2]
	ldrd r0, r1, [r0]
.endm
// REG(rd) = REG(rs1) op REG(rs2): \opl for the low words, \oph the high
.macro OP_ARITH opl, oph
	OPTYPE
	\opl r2, r2, r0
	\oph r3, r3, r1
	strd r2, r3, [lr]
	NEXT_INSTR
.endm
// Shifts by REG(rs2) mod 64
.macro OP_SHIFT op
	OPTYPE
	and r0, r0, #63
	SHIFT64 \op
	strd r2, r3, [lr]
	NEXT_INSTR
.endm
// REG(rd) = REG(rs1) < REG(rs2) ? 1 : 0, \lt = lt or lo
.macro OP_SET lt, ge
	OPTYPE
	cmp r2, r0
	sbcs r3, r3, r1             // the flags of a 64-bit compare
	mov\lt r2, #1
	mov\ge r2, #0
	mov r3, #0
	strd r2, r3, [lr]
	NEXT_INSTR
.endm
// rd = rs2 + (rs1 << n)
.macro OP_SHADD n
	OPTYPE
	adds r0, r0, r2, lsl #\n
	adc r1, r1, r3, lsl #\n
	add r1, r1, r2, lsr #(32 - \n)   // the bits shifted out of the low word
	strd r0, r1, [lr]
	NEXT_INSTR
.endm
// rd = rs2 + (zext32(rs1) << n)
.macro OP_SHADD_UW n
	OPTYPE
.if \n
	adds r0, r0, r2, lsl #\n
	adc r1, r1, r2, lsr #(32 - \n)
.else
	adds r0, r0, r2
	adc r1, r1, #0
.endif
	strd r0, r1, [lr]
	NEXT_INSTR
.endm
// RV64 W-operations: REG(rd @4) = sext32(REG(rs1 @7) \op REG(rs2 @6)), from
// the low words only
.macro OP_W op
	F_B6 r3
	ldr r2, [RREGS, ROPS, lsr #21]
	F_B4 r0
	ldr r3, [RREGS, r3, lsl #3]
	add r0, RREGS, r0, lsl #3
	PRE_INSTR
	\op r2, r2, r3
	asr r3, r2, #31
	strd r2, r3, [r0]
	GO
.endm

// rs1 @7, rs2 @6. eq and ne compare both words, the others take the flags
// of a 64-bit subtraction (SBCS). ROPS (the branch offset) is kept.
.macro BRANCH cond, check
	REG6_ADDR r0
	REG7_ADDR r2
	ldr lr, [r0, #4]
	ldr r0, [r0]
	ldrd r2, r3, [r2]
	cmp r2, r0
.ifc \cond, eq
	cmpeq r3, lr
.else
.ifc \cond, ne
	cmpeq r3, lr
.else
	sbcs r3, r3, lr
.endif
.endif
	b\cond 1f
	NEXT_BLOCK_INSTR
1:	TAKE_BRANCH \check
.endm

// RVC: REG(dst @7) = REG(dst) op REG(src @6), see OP_ARITH
.macro C_ARITH opl, oph
	REG6_ADDR r0
	REG7_ADDR lr
	ldrd r0, r1, [r0]
	ldrd r2, r3, [lr]
	\opl r2, r2, r0
	\oph r3, r3, r1
	strd r2, r3, [lr]
	NEXT_C_INSTR
.endm
// RVC: REG(dst @7) = sext32(REG(dst) \op REG(src @6)), from the low words
.macro C_ARITHW op
	F_B6 r3
	REG7_ADDR r0
	ldr r3, [RREGS, r3, lsl #3]
	ldr r2, [r0]
	PRE_C_INSTR
	\op r2, r2, r3
	asr r3, r2, #31
	strd r2, r3, [r0]
	GO
.endm
// RVC: REG(dst @7) = REG(dst) \op imm (0..63). Byte 6 is not always set.
.macro C_SHIFT op
	REG7_ADDR_ANY lr
	F_U4 r0
	ldrd r2, r3, [lr]
	SHIFT64 \op
	strd r2, r3, [lr]
	NEXT_C_INSTR
.endm
#endif // XLEN

// -== Handler lists ==-
// The handlers this file defines. The lists must match ASMDISPATCH_*HANDLERS
// in amd64/asm_dispatch.cpp.
#define HANDLERS(X) \
	X(fallback) X(stop) \
	X(addi) X(li) X(mv) X(slli) X(srli) X(srai) X(slti) X(sltiu) \
	X(xori) X(ori) X(andi) X(sext_b) X(sext_h) X(bseti) X(bexti) \
	X(lui) X(auipc) \
	X(op_add) X(op_sub) X(op_sll) X(op_srl) X(op_sra) X(op_slt) X(op_sltu) \
	X(op_xor) X(op_or) X(op_and) X(op_mul) X(op_zext_h) \
	X(op_div) X(op_divu) X(op_rem) X(op_remu) \
	X(op_sh1add) X(op_sh2add) X(op_sh3add) \
	X(function) X(funcblock) X(syscall) X(dyncall) X(system) X(step) \
	X(translator) X(asmjit) X(livepatch) \
	X(beq) X(bne) X(beq_fw) X(bne_fw) X(blt) X(bge) X(bltu) X(bgeu) \
	X(jal) X(fast_jal) X(fast_call) X(jalr) \
	X(ldw) X(ldh) X(ldhu) X(ldb) X(ldbu) X(stw) X(sth) X(stb) \
	X(flw) X(fld) X(fsw) X(fsd) X(fadd) X(fsub) X(fmul) X(fdiv) X(fmadd)
#define C_HANDLERS(X) \
	X(c_addi) X(c_mv) X(c_slli) X(c_srli) X(c_andi) X(c_add) X(c_xor) X(c_or) \
	X(c_bnez) X(c_beqz) X(c_jmp) X(c_jal_addiw) X(c_jr) X(c_jalr) \
	X(c_function) X(c_ldw) X(c_stw) X(c_lui) X(c_fld) X(c_fsd) X(c_step) \
	X(c_srai) X(c_sub) X(c_and)
#define RV32_C_HANDLERS(X) X(c_flw) X(c_fsw)
// function_idiv is only on this host (see FUNCTION_OP32)
#define RV64_HANDLERS(X) \
	X(function_idiv) \
	X(addiw) X(slliw) X(srliw) X(sraiw) \
	X(op_addw) X(op_subw) X(op_mulw) X(op_add_uw) X(op_sh1add_uw) X(op_sh2add_uw) \
	X(ldwu) X(ldd) X(std)
#define RV64_C_HANDLERS(X) X(c_ldd) X(c_std) X(c_subw) X(c_addw)

// Handler classes, the color of their copies: 0 = control flow, 1 = ALU,
// 2 = memory and everything else
#define CLS(name) CAT(CLS_, name)
#define CLS_fallback 0
#define CLS_stop 0
#define CLS_translator 0
#define CLS_asmjit 0
#define CLS_livepatch 0
#define CLS_beq 0
#define CLS_bne 0
#define CLS_beq_fw 0
#define CLS_bne_fw 0
#define CLS_blt 0
#define CLS_bge 0
#define CLS_bltu 0
#define CLS_bgeu 0
#define CLS_jal 0
#define CLS_fast_jal 0
#define CLS_fast_call 0
#define CLS_jalr 0
#define CLS_c_bnez 0
#define CLS_c_beqz 0
#define CLS_c_jmp 0
#if XLEN == 64
#define CLS_c_jal_addiw 1    // C.ADDIW
#else
#define CLS_c_jal_addiw 0    // C.JAL
#endif
#define CLS_c_jr 0
#define CLS_c_jalr 0
#define CLS_addi 1
#define CLS_li 1
#define CLS_mv 1
#define CLS_slli 1
#define CLS_srli 1
#define CLS_srai 1
#define CLS_slti 1
#define CLS_sltiu 1
#define CLS_xori 1
#define CLS_ori 1
#define CLS_andi 1
#define CLS_sext_b 1
#define CLS_sext_h 1
#define CLS_bseti 1
#define CLS_bexti 1
#define CLS_lui 1
#define CLS_auipc 1
#define CLS_op_add 1
#define CLS_op_sub 1
#define CLS_op_sll 1
#define CLS_op_srl 1
#define CLS_op_sra 1
#define CLS_op_slt 1
#define CLS_op_sltu 1
#define CLS_op_xor 1
#define CLS_op_or 1
#define CLS_op_and 1
#define CLS_op_mul 1
#define CLS_op_zext_h 1
#define CLS_op_div 1
#define CLS_op_divu 1
#define CLS_op_rem 1
#define CLS_op_remu 1
#define CLS_op_sh1add 1
#define CLS_op_sh2add 1
#define CLS_op_sh3add 1
#define CLS_fadd 1
#define CLS_fsub 1
#define CLS_fmul 1
#define CLS_fdiv 1
#define CLS_fmadd 1
#define CLS_c_addi 1
#define CLS_c_mv 1
#define CLS_c_slli 1
#define CLS_c_srli 1
#define CLS_c_srai 1
#define CLS_c_andi 1
#define CLS_c_add 1
#define CLS_c_sub 1
#define CLS_c_and 1
#define CLS_c_xor 1
#define CLS_c_or 1
#define CLS_c_lui 1
#define CLS_addiw 1
#define CLS_slliw 1
#define CLS_srliw 1
#define CLS_sraiw 1
#define CLS_op_addw 1
#define CLS_op_subw 1
#define CLS_op_mulw 1
#define CLS_op_add_uw 1
#define CLS_op_sh1add_uw 1
#define CLS_op_sh2add_uw 1
#define CLS_c_subw 1
#define CLS_c_addw 1
#define CLS_function 2
#define CLS_c_function 2
#define CLS_funcblock 2
#define CLS_syscall 2
#define CLS_dyncall 2
#define CLS_system 2
#define CLS_step 2
#define CLS_c_step 2
#define CLS_ldw 2
#define CLS_ldh 2
#define CLS_ldhu 2
#define CLS_ldb 2
#define CLS_ldbu 2
#define CLS_stw 2
#define CLS_sth 2
#define CLS_stb 2
#define CLS_flw 2
#define CLS_fld 2
#define CLS_fsw 2
#define CLS_fsd 2
#define CLS_c_ldw 2
#define CLS_c_stw 2
#define CLS_c_fld 2
#define CLS_c_fsd 2
#define CLS_c_flw 2
#define CLS_c_fsw 2
#define CLS_function_idiv 2
#define CLS_ldwu 2
#define CLS_ldd 2
#define CLS_std 2
#define CLS_c_ldd 2
#define CLS_c_std 2

// The groups of fused_pairs.inc that exist in this configuration
#define FUSED_IF_COMMON(...) __VA_ARGS__
#if XLEN == 64
#define FUSED_IF_RV64(...) __VA_ARGS__
#else
#define FUSED_IF_RV64(...)
#endif
#if COMPRESSED
#define FUSED_IF_C(...) __VA_ARGS__
#else
#define FUSED_IF_C(...)
#endif
#if COMPRESSED && XLEN == 32
#define FUSED_IF_C_RV32(...) __VA_ARGS__
#else
#define FUSED_IF_C_RV32(...)
#endif
#if COMPRESSED && XLEN == 64
#define FUSED_IF_C_RV64(...) __VA_ARGS__
#else
#define FUSED_IF_C_RV64(...)
#endif

#ifndef HANDLER_ALIGN
#define HANDLER_ALIGN 3
#endif
// PAD_SEED != 0 (layout experiments only): a pseudo-random 0..7 nops before
// every handler, to measure how a change performs across code layouts.
#ifndef PAD_SEED
#define PAD_SEED 0
#endif
	.set HANDLER_ID, 0
// Copy \copy of the handler \name, of class \cls
.macro HANDLER name, copy, cls
	.p2align HANDLER_ALIGN
#if PAD_SEED
	.set HANDLER_ID, HANDLER_ID + 1
	.rept ((((HANDLER_ID + PAD_SEED) * 2654435761) >> 13) & 7)
	nop
	.endr
#endif
	.set CUR_COLOR, ((\cls) % NCOPIES)
h_\name\()_\copy:
.endm

	.text

// The shared code (entry, fallbacks) dispatches through table 0
	.set CUR_COLOR, 0

// uint32_t <prefix>dispatch(AsmDispatchContext* ctx)
// Starts executing at ctx->pc, which must be inside the execute segment.
// Returns an EXIT_* code with ctx->pc set accordingly. No exception unwinds
// through here (<prefix>call is noexcept), hence .cantunwind.
	.p2align 4
	.globl SYM(dispatch)
	.type SYM(dispatch), %function
SYM(dispatch):
	.fnstart
	.cantunwind
	push {r4-r11, lr}
	sub sp, sp, #LOCALS
	str r0, [sp, #F_CTX]
	ldr RREGS,  [r0, #CTX_REGS]
	ldr r1,     [r0, #CTX_DECODER]
	ldr RARENA, [r0, #CTX_ARENA]
	ldr RTAB,   [r0, #CTX_TABLE]
	LOAD_ARENA_BOUNDS r0
	ldr r2, [r0, #CTX_BEGIN]
	ldr r3, [r0, #CTX_LENGTH]
	str r2, [sp, #F_BEGIN]
	str r3, [sp, #F_LENGTH]
#if XLEN == 64
	ldr r3, [r0, #CTX_BEGIN + 4]
	str r3, [sp, #F_BEGINHI]
#endif
#ifdef RDECB
	add RDECB, r1, r2, lsl #PC2DEC
	ldr r1, [r0, #CTX_PC]
	sub r1, r1, r2
	add RENT, RDECB, r1, lsl #PC2DEC
#else
	add r3, r1, r2, lsl #PC2DEC
	str r3, [sp, #F_DECB]
	add RTAB1, RTAB, #1024
	ldr r1, [r0, #CTX_PC]
	sub r1, r1, r2
	add RENT, r3, r1, lsl #PC2DEC
#endif
#if COUNTING
	mov r1, r0
	SYNC_IN
	ldrb r3, [r1, #CTX_ENTER_COUNT]
	cmp r3, #0
	beq 1f
	DISPATCH_BLOCK
1:
#else
	mov RBEGIN, r2
#endif
	DISPATCH

// Leave the dispatch: r0 = exit code, ctx->pc already written
exit_dispatch:
	SYNC_OUT
exit_restore:
	add sp, sp, #LOCALS
	pop {r4-r11, pc}

#if COUNTING
// RLEFT says that the counter may have reached the max: stop at the pc of
// r4, or at r0 (RV64: r0:r3), when it has. Otherwise RLEFT had been clamped
// to LIMIT_MAX, and the dispatch is re-entered there with a new base, like a
// jump.
exit_overflow_rbx:
	RECONSTRUCT_PC r0, PC_HI
exit_overflow:
#if XLEN == 64
	ldr r1, [sp, #F_CTX]
	str r3, [r1, #CTX_PC + 4]
#endif
	SYNC_OUT                // r1 = ctx, r2:r3 = counter
	str r0, [r1, #CTX_PC]
	ldr r0, [r1, #CTX_MAX]
	ldr lr, [r1, #CTX_MAX + 4]
	subs r2, r2, r0
	sbcs r3, r3, lr
	movhs r0, #EXIT_OVERFLOW
	movlo r0, #EXIT_JUMP
	b exit_restore
#endif

// Jump to r0 (RV64: r0:r3), which is outside the current execute segment
exit_jump:
	ldr r1, [sp, #F_CTX]
	str r0, [r1, #CTX_PC]
#if XLEN == 64
	str r3, [r1, #CTX_PC + 4]
#endif
	mov r0, #EXIT_JUMP
	b exit_dispatch

do_stop:
	RECONSTRUCT_PC r0, PC_HI
#if XLEN == 64
	adds r0, r0, #4
	adc r3, r3, #0
#else
	add r0, r0, #4
#endif
	ldr r1, [sp, #F_CTX]
	str r0, [r1, #CTX_PC]
#if XLEN == 64
	str r3, [r1, #CTX_PC + 4]
#endif
	mov r0, #EXIT_STOP
	b exit_dispatch

// <prefix>call asked to continue at ctx->pc
call_goto:
	ldr r1, [sp, #F_CTX]
#if XLEN == 64
	ldr r3, [r1, #CTX_PC + 4]
#endif
	ldr r0, [r1, #CTX_PC]
	JUMP_TO_EAX

// r0 = KIND_*: execute the current decoder entry in C++, and return the
// result of <prefix>call in r0, with the pinned state reloaded
call_common:
	str lr, [sp, #F_RET]
	SYNC_OUT                // r1 = ctx, keeps r0
	mov r2, r0
	mov r0, r1
	mov r1, RENT
	bl SYM(call)
	ldr r1, [sp, #F_CTX]
	// The arena boundaries can change in any system call
	LOAD_ARENA_BOUNDS r1
#if COUNTING
	// So can the counters (penalties, stopping)
	SYNC_IN
#else
	ldr RBEGIN, [sp, #F_BEGIN]
#endif
	ldr pc, [sp, #F_RET]

// A fast path could not handle the current instruction (a load or store
// outside the flat arena, a misaligned jump, ...): C++ executes it from
// memory (CPU::step_one), raising whatever exception is due.
do_fallback:
	CALL_CPP KIND_STEP, NEXT_INSTR
#if COMPRESSED
do_c_fallback:
	CALL_CPP KIND_C_STEP, NEXT_C_INSTR
#endif

// RV32I_BC_INVALID and every unknown bytecode
.macro BODY_fallback
	CALL_CPP KIND_INVALID, NEXT_INSTR
.endm
.macro BODY_stop
	b do_stop
.endm

#if XLEN == 32
// -== Immediate ALU, FasterItype: imm16 @4, rs2 (src) @6, rs1 (dst) @7 ==-

.macro BODY_addi
	IMM_ARITH add
.endm
// FasterImmediate: rd @4, imm16 @6
.macro BODY_li
	F_B4 r2
	F_S6 r3
	PRE_INSTR
	STREG r3, r2
	GO
.endm
// FasterMove: rs1 @4, rd @5
.macro BODY_mv
	F_B4 r2
	F_B5 r3
	LDREG r2, r2
	PRE_INSTR
	STREG r2, r3
	GO
.endm
// The immediate is already masked to 0..31 (threaded_rewriter.cpp)
.macro BODY_slli
	IMM_ARITH lsl, 0
.endm
.macro BODY_srli
	IMM_ARITH lsr, 0
.endm
.macro BODY_srai
	IMM_ARITH asr, 0
.endm
.macro BODY_slti
	ITYPE
	PRE_INSTR
	cmp r2, r3
	movlt r2, #1
	movge r2, #0
	STREG r2, r0
	GO
.endm
.macro BODY_sltiu
	ITYPE
	PRE_INSTR
	cmp r2, r3
	movlo r2, #1
	movhs r2, #0
	STREG r2, r0
	GO
.endm
.macro BODY_xori
	IMM_ARITH eor
.endm
.macro BODY_ori
	IMM_ARITH orr
.endm
.macro BODY_andi
	IMM_ARITH and
.endm
.macro BODY_sext_b
	F_B6 r2
	LDREG r2, r2
	sxtb r2, r2
	STREG7 r2
	NEXT_INSTR
.endm
.macro BODY_sext_h
	F_B6 r2
	LDREG r2, r2
	sxth r2, r2
	STREG7 r2
	NEXT_INSTR
.endm
// After PRE_INSTR, r1 and lr belong to the next entry: no scratch left
.macro BODY_bseti
	ITYPE 0
	mov r1, #1
	lsl r3, r1, r3
	PRE_INSTR
	orr r2, r2, r3
	STREG r2, r0
	GO
.endm
.macro BODY_bexti
	ITYPE 0
	PRE_INSTR
	lsr r2, r2, r3
	and r2, r2, #1
	STREG r2, r0
	GO
.endm

// -== Upper immediates, FasterJtype: offset24 @4..6, rd @7 ==-
// (Byte 6 is part of the immediate here: no STREG7)

.macro BODY_lui
	F_B7 r3
	lsl r2, ROPS, #8
	STREG r2, r3
	NEXT_INSTR
.endm
.macro BODY_auipc
	RECONSTRUCT_PC r2, r3
	F_B7 r3
	add r2, r2, ROPS, lsl #8
	STREG r2, r3
	NEXT_INSTR
.endm

// -== Register ALU, FasterOpType: rd16 @4, rs2 @6, rs1 @7 ==-

.macro BODY_op_add
	OP_ARITH add
.endm
.macro BODY_op_sub
	OP_ARITH sub
.endm
.macro BODY_op_sll
	OP_SHIFT lsl
.endm
.macro BODY_op_srl
	OP_SHIFT lsr
.endm
.macro BODY_op_sra
	OP_SHIFT asr
.endm
.macro BODY_op_slt
	OPTYPE
	PRE_INSTR
	cmp r2, r3
	movlt r2, #1
	movge r2, #0
	STREG r2, r0
	GO
.endm
.macro BODY_op_sltu
	OPTYPE
	PRE_INSTR
	cmp r2, r3
	movlo r2, #1
	movhs r2, #0
	STREG r2, r0
	GO
.endm
.macro BODY_op_xor
	OP_ARITH eor
.endm
.macro BODY_op_or
	OP_ARITH orr
.endm
.macro BODY_op_and
	OP_ARITH and
.endm
.macro BODY_op_mul
	OP_ARITH mul
.endm
// Division with RISC-V semantics. ARMv7-A does not trap either: x/0 = 0,
// which becomes all ones here, and MIN/-1 = MIN, as RISC-V wants. The
// remainder a - (a/b)*b is then already right in every case: a for b = 0,
// and 0 for MIN/-1. Only in the table when the CPU has SDIV/UDIV.
.macro BODY_op_div
	OPTYPE
	sdiv lr, r2, r3
	cmp r3, #0
	mvneq lr, #0
	STREG lr, r0
	NEXT_INSTR
.endm
.macro BODY_op_divu
	OPTYPE
	udiv lr, r2, r3
	cmp r3, #0
	mvneq lr, #0
	STREG lr, r0
	NEXT_INSTR
.endm
.macro BODY_op_rem
	OPTYPE
	sdiv lr, r2, r3
	mls lr, lr, r3, r2
	STREG lr, r0
	NEXT_INSTR
.endm
.macro BODY_op_remu
	OPTYPE
	udiv lr, r2, r3
	mls lr, lr, r3, r2
	STREG lr, r0
	NEXT_INSTR
.endm
.macro BODY_op_zext_h
	LDREG7 r2
	F_B4 r0
	uxth r2, r2
	STREG r2, r0
	NEXT_INSTR
.endm
// rd = rs2 + (rs1 << n)
.macro BODY_op_sh1add
	OPTYPE
	add r2, r3, r2, lsl #1
	STREG r2, r0
	NEXT_INSTR
.endm
.macro BODY_op_sh2add
	OPTYPE
	add r2, r3, r2, lsl #2
	STREG r2, r0
	NEXT_INSTR
.endm
.macro BODY_op_sh3add
	OPTYPE
	add r2, r3, r2, lsl #3
	STREG r2, r0
	NEXT_INSTR
.endm

#else // XLEN == 64
// -== RV64 immediate ALU, FasterItype: imm16 @4, rs2 (src) @6, rs1 (dst) @7 ==-

.macro BODY_addi
	IMM_ARITH adds, adc
.endm
// FasterImmediate: rd @4, imm16 @6
.macro BODY_li
	F_B4 r0
	asr r2, ROPS, #16
	asr r3, ROPS, #31
	add r0, RREGS, r0, lsl #3
	WRITEBACK
.endm
// FasterMove: rs1 @4, rd @5
.macro MOVE pre
	F_B4 r2
	F_B5 r0
	add r2, RREGS, r2, lsl #3
	add r0, RREGS, r0, lsl #3
	ldrd r2, r3, [r2]
	WRITEBACK \pre
.endm
.macro BODY_mv
	MOVE PRE_INSTR
.endm
// The immediate is already masked to 0..63 (threaded_rewriter.cpp)
.macro BODY_slli
	IMM_SHIFT lsl
.endm
.macro BODY_srli
	IMM_SHIFT lsr
.endm
.macro BODY_srai
	IMM_SHIFT asr
.endm
.macro BODY_slti
	IMM_SET lt, ge
.endm
.macro BODY_sltiu
	IMM_SET lo, hs
.endm
.macro BODY_xori
	IMM_ARITH eor, eor
.endm
.macro BODY_ori
	IMM_ARITH orr, orr
.endm
.macro BODY_andi
	IMM_ARITH and, and
.endm
.macro BODY_sext_b
	SEXT sxtb
.endm
.macro BODY_sext_h
	SEXT sxth
.endm
// Bit 0..63: setting 1 << n in each word sets nothing in the other one, as a
// shift by a register of 32..255 (n - 32 < 0 included) gives 0
.macro BODY_bseti
	ITYPE r0, 0
	mov lr, #1
	orr r2, r2, lr, lsl r0
	sub r0, r0, #32
	orr r3, r3, lr, lsl r0
	REG7_ADDR r0
	WRITEBACK
.endm
.macro BODY_bexti
	ITYPE r0, 0
	lsr r2, r2, r0
	sub r0, r0, #32
	orr r2, r2, r3, lsr r0
	and r2, r2, #1
	mov r3, #0
	REG7_ADDR r0
	WRITEBACK
.endm
// The immediate is already masked to 0..31
.macro BODY_addiw
	ADDIW PRE_INSTR
.endm
.macro BODY_slliw
	IMM_SHIFTW lsl
.endm
.macro BODY_srliw
	IMM_SHIFTW lsr
.endm
.macro BODY_sraiw
	IMM_SHIFTW asr
.endm

// -== Upper immediates, FasterJtype: offset24 @4..6, rd @7 ==-
// (Byte 6 is part of the immediate here: no REG7_ADDR)

.macro LUI pre
	lsl r2, ROPS, #8
	lsr r0, ROPS, #24
	asr r3, r2, #31
	add r0, RREGS, r0, lsl #3
	WRITEBACK \pre
.endm
.macro BODY_lui
	LUI PRE_INSTR
.endm
.macro BODY_auipc
	RECONSTRUCT_PC r2, r3
	lsl r0, ROPS, #8
	adds r2, r2, r0
	adc r3, r3, r0, asr #31
	lsr r0, ROPS, #24
	add r0, RREGS, r0, lsl #3
	WRITEBACK
.endm

// -== Register ALU, FasterOpType: rd16 @4, rs2 @6, rs1 @7 ==-

.macro BODY_op_add
	OP_ARITH adds, adc
.endm
.macro BODY_op_sub
	OP_ARITH subs, sbc
.endm
.macro BODY_op_sll
	OP_SHIFT lsl
.endm
.macro BODY_op_srl
	OP_SHIFT lsr
.endm
.macro BODY_op_sra
	OP_SHIFT asr
.endm
.macro BODY_op_slt
	OP_SET lt, ge
.endm
.macro BODY_op_sltu
	OP_SET lo, hs
.endm
.macro BODY_op_xor
	OP_ARITH eor, eor
.endm
.macro BODY_op_or
	OP_ARITH orr, orr
.endm
.macro BODY_op_and
	OP_ARITH and, and
.endm
// The low 64 bits of the product: lo*lo + ((hi*lo + lo*hi) << 32)
.macro BODY_op_mul
	OPTYPE
	mul r3, r3, r0
	mla r3, r2, r1, r3
	umull r0, r1, r2, r0
	add r1, r1, r3
	strd r0, r1, [lr]
	NEXT_INSTR
.endm
// There is no 64-bit division: when both operands are 32-bit values
// (sign-extended for DIV and REM, zero-extended for DIVU and REMU) the
// 32-bit division gives the right result, see the RV32 handlers, otherwise
// C++ executes the instruction (CPU::step_one). Only in the table when the
// CPU has SDIV/UDIV.
.macro SIGNED_32BIT_OPERANDS
	cmp r3, r2, asr #31
	cmpeq r1, r0, asr #31
	bne do_fallback
.endm
// MIN / -1 = -MIN does not fit in 32 bits: dividing by -1 is a 64-bit
// negation instead
.macro BODY_op_div
	OPTYPE
	SIGNED_32BIT_OPERANDS
	cmn r0, #1
	beq 1f
	sdiv r2, r2, r0
	cmp r0, #0
	mvneq r2, #0
	asr r3, r2, #31
	strd r2, r3, [lr]
	NEXT_INSTR
1:	rsbs r2, r2, #0
	rsc r3, r3, #0
	strd r2, r3, [lr]
	NEXT_INSTR
.endm
.macro BODY_op_divu
	OPTYPE
	orrs r3, r3, r1
	bne do_fallback
	udiv r2, r2, r0
	cmp r0, #0
	mvneq r2, #0
	mvneq r3, #0
	strd r2, r3, [lr]
	NEXT_INSTR
.endm
.macro BODY_op_rem
	OPTYPE
	SIGNED_32BIT_OPERANDS
	sdiv r1, r2, r0
	mls r2, r1, r0, r2
	asr r3, r2, #31
	strd r2, r3, [lr]
	NEXT_INSTR
.endm
.macro BODY_op_remu
	OPTYPE
	orrs r3, r3, r1
	bne do_fallback
	udiv r1, r2, r0
	mls r2, r1, r0, r2
	strd r2, r3, [lr]
	NEXT_INSTR
.endm
.macro BODY_op_zext_h
	ldr r2, [RREGS, ROPS, lsr #21]
	F_B4 r0
	uxth r2, r2
	mov r3, #0
	add r0, RREGS, r0, lsl #3
	WRITEBACK
.endm
.macro BODY_op_sh1add
	OP_SHADD 1
.endm
.macro BODY_op_sh2add
	OP_SHADD 2
.endm
.macro BODY_op_sh3add
	OP_SHADD 3
.endm
.macro BODY_op_addw
	OP_W add
.endm
.macro BODY_op_subw
	OP_W sub
.endm
.macro BODY_op_mulw
	OP_W mul
.endm
.macro BODY_op_add_uw
	OP_SHADD_UW 0
.endm
.macro BODY_op_sh1add_uw
	OP_SHADD_UW 1
.endm
.macro BODY_op_sh2add_uw
	OP_SHADD_UW 2
.endm
#endif // XLEN

// -== Calls into C++ ==-

#if XLEN == 64
// FUNCTION, the operands are the original instruction. The OP-32 instructions
// that have no bytecode of their own run here: SLLW, SRLW and SRAW, and with
// \div = 1 DIVW, DIVUW, REMW and REMUW (function_idiv, which C++ puts in the
// table when the CPU has SDIV/UDIV). Going through C++ costs these several
// times more than the C++ dispatch, which calls the instruction handler
// directly. Everything else is executed by C++.
.macro FUNCTION_OP32 div
	and r0, ROPS, #0x7f
	cmp r0, #0x3b               // OP-32
	bne 9f
	ubfx r2, ROPS, #15, #5      // rs1
	ubfx r3, ROPS, #20, #5      // rs2
	ubfx r0, ROPS, #12, #3      // funct3
	ldr r2, [RREGS, r2, lsl #3]
	ldr r3, [RREGS, r3, lsl #3]
	lsrs lr, ROPS, #25          // funct7
	bne 3f
	and r3, r3, #31
	cmp r0, #1
	lsleq r2, r2, r3            // SLLW
	beq 8f
	cmp r0, #5
	lsreq r2, r2, r3            // SRLW
	beq 8f
	b 9f
3:	cmp lr, #0x20
	bne 4f
	cmp r0, #5
	bne 9f
	and r3, r3, #31
	asr r2, r2, r3              // SRAW
	b 8f
4:
.if \div
	// funct3 4 = DIVW, 5 = DIVUW, 6 = REMW, 7 = REMUW, with the semantics
	// of the RV32 DIV and REM handlers, on the low words
	cmp lr, #1
	bne 9f
	subs r0, r0, #4
	blo 9f
	tst r0, #1
	sdiveq lr, r2, r3
	udivne lr, r2, r3
	tst r0, #2
	mlsne r2, lr, r3, r2        // REM: a - (a / b) * b
	bne 8f
	cmp r3, #0
	mvneq lr, #0                // DIV: x / 0 = -1
	mov r2, lr
.else
	b 9f
.endif
	// REG(rd) = sext32(r2), unless rd is x0
8:	ands r0, ROPS, #0xf80       // rd << 7
	asr r3, r2, #31
	add r0, RREGS, r0, lsr #4
	strdne r2, r3, [r0]
	NEXT_INSTR
9:	CALL_CPP KIND_FUNCTION, NEXT_INSTR
.endm
.macro BODY_function
	FUNCTION_OP32 0
.endm
.macro BODY_function_idiv
	FUNCTION_OP32 1
.endm
#else
.macro BODY_function
	CALL_CPP KIND_FUNCTION, NEXT_INSTR
.endm
#endif
.macro BODY_funcblock
	CALL_CPP KIND_FUNCBLOCK, NEXT_INSTR   // C++ always continues at ctx->pc
.endm
.macro BODY_syscall
	CALL_CPP KIND_SYSCALL, NEXT_BLOCK_INSTR
.endm
.macro BODY_dyncall
	CALL_CPP KIND_DYNCALL, NEXT_INSTR
.endm
.macro BODY_system
	CALL_CPP KIND_SYSTEM, NEXT_BLOCK_INSTR
.endm
.macro BODY_translator
	CALL_CPP KIND_TRANSLATOR, NEXT_INSTR
.endm
.macro BODY_asmjit
	CALL_CPP KIND_ASMJIT, NEXT_INSTR
.endm
.macro BODY_livepatch
	CALL_CPP KIND_LIVEPATCH, NEXT_INSTR
.endm
.macro BODY_step
	CALL_CPP KIND_STEP, NEXT_INSTR
.endm

// -== Branches, FasterItype: imm16 @4, rs2 @6, rs1 @7 ==-

.macro BODY_beq
	BRANCH eq, 1
.endm
.macro BODY_bne
	BRANCH ne, 1
.endm
.macro BODY_beq_fw
	BRANCH eq, 0
.endm
.macro BODY_bne_fw
	BRANCH ne, 0
.endm
.macro BODY_blt
	BRANCH lt, 1
.endm
.macro BODY_bge
	BRANCH ge, 1
.endm
.macro BODY_bltu
	BRANCH lo, 1
.endm
.macro BODY_bgeu
	BRANCH hs, 1
.endm

#if XLEN == 32
// -== Jumps ==-

// FasterJtype: rd = pc + 4, pc += sext(offset24)
.macro BODY_jal
	RECONSTRUCT_PC r2, r3
	F_B7 r3
	add r2, r2, #4
	STREG r2, r3
	lsl r2, ROPS, #8        // offset24 << 8, then an arithmetic shift
	add RENT, RENT, r2, asr #(8 - PC2DEC)
	CHECK_OVERFLOW_RBX
	DISPATCH_BLOCK
.endm
// The whole operand word is the offset
.macro BODY_fast_jal
	add RENT, RENT, ROPS, lsl #PC2DEC
	CHECK_OVERFLOW_RBX
	DISPATCH_BLOCK
.endm
.macro BODY_fast_call
	RECONSTRUCT_PC r2, r3
	add r2, r2, #4
	str r2, [RREGS, #4]
	add RENT, RENT, ROPS, lsl #PC2DEC
	CHECK_OVERFLOW_RBX
	DISPATCH_BLOCK
.endm
// FasterItype: target = REG(rs2) + imm, rs1 = link register (0 = none)
.macro BODY_jalr
	F_B6 r2
	F_S4 r3
	LDREG r2, r2
	add r0, r2, r3
	bic r0, r0, #1
#if COMPRESSED == 0
	tst r0, #3
	bne do_fallback         // C++ raises the misaligned exception
#endif
	lsrs lr, ROPS, #24
	beq 2f
	RECONSTRUCT_PC r2, r3
	add r2, r2, #4
	STREG r2, lr
2:	JUMP_TO_EAX
.endm

// -== Loads and stores ==-

.macro BODY_ldw
	LOAD ldr
.endm
.macro BODY_ldh
	LOAD ldrsh
.endm
.macro BODY_ldb
	LOAD ldrsb
.endm
.macro BODY_ldhu
	LOAD ldrh
.endm
.macro BODY_ldbu
	LOAD ldrb
.endm
.macro BODY_stw
	STORE str
.endm
.macro BODY_sth
	STORE strh
.endm
.macro BODY_stb
	STORE strb
.endm

#else // XLEN == 64
// -== RV64 jumps ==-

// FasterJtype: rd = pc + 4, pc += sext(offset24)
.macro BODY_jal
	RECONSTRUCT_PC r2, r3
	lsr r0, ROPS, #24
	adds r2, r2, #4
	adc r3, r3, #0
	add r0, RREGS, r0, lsl #3
	strd r2, r3, [r0]
	lsl r2, ROPS, #8        // offset24 << 8, then an arithmetic shift
	add RENT, RENT, r2, asr #(8 - PC2DEC)
	CHECK_OVERFLOW_RBX
	DISPATCH_BLOCK
.endm
// The whole operand word is the offset
.macro BODY_fast_jal
	add RENT, RENT, ROPS, lsl #PC2DEC
	CHECK_OVERFLOW_RBX
	DISPATCH_BLOCK
.endm
.macro BODY_fast_call
	RECONSTRUCT_PC r2, r3
	adds r2, r2, #4
	adc r3, r3, #0
	strd r2, r3, [RREGS, #8]
	add RENT, RENT, ROPS, lsl #PC2DEC
	CHECK_OVERFLOW_RBX
	DISPATCH_BLOCK
.endm
// FasterItype: target = REG(rs2) + imm, rs1 = link register (0 = none).
// The target (r0:r3) is taken before the link register is written, which
// can be rs2.
.macro BODY_jalr
	REG6_ADDR r2
	F_S4 lr
	ldrd r2, r3, [r2]
	adds r0, r2, lr
	adc r3, r3, lr, asr #31
	bic r0, r0, #1
#if COMPRESSED == 0
	tst r0, #3
	bne do_fallback         // C++ raises the misaligned exception
#endif
	lsrs lr, ROPS, #24
	beq 2f
	RECONSTRUCT_PC r2, r1
	adds r2, r2, #4
	adc r1, r1, #0
	add lr, RREGS, lr, lsl #3
	str r2, [lr]
	str r1, [lr, #4]
2:	JUMP_TO_EAX
.endm

// -== RV64 loads and stores ==-

.macro BODY_ldw
	LOAD ldr, sign
.endm
.macro BODY_ldh
	LOAD ldrsh, sign
.endm
.macro BODY_ldb
	LOAD ldrsb, sign
.endm
.macro BODY_ldwu
	LOAD ldr, zero
.endm
.macro BODY_ldhu
	LOAD ldrh, zero
.endm
.macro BODY_ldbu
	LOAD ldrb, zero
.endm
.macro BODY_ldd
	LOAD ldr, dword
.endm
.macro BODY_stw
	STORE str
.endm
.macro BODY_sth
	STORE strh
.endm
.macro BODY_stb
	STORE strb
.endm
.macro BODY_std
	STORE str, 1
.endm
#endif // XLEN

.macro BODY_flw
	FLOAD 0
.endm
.macro BODY_fld
	FLOAD 1
.endm
.macro BODY_fsw
	FSTORE 0
.endm
.macro BODY_fsd
	FSTORE 1
.endm

// -== Floating point arithmetic (C++ maps these only without FCSR emulation
//     and NaN-boxing) ==-

.macro BODY_fadd
	FP_ARITH vadd
.endm
.macro BODY_fsub
	FP_ARITH vsub
.endm
.macro BODY_fmul
	FP_ARITH vmul
.endm
.macro BODY_fdiv
	FP_ARITH vdiv
.endm
// The original instruction (R4type): rd @7, rs1 @15, rs2 @20, funct2 @25,
// rs3 @27. rd = rs1 * rs2 + rs3, rounded once (VFMA, VFPv4: only in the
// table when the CPU has it).
.macro BODY_fmadd
	tst ROPS, #(1 << 26)    // funct2 >= 2 (half, quad)
	bne do_fallback
	ubfx r0, ROPS, #15, #5
	ubfx r2, ROPS, #20, #5
	lsr r3, ROPS, #27
	ubfx lr, ROPS, #7, #5
	FREG_ADDR r0, r0
	FREG_ADDR r2, r2
	FREG_ADDR r3, r3
	FREG_ADDR lr, lr
	tst ROPS, #(1 << 25)
	bne 1f
	vldr s0, [r3, #FPOFF]
	vldr s1, [r0, #FPOFF]
	vldr s2, [r2, #FPOFF]
	vfma.f32 s0, s1, s2
	vstr s0, [lr, #FPOFF]
	NEXT_INSTR
1:	vldr d0, [r3, #FPOFF]
	vldr d1, [r0, #FPOFF]
	vldr d2, [r2, #FPOFF]
	vfma.f64 d0, d1, d2
	vstr d0, [lr, #FPOFF]
	NEXT_INSTR
.endm

#if COMPRESSED
// -== Compressed bytecodes, one decoder entry each ==-
.macro BODY_c_jmp
	TAKE_BRANCH 1
.endm
.macro BODY_c_fld
	FLOAD 1, NEXT_C_INSTR, do_c_fallback
.endm
.macro BODY_c_fsd
	FSTORE 1, NEXT_C_INSTR, do_c_fallback
.endm
.macro BODY_c_flw
	FLOAD 0, NEXT_C_INSTR, do_c_fallback
.endm
.macro BODY_c_fsw
	FSTORE 0, NEXT_C_INSTR, do_c_fallback
.endm
.macro BODY_c_step
	CALL_CPP KIND_C_STEP, NEXT_C_INSTR
.endm
// RV32C_BC_FUNCTION keeps the original 16-bit instruction, executed by C++
.macro BODY_c_function
	CALL_CPP KIND_C_FUNCTION, NEXT_C_INSTR
.endm

#if XLEN == 32
// FasterItype: rs1 = dst @7, rs2 = src @6, imm16 @4 (C.ADDI and C.LI)
.macro BODY_c_addi
	ITYPE
	PRE_C_INSTR
	add r2, r2, r3
	STREG r2, r0
	GO
.endm
.macro BODY_c_mv
	F_B4 r2
	F_B5 r3
	LDREG r2, r2
	STREG r2, r3
	NEXT_C_INSTR
.endm
.macro BODY_c_slli
	C_IMM lsl, 0
.endm
.macro BODY_c_srli
	C_IMM lsr, 0
.endm
.macro BODY_c_srai
	C_IMM asr, 0
.endm
.macro BODY_c_andi
	C_IMM and
.endm
.macro BODY_c_sub
	C_ARITH sub
.endm
.macro BODY_c_and
	C_ARITH and
.endm
.macro BODY_c_add
	C_ARITH add
.endm
.macro BODY_c_xor
	C_ARITH eor
.endm
.macro BODY_c_or
	C_ARITH orr
.endm
// Taken compressed branches check the counter in either direction, like
// PERFORM_BRANCH in cpu_dispatch.cpp. Byte 6 is 0.
.macro BODY_c_bnez
	LDREG7 r2
	cmp r2, #0
	bne 1f
	NEXT_BLOCK_C_INSTR
1:	TAKE_BRANCH 1
.endm
.macro BODY_c_beqz
	LDREG7 r2
	cmp r2, #0
	beq 1f
	NEXT_BLOCK_C_INSTR
1:	TAKE_BRANCH 1
.endm
// C.JAL (RV32)
.macro BODY_c_jal_addiw
	RECONSTRUCT_PC r2, r3
	add r2, r2, #2
	str r2, [RREGS, #4]
	TAKE_BRANCH 1
.endm
// The operands are the register index
.macro BODY_c_jr
	LDREG r0, ROPS
	bic r0, r0, #1
	JUMP_TO_EAX
.endm
.macro BODY_c_jalr
	LDREG r0, ROPS
	RECONSTRUCT_PC r2, r3
	bic r0, r0, #1
	add r2, r2, #2
	str r2, [RREGS, #4]
	JUMP_TO_EAX
.endm
// FasterJtype: offset24 @4..6, rd @7
.macro BODY_c_lui
	F_B7 r3
	lsl r2, ROPS, #8
	STREG r2, r3
	NEXT_C_INSTR
.endm
.macro BODY_c_ldw
	LOAD ldr, PRE_C_INSTR, do_c_fallback
.endm
.macro BODY_c_stw
	STORE str, PRE_C_INSTR, do_c_fallback
.endm
#else // XLEN == 64
// -== RV64 compressed bytecodes ==-

// FasterItype: rs1 = dst @7, rs2 = src @6, imm16 @4 (C.ADDI and C.LI)
.macro BODY_c_addi
	IMM_ARITH adds, adc, PRE_C_INSTR
.endm
.macro BODY_c_mv
	MOVE PRE_C_INSTR
.endm
.macro BODY_c_slli
	C_SHIFT lsl
.endm
.macro BODY_c_srli
	C_SHIFT lsr
.endm
.macro BODY_c_srai
	C_SHIFT asr
.endm
// Byte 6 is not set
.macro BODY_c_andi
	REG7_ADDR_ANY r0
	F_S4 lr
	ldrd r2, r3, [r0]
	and r2, r2, lr
	and r3, r3, lr, asr #31
	WRITEBACK PRE_C_INSTR
.endm
.macro BODY_c_sub
	C_ARITH subs, sbc
.endm
.macro BODY_c_and
	C_ARITH and, and
.endm
.macro BODY_c_add
	C_ARITH adds, adc
.endm
.macro BODY_c_xor
	C_ARITH eor, eor
.endm
.macro BODY_c_or
	C_ARITH orr, orr
.endm
.macro BODY_c_subw
	C_ARITHW sub
.endm
.macro BODY_c_addw
	C_ARITHW add
.endm

// Taken compressed branches check the counter in either direction, like
// PERFORM_BRANCH in cpu_dispatch.cpp. Byte 6 is 0.
.macro BODY_c_bnez
	REG7_ADDR r2
	ldrd r2, r3, [r2]
	orrs r2, r2, r3
	bne 1f
	NEXT_BLOCK_C_INSTR
1:	TAKE_BRANCH 1
.endm
.macro BODY_c_beqz
	REG7_ADDR r2
	ldrd r2, r3, [r2]
	orrs r2, r2, r3
	beq 1f
	NEXT_BLOCK_C_INSTR
1:	TAKE_BRANCH 1
.endm
// C.ADDIW (RV64)
.macro BODY_c_jal_addiw
	ADDIW PRE_C_INSTR
.endm
// The operands are the register index
.macro BODY_c_jr
	add r2, RREGS, ROPS, lsl #3
	ldr r0, [r2]
	ldr r3, [r2, #4]
	bic r0, r0, #1
	JUMP_TO_EAX
.endm
.macro BODY_c_jalr
	add r2, RREGS, ROPS, lsl #3
	ldr r0, [r2]
	ldr r3, [r2, #4]
	RECONSTRUCT_PC r2, r1
	bic r0, r0, #1
	adds r2, r2, #2
	adc r1, r1, #0
	str r2, [RREGS, #8]
	str r1, [RREGS, #12]
	JUMP_TO_EAX
.endm
// FasterJtype: offset24 @4..6, rd @7
.macro BODY_c_lui
	LUI PRE_C_INSTR
.endm
.macro BODY_c_ldw
	LOAD ldr, sign, PRE_C_INSTR, do_c_fallback
.endm
.macro BODY_c_stw
	STORE str, 0, PRE_C_INSTR, do_c_fallback
.endm
.macro BODY_c_ldd
	LOAD ldr, dword, PRE_C_INSTR, do_c_fallback
.endm
.macro BODY_c_std
	STORE str, 1, PRE_C_INSTR, do_c_fallback
.endm
#endif // XLEN
#endif // COMPRESSED

// -== The handlers ==-
// Every handler above is a BODY_<name> macro, emitted here in list order
#define EMIT(name) .irp copy, COPY_LIST; HANDLER name, \copy, CLS(name); BODY_##name; .endr;
HANDLERS(EMIT)
#if XLEN == 64
RV64_HANDLERS(EMIT)
#endif
#if COMPRESSED
C_HANDLERS(EMIT)
#if XLEN == 64
RV64_C_HANDLERS(EMIT)
#else
RV32_C_HANDLERS(EMIT)
#endif
#endif

// -== Fused pairs ==-
// The decoder gives an entry the bytecode of a pair (fused_pairs.inc, shared
// with C++) when it is the first half and the next instruction, in the same
// block, is the second half. The handler for the pair is the body of the
// first half, which continues with the handler of the second half (from the
// next entry, which is unchanged) by a direct branch instead of a dispatch.
// GO, the straight-line continuation after the next entry has been loaded,
// is redefined for the body; everything else (branches, the fallbacks into
// C++) dispatches through the table, with GO_TABLE.
// Branch to copy \color of the handler \name
.macro GOTO_COPY name, color
	.if (\color) == 0
	b h_\name\()_0
	.elseif (\color) == 1
	b h_\name\()_1
	.else
	b h_\name\()_2
	.endif
.endm
// The second half runs the copy for the class of the first half, as if it
// had been dispatched after it
.macro FUSED name, a, b, cls
	.irp copy, COPY_LIST
	HANDLER f_\name, \copy, \cls
	.purgem GO
	.macro GO
	GOTO_COPY \b, CUR_COLOR
	.endm
	BODY_\a
	.purgem GO
	.macro GO
	JUMP_TABLE lr
	.endm
	.endr
.endm
#define FUSED_PAIR(name, a, b, A, B, G) FUSED_IF_##G(FUSED name, a, b, CLS(a);)
#include "fused_pairs.inc"
#undef FUSED_PAIR

	.fnend
	.size SYM(dispatch), . - SYM(dispatch)

// -== Exported handler arrays ==-
// Each <prefix><name> is an array with the address of every copy of the
// handler, of which there are NCOPIES (<prefix>ncopies).
#if NCOPIES == 1
#define COPY_WORDS(handler) .word h_##handler##_0
#elif NCOPIES == 2
#define COPY_WORDS(handler) .word h_##handler##_0, h_##handler##_1
#else
#define COPY_WORDS(handler) .word h_##handler##_0, h_##handler##_1, h_##handler##_2
#endif
#define EXPORT_AS(sym, handler) .globl SYM(sym); .type SYM(sym), %object; SYM(sym): COPY_WORDS(handler);
#define EXPORT(name) EXPORT_AS(name, name)

	.section .data.rel.ro, "aw"
	.p2align 2
HANDLERS(EXPORT)
#if XLEN == 64
RV64_HANDLERS(EXPORT)
#endif
#if COMPRESSED
C_HANDLERS(EXPORT)
#if XLEN == 64
RV64_C_HANDLERS(EXPORT)
#else
RV32_C_HANDLERS(EXPORT)
#endif
#endif
#define FUSED_PAIR(name, a, b, A, B, G) FUSED_IF_##G(EXPORT(f_##name))
#include "fused_pairs.inc"
#undef FUSED_PAIR

	.section .rodata
	.p2align 2
	.globl SYM(ncopies)
	.type SYM(ncopies), %object
SYM(ncopies):
	.word NCOPIES

	.section .note.GNU-stack, "", %progbits
