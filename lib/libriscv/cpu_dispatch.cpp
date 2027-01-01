#include "internal_common.hpp"
#include "machine.hpp"
#include "decoder_cache.hpp"
#include "instruction_counter.hpp"
#include "threaded_bytecodes.hpp"
#include "rv32i_instr.hpp"
#include "rvfd.hpp"
#include "bytecode_bodies.hpp"
#ifdef RISCV_EXT_COMPRESSED
#include "rvc.hpp"
#endif
#ifdef RISCV_EXT_VECTOR
#include "rvv.hpp"
#endif

/**
 * This file is included by threaded_dispatch.cpp and bytecode_dispatch.cpp
 * It implements the logic for switch-based and threaded dispatch.
 * 
 * All dispatch modes share bytecode_impl.cpp
**/

namespace riscv
{
#define VIEW_INSTR() \
	auto instr = *(rv32i_instruction *)&decoder->instr;
#define VIEW_INSTR_AS(name, x) \
	auto &&name = *(x *)&decoder->instr;
#define NEXT_INSTR()                  \
	if constexpr (compressed_enabled) \
		decoder += 2;                 \
	else                              \
		decoder += 1;                 \
	EXECUTE_INSTR();
#define NEXT_C_INSTR() \
	decoder += 1;      \
	EXECUTE_INSTR();
#define NEXT_INSTR_TO(bc)             \
	if constexpr (compressed_enabled) \
		decoder += 2;                 \
	else                              \
		decoder += 1;                 \
	EXECUTE_BYTECODE(bc);
#define NEXT_C_INSTR_TO(bc) \
	decoder += 1;           \
	EXECUTE_BYTECODE(bc);

#define NEXT_BLOCK(len, OF)                 \
	pc += len;                              \
	decoder += len >> DecoderData<W>::SHIFT;              \
	if constexpr (FUZZING) /* Give OOB-aid to ASAN */      \
	decoder = &exec_decoder[pc >> DecoderData<W>::SHIFT]; \
	if constexpr (OF) {						\
		if (UNLIKELY(counter.overflowed())) \
			goto check_jump;				\
	}										\
	pc += decoder->block_bytes();                            \
	counter.increment_counter(decoder->instruction_count()); \
	EXECUTE_INSTR();

#define SAFE_INSTR_NEXT(len)                  \
	pc += len;                                \
	decoder += len >> DecoderData<W>::SHIFT; \
	counter.increment_counter(1);

#define NEXT_SEGMENT()                                       \
	decoder = &exec_decoder[pc >> DecoderData<W>::SHIFT];  \
	pc += decoder->block_bytes();                            \
	counter.increment_counter(decoder->instruction_count()); \
	EXECUTE_INSTR();

#define PERFORM_BRANCH()                 \
	if constexpr (VERBOSE_JUMPS) fprintf(stderr, "Branch 0x%lX >= 0x%lX (decoder=%p)\n", long(pc), long(pc + fi.signed_imm()), decoder); \
	if (LIKELY(!counter.overflowed())) { \
		NEXT_BLOCK(fi.signed_imm(), false);     \
	}                                    \
	pc += fi.signed_imm();               \
	goto check_jump;

#define PERFORM_FORWARD_BRANCH()         \
	if constexpr (VERBOSE_JUMPS) fprintf(stderr, "Fw.Branch 0x%lX >= 0x%lX\n", long(pc), long(pc + fi.signed_imm())); \
	NEXT_BLOCK(fi.signed_imm(), false);

#define OVERFLOW_CHECKED_JUMP() \
	goto check_jump


#if defined(RISCV_ASM_DISPATCH) || defined(RISCV_WASM_DISPATCH)
#define DISPATCH_FUNCNAME simulate_cpp
#else
#define DISPATCH_FUNCNAME simulate
#endif

template <int W> DISPATCH_ATTR
bool CPU<W>::DISPATCH_FUNCNAME(address_t pc, uint64_t inscounter, uint64_t maxcounter)
{
	[[maybe_unused]] static constexpr uint32_t XLEN = W * 8;
	using addr_t  = address_type<W>;
	using saddr_t = signed_address_type<W>;

#ifdef DISPATCH_MODE_THREADED
#include "threaded_bytecode_array.hpp"
#endif

	DecodedExecuteSegment<W>* exec = this->m_exec;
	address_t current_begin = exec->exec_begin();
	address_t current_end   = exec->exec_end();

	DecoderData<W>* exec_decoder = exec->decoder_cache();
	DecoderData<W>* decoder;

	InstrCounter counter{inscounter, maxcounter};

	// We need an execute segment matching current PC
	if (UNLIKELY(!(pc >= current_begin && pc < current_end)))
		goto new_execute_segment;

#  ifdef RISCV_BINARY_TRANSLATION
	// There's a very high chance that the (first) instruction is a translated function
	decoder = &exec_decoder[pc >> DecoderData<W>::SHIFT];
	if (LIKELY(decoder->get_bytecode() == RV32I_BC_TRANSLATOR))
		goto begin_translated_function;
#  endif
#  ifdef RISCV_ASMJIT
	decoder = &exec_decoder[pc >> DecoderData<W>::SHIFT];
	if (LIKELY(decoder->get_bytecode() == RV32I_BC_ASMJIT))
		goto begin_asmjit_function;
#  endif

continue_segment:
	decoder = &exec_decoder[pc >> DecoderData<W>::SHIFT];

	pc += decoder->block_bytes();
	counter.increment_counter(decoder->instruction_count());

#ifdef DISPATCH_MODE_SWITCH_BASED

while (true) {
	switch (decoder->get_bytecode()) {
	#define INSTRUCTION(bc, lbl) case bc:

#else
	goto *computed_opcode[decoder->get_bytecode()];
	#define INSTRUCTION(bc, lbl) lbl:

#endif

#define DECODER()   (*decoder)
#define CPU()       (*this)
#define REG(x)      registers().get()[x]
#define REGISTERS() registers()
#define VECTORS()   registers().rvv()
#define MACHINE()   machine()
#define RECONSTRUCT_PC() ((decoder - exec_decoder) << DecoderData<W>::SHIFT)
#define ENTER_NEW_EXECUTE_SEGMENT() goto new_execute_segment

	/** Instruction handlers **/

#include "bytecode_impl.cpp"


INSTRUCTION(RV32I_BC_SYSTEM, rv32i_system) {
	VIEW_INSTR();
	// Make the current PC visible
	REGISTERS().pc = pc;
	// Make the instruction counters visible
	counter.apply(MACHINE());
	// Invoke SYSTEM
	MACHINE().system(instr);
	// Restore counters
	counter.retrieve_counters(MACHINE());
	if (UNLIKELY(counter.overflowed() || pc != REGISTERS().pc))
	{
		pc = REGISTERS().pc;
		goto check_jump;
	}
	// Overflow-check, next block
	NEXT_BLOCK(4, true);
}

#ifdef RISCV_BINARY_TRANSLATION
INSTRUCTION(RV32I_BC_TRANSLATOR, translated_function) {
	counter.increment_counter(-1);
begin_translated_function:
	auto max = counter.max();
	auto cnt = counter.value();
retry_translated_function:
	// Invoke translated code
	auto bintr_results = 
		exec->unchecked_mapping_at(decoder->instr)(*this, cnt, max, pc);
#ifdef RISCV_LIBTCC
	if (UNLIKELY(CPU().has_current_exception()))
		goto handle_rethrow_exception;
#endif

	pc = REGISTERS().pc;
	cnt = bintr_results.counter;
	max = bintr_results.max_counter;

	if (LIKELY(cnt < max && (pc - current_begin < current_end - current_begin))) {
		if (UNLIKELY(exec->is_stale())) {
			// check_jump would send us back into the segment we just invalidated
			counter.set_counters(cnt, max);
			goto new_execute_segment;
		}
		decoder = &exec_decoder[pc >> DecoderData<W>::SHIFT];
		if (decoder->get_bytecode() == RV32I_BC_TRANSLATOR) {
			goto retry_translated_function;
		}
		counter.set_counters(cnt, max);
		goto continue_segment;
	}
	counter.set_counters(cnt, max);
	goto check_jump;
}
#endif // RISCV_BINARY_TRANSLATION

#ifdef RISCV_ASMJIT
INSTRUCTION(RV32I_BC_ASMJIT, asmjit_function) {
	// Undo the counter increment that continue_segment applied for this entry.
	counter.increment_counter(-int64_t(decoder->instruction_count()));
begin_asmjit_function:
	AjState<W> state { counter.value(), counter.max(), pc };
	state.file_refault_pending = &MACHINE().memory.file_refault_pending_ref();
retry_asmjit_function:
	// Invoke asmjit-generated code. Re-entering here without rebuilding state is
	// correct: the callee already wrote counter, max_counter and pc into it.
	exec->unchecked_asmjit_mapping_at(decoder->instr)(*this, &state);
	pc = state.pc;
	if (LIKELY(state.counter < state.max_counter
		&& (pc - current_begin < current_end - current_begin)))
	{
		decoder = &exec_decoder[pc >> DecoderData<W>::SHIFT];
		if (decoder->get_bytecode() == RV32I_BC_ASMJIT)
			goto retry_asmjit_function;
		counter.set_counters(state.counter, state.max_counter);
		goto continue_segment;
	}
	counter.set_counters(state.counter, state.max_counter);
	if (UNLIKELY(state.max_counter == 0 && CPU().has_current_exception()))
		goto handle_rethrow_exception;
	goto check_jump;
}
#endif // RISCV_ASMJIT

INSTRUCTION(RV32I_BC_SYSCALL, rv32i_syscall) {
	// Make the current PC visible
	REGISTERS().pc = pc;
	// Make the instruction counter(s) visible
	counter.apply(MACHINE());
	// Invoke system call
	MACHINE().system_call(REG(REG_ECALL));
	// Restore counters
	counter.retrieve_counters(MACHINE());
	if (UNLIKELY(counter.overflowed() || pc != REGISTERS().pc))
	{
		// System calls are always full-length instructions
		if constexpr (VERBOSE_JUMPS) {
			if (pc != REGISTERS().pc)
			fprintf(stderr, "SYSCALL jump from 0x%lX to 0x%lX\n",
				long(pc), long(REGISTERS().pc + 4));
		}
		pc = REGISTERS().pc + 4;
		goto check_jump;
	}
	NEXT_BLOCK(4, false);
}

INSTRUCTION(RV32I_BC_DYNCALL, rv32i_dyncall) {
#ifdef RISCV_DYNCALL_PC
	REGISTERS().pc = RECONSTRUCT_PC();
#endif
	counter.apply(MACHINE());
	CPU().execute(DECODER().m_handler, DECODER().instr);
	counter.retrieve_counters(MACHINE());
	if (UNLIKELY(counter.overflowed())) {
		pc = RECONSTRUCT_PC() + 4;
		goto check_jump;
	}
	NEXT_INSTR();
}

INSTRUCTION(RV32I_BC_STOP, rv32i_stop) {
	REGISTERS().pc = pc + 4;
	MACHINE().set_instruction_counter(counter.value());
	return true;
}

#ifdef DISPATCH_MODE_SWITCH_BASED
	default:
		goto execute_invalid;
	} // switch case
} // while loop

#endif

check_jump:
	if (UNLIKELY(counter.overflowed()))
		goto counter_overflow;

	if (LIKELY(pc - current_begin < current_end - current_begin))
		goto continue_segment;
	else
		goto new_execute_segment;

counter_overflow:
#if defined(RISCV_LIBTCC) || defined(RISCV_ASMJIT)
	// We need to check if we have a current exception
	if (UNLIKELY(CPU().has_current_exception()))
		goto handle_rethrow_exception;
#endif

	registers().pc = pc;
	MACHINE().set_instruction_counter(counter.value());

	// Machine stopped normally?
	return counter.max() == 0;

	// Change to a new execute segment
new_execute_segment: {
		auto new_values = this->next_execute_segment(pc);
		exec = new_values.exec;
		pc   = new_values.pc;
		current_begin = exec->exec_begin();
		current_end   = exec->exec_end();
		exec_decoder  = exec->decoder_cache();
		if (UNLIKELY(new_values.penalty != 0)) {
			counter.increment_counter(new_values.penalty);
			if (counter.overflowed())
				goto counter_overflow;
		}
	}
	goto continue_segment;

execute_invalid:
	// Calculate the current PC from the decoder pointer
	pc = (decoder - exec_decoder) << DecoderData<W>::SHIFT;
	// We cannot directly say whether the instruction is truly invalid.
	// It is, for example, possible that the decoder cache encountered
	// mid-stream JIT constants and lost alignment.
	if (decoder->instr == 0 && LIKELY(exec->is_within(pc))) {
		counter.apply(MACHINE());
		pc = this->simulate_undecoded(pc);
		counter.retrieve_counters(MACHINE());
		if (UNLIKELY(exec->is_stale() && !counter.overflowed()))
			goto new_execute_segment;
		goto check_jump;
	}
	MACHINE().set_instruction_counter(counter.value());
	registers().pc = pc;
	trigger_exception(ILLEGAL_OPCODE, decoder->instr);

#if defined(RISCV_LIBTCC) || defined(RISCV_ASMJIT)
handle_rethrow_exception:
	// We have an exception, so we need to rethrow it
	const auto except = CPU().current_exception();
	CPU().clear_current_exception();
	std::rethrow_exception(except);
#endif

} // CPU::simulate_XXX()

} // riscv
