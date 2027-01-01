#include "internal_common.hpp"
#include "machine.hpp"
#include "decoder_cache.hpp"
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
#undef VIEW_INSTR
#undef VIEW_INSTR_AS
#undef NEXT_INSTR
#undef NEXT_C_INSTR
#undef NEXT_INSTR_TO
#undef NEXT_C_INSTR_TO
#undef NEXT_BLOCK
#undef SAFE_INSTR_NEXT
#undef NEXT_SEGMENT
#undef PERFORM_BRANCH
#undef PERFORM_FORWARD_BRANCH
#undef OVERFLOW_CHECKED_JUMP
#define INACCURATE_DISPATCH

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

#define NEXT_BLOCK(len, OF)                                    \
	pc += len;                                                 \
	decoder += len >> DecoderData<W>::SHIFT;                  \
	if constexpr (FUZZING) /* Give OOB-aid to ASAN */          \
		decoder = &exec_decoder[pc >> DecoderData<W>::SHIFT]; \
	pc += decoder->block_bytes();                              \
	EXECUTE_INSTR();

#define SAFE_INSTR_NEXT(len)                  \
	pc += len;                                \
	decoder += len >> DecoderData<W>::SHIFT;

#define NEXT_SEGMENT()                                       \
	decoder = &exec_decoder[pc >> DecoderData<W>::SHIFT];   \
	pc += decoder->block_bytes();                            \
	EXECUTE_INSTR();

#define PERFORM_BRANCH()                                                                                        \
	if constexpr (VERBOSE_JUMPS)                                                                                \
		fprintf(stderr, "Branch 0x%lX >= 0x%lX (decoder=%p)\n", long(pc), long(pc + fi.signed_imm()), decoder); \
	NEXT_BLOCK(fi.signed_imm(), false);

#define PERFORM_FORWARD_BRANCH PERFORM_BRANCH

#define OVERFLOW_CHECKED_JUMP()                                   \
	if (LIKELY(pc - exec->exec_begin() < exec->exec_end() - exec->exec_begin())) \
		goto continue_segment;                                    \
	else                                                          \
		goto new_execute_segment;

#ifdef RISCV_WASM_DISPATCH
#define INACCURATE_FUNCNAME simulate_inaccurate_cpp
#else
#define INACCURATE_FUNCNAME simulate_inaccurate
#endif
	template <int W>
	DISPATCH_ATTR void CPU<W>::INACCURATE_FUNCNAME(address_t pc)
	{
		[[maybe_unused]] static constexpr uint32_t XLEN = W * 8;
		using addr_t = address_type<W>;
		using saddr_t = signed_address_type<W>;

#ifdef DISPATCH_MODE_THREADED
#include "threaded_bytecode_array.hpp"
#endif

		machine().set_instruction_counter(0);
		machine().set_max_instructions(UINT64_MAX);

		DecodedExecuteSegment<W> *exec = this->m_exec;
		DecoderData<W> *exec_decoder = exec->decoder_cache();
		DecoderData<W> *decoder;

		// We need an execute segment matching current PC
		if (UNLIKELY(!(pc >= exec->exec_begin() && pc < exec->exec_end())))
			goto new_execute_segment;

#ifdef RISCV_BINARY_TRANSLATION
		// There's a very high chance that the (first) instruction is a translated function
		decoder = &exec_decoder[pc >> DecoderData<W>::SHIFT];
		if (LIKELY(decoder->get_bytecode() == RV32I_BC_TRANSLATOR))
			goto retry_translated_function;
#endif
#ifdef RISCV_ASMJIT
		decoder = &exec_decoder[pc >> DecoderData<W>::SHIFT];
		if (LIKELY(decoder->get_bytecode() == RV32I_BC_ASMJIT))
			goto begin_asmjit_function;
#endif

	continue_segment:
		decoder = &exec_decoder[pc >> DecoderData<W>::SHIFT];

		pc += decoder->block_bytes();

#ifdef DISPATCH_MODE_SWITCH_BASED

		while (true)
		{
			switch (decoder->get_bytecode())
			{
#define INSTRUCTION(bc, lbl) case bc:

#else
		goto *computed_opcode[decoder->get_bytecode()];
#define INSTRUCTION(bc, lbl) \
	lbl:

#endif

#define DECODER() (*decoder)
#define CPU() (*this)
#define REG(x) registers().get()[x]
#define REGISTERS() registers()
#define VECTORS() registers().rvv()
#define MACHINE() machine()
#define RECONSTRUCT_PC() ((decoder - exec_decoder) << DecoderData<W>::SHIFT)
#define ENTER_NEW_EXECUTE_SEGMENT() goto new_execute_segment

/** Instruction handlers **/

#include "bytecode_impl.cpp"


INSTRUCTION(RV32I_BC_SYSTEM, rv32i_system)
{
	VIEW_INSTR();
	// Make the current PC visible
	REGISTERS().pc = pc;
	// Invoke SYSTEM
	MACHINE().system(instr);
	// Check if we need to jump
	if (UNLIKELY(pc != REGISTERS().pc))
	{
		pc = REGISTERS().pc;
		goto check_jump;
	}
	// Overflow-check, next block
	NEXT_BLOCK(4, true);
}

#ifdef RISCV_BINARY_TRANSLATION
INSTRUCTION(RV32I_BC_TRANSLATOR, translated_function)
{
retry_translated_function:
	// Invoke translated code
	auto bintr_results =
		exec->unchecked_mapping_at(decoder->instr)(*this, 0, ~0ULL, pc);
#ifdef RISCV_LIBTCC
	if (UNLIKELY(CPU().has_current_exception()))
		goto handle_rethrow_exception;
#endif
	if (bintr_results.max_counter == 0) {
		return;
	}

	pc = REGISTERS().pc;
	if (LIKELY(bintr_results.max_counter != 0 && (pc - exec->exec_begin() < exec->exec_end() - exec->exec_begin())))
	{
		if (UNLIKELY(exec->is_stale()))
			goto new_execute_segment;
		decoder = &exec_decoder[pc >> DecoderData<W>::SHIFT];
		if (decoder->get_bytecode() == RV32I_BC_TRANSLATOR) {
			goto retry_translated_function;
		}
#ifdef RISCV_DEBUG
		if (exec->is_recording_slowpaths())
			exec->insert_slowpath_address(pc);
#endif
		goto continue_segment;
	} else
		goto check_jump;
}
#endif // RISCV_BINARY_TRANSLATION

#ifdef RISCV_ASMJIT
INSTRUCTION(RV32I_BC_ASMJIT, asmjit_function)
{
begin_asmjit_function:
	// The inaccurate dispatch does not count instructions, so the region only
	// ever exits on control flow it cannot handle, or when a helper faults.
	AjState<W> state { 0, ~0ULL, pc };
	state.file_refault_pending = &MACHINE().memory.file_refault_pending_ref();
retry_asmjit_function:
	exec->unchecked_asmjit_mapping_at(decoder->instr)(*this, &state);
	if (UNLIKELY(state.max_counter == 0)) {
		if (UNLIKELY(CPU().has_current_exception()))
			goto handle_rethrow_exception;
		return;
	}
	pc = state.pc;
	if (LIKELY(pc - exec->exec_begin() < exec->exec_end() - exec->exec_begin())) {
		decoder = &exec_decoder[pc >> DecoderData<W>::SHIFT];
		if (decoder->get_bytecode() == RV32I_BC_ASMJIT)
			goto retry_asmjit_function;
		goto continue_segment;
	}
	goto check_jump;
}
#endif // RISCV_ASMJIT

INSTRUCTION(RV32I_BC_SYSCALL, rv32i_syscall)
{
	// Make the current PC visible
	REGISTERS().pc = pc;
	// Invoke system call
	MACHINE().system_call(REG(REG_ECALL));
	if (MACHINE().stopped())
		return;
	else if (UNLIKELY(pc != REGISTERS().pc))
	{
		// System calls are always full-length instructions
		if constexpr (VERBOSE_JUMPS)
		{
			if (pc != REGISTERS().pc)
				fprintf(stderr, "SYSCALL jump from 0x%lX to 0x%lX\n",
						long(pc), long(REGISTERS().pc + 4));
		}
		pc = REGISTERS().pc + 4;
		goto check_jump;
	}
	NEXT_BLOCK(4, false);
}

INSTRUCTION(RV32I_BC_DYNCALL, rv32i_dyncall)
{
#ifdef RISCV_DYNCALL_PC
	REGISTERS().pc = RECONSTRUCT_PC();
#endif
	CPU().execute(DECODER().m_handler, DECODER().instr);
	NEXT_INSTR();
}

INSTRUCTION(RV32I_BC_STOP, rv32i_stop)
{
	REGISTERS().pc = pc + 4;
	return;
}

#ifdef DISPATCH_MODE_SWITCH_BASED
			default:
				goto execute_invalid;
			} // switch case
		} // while loop

#endif

	check_jump:
		if (LIKELY(pc - exec->exec_begin() < exec->exec_end() - exec->exec_begin()))
			goto continue_segment;

		// Change to a new execute segment
	new_execute_segment:
	{
		auto new_values = this->next_execute_segment(pc);
		exec = new_values.exec;
		pc = new_values.pc;
		exec_decoder = exec->decoder_cache();
	}
		goto continue_segment;

	execute_invalid:
		// Calculate the current PC from the decoder pointer
		pc = (decoder - exec_decoder) << DecoderData<W>::SHIFT;
		// See the same fallback in cpu_dispatch.cpp
		if (decoder->instr == 0 && LIKELY(exec->is_within(pc))) {
			pc = this->simulate_undecoded(pc);
			if (MACHINE().stopped())
				return;
			if (UNLIKELY(exec->is_stale()))
				goto new_execute_segment;
			goto check_jump;
		}
		registers().pc = pc;
		trigger_exception(ILLEGAL_OPCODE, decoder->instr);

#if (defined(RISCV_BINARY_TRANSLATION) && defined(RISCV_LIBTCC)) || defined(RISCV_ASMJIT)
	handle_rethrow_exception:
		// We have an exception, so we need to rethrow it
		const auto except = CPU().current_exception();
		CPU().clear_current_exception();
		std::rethrow_exception(except);
#endif

	} // CPU::simulate_inaccurate()

} // riscv
