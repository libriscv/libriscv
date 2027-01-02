// Dyncalls through Machine::set_dyncall_table() in translated code: the results, and
// where the program is left, have to be those of the interpreter.
//
//   node dyncall.js dyncall_guest.elf [rounds to time]
#include <libriscv/machine.hpp>
#include <libriscv/dyncall.hpp>
#include <libriscv/rv32i_instr.hpp>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <optional>

using namespace riscv;
using Machine8 = Machine<RISCV64>;

struct State {
	unsigned calls = 0, throw_at = ~0u, stop_at = ~0u, penalize_at = ~0u;
	uint64_t callback = 0;
	uint64_t trace = 0; // of the PC and SP that each call is made with
};
static void host_function(Machine8& m, uint32_t index)
{
	auto& state = *m.get_userdata<State>();
	const unsigned call = state.calls++;
	for (uint64_t v : { uint64_t(m.cpu.pc()), uint64_t(m.cpu.reg(REG_SP)) })
		state.trace = (state.trace ^ v) * 1099511628211ull;
	if (call == state.throw_at) throw MachineException(ILLEGAL_OPERATION, "table", index);
	if (call == state.stop_at) m.stop();
	if (call == state.penalize_at) m.penalize(1000);
	if (state.callback) m.preempt(100000ull, state.callback);
	m.cpu.reg(REG_ARG0) += m.cpu.reg(REG_ARG1) + index;
	if (index != 6)
		m.cpu.registers().getfl(REG_FA0).set_double(m.cpu.registers().getfl(REG_FA0).f64 + 0.5);
}
static uint32_t table_function(Machine8& m, uint32_t index) noexcept
{
	try {
		host_function(m, index);
		return 0;
	} catch (...) {
		m.cpu.set_current_exception(std::current_exception());
		return 1;
	}
}
// The smallest function there is, for timing
static uint32_t empty_function(Machine8& m, uint32_t) noexcept
{
	m.cpu.reg(REG_ARG0) += 1;
	return 0;
}
static Machine8::dyncall_function_t g_table[8];

static const Instruction<RISCV64> handler {
	[] (CPU<RISCV64>& cpu, rv32i_instruction i) {
		if (i.Itype.imm < 8) {
			if (Machine8::dyncall_table_ref()[i.Itype.imm](cpu.machine(), i.Itype.imm)) cpu.rethrow_dyncall();
		} else host_function(cpu.machine(), i.Itype.imm);
	},
	[] (char* buffer, size_t len, const CPU<RISCV64>&, rv32i_instruction) {
		return snprintf(buffer, len, "dyncall");
	}
};

struct Outcome {
	uint64_t result, pc, counter, calls, trace, sp, saved, temporary;
	int exception;
	bool operator==(const Outcome&) const = default;
	void print(const char* who) const {
		printf("  %s: a0=%llx pc=%llx counter=%llu calls=%llu trace=%llx sp=%llx s1=%llx t3=%llx exception=%d\n", who,
			(unsigned long long)result, (unsigned long long)pc, (unsigned long long)counter, (unsigned long long)calls,
			(unsigned long long)trace, (unsigned long long)sp, (unsigned long long)saved, (unsigned long long)temporary, exception);
	}
};
static Outcome run(Machine8& m, const char* function, State state, uint64_t rounds, bool counting)
{
	if (state.callback) state.callback = m.address_of("callback");
	m.set_userdata(&state);
	for (unsigned r = 5; r < 32; r++) m.cpu.reg(r) = 0;
	m.cpu.reset_stack_pointer();
	m.cpu.reg(REG_RA) = m.address_of("_start");
	m.cpu.reg(REG_ARG0) = rounds;
	Outcome o {};
	o.exception = -1;
	try {
		m.cpu.jump(m.address_of(function));
		if (counting) m.simulate<false>(UINT64_MAX >> 1, 0);
		else m.cpu.simulate_inaccurate(m.cpu.pc());
	} catch (const MachineException& e) {
		o.exception = e.type();
	}
	o.result = m.cpu.reg(REG_ARG0); o.pc = m.cpu.pc(); o.calls = state.calls;
	o.counter = m.instruction_counter(); o.trace = state.trace;
	o.sp = m.cpu.reg(REG_SP); o.saved = m.cpu.reg(9); o.temporary = m.cpu.reg(28);
	return o;
}

int main(int argc, char** argv)
{
	if (argc < 2) return 1;
	std::ifstream file(argv[1], std::ios::binary);
	const std::vector<uint8_t> binary { std::istreambuf_iterator<char>(file), {} };
	const uint64_t rounds = (argc > 2) ? strtoull(argv[2], nullptr, 10) : 0;

	CPU<RISCV64>::on_unimplemented_instruction = [] (rv32i_instruction i) -> const Instruction<RISCV64>& {
		if (Dyncall::valid(i.whole)) return handler;
		return CPU<RISCV64>::get_unimplemented_instruction();
	};
	std::fill(std::begin(g_table), std::end(g_table), table_function);
	Machine8::set_dyncall_table(g_table, 8);

	const auto options = [] (bool translate) {
		MachineOptions<RISCV64> o;
		o.memory_max = 32u << 20;
		o.use_shared_execute_segments = false;
		o.translate_enabled = o.translate_invoke_compiler = translate;
		o.translate_enable_embedded = false;
		o.translate_backend = TranslateBackend::Wasm;
		o.dyncall_table_size = 8;
		return o;
	};
	Machine8 interpreter { binary, options(false) };
	Machine8 translated { binary, options(true) };
	if (!translated.cpu.current_execute_segment().is_binary_translated()) {
		printf("FAIL: not translated\n");
		return 1;
	}

	static constexpr const char* functions[] = { "work_inline", "work_integer", "work_stub", "work_fallback" };
	int failures = 0;
	const std::pair<const char*, State> scenarios[] = {
		{ "plain", {} },
		{ "callback", { .callback = 1 } },
		{ "throw", { .throw_at = 2 } },
		{ "stop", { .stop_at = 2 } },
		{ "penalty", { .penalize_at = 2 } },
		{ "throw after callbacks", { .throw_at = 3, .callback = 1 } },
	};
	for (const char* function : functions)
	for (const auto& [name, state] : scenarios)
	for (const bool counting : { true, false }) {
		auto a = run(interpreter, function, state, 5, counting);
		auto b = run(translated, function, state, 5, counting);
		// The interpreter counts a block when it begins, and only when asked to
		const bool finished = state.stop_at == ~0u && state.throw_at == ~0u;
		if (!counting || !finished) a.counter = b.counter = 0;
		// The caller of a stub executes all of it, with the return
		if (state.stop_at != ~0u && a.pc == interpreter.address_of("stub") + 4)
			a.pc = interpreter.cpu.reg(REG_RA);
		if (!(a == b)) {
			failures++;
			printf("FAIL: %s, %s, counting=%d\n", function, name, counting);
			a.print("interpreter"); b.print("translated ");
		}
	}
	printf(failures ? "%d FAILED\n" : "All dyncall tests passed\n", failures);

	if (rounds != 0) {
		std::fill(std::begin(g_table), std::end(g_table), empty_function);
		for (const char* function : { "work_inline", "work_integer", "work_stub" }) {
			const auto time = [&] (Machine8& m) {
				double best = 1e9;
				for (int i = 0; i < 7; i++) {
					const auto t0 = std::chrono::steady_clock::now();
					run(m, function, {}, rounds, false);
					best = std::min(best, std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - t0).count());
				}
				return best / rounds;
			};
			const double ti = time(interpreter), tt = time(translated);
			printf("%-14s interpreter %6.2f ns, translated %6.2f ns a round\n", function, ti, tt);
		}
	}
	return failures != 0;
}
