#include "machine.hpp"
#include "decoder_cache.hpp"
#include "internal_common.hpp"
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

#define MUSTTAIL __attribute__((musttail))
#define MUNUSED  [[maybe_unused]]
#define DISPATCH_MODE_TAILCALL
#define INSTRUCTION(bytecode, name) \
	template <int W> __attribute__((preserve_none)) \
	static TcoRet<W> name(DecoderData<W>* d, MUNUSED DecodedExecuteSegment<W>* exec, MUNUSED CPU<W>& cpu, MUNUSED address_type<W> pc, MUNUSED InstrCounter& counter)
#define addr_t  address_type<W>
#define saddr_t signed_address_type<W>
#define XLEN    (8 * W)

#define VIEW_INSTR() \
	auto instr = *(rv32i_instruction *)&d->instr;
#define VIEW_INSTR_AS(name, x) \
	auto&& name = *(x *)&d->instr;
#define EXECUTE_INSTR() \
	computed_opcode<W>[d->get_bytecode()](d, exec, cpu, pc, counter)
#define EXECUTE_CURRENT()              \
	MUSTTAIL return EXECUTE_INSTR();
#define NEXT_INSTR()                   \
	d += (compressed_enabled ? 2 : 1); \
	EXECUTE_CURRENT()
#define NEXT_C_INSTR() \
	d += 1;            \
	EXECUTE_CURRENT()
#define NEXT_INSTR_TO(bc)              \
	d += (compressed_enabled ? 2 : 1); \
	MUSTTAIL return computed_opcode<W>[bc](d, exec, cpu, pc, counter);
#define NEXT_C_INSTR_TO(bc) \
	d += 1;                 \
	MUSTTAIL return computed_opcode<W>[bc](d, exec, cpu, pc, counter);

#define RETURN_VALUES()   \
	pc
#define UNUSED_FUNCTION() \
	cpu.trigger_exception(ILLEGAL_OPCODE);

#define BEGIN_BLOCK()                               \
	pc += d->block_bytes();                         \
	counter.increment_counter(d->instruction_count());
#define NEXT_BLOCK(len, OF)              \
	pc += len;                           \
	d += len >> DecoderData<W>::SHIFT;  \
	if constexpr (OF) {                  \
		OVERFLOW_CHECK();                \
	}									 \
	if constexpr (FUZZING) /* Give OOB-aid to ASAN */          \
	d = &exec->decoder_cache()[pc >> DecoderData<W>::SHIFT];  \
	BEGIN_BLOCK()                        \
	EXECUTE_CURRENT()

#define QUICK_EXEC_CHECK()                                              \
	if (UNLIKELY(!(pc >= exec->exec_begin() && pc < exec->exec_end()))) \
		MUSTTAIL return next_execute_segment(d, exec, cpu, pc, counter);

#define UNCHECKED_JUMP()                                       \
	QUICK_EXEC_CHECK()                                         \
	d = &exec->decoder_cache()[pc >> DecoderData<W>::SHIFT];  \
	BEGIN_BLOCK()                                              \
	EXECUTE_CURRENT()
#define OVERFLOW_CHECK()                            \
	if (UNLIKELY(counter.overflowed())) \
		return RETURN_VALUES();

#define PERFORM_BRANCH()                \
	if constexpr (VERBOSE_JUMPS) {      \
		printf("Branch from 0x%lX to 0x%lX\n", \
			pc, pc + fi.signed_imm());  \
	}                                   \
	pc += fi.signed_imm();              \
	d += fi.signed_imm() >> DecoderData<W>::SHIFT; \
	OVERFLOW_CHECK()                    \
	BEGIN_BLOCK()                       \
	EXECUTE_CURRENT()

#define PERFORM_FORWARD_BRANCH()        \
	if constexpr (VERBOSE_JUMPS) {      \
		printf("Fwd. Branch from 0x%lX to 0x%lX\n", \
			pc, pc + fi.signed_imm());  \
	}                                   \
	NEXT_BLOCK(fi.signed_imm(), false)

#define OVERFLOW_CHECKED_JUMP() \
	OVERFLOW_CHECK(); \
	UNCHECKED_JUMP();


namespace riscv
{
	static constexpr bool VERBOSE_JUMPS = riscv::verbose_branches_enabled;
#ifdef FUZZING_BUILD_MODE_UNSAFE_FOR_PRODUCTION
	static constexpr bool FUZZING = true;
#else
	static constexpr bool FUZZING = false;
#endif

	template <int W> static inline
	DecodedExecuteSegment<W>* resolve_execute_segment(CPU<W>& cpu, address_type<W>& pc, InstrCounter& counter)
	{
		// Change execute segment
		auto results = cpu.next_execute_segment(pc);
		// Restore PC
		pc = results.pc;
		counter.increment_counter(results.penalty);
		return results.exec;
	}

	template <int W>
	using TcoRet = address_type<W>;

	template <int W>
	using DecoderFunc =  __attribute__((preserve_none)) TcoRet<W>(*)(DecoderData<W>*, DecodedExecuteSegment<W>*, CPU<W> &, address_type<W> pc, InstrCounter& counter);
	namespace {
		template <int W>
		extern const DecoderFunc<W> computed_opcode[BYTECODES_MAX];
	}

#define DECODER()   (*d)
#define CPU()       cpu
#define REG(x)      cpu.reg(x)
#define REGISTERS() cpu.registers()
#define VECTORS()   cpu.registers().rvv()
#define MACHINE()   cpu.machine()
#define RECONSTRUCT_PC() ((d - exec->decoder_cache()) << DecoderData<W>::SHIFT)
#define ENTER_NEW_EXECUTE_SEGMENT()                            \
	exec = resolve_execute_segment<W>(cpu, pc, counter);       \
	OVERFLOW_CHECK();                                          \
	d = &exec->decoder_cache()[pc >> DecoderData<W>::SHIFT];   \
	BEGIN_BLOCK();                                             \
	EXECUTE_CURRENT();


#include "bytecode_impl.cpp"

	INSTRUCTION(RV32I_BC_STOP, rv32i_stop)
	{
		(void) d;
		pc += 4; // Complete STOP instruction
		counter.stop();
		return RETURN_VALUES();
	}

	INSTRUCTION(RV32I_BC_SYSCALL, rv32i_syscall)
	{
		// Make the current PC visible
		cpu.registers().pc = pc;
		// Make the instruction counters visible
		counter.apply(MACHINE());
		// Invoke system call
		cpu.machine().system_call(cpu.reg(REG_ECALL));
		// Restore both counters
		counter.retrieve_counters(MACHINE());
		// Check for signs of stopping/overflow or PC diverging
		if (UNLIKELY(counter.overflowed() || pc != cpu.registers().pc))
		{
			pc = cpu.registers().pc + 4;
			OVERFLOW_CHECKED_JUMP();
		}
		NEXT_BLOCK(4, false);
	}

	INSTRUCTION(RV32I_BC_DYNCALL, rv32i_dyncall)
	{
#ifdef RISCV_DYNCALL_PC
		cpu.registers().pc = RECONSTRUCT_PC();
#endif
		counter.apply(MACHINE());
		cpu.execute(d->m_handler, d->instr);
		counter.retrieve_counters(MACHINE());
		if (UNLIKELY(counter.overflowed()))
			return RECONSTRUCT_PC() + 4;
		NEXT_INSTR();
	}

#ifdef RISCV_BINARY_TRANSLATION
	INSTRUCTION(RV32I_BC_TRANSLATOR, translated_function) {
		VIEW_INSTR();
		auto new_values = 
			exec->mapping_at(instr.whole)(CPU(), counter.value()-1, counter.max(), pc);
#ifdef RISCV_LIBTCC
		if (UNLIKELY(CPU().has_current_exception())) {
			const auto except = CPU().current_exception();
			CPU().clear_current_exception();
			std::rethrow_exception(except);
		}
#endif
		counter.set_counters(new_values.counter, new_values.max_counter);
		pc = REGISTERS().pc;
		OVERFLOW_CHECK();
		UNCHECKED_JUMP();
	}
#endif

#ifdef RISCV_ASMJIT
	INSTRUCTION(RV32I_BC_ASMJIT, asmjit_function) {
		AjState<W> state { counter.value() - d->instruction_count(), counter.max(), pc };
		state.file_refault_pending = &machine.memory.file_refault_pending_ref();
		do {
			exec->unchecked_asmjit_mapping_at(d->instr)(cpu, &state);
			if (UNLIKELY(state.max_counter == 0 && cpu.has_current_exception())) {
				const auto except = cpu.current_exception();
				cpu.clear_current_exception();
				std::rethrow_exception(except);
			}
			pc = state.pc;
			if (UNLIKELY(!(pc >= exec->exec_begin() && pc < exec->exec_end())))
				break;
			d = &exec->decoder_cache()[pc >> DecoderData<W>::SHIFT];
		} while (state.counter < state.max_counter && d->get_bytecode() == RV32I_BC_ASMJIT);
		counter.set_counters(state.counter, state.max_counter);
		OVERFLOW_CHECK();
		UNCHECKED_JUMP();
	}
#endif

	INSTRUCTION(RV32I_BC_SYSTEM, rv32i_system) {
		VIEW_INSTR();
		// Make the current PC visible
		cpu.registers().pc = pc;
		// Make the instruction counter visible
		counter.apply(MACHINE());
		// Invoke SYSTEM
		cpu.machine().system(instr);
		// Restore counters (EBREAK handlers and the libc fast-path penalize)
		counter.retrieve_counters(MACHINE());
		// Stopping, or a changed PC, continues at the current PC,
		// like cpu_dispatch.cpp
		if (UNLIKELY(counter.overflowed() || pc != cpu.registers().pc))
		{
			pc = cpu.registers().pc;
			OVERFLOW_CHECKED_JUMP();
		}
		NEXT_BLOCK(4, false);
	}

	INSTRUCTION(0, next_execute_segment) {
		// A helper function to change execute segment
		exec = resolve_execute_segment<W>(cpu, pc, counter);
		OVERFLOW_CHECK();
		d = &exec->decoder_cache()[pc >> DecoderData<W>::SHIFT];
		BEGIN_BLOCK();
		EXECUTE_CURRENT();
	}

	INSTRUCTION(RV32I_BC_INVALID, execute_invalid)
	{
		// Calculate the current PC (mid block)
		pc = (d - exec->decoder_cache()) << DecoderData<W>::SHIFT;
		// See the same fallback in cpu_dispatch.cpp
		if (d->instr == 0 && LIKELY(exec->is_within(pc))) {
			counter.apply(MACHINE());
			pc = cpu.simulate_undecoded(pc);
			counter.retrieve_counters(MACHINE());
			OVERFLOW_CHECK();
			if (UNLIKELY(exec->is_stale())) {
				exec = resolve_execute_segment<W>(cpu, pc, counter);
				OVERFLOW_CHECK();
			}
			UNCHECKED_JUMP();
		}
		MACHINE().set_instruction_counter(counter.value());
		cpu.registers().pc = pc;
		cpu.trigger_exception(ILLEGAL_OPCODE, d->instr);
	}

	namespace
	{
		template <int W>
		static const DecoderFunc<W> computed_opcode[BYTECODES_MAX] = {
		[RV32I_BC_INVALID] = execute_invalid,
		[RV32I_BC_ADDI]    = rv32i_addi,
		[RV32I_BC_LI]      = rv32i_li,
		[RV32I_BC_MV]      = rv32i_mv,
		[RV32I_BC_SLLI]    = rv32i_slli,
		[RV32I_BC_SLTI]    = rv32i_slti,
		[RV32I_BC_SLTIU]   = rv32i_sltiu,
		[RV32I_BC_XORI]    = rv32i_xori,
		[RV32I_BC_SRLI]    = rv32i_srli,
		[RV32I_BC_SRAI]    = rv32i_srai,
		[RV32I_BC_ORI]     = rv32i_ori,
		[RV32I_BC_ANDI]    = rv32i_andi,

		[RV32I_BC_LUI]     = rv32i_lui,
		[RV32I_BC_AUIPC]   = rv32i_auipc,

		[RV32I_BC_LDB]     = rv32i_ldb,
		[RV32I_BC_LDBU]    = rv32i_ldbu,
		[RV32I_BC_LDH]     = rv32i_ldh,
		[RV32I_BC_LDHU]    = rv32i_ldhu,
		[RV32I_BC_LDW]     = rv32i_ldw,

		[RV32I_BC_STB]     = rv32i_stb,
		[RV32I_BC_STH]     = rv32i_sth,
		[RV32I_BC_STW]     = rv32i_stw,

#ifdef RISCV_64I
		[RV32I_BC_LDWU]    = rv32i_ldwu,
		[RV32I_BC_LDD]     = rv32i_ldd,
		[RV32I_BC_STD]     = rv32i_std,
#endif

		[RV32I_BC_BEQ]     = rv32i_beq,
		[RV32I_BC_BNE]     = rv32i_bne,
		[RV32I_BC_BLT]     = rv32i_blt,
		[RV32I_BC_BGE]     = rv32i_bge,
		[RV32I_BC_BLTU]    = rv32i_bltu,
		[RV32I_BC_BGEU]    = rv32i_bgeu,
		[RV32I_BC_BEQ_FW]  = rv32i_beq_fw,
		[RV32I_BC_BNE_FW]  = rv32i_bne_fw,

		[RV32I_BC_JAL]     = rv32i_jal,
		[RV32I_BC_JALR]    = rv32i_jalr,
		[RV32I_BC_FAST_JAL] = rv32i_fast_jal,
		[RV32I_BC_FAST_CALL] = rv32i_fast_call,

		[RV32I_BC_OP_ADD]  = rv32i_op_add,
		[RV32I_BC_OP_SUB]  = rv32i_op_sub,
		[RV32I_BC_OP_SLL]  = rv32i_op_sll,
		[RV32I_BC_OP_SLT]  = rv32i_op_slt,
		[RV32I_BC_OP_SLTU] = rv32i_op_sltu,
		[RV32I_BC_OP_XOR]  = rv32i_op_xor,
		[RV32I_BC_OP_SRL]  = rv32i_op_srl,
		[RV32I_BC_OP_OR]   = rv32i_op_or,
		[RV32I_BC_OP_AND]  = rv32i_op_and,
		[RV32I_BC_OP_MUL]  = rv32i_op_mul,
		[RV32I_BC_OP_DIV]  = rv32i_op_div,
		[RV32I_BC_OP_DIVU] = rv32i_op_divu,
		[RV32I_BC_OP_REM]  = rv32i_op_rem,
		[RV32I_BC_OP_REMU] = rv32i_op_remu,
		[RV32I_BC_OP_SRA]  = rv32i_op_sra,
		[RV32I_BC_OP_ZEXT_H] = rv32i_op_zext_h,
		[RV32I_BC_OP_SH1ADD] = rv32i_op_sh1add,
		[RV32I_BC_OP_SH2ADD] = rv32i_op_sh2add,
		[RV32I_BC_OP_SH3ADD] = rv32i_op_sh3add,

		[RV32I_BC_SEXT_B] = rv32i_sext_b,
		[RV32I_BC_SEXT_H] = rv32i_sext_h,
		[RV32I_BC_BSETI]  = rv32i_bseti,
		[RV32I_BC_BEXTI]  = rv32i_bexti,
		[RV32I_BC_RORI] = rv32i_rori,
		[RV32I_BC_OP_ANDN] = rv32i_op_andn,
		[RV32I_BC_OP_MIN] = rv32i_op_min,
		[RV32I_BC_OP_MINU] = rv32i_op_minu,
		[RV32I_BC_OP_MAX] = rv32i_op_max,
		[RV32I_BC_OP_MAXU] = rv32i_op_maxu,

#ifdef RISCV_64I
		[RV64I_BC_ADDIW]  = rv64i_addiw,
		[RV64I_BC_SLLIW]  = rv64i_slliw,
		[RV64I_BC_SRLIW]  = rv64i_srliw,
		[RV64I_BC_SRAIW]  = rv64i_sraiw,
		[RV64I_BC_OP_ADDW] = rv64i_op_addw,
		[RV64I_BC_OP_SUBW] = rv64i_op_subw,
		[RV64I_BC_OP_MULW] = rv64i_op_mulw,
		[RV64I_BC_OP_ADD_UW] = rv64i_op_add_uw,
		[RV64I_BC_OP_SH1ADD_UW] = rv64i_op_sh1add_uw,
		[RV64I_BC_OP_SH2ADD_UW] = rv64i_op_sh2add_uw,
		[RV64I_BC_RORIW] = rv64i_roriw,
		[RV64I_BC_OP_SLLW] = rv64i_op_sllw,
		[RV64I_BC_OP_SRLW] = rv64i_op_srlw,
#endif // RISCV_64I

#ifdef RISCV_EXT_COMPRESSED
		[RV32C_BC_ADDI]     = rv32c_addi,
		[RV32C_BC_LI]       = rv32c_addi,
		[RV32C_BC_MV]       = rv32c_mv,
		[RV32C_BC_SLLI]     = rv32c_slli,
		[RV32C_BC_BEQZ]     = rv32c_beqz,
		[RV32C_BC_BNEZ]     = rv32c_bnez,
		[RV32C_BC_JMP]      = rv32c_jmp,
		[RV32C_BC_JR]       = rv32c_jr,
		[RV32C_BC_JAL_ADDIW]= rv32c_jal_addiw,
		[RV32C_BC_JALR]     = rv32c_jalr,
		[RV32C_BC_LDD]      = rv32c_ldd,
		[RV32C_BC_STD]      = rv32c_std,
		[RV32C_BC_LDW]      = rv32c_ldw,
		[RV32C_BC_STW]      = rv32c_stw,
		[RV32C_BC_SRLI]     = rv32c_srli,
		[RV32C_BC_ANDI]     = rv32c_andi,
		[RV32C_BC_ADD]      = rv32c_add,
		[RV32C_BC_XOR]      = rv32c_xor,
		[RV32C_BC_OR]       = rv32c_or,
		[RV32C_BC_LUI]      = rv32c_lui,
		[RV32C_BC_FLD]      = rv32c_fld,
		[RV32C_BC_FSD]      = rv32c_fsd,
		[RV32C_BC_FLW]      = rv32c_flw,
		[RV32C_BC_FSW]      = rv32c_fsw,
		[RV32C_BC_SRAI]     = rv32c_srai,
		[RV32C_BC_SUB]      = rv32c_sub,
		[RV32C_BC_AND]      = rv32c_and,
		[RV32C_BC_SUBW]     = rv32c_subw,
		[RV32C_BC_ADDW]     = rv32c_addw,
		[RV32C_BC_FUNCTION] = rv32c_func,
#endif

		[RV32I_BC_SYSCALL] = rv32i_syscall,
		[RV32I_BC_DYNCALL] = rv32i_dyncall,
		[RV32I_BC_STOP]    = rv32i_stop,

		[RV32F_BC_FLW]     = rv32i_flw,
		[RV32F_BC_FLD]     = rv32i_fld,
		[RV32F_BC_FSW]     = rv32i_fsw,
		[RV32F_BC_FSD]     = rv32i_fsd,
		[RV32F_BC_FADD]    = rv32f_fadd,
		[RV32F_BC_FSUB]    = rv32f_fsub,
		[RV32F_BC_FMUL]    = rv32f_fmul,
		[RV32F_BC_FDIV]    = rv32f_fdiv,
		[RV32F_BC_FMADD]   = rv32f_fmadd,
		[RV32F_BC_FMSUB] = rv32f_fmsub,
		[RV32I_BC_FUNCTION] = execute_decoded_function,
		[RV32I_BC_FUNCBLOCK] = execute_function_block,
#ifdef RISCV_BINARY_TRANSLATION
		[RV32I_BC_TRANSLATOR] = translated_function,
#endif
#ifdef RISCV_ASMJIT
		[RV32I_BC_ASMJIT] = asmjit_function,
#endif
		[RV32I_BC_LIVEPATCH] = execute_livepatch,
		[RV32I_BC_SYSTEM]  = rv32i_system,
#define FUSED_PAIR(name, a, b, A, B, G) RISCV_FUSED_IF_ ## G([RV32I_BC_F_ ## name] = rv_fused_ ## name,)
#include "fused_pairs.inc"
#undef FUSED_PAIR
		};
	}

	template <int W> inline RISCV_HOT_PATH()
	bool CPU<W>::simulate(address_t pc, uint64_t inscounter, uint64_t maxcounter)
	{
		InstrCounter counter{inscounter, maxcounter};

		auto* exec = this->m_exec;

		// We need an execute segment matching current PC
		if (UNLIKELY(!(pc >= exec->exec_begin() && pc < exec->exec_end())))
		{
			auto results = this->next_execute_segment(pc);
			exec = results.exec;
			pc   = results.pc;
			counter.increment_counter(results.penalty);
			if (UNLIKELY(counter.overflowed())) {
				this->registers().pc = pc;
				machine().set_instruction_counter(counter.value());
				return counter.max() == 0;
			}
		}

		DecoderData<W>* exec_decoder = exec->decoder_cache();
		auto* d = &exec_decoder[pc >> DecoderData<W>::SHIFT];
		auto& cpu = *this;

		BEGIN_BLOCK();

		const addr_t new_pc = EXECUTE_INSTR();

		cpu.registers().pc = new_pc;
		MACHINE().set_instruction_counter(counter.value());

		// Machine stopped normally?
		return counter.max() == 0;

	} // CPU::simulate()

	template <int W>
	void CPU<W>::simulate_inaccurate(address_t pc)
	{
		machine().set_instruction_counter(0);
		machine().set_max_instructions(UINT64_MAX);
		InstrCounter counter{0, UINT64_MAX};

		auto* exec = this->m_exec;

		// We need an execute segment matching current PC
		if (UNLIKELY(!(pc >= exec->exec_begin() && pc < exec->exec_end())))
		{
			auto results = this->next_execute_segment(pc);
			exec = results.exec;
			pc   = results.pc;
		}

		DecoderData<W>* exec_decoder = exec->decoder_cache();
		auto* d = &exec_decoder[pc >> DecoderData<W>::SHIFT];
		auto& cpu = *this;

		BEGIN_BLOCK();

		const addr_t new_pc = EXECUTE_INSTR();

		cpu.registers().pc = new_pc;
	}

	INSTANTIATE_32_IF_ENABLED(CPU);
	INSTANTIATE_64_IF_ENABLED(CPU);
	INSTANTIATE_128_IF_ENABLED(CPU);
} // riscv
