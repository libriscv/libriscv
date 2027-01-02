#include <catch2/catch_test_macros.hpp>
#include <libriscv/machine.hpp>
#include <libriscv/dyncall.hpp>
#include <libriscv/rv32i_instr.hpp>
#include <libriscv/decoded_exec_segment.hpp>
#include <array>
using namespace riscv;
extern std::vector<uint8_t> build_and_load(const std::string&, const std::string&, bool);

TEST_CASE("Counted dyncall FP flag encoding", "[Dyncall]") {
	for (unsigned funct3 = 0; funct3 < 8; funct3++)
	for (unsigned rd = 0; rd < 32; rd++)
	for (unsigned rs1 = 0; rs1 < 32; rs1++) {
		const uint32_t word = (4095u << 20) | (rs1 << 15) | (funct3 << 12) | (rd << 7) | 0x5b;
		const bool legacy = funct3 == 0 && rd == 0 && rs1 == 0;
		const bool counted = funct3 == 7 && rd >= 16 && rd <= 24 &&
			((rs1 >= 24 && rs1 <= 26) || (rs1 >= 28 && rs1 <= 30));
		REQUIRE(Dyncall::valid(word) == (legacy || counted));
		if (counted) {
			REQUIRE(Dyncall::inputs(word) == (rd & 15));
			REQUIRE(Dyncall::outputs(word) == (rs1 & 3));
			REQUIRE(Dyncall::floats(word) == bool(rs1 & 4));
			REQUIRE(Dyncall::encode(4095, rd & 15, rs1 & 3, rs1 & 4) == word);
		}
	}
	REQUIRE(Dyncall::floats(Dyncall::opcode));
	REQUIRE(Dyncall::floats(Dyncall::encode(0, 1, 1)));
}

namespace {
// A dyncall's handler sees its exact PC with RISCV_DYNCALL_PC, and always
// in asmjit code, where the call goes through an out-of-line helper anyway.
bool dyncall_pc_is_exact([[maybe_unused]] const Machine<RISCV64>& machine) {
#ifdef RISCV_DYNCALL_PC
	return true;
#elif defined(RISCV_ASMJIT)
	return machine.cpu.current_execute_segment().is_asmjit_translated();
#else
	return false;
#endif
}
struct CallState { unsigned calls = 0, scenario = 0; };
const Instruction<RISCV64> call_handler {
	[](CPU<RISCV64>& cpu, rv32i_instruction i) {
		auto& machine = cpu.machine();
		auto& state = *machine.get_userdata<CallState>();
		state.calls++;
		cpu.reg(REG_ARG0) += 7;
		if (i.Itype.imm == 501) {
			double sum = 0;
			for (unsigned r = REG_FA0; r < REG_FA0 + 8; r++)
				sum += cpu.registers().getfl(r).f64;
			cpu.registers().getfl(REG_FA0).f64 = sum / 16;
			cpu.registers().getfl(REG_FA0 + 1).f64 = sum / 32;
		}
		if (state.scenario == 1) machine.penalize(100000);
		if (state.scenario == 2) machine.stop();
		if (state.scenario == 3) cpu.trigger_exception(ILLEGAL_OPERATION);
	},
	[](char* buffer, size_t len, const CPU<RISCV64>&, rv32i_instruction) {
		return snprintf(buffer, len, "Test dyncall");
	}
};
}

TEST_CASE("Counted integer calls preserve live FP values", "[Dyncall]") {
	const auto previous = CPU<RISCV64>::on_unimplemented_instruction;
	struct Restore {
		decltype(previous) callback;
		~Restore() { CPU<RISCV64>::on_unimplemented_instruction = callback; }
	} restore{previous};
	CPU<RISCV64>::on_unimplemented_instruction = [](rv32i_instruction i) -> const Instruction<RISCV64>& {
		if (Dyncall::valid(i.whole) && (i.Itype.imm == 500 || i.Itype.imm == 501) &&
			(!Dyncall::is_counted(i.whole) || (Dyncall::inputs(i.whole) == 1 && Dyncall::outputs(i.whole) == 1)) &&
			(i.Itype.imm != 501 || Dyncall::floats(i.whole))) return call_handler;
		return CPU<RISCV64>::get_unimplemented_instruction();
	};
	for (const uint32_t word : {Dyncall::encode(500, 1, 1, false),
		Dyncall::encode(500, 1, 1), (500u << 20) | Dyncall::opcode,
		Dyncall::encode(501, 1, 1, false)}) {
		// Dirty every FP argument and a non-argument. Each loop also mixes in
		// an FP-enabled handler, and a branch skips an integer call.
		std::string body = "li t0, 7\n1:\naddi a0, a0, 1\n";
		for (unsigned r = 10; r < 18; r++)
			body += "fadd.d f" + std::to_string(r) + ", f" + std::to_string(r) + ", f31\n";
		body += "fadd.d f2, f2, f31\n.word " + std::to_string(word) + "\n";
		body += ".word " + std::to_string(Dyncall::encode(501, 1, 1)) + "\n";
		body += "andi t1, t0, 1\nbeqz t1, 2f\n.word " + std::to_string(word) + "\n2:\n";
		body += "addi t0, t0, -1\nbnez t0, 1b\n.word 0x7ff00073\n";
		std::string source = "__attribute__((naked)) void _start(void) { __asm__ volatile(\"";
		for (char c : body) source += c == '\n' ? "\\n" : std::string(1, c);
		source += "\"); }";
		// The guest is hand-written assembly, so pin it to GCC: Zig rejects -march=rv64g.
		const char* cc = getenv("RVVCC");
		setenv("RCC", cc ? cc : "riscv64-linux-gnu-gcc-14", 1);
		const auto binary = build_and_load(source, "-nostdlib -static -march=rv64g -mabi=lp64d -Wl,-e,_start", false);
		for (unsigned scenario = 0; scenario < 4; scenario++) {
			std::array<uint64_t, 32> expected_gpr{};
			std::array<int64_t, 32> expected_fp{};
			uint64_t expected_pc = 0, expected_counter = 0;
			unsigned expected_calls = 0;
			int expected_exception = -1;
			for (bool translated : {false, true}) {
#if !defined(RISCV_ASMJIT) && !defined(RISCV_BINARY_TRANSLATION)
				if (translated) continue;
#endif
				MachineOptions<RISCV64> options;
				options.memory_max = 8u << 20;
				options.use_shared_execute_segments = false;
#ifdef RISCV_BINARY_TRANSLATION
				options.translate_enabled = translated;
				options.translation_cache = false;
				options.translate_enable_embedded = false;
#endif
#ifdef RISCV_ASMJIT
				options.asmjit_enabled = translated;
#endif
				Machine<RISCV64> machine(binary, options);
#if defined(RISCV_ASMJIT) || defined(RISCV_BINARY_TRANSLATION)
				if (translated) REQUIRE((machine.cpu.current_execute_segment().is_binary_translated() ||
					machine.cpu.current_execute_segment().is_asmjit_translated()));
#endif
				CallState state{0, scenario};
				machine.set_userdata(&state);
				for (unsigned r = 0; r < 32; r++) machine.cpu.registers().getfl(r).f64 = r + 0.25;
				int exception = -1;
				try { machine.simulate(10000); }
				catch (const MachineException& e) { exception = e.type(); }
				CAPTURE(word, scenario, translated, state.calls, exception);
				if (scenario == 1 || scenario == 2) {
					const bool invalid = (word >> 20) == 501;
					REQUIRE(state.calls == (invalid ? 0 : 1));
					REQUIRE(exception == (invalid ? UNIMPLEMENTED_INSTRUCTION : scenario == 1 ? MAX_INSTRUCTIONS_REACHED : -1));
					REQUIRE(machine.cpu.reg(REG_ARG0) == (invalid ? 1 : 8));
					for (unsigned r = 0; r < 32; r++)
						REQUIRE(machine.cpu.registers().getfl(r).f64 == r + 0.25 +
							((r == 2 || (r >= 10 && r < 18)) ? 31.25 : 0.0));
					continue;
				}
				for (unsigned r = 0; r < 32; r++) {
					CAPTURE(r);
					if (!translated) {
						expected_gpr[r] = machine.cpu.reg(r);
						expected_fp[r] = machine.cpu.registers().getfl(r).i64;
					} else {
						REQUIRE(machine.cpu.reg(r) == expected_gpr[r]);
						REQUIRE(machine.cpu.registers().getfl(r).i64 == expected_fp[r]);
					}
				}
				if (!translated) {
#ifdef RISCV_DYNCALL_PC
					if (exception != -1)
						REQUIRE(machine.cpu.pc() == machine.address_of("_start") + 44);
#endif
					expected_pc = machine.cpu.pc();
					expected_counter = machine.instruction_counter();
					expected_calls = state.calls;
					expected_exception = exception;
				} else {
					if (exception == -1) {
						REQUIRE(machine.cpu.pc() == expected_pc);
						REQUIRE(machine.instruction_counter() == expected_counter);
					} else if (dyncall_pc_is_exact(machine)) {
						REQUIRE(machine.cpu.pc() == machine.address_of("_start") + 44);
					}
					REQUIRE(state.calls == expected_calls);
					REQUIRE(exception == expected_exception);
				}
			}
		}
	}
}

namespace {
struct CountState {
	std::vector<uint64_t> seen;
	unsigned penalize_at = ~0u, stop_at = ~0u;
};
const Instruction<RISCV64> count_handler {
	[](CPU<RISCV64>& cpu, rv32i_instruction) {
		auto& machine = cpu.machine();
		auto& state = *machine.get_userdata<CountState>();
		const unsigned call = state.seen.size();
		state.seen.push_back(machine.instruction_counter());
		cpu.reg(REG_ARG1) += 1;
		if (call == state.penalize_at) machine.penalize(1000);
		if (call == state.stop_at) machine.stop();
	},
	[](char* buffer, size_t len, const CPU<RISCV64>&, rv32i_instruction) {
		return snprintf(buffer, len, "Count dyncall");
	}
};
}

TEST_CASE("Dyncalls see and update the instruction counter in every backend", "[Dyncall]") {
	const auto previous = CPU<RISCV64>::on_unimplemented_instruction;
	struct Restore {
		decltype(previous) callback;
		~Restore() { CPU<RISCV64>::on_unimplemented_instruction = callback; }
	} restore{previous};
	CPU<RISCV64>::on_unimplemented_instruction = [](rv32i_instruction i) -> const Instruction<RISCV64>& {
		if (Dyncall::valid(i.whole) && i.Itype.imm == 600) return count_handler;
		return CPU<RISCV64>::get_unimplemented_instruction();
	};
	const uint32_t word = Dyncall::encode(600, 0, 0, false);
	std::string body = "li t0, 3\n1:\naddi a0, a0, 1\naddi a0, a0, 1\n";
	body += ".word " + std::to_string(word) + "\n";
	body += "addi a0, a0, 1\naddi t0, t0, -1\nbnez t0, 1b\n.word 0x7ff00073\n";
	std::string source = "__attribute__((naked)) void _start(void) { __asm__ volatile(\"";
	for (char c : body) source += c == '\n' ? "\\n" : std::string(1, c);
	source += "\"); }";
	const char* cc = getenv("RVVCC");
	setenv("RCC", cc ? cc : "riscv64-linux-gnu-gcc-14", 1);

	std::vector<std::string> marches { "rv64g" };
	if constexpr (compressed_enabled)
		marches.push_back("rv64gc");
	for (const auto& march : marches) {
		const auto binary = build_and_load(source,
			"-nostdlib -static -march=" + march + " -mabi=lp64d -Wl,-e,_start", false);
		for (unsigned scenario = 0; scenario < 3; scenario++)
		for (bool translated : {false, true}) {
#if !defined(RISCV_ASMJIT) && !defined(RISCV_BINARY_TRANSLATION)
			if (translated) continue;
#endif
			MachineOptions<RISCV64> options;
			options.memory_max = 8u << 20;
			options.use_shared_execute_segments = false;
#ifdef RISCV_BINARY_TRANSLATION
			options.translate_enabled = translated;
			options.translation_cache = false;
			options.translate_enable_embedded = false;
#endif
#ifdef RISCV_ASMJIT
			options.asmjit_enabled = translated;
#endif
			Machine<RISCV64> machine(binary, options);
			CountState state;
			if (scenario == 1) state.penalize_at = 1;
			if (scenario == 2) state.stop_at = 1;
			machine.set_userdata(&state);
			const bool stopped = machine.simulate<false>(10000);
			CAPTURE(march, scenario, translated, state.seen);

			const uint64_t dyncall_pc = machine.address_of("_start")
				+ (march == "rv64gc" ? 6 : 12);
			const std::vector<uint64_t> exact { 4, 10, 16 };
			const auto near = [&] (unsigned call, uint64_t penalty = 0) {
				const uint64_t want = exact.at(call) + penalty;
				return state.seen.at(call) + 7 >= want && state.seen.at(call) <= want + 7;
			};
			switch (scenario) {
			case 0:
				REQUIRE(state.seen.size() == 3);
				REQUIRE((near(0) && near(1) && near(2)));
				REQUIRE(stopped);
				REQUIRE(machine.instruction_counter() == 20);
				REQUIRE(machine.cpu.reg(REG_ARG0) == 9);
				break;
			case 1:
				REQUIRE(state.seen.size() == 3);
				REQUIRE((near(0) && near(1) && near(2, 1000)));
				REQUIRE(stopped);
				REQUIRE(machine.instruction_counter() == 1020);
				REQUIRE(machine.cpu.reg(REG_ARG0) == 9);
				break;
			case 2:
				REQUIRE(state.seen.size() == 2);
				REQUIRE((near(0) && near(1)));
				REQUIRE(stopped);
				REQUIRE(machine.instruction_counter() >= 10);
				REQUIRE(machine.instruction_counter() <= 13);
				REQUIRE(machine.cpu.pc() == dyncall_pc + 4);
				REQUIRE(machine.cpu.reg(REG_ARG0) == 5);
				break;
			}
			REQUIRE(machine.cpu.reg(REG_ARG1) == state.seen.size());
		}
	}
}

namespace {
struct PassState { unsigned calls = 0, throw_at = ~0u; };
// Touches no registers: every output keeps whatever the guest had in it.
const Instruction<RISCV64> pass_handler {
	[](CPU<RISCV64>& cpu, rv32i_instruction) {
		auto& state = *cpu.machine().get_userdata<PassState>();
		if (state.calls++ == state.throw_at)
			cpu.trigger_exception(ILLEGAL_OPERATION);
	},
	[](char* buffer, size_t len, const CPU<RISCV64>&, rv32i_instruction) {
		return snprintf(buffer, len, "Pass dyncall");
	}
};
}

TEST_CASE("Dyncall outputs the handler leaves alone keep their guest values", "[Dyncall]") {
	const auto previous = CPU<RISCV64>::on_unimplemented_instruction;
	struct Restore {
		decltype(previous) callback;
		~Restore() { CPU<RISCV64>::on_unimplemented_instruction = callback; }
	} restore{previous};
	CPU<RISCV64>::on_unimplemented_instruction = [](rv32i_instruction i) -> const Instruction<RISCV64>& {
		if (Dyncall::valid(i.whole) && i.Itype.imm == 700) return pass_handler;
		return CPU<RISCV64>::get_unimplemented_instruction();
	};
	// a0 and a1 are made dirty right before calls that declare them as
	// outputs but not (or not all) as inputs, and are then read back.
	std::string body = "li t0, 5\n1:\n";
	body += "slti a0, t0, 3\naddi a1, a1, 3\n";
	body += ".word " + std::to_string(Dyncall::encode(700, 0, 2, false)) + "\n";
	body += "add a2, a2, a0\nadd a3, a3, a1\n";
	body += "addi a0, a0, 1\naddi a1, a1, 5\n";
	body += ".word " + std::to_string(Dyncall::encode(700, 1, 2, false)) + "\n";
	body += "add a2, a2, a0\nadd a3, a3, a1\n";
	body += "addi a1, a1, 1\n";
	body += ".word " + std::to_string(Dyncall::encode(700, 0, 1)) + "\n";
	body += "add a3, a3, a1\n";
	body += "addi t0, t0, -1\nbnez t0, 1b\n.word 0x7ff00073\n";
	std::string source = "__attribute__((naked)) void _start(void) { __asm__ volatile(\"";
	for (char c : body) source += c == '\n' ? "\\n" : std::string(1, c);
	source += "\"); }";
	const char* cc = getenv("RVVCC");
	setenv("RCC", cc ? cc : "riscv64-linux-gnu-gcc-14", 1);
	const auto binary = build_and_load(source,
		"-nostdlib -static -march=rv64g -mabi=lp64d -Wl,-e,_start", false);

	for (const unsigned throw_at : {~0u, 4u}) {
		std::array<uint64_t, 32> expected{};
		for (bool translated : {false, true}) {
#if !defined(RISCV_ASMJIT) && !defined(RISCV_BINARY_TRANSLATION)
			if (translated) continue;
#endif
			MachineOptions<RISCV64> options;
			options.memory_max = 8u << 20;
			options.use_shared_execute_segments = false;
#ifdef RISCV_BINARY_TRANSLATION
			options.translate_enabled = translated;
			options.translation_cache = false;
			options.translate_enable_embedded = false;
#endif
#ifdef RISCV_ASMJIT
			options.asmjit_enabled = translated;
#endif
			Machine<RISCV64> machine(binary, options);
			PassState state;
			state.throw_at = throw_at;
			machine.set_userdata(&state);
			int exception = -1;
			try { machine.simulate(10000); }
			catch (const MachineException& e) { exception = e.type(); }
			CAPTURE(throw_at, translated, state.calls, exception);
			if (throw_at == ~0u) {
				REQUIRE(exception == -1);
				REQUIRE(state.calls == 15);
				REQUIRE(machine.cpu.reg(REG_ARG2) == 9);
				REQUIRE(machine.cpu.reg(REG_ARG3) == 370);
			} else {
				REQUIRE(exception == ILLEGAL_OPERATION);
				REQUIRE(state.calls == throw_at + 1);
				// The second iteration's (1, 2) call raised: its outputs are
				// the values written right before it.
				REQUIRE(machine.cpu.reg(REG_ARG0) == 1);
				REQUIRE(machine.cpu.reg(REG_ARG1) == 17);
			}
			for (unsigned r = 1; r < 32; r++) {
				CAPTURE(r);
				if (!translated) expected[r] = machine.cpu.reg(r);
				else REQUIRE(machine.cpu.reg(r) == expected[r]);
			}
		}
	}
}

namespace {
struct StackState {
	address_type<RISCV64> callback = 0;
	std::vector<uint64_t> seen;
};
const Instruction<RISCV64> stack_handler {
	[](CPU<RISCV64>& cpu, rv32i_instruction) {
		auto& state = *cpu.machine().get_userdata<StackState>();
		state.seen.push_back(cpu.reg(REG_SP));
		cpu.machine().preempt(10000u, state.callback);
	},
	[](char* buffer, size_t len, const CPU<RISCV64>&, rv32i_instruction) {
		return snprintf(buffer, len, "Stack dyncall");
	}
};
}

TEST_CASE("A dyncall that calls back leaves its caller's frame alone", "[Dyncall]") {
	const auto previous = CPU<RISCV64>::on_unimplemented_instruction;
	struct Restore {
		decltype(previous) callback;
		~Restore() { CPU<RISCV64>::on_unimplemented_instruction = callback; }
	} restore{previous};
	CPU<RISCV64>::on_unimplemented_instruction = [](rv32i_instruction i) -> const Instruction<RISCV64>& {
		if (Dyncall::valid(i.whole) && i.Itype.imm == 900) return stack_handler;
		return CPU<RISCV64>::get_unimplemented_instruction();
	};
	// The frame is made and used in the same block as the dyncall, with no
	// guest call between, and the callback writes below the SP it is given.
	const std::string word = std::to_string(Dyncall::encode(900, 0, 0, false));
	const std::string body = "jal work\n.word 0x7ff00073\n.global work\nwork:\n"
		"li t0, 5\n1:\naddi sp, sp, -64\nsd t0, 0(sp)\nsd t0, 40(sp)\n"
		".word " + word + "\n"
		"ld a2, 0(sp)\nld a3, 40(sp)\nadd a4, a4, a2\nadd a5, a5, a3\n"
		"addi sp, sp, 64\naddi t0, t0, -1\nbnez t0, 1b\nret\n"
		".global callback\ncallback:\naddi sp, sp, -64\nli t1, -1\n"
		"sd t1, 0(sp)\nsd t1, 8(sp)\nsd t1, 16(sp)\nsd t1, 24(sp)\n"
		"sd t1, 32(sp)\nsd t1, 40(sp)\nsd t1, 48(sp)\nsd t1, 56(sp)\n"
		"addi sp, sp, 64\nret\n";
	std::string source = "__attribute__((naked)) void _start(void) { __asm__ volatile(\"";
	for (char c : body) source += c == '\n' ? "\\n" : std::string(1, c);
	source += "\"); }";
	const char* cc = getenv("RVVCC");
	setenv("RCC", cc ? cc : "riscv64-linux-gnu-gcc-14", 1);
	const auto binary = build_and_load(source,
		"-nostdlib -static -march=rv64g -mabi=lp64d -Wl,-e,_start", false);

	for (bool translated : {false, true}) {
#if !defined(RISCV_ASMJIT) && !defined(RISCV_BINARY_TRANSLATION)
		if (translated) continue;
#endif
		MachineOptions<RISCV64> options;
		options.memory_max = 8u << 20;
		options.use_shared_execute_segments = false;
#ifdef RISCV_BINARY_TRANSLATION
		options.translate_enabled = translated;
		options.translation_cache = false;
		options.translate_enable_embedded = false;
#endif
#ifdef RISCV_ASMJIT
		options.asmjit_enabled = translated;
#endif
		Machine<RISCV64> machine(binary, options);
		StackState state;
		state.callback = machine.address_of("callback");
		REQUIRE(state.callback != 0);
		machine.set_userdata(&state);
		const uint64_t sp = machine.cpu.reg(REG_SP);
		machine.simulate(100000);
		CAPTURE(translated);
		REQUIRE(state.seen == std::vector<uint64_t>(5, sp - 64));
		REQUIRE(machine.cpu.reg(REG_ARG4) == 15);
		REQUIRE(machine.cpu.reg(REG_ARG5) == 15);
		REQUIRE(machine.cpu.reg(REG_SP) == sp);
	}
}

namespace {
const Instruction<RISCV64> pc_handler {
	[](CPU<RISCV64>& cpu, rv32i_instruction) {
		auto& state = *cpu.machine().get_userdata<PassState>();
		// The handler itself sees where it was called from
		if (state.calls++ == state.throw_at)
			cpu.trigger_exception(ILLEGAL_OPERATION, cpu.pc());
	},
	[](char* buffer, size_t len, const CPU<RISCV64>&, rv32i_instruction) {
		return snprintf(buffer, len, "PC dyncall");
	}
};
}

TEST_CASE("A raising dyncall names its own instruction", "[Dyncall]") {
	const auto previous = CPU<RISCV64>::on_unimplemented_instruction;
	struct Restore {
		decltype(previous) callback;
		~Restore() { CPU<RISCV64>::on_unimplemented_instruction = callback; }
	} restore{previous};
	CPU<RISCV64>::on_unimplemented_instruction = [](rv32i_instruction i) -> const Instruction<RISCV64>& {
		if (Dyncall::valid(i.whole) && i.Itype.imm == 800) return pc_handler;
		return CPU<RISCV64>::get_unimplemented_instruction();
	};
	// Two call sites in one block, neither at its start. The second call of
	// the second site raises, after the loop branch has published a PC.
	const uint32_t word = Dyncall::encode(800, 1, 1, false);
	std::string body = "li t0, 3\n1:\naddi a0, a0, 1\n";
	body += ".word " + std::to_string(word) + "\n";
	body += "addi a0, a0, 1\n";
	body += ".word " + std::to_string(word) + "\n";
	body += "addi t0, t0, -1\nbnez t0, 1b\n.word 0x7ff00073\n";
	std::string source = "__attribute__((naked)) void _start(void) { __asm__ volatile(\"";
	for (char c : body) source += c == '\n' ? "\\n" : std::string(1, c);
	source += "\"); }";
	const char* cc = getenv("RVVCC");
	setenv("RCC", cc ? cc : "riscv64-linux-gnu-gcc-14", 1);

	std::vector<std::string> marches { "rv64g" };
	if constexpr (compressed_enabled)
		marches.push_back("rv64gc");
	for (const auto& march : marches) {
		const auto binary = build_and_load(source,
			"-nostdlib -static -march=" + march + " -mabi=lp64d -Wl,-e,_start", false);
		for (bool translated : {false, true})
		for (bool inaccurate : {false, true}) {
#if !defined(RISCV_ASMJIT) && !defined(RISCV_BINARY_TRANSLATION)
			if (translated) continue;
#endif
			MachineOptions<RISCV64> options;
			options.memory_max = 8u << 20;
			options.use_shared_execute_segments = false;
#ifdef RISCV_BINARY_TRANSLATION
			options.translate_enabled = translated;
			options.translation_cache = false;
			options.translate_enable_embedded = false;
#endif
#ifdef RISCV_ASMJIT
			options.asmjit_enabled = translated;
#endif
			Machine<RISCV64> machine(binary, options);
			PassState state;
			state.throw_at = 3;
			machine.set_userdata(&state);
			const auto start = machine.address_of("_start");
			// li, addi, dyncall, addi: the second site
			const uint64_t site = start + (march == "rv64gc" ? 2 + 2 + 4 + 2 : 16);
			int exception = -1;
			uint64_t data = 0;
			try {
				if (inaccurate) machine.cpu.simulate_inaccurate(machine.cpu.pc());
				else machine.simulate(10000);
			} catch (const MachineException& e) {
				exception = e.type();
				data = e.data();
			}
			CAPTURE(march, translated, inaccurate, state.calls);
			REQUIRE(exception == ILLEGAL_OPERATION);
			REQUIRE(state.calls == 4);
			if (dyncall_pc_is_exact(machine)) {
				REQUIRE(data == site);
				REQUIRE(machine.cpu.pc() == site);
			}
		}
	}
}

TEST_CASE("A float result replaces the whole register", "[Dyncall]") {
	Machine<RISCV64> machine { std::string_view{}, {} };
	auto& fa0 = machine.cpu.registers().getfl(REG_FA0);
	auto& fa1 = machine.cpu.registers().getfl(REG_FA0 + 1);
	const uint32_t upper = riscv::nanboxing ? ~0u : 0u;
	for (const float value : {1.5f, -0.0f, -2.25f}) {
		fa0.load_u64(0x123456789ABCDEF0ull);
		fa1.load_u64(0x123456789ABCDEF0ull);
		machine.set_result(value, 7, -value);
		REQUIRE(uint64_t(fa0.i64) == (uint64_t(upper) << 32 | std::bit_cast<uint32_t>(value)));
		REQUIRE(uint64_t(fa1.i64) == (uint64_t(upper) << 32 | std::bit_cast<uint32_t>(-value)));
		REQUIRE(machine.cpu.reg(REG_ARG0) == 7);
	}
	machine.set_result(-2.5);
	REQUIRE(fa0.f64 == -2.5);
}

#ifdef RISCV_ASMJIT
namespace {
// Host functions in the table of Machine::set_dyncall_table(). Index 950 is past its end.
struct TableState {
	unsigned calls = 0, fallbacks = 0, throw_at = ~0u, stop_at = ~0u, penalize_at = ~0u;
	uint64_t callback = 0;
	std::vector<uint64_t> pcs, counters;
};
uint32_t table_function(Machine<RISCV64>& m, uint32_t index) noexcept
{
	auto& state = *m.get_userdata<TableState>();
	try {
		const unsigned call = state.calls++;
		state.pcs.push_back(m.cpu.pc());
		state.counters.push_back(m.instruction_counter());
		if (call == state.throw_at) throw MachineException(ILLEGAL_OPERATION, "table", index);
		if (call == state.stop_at) m.stop();
		if (call == state.penalize_at) m.penalize(1000);
		if (state.callback) m.preempt(100000ull, state.callback);
		m.cpu.reg(REG_ARG0) += m.cpu.reg(REG_ARG1) + index;
		m.cpu.registers().getfl(REG_FA0).set_double(m.cpu.registers().getfl(REG_FA0).f64 + 0.5);
		return 0;
	} catch (...) {
		m.cpu.set_current_exception(std::current_exception());
		return 1;
	}
}
const Instruction<RISCV64> table_fallback {
	[](CPU<RISCV64>& cpu, rv32i_instruction) { cpu.machine().get_userdata<TableState>()->fallbacks++; },
	[](char* buffer, size_t len, const CPU<RISCV64>&, rv32i_instruction) {
		return snprintf(buffer, len, "Table dyncall");
	}
};
}

TEST_CASE("Native code calls the dyncall table directly", "[Dyncall]") {
	const auto previous = CPU<RISCV64>::on_unimplemented_instruction;
	struct Restore {
		decltype(previous) callback;
		~Restore() { CPU<RISCV64>::on_unimplemented_instruction = callback; }
	} restore{previous};
	CPU<RISCV64>::on_unimplemented_instruction = [](rv32i_instruction i) -> const Instruction<RISCV64>& {
		if (Dyncall::valid(i.whole)) return table_fallback;
		return CPU<RISCV64>::get_unimplemented_instruction();
	};
	// Five rounds: one call through the table, and one with an index past its end. s1 and
	// the frame have to survive both, also when the function calls back into the guest.
	const std::string body = "li s0, 5\nli s1, 77\nli a0, 0\nfmv.d.x fa0, zero\n1:\n"
		"addi sp, sp, -32\nsd s0, 8(sp)\nli a1, 2\n.global site\nsite:\n"
		".word " + std::to_string(Dyncall::encode(7, 2, 1, true)) + "\n"
		".word " + std::to_string(Dyncall::encode(950, 0, 0, false)) + "\n"
		"ld s0, 8(sp)\naddi sp, sp, 32\naddi s0, s0, -1\nbnez s0, 1b\n.word 0x7ff00073\n"
		".global callback\ncallback:\naddi sp, sp, -32\nli t1, -1\nsd t1, 8(sp)\nli a0, -1\n"
		"li a1, -1\nfmv.d.x fa0, t1\naddi sp, sp, 32\nret\n";
	std::string source = "__attribute__((naked)) void _start(void) { __asm__ volatile(\"";
	for (char c : body) source += c == '\n' ? "\\n" : std::string(1, c);
	source += "\"); }";
	const char* cc = getenv("RVVCC");
	setenv("RCC", cc ? cc : "riscv64-linux-gnu-gcc-14", 1);
	const auto binary = build_and_load(source,
		"-nostdlib -static -march=rv64g -mabi=lp64d -Wl,-e,_start", false);
	const std::vector<Machine<RISCV64>::dyncall_function_t> table(8, table_function);

	enum { PLAIN, CALLBACK, THROW, STOP, PENALTY, LIMIT, FORK };
	for (bool inaccurate : {false, true})
	for (bool unlimited : {false, true})
	for (int scenario : {PLAIN, CALLBACK, THROW, STOP, PENALTY, LIMIT, FORK}) {
		// (without an instruction limit, native code does not look at the counters)
		if ((unlimited || inaccurate) && (scenario == STOP || scenario == PENALTY || scenario == LIMIT)) continue;
		// (a fork needs pages of its own)
		if (scenario == FORK && !riscv::virtual_paging_enabled) continue;
		CAPTURE(inaccurate, unlimited, scenario);
		MachineOptions<RISCV64> options;
		options.memory_max = 32u << 20;   // (with the stack in the arena, or native code leaves at the first store)
		options.use_shared_execute_segments = false;
		options.use_memory_arena = scenario != FORK;
#ifdef RISCV_BINARY_TRANSLATION
		options.translate_enabled = false;
		options.translate_enable_embedded = false;
#endif
		options.translate_ignore_instruction_limit = unlimited;
		options.asmjit_enabled = true;
		options.dyncall_table_size = table.size();
		Machine<RISCV64> parent(binary, options);
		REQUIRE(parent.cpu.current_execute_segment().is_asmjit_translated());
		parent.set_dyncall_table(table.data(), table.size());
		std::unique_ptr<Machine<RISCV64>> fork;
		if (scenario == FORK) fork = std::make_unique<Machine<RISCV64>>(parent, options);
		Machine<RISCV64>& machine = fork ? *fork : parent;

		TableState state;
		const uint64_t site = machine.address_of("site"), sp = machine.cpu.reg(REG_SP);
		if (scenario == CALLBACK) state.callback = machine.address_of("callback");
		if (scenario == THROW) state.throw_at = 2;
		if (scenario == STOP) state.stop_at = 2;
		if (scenario == PENALTY) state.penalize_at = 2;
		if (scenario == LIMIT) state.penalize_at = 2;
		machine.set_userdata(&state);

		int exception = -1;
		uint64_t data = 0;
		bool stopped = false;
		try {
			if (inaccurate) {
				machine.cpu.simulate_inaccurate(machine.cpu.pc());
				stopped = true;
			} else {
				stopped = machine.simulate<false>(scenario == LIMIT ? 500 : 100000);
			}
		} catch (const MachineException& e) {
			exception = e.type();
			data = e.data();
		}
		CAPTURE(state.calls, state.fallbacks, stopped, exception, machine.cpu.pc() - site, machine.instruction_counter());
		// Each call is made with its own address as the PC, and an up-to-date counter
		for (auto pc : state.pcs) REQUIRE(pc == site);
		const double fa0 = machine.cpu.registers().getfl(REG_FA0).f64;
		switch (scenario) {
		case PLAIN: case PENALTY: case FORK:
			REQUIRE((stopped && exception == -1));
			REQUIRE((state.calls == 5 && state.fallbacks == 5));
			REQUIRE(machine.cpu.reg(REG_ARG0) == 5 * (2 + 7));
			REQUIRE(fa0 == 2.5);
			REQUIRE(machine.cpu.reg(REG_SP) == sp);
			if (!unlimited && !inaccurate) {
				REQUIRE(machine.instruction_counter() == 4 + 5 * 9 + 1 + (scenario == PENALTY ? 1000u : 0u));
				for (unsigned i = 1; i < 5; i++)
					REQUIRE(state.counters[i] - state.counters[i - 1] == 9 + (scenario == PENALTY && i == 3 ? 1000u : 0u));
			}
			break;
		case CALLBACK:
			REQUIRE((stopped && exception == -1));
			REQUIRE((state.calls == 5 && state.fallbacks == 5));
			REQUIRE(machine.cpu.reg(REG_ARG0) == 5 * (2 + 7));
			REQUIRE(fa0 == 2.5);
			REQUIRE(machine.cpu.reg(REG_SP) == sp);
			break;
		case THROW:
			REQUIRE((exception == ILLEGAL_OPERATION && data == 7));
			REQUIRE((state.calls == 3 && state.fallbacks == 2));
			REQUIRE(machine.cpu.pc() == site);
			REQUIRE(!machine.cpu.has_current_exception());
			// Native code left its registers behind, as they were before the call
			REQUIRE(machine.cpu.reg(REG_ARG0) == 2 * (2 + 7));
			REQUIRE(machine.cpu.reg(9) == 77);
			REQUIRE(machine.cpu.reg(REG_SP) == sp - 32);
			break;
		case STOP:
			REQUIRE((stopped && exception == -1));
			REQUIRE((state.calls == 3 && state.fallbacks == 2));
			REQUIRE(machine.cpu.pc() == site + 4);
			REQUIRE(machine.cpu.reg(REG_ARG0) == 3 * (2 + 7));
			break;
		case LIMIT:
			REQUIRE((!stopped && exception == -1));
			REQUIRE((state.calls == 3 && state.fallbacks == 2));
			REQUIRE(machine.cpu.pc() == site + 4);
			break;
		}
		REQUIRE(machine.cpu.reg(9) == 77);
	}
}
#endif

namespace {
struct SharedTableState { unsigned calls = 0, fallbacks = 0, throw_at = ~0u, penalize_at = ~0u; };
uint32_t shared_table_function(Machine<RISCV64>& m, uint32_t index) noexcept
{
	auto& state = *m.get_userdata<SharedTableState>();
	try {
		const unsigned call = state.calls++;
		if (call == state.throw_at) throw MachineException(ILLEGAL_OPERATION, "table", index);
		if (call == state.penalize_at) m.penalize(1ull << 40);
		m.cpu.reg(REG_ARG0) += m.cpu.reg(REG_ARG1);
		return 0;
	} catch (...) {
		m.cpu.set_current_exception(std::current_exception());
		return 1;
	}
}
const Instruction<RISCV64> shared_table_fallback {
	[](CPU<RISCV64>& cpu, rv32i_instruction) { cpu.machine().get_userdata<SharedTableState>()->fallbacks++; },
	[](char* buffer, size_t len, const CPU<RISCV64>&, rv32i_instruction) {
		return snprintf(buffer, len, "Shared table dyncall");
	}
};
}

TEST_CASE("Every backend calls the dyncall table", "[Dyncall]") {
	static const std::vector<Machine<RISCV64>::dyncall_function_t> table(8, shared_table_function);
	struct Restore {
		decltype(CPU<RISCV64>::on_unimplemented_instruction) callback = CPU<RISCV64>::on_unimplemented_instruction;
		~Restore() {
			CPU<RISCV64>::on_unimplemented_instruction = callback;
			Machine<RISCV64>::set_dyncall_table(nullptr, 0);
		}
	} restore;
	CPU<RISCV64>::on_unimplemented_instruction = [](rv32i_instruction i) -> const Instruction<RISCV64>& {
		if (Dyncall::valid(i.whole)) return shared_table_fallback;
		return CPU<RISCV64>::get_unimplemented_instruction();
	};
	Machine<RISCV64>::set_dyncall_table(table.data(), table.size());
	// Index 7 is the last in the table, and 8 is past its end
	const std::string body = "li s0, 5\nli a0, 0\n1:\nli a1, 2\n"
		".word " + std::to_string(Dyncall::encode(7, 2, 1, false)) + "\n"
		".word " + std::to_string(Dyncall::encode(8, 0, 0, false)) + "\n"
		"addi s0, s0, -1\nbnez s0, 1b\n.word 0x7ff00073\n";
	std::string source = "__attribute__((naked)) void _start(void) { __asm__ volatile(\"";
	for (char c : body) source += c == '\n' ? "\\n" : std::string(1, c);
	source += "\"); }";
	const char* cc = getenv("RVVCC");
	setenv("RCC", cc ? cc : "riscv64-linux-gnu-gcc-14", 1);
	const auto binary = build_and_load(source,
		"-nostdlib -static -march=rv64g -mabi=lp64d -Wl,-e,_start", false);

	enum { INTERPRETER, TRANSLATED, TRANSLATED_REGCACHE, ASMJIT };
	enum { PLAIN, THROW, PENALTY };
	for (int backend : {INTERPRETER, TRANSLATED, TRANSLATED_REGCACHE, ASMJIT})
	for (bool inaccurate : {false, true})
	for (int scenario : {PLAIN, THROW, PENALTY}) {
		const bool translated = backend == TRANSLATED || backend == TRANSLATED_REGCACHE;
		if (translated && !binary_translation_enabled) continue;
		if (inaccurate && scenario == PENALTY) continue;
		CAPTURE(backend, inaccurate, scenario);
		MachineOptions<RISCV64> options;
		options.memory_max = 32u << 20;
		options.use_shared_execute_segments = false;
		options.dyncall_table_size = table.size();
#ifdef RISCV_BINARY_TRANSLATION
		options.translate_enabled = translated;
		options.translate_enable_embedded = false;
		options.translate_use_register_caching = backend == TRANSLATED_REGCACHE;
#endif
#ifdef RISCV_ASMJIT
		options.asmjit_enabled = backend == ASMJIT;
#else
		if (backend == ASMJIT) continue;
#endif
		Machine<RISCV64> machine(binary, options);
		if (translated) REQUIRE(machine.cpu.current_execute_segment().is_binary_translated());
		SharedTableState state;
		if (scenario == THROW) state.throw_at = 2;
		if (scenario == PENALTY) state.penalize_at = 2;
		machine.set_userdata(&state);

		int exception = -1;
		uint64_t data = 0;
		bool stopped = false;
		try {
			if (inaccurate) {
				machine.cpu.simulate_inaccurate(machine.cpu.pc());
				stopped = true;
			} else {
				stopped = machine.simulate<false>(1ull << 39);
			}
		} catch (const MachineException& e) {
			exception = e.type();
			data = e.data();
		}
		if (scenario == PLAIN) {
			REQUIRE((stopped && exception == -1));
			REQUIRE((state.calls == 5 && state.fallbacks == 5));
			REQUIRE(machine.cpu.reg(REG_ARG0) == 10);
		} else if (scenario == THROW) {
			REQUIRE((exception == ILLEGAL_OPERATION && data == 7));
			REQUIRE((state.calls == 3 && state.fallbacks == 2));
			REQUIRE(machine.cpu.reg(REG_ARG0) == 4);
			REQUIRE(!machine.cpu.has_current_exception());
		} else {
			REQUIRE((!stopped && exception == -1));
			REQUIRE((state.calls == 3 && state.fallbacks == 2));
			REQUIRE(machine.cpu.reg(REG_ARG0) == 6);
		}
	}
}
