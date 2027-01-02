#include "../machine.hpp"
#include "../decoder_cache.hpp"
#include "../instruction_list.hpp"
#include "../dyncall.hpp"
#include "../rv32i_instr.hpp"
#include "../rvfd.hpp"
#include "../tr_types.hpp"
#include "../util/crc32.hpp"
#include "wasm_writer.hpp"
#include "../asmjit/aj_decode.hpp" // RVC expansion (standalone, no asmjit needed)
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <tuple>
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif

namespace riscv
{

using namespace riscv::wasm;

// Byte offsets from the CPU pointer
struct WasmLayout
{
	uint32_t regs_off;    // x0
	uint32_t pc_off;
	uint32_t fregs_off;   // f0
	uint32_t arena_off;   // the arena pointer
	uint32_t counter_off; // Machine::m_counter, followed by m_max_counter
	int32_t  machine_off; // the machine itself
	uint32_t dyncalls;    // the address of the pointer to the dyncall table
	uint32_t dyncall_table_size;
	bool fused_madd;      // relaxed_madd rounds once on this engine
};

// Function index space: imports, helpers, translated functions
enum WasmImport : uint32_t {
	IMP_LOAD,     // uint64_t (CPU*, uint64_t addr, uint32_t funct3, uint64_t pc)
	IMP_STORE,    // void (CPU*, uint64_t addr, uint64_t value, uint32_t funct3, uint64_t pc)
	IMP_SYSCALL,  // uint32_t (CPU*, uint64_t pc, uint64_t ic, uint64_t sysno)
	IMP_EXECUTE,  // uint32_t (CPU*, uint32_t instr, uint32_t handler, uint64_t pc, uint64_t ic)
	IMP_EXECUTE_SIMPLE, // void (CPU*, uint32_t instr, uint32_t handler, uint64_t pc)
	IMP_STEP,     // uint64_t (CPU*, uint64_t pc, uint64_t ic): the next pc
	IMP_FMA32,    // float (float, float, float): std::fma, as the handlers
	IMP_FMA64,    // double (double, double, double)
	IMP_RETHROW,  // void (CPU*): raise what a function in the dyncall table left behind
	IMP_COUNT,
	FN_LEAVE = IMP_COUNT, // Slot 0 of the module's table: return to the dispatch
	FN_ENTER,             // The export: called by the dispatch
	FN_FIRST,
};

enum WasmType : uint32_t {
	TYPE_ENTER,   // (sret, cpu, ic, max_ic, pc) -> (), see bintr_block_func
	TYPE_FUNC,    // (cpu, ic, limit, pc, depth) -> (ic, pc)
	TYPE_LOAD,
	TYPE_STORE,
	TYPE_SYSCALL,
	TYPE_EXECUTE,
	TYPE_EXECUTE_SIMPLE,
	TYPE_STEP,
	TYPE_FMA32,
	TYPE_FMA64,
	TYPE_RETHROW,
	TYPE_DYNCALL, // Machine::dyncall_function_t
	TYPE_COUNT
};
// The function table of the program, which C++ function pointers index, and the
// module's own, which guest addresses are looked up in.
enum WasmTable : uint32_t { TABLE_HOST, TABLE_MODULE };
// The lookup array, and the guest addresses that it covers
enum WasmGlobal : uint32_t { GLOBAL_LOOKUP, GLOBAL_BEGIN, GLOBAL_SIZE };

// Leave loops after this many counted instructions so that V8, which cannot
// replace a running Wasm function, enters optimized code on the next call.
static constexpr int64_t WASM_YIELD_INSTRUCTIONS = 1 << 20;
// Guest calls are Wasm calls down to this depth. Beyond it the frames unwind
// and execution continues from the first one, so guest recursion is unbounded.
static constexpr int32_t WASM_CALL_DEPTH = 100;
// Cut a guest function into more than one Wasm function when it has this many
// instructions, after a jump (SOFT) or anywhere (HARD). Both keep V8's compile
// times reasonable, and jump tables well below its limit of 65520 entries.
static constexpr uint32_t WASM_FUNCTION_SOFT_MAX = 8000;
static constexpr uint32_t WASM_FUNCTION_HARD_MAX = 20000;
// Each exit from the middle of a function stores registers, and V8 allocates
// registers for all of them at once. When a function would store more than
// this many in total, write them back along the way instead.
static constexpr uint32_t WASM_EXIT_STORES_MAX = 600;
static constexpr int WASM_WRITEBACK_REGISTERS = 6;
// Nested loops in a function. More are only found in goto-heavy functions.
static constexpr size_t WASM_LOOP_DEPTH = 4;
// call instructions are patched with this many bytes of LEB128
static constexpr size_t WASM_CALL_LEB = 4;

// How to execute from an address: the function, as an index into the table of
// the module (0: not translated), and which of its labels to begin at.
struct WasmLookup
{
	uint16_t function = 0;
	uint16_t label = 0;
};
static_assert(sizeof(WasmLookup) == 4);

struct WasmFuncOutput
{
	Code code;
	std::vector<std::pair<size_t, uint32_t>> calls; // code offset, callee
	std::vector<uint32_t> labels; // instructions, the first one is label 1
	size_t fallbacks = 0; // instructions executed by a handler
};

// The instructions of an execute segment, divided into guest functions
template <int W>
struct WasmProgram
{
	using address_t = address_type<W>;

	enum Flow : uint8_t {
		SEQUENTIAL,
		BRANCH,   // to target
		JUMP,     // to target, without a link register
		CALL,     // to target, with a link register
		CALL_REG,
		JUMP_REG,
		RETURN,   // a jump to a link register
		STOP,
	};
	enum : uint8_t {
		IS_TARGET = 1, // of a direct branch, jump or call
		IS_CALLED = 2, // the target of a direct call
		IS_DATA   = 4, // the address is found in the program's data, or is a hint
		IS_ENTRY  = 8, // execution can begin here
	};
	struct Instr {
		address_t pc;
		rv32i_instruction raw;    // As found in the program
		rv32i_instruction instr;  // Expanded to 32 bits (if valid)
		uint8_t length;
		bool valid;               // Expansion succeeded
		uint8_t flags = 0;
		Flow flow = SEQUENTIAL;
		address_t target = 0;
		uint32_t function = 0;
		uint32_t dyncall = 0; // The dyncall made here, itself or as all that a callee does

		address_t next_pc() const noexcept { return pc + length; }
	};
	struct Function { uint32_t first, last; };

	std::vector<Instr> instrs;
	std::vector<Function> functions;
	address_t basepc = 0;
	address_t endpc = 0;

	WasmProgram(const TransBlocks<W>& discovered, Memory<W>& memory, uint32_t dyncall_table_size);

	// The index of the instruction at pc, or -1
	int32_t find(address_t pc) const noexcept {
		const address_t slot = (pc - basepc) >> 1;
		return (pc >= basepc && pc < endpc && !(pc & 1)) ? m_slots[slot] : -1;
	}

private:
	void find_jump_tables(Memory<W>& memory);
	void divide();
	std::vector<int32_t> m_slots;
};

template <int W>
WasmProgram<W>::WasmProgram(const TransBlocks<W>& discovered, Memory<W>& memory, uint32_t dyncall_table_size)
{
	this->basepc = discovered.blocks.front().basepc;
	this->endpc  = discovered.blocks.back().endpc;
	this->m_slots.assign((endpc - basepc) >> 1, -1);
	for (const auto& block : discovered.blocks) {
		address_t addr = block.basepc;
		for (const auto raw : block.instr) {
			Instr in;
			in.pc = addr;
			in.raw = raw;
			in.length = raw.length();
			if (in.length == 2) {
#ifdef RISCV_EXT_C
				const auto d = aj_expand_rvc<W>(raw.half[0]);
				in.instr = d.instr;
				in.valid = d.valid;
#else
				in.valid = false;
#endif
			} else {
				in.instr = raw;
				in.valid = true;
			}
			m_slots[(addr - basepc) >> 1] = instrs.size();
			instrs.push_back(in);
			addr += in.length;
		}
	}

	const auto flag = [this] (address_t addr, uint8_t flags) {
		if (const auto i = this->find(addr); i >= 0) instrs[i].flags |= flags;
	};
	const auto is_link = [] (unsigned r) { return r == 1 || r == 5; };
	const address_t misaligned = compressed_enabled ? 0x1 : 0x3;
	for (auto& in : instrs) {
		if (!in.valid) continue;
		const auto instr = in.instr;
		switch (instr.opcode()) {
		case RV32I_BRANCH:
			in.target = in.pc + instr.Btype.signed_imm();
			if (instr.Btype.funct3 == 2 || instr.Btype.funct3 == 3 || (in.target & misaligned)) break;
			in.flow = BRANCH;
			break;
		case RV32I_JAL:
			in.target = in.pc + instr.Jtype.jump_offset();
			if (in.target & misaligned) break;
			in.flow = (instr.Jtype.rd != 0) ? CALL : JUMP;
			break;
		case RV32I_JALR:
			if (instr.Itype.funct3 != 0) break;
			if (instr.Itype.rd != 0) in.flow = CALL_REG;
			else in.flow = is_link(instr.Itype.rs1) ? RETURN : JUMP_REG;
			break;
		case RV32I_SYSTEM:
			if (instr.Itype.funct3 == 0 && (instr.Itype.imm == 261 || instr.Itype.imm == 0x7FF))
				in.flow = STOP;
			break;
		}
		if (in.flow == BRANCH || in.flow == JUMP) flag(in.target, IS_TARGET);
		else if (in.flow == CALL) flag(in.target, IS_TARGET | IS_CALLED);
	}
	for (const auto addr : discovered.data_jump_targets)
		flag(addr, IS_DATA | IS_ENTRY);
	this->find_jump_tables(memory);
	// AUIPC + JALR is a direct call or jump, unless something jumps in between
	for (size_t i = 1; i < instrs.size(); i++) {
		auto& in = instrs[i];
		const auto& prev = instrs[i - 1];
		if ((in.flow != CALL_REG && in.flow != JUMP_REG && in.flow != RETURN) || in.flags != 0
			|| !prev.valid || prev.next_pc() != in.pc || prev.instr.opcode() != RV32I_AUIPC
			|| prev.instr.Utype.rd == 0 || prev.instr.Utype.rd != in.instr.Itype.rs1)
			continue;
		const address_t target = (prev.pc + int64_t(prev.instr.Utype.upper_imm())
			+ in.instr.Itype.signed_imm()) & ~address_t(1);
		if (target & misaligned) continue;
		in.target = target;
		in.flow = (in.instr.Itype.rd != 0) ? CALL : JUMP;
		flag(target, (in.flow == CALL) ? (IS_TARGET | IS_CALLED) : IS_TARGET);
	}

	// Dyncalls that the table has, and calls to stubs with nothing but one: the
	// caller makes those itself, and keeps its registers.
	const auto table_dyncall = [&] (const Instr& in) {
		return in.valid && in.length == 4 && Dyncall::valid(in.instr.whole)
			&& in.instr.Itype.imm < dyncall_table_size;
	};
	for (size_t i = 0; i < instrs.size(); i++) {
		auto& in = instrs[i];
		if (in.flow == SEQUENTIAL && table_dyncall(in)) {
			in.dyncall = in.instr.whole;
		} else if (in.flow == CALL && in.instr.Itype.rd == REG_RA) {
			const auto t = this->find(in.target);
			if (t < 0 || size_t(t) + 1 >= instrs.size() || !table_dyncall(instrs[t])) continue;
			const auto& ret = instrs[t + 1];
			if (ret.valid && ret.flow == RETURN && ret.pc == instrs[t].next_pc()
				&& ret.instr.Itype.rs1 == REG_RA && ret.instr.Itype.imm == 0)
				in.dyncall = instrs[t].instr.whole;
		}
	}

	this->divide();

	// Entries: the start of a function, return addresses, jumps from another
	// function and loops, which are re-entered after yielding.
	for (const auto& func : functions)
		instrs[func.first].flags |= IS_ENTRY;
	for (size_t i = 0; i < instrs.size(); i++) {
		const auto& in = instrs[i];
		if (in.dyncall != 0) {
			// Continues by itself
		} else if (in.flow == CALL || in.flow == CALL_REG) {
			flag(in.next_pc(), IS_ENTRY);
		} else if (in.flow == BRANCH || in.flow == JUMP) {
			const auto t = this->find(in.target);
			if (t >= 0 && (t <= int32_t(i) || instrs[t].function != in.function))
				instrs[t].flags |= IS_ENTRY;
		}
	}
}

// Compilers for Linux emit switch tables with 32-bit offsets from the table to
// each case. Look for them everywhere that the address of data is formed.
template <int W>
void WasmProgram<W>::find_jump_tables(Memory<W>& memory)
{
	static constexpr unsigned MIN_CASES = 3, MAX_CASES = 4096, WINDOW = 8;
	std::unordered_set<address_t> visited;
	for (size_t i = 0; i < instrs.size(); i++) {
		const auto hi = instrs[i].instr;
		if (!instrs[i].valid || (hi.opcode() != RV32I_AUIPC && hi.opcode() != RV32I_LUI) || hi.Utype.rd == 0)
			continue;
		const address_t upper = int64_t(hi.Utype.upper_imm())
			+ ((hi.opcode() == RV32I_AUIPC) ? instrs[i].pc : 0);
		for (size_t j = i + 1; j < std::min(i + WINDOW, instrs.size()); j++) {
			const auto lo = instrs[j].instr;
			if (!instrs[j].valid || lo.opcode() != RV32I_OP_IMM || lo.Itype.funct3 != 0
				|| lo.Itype.rs1 != hi.Utype.rd)
				continue;
			const address_t table = upper + lo.Itype.signed_imm();
			if ((table & 3) || (table >= basepc && table < endpc) || !visited.insert(table).second)
				break;
			std::vector<uint32_t> cases;
			while (cases.size() < MAX_CASES) {
				const address_t entry = table + 4 * cases.size();
				const address_t end = memory.initial_rodata_end();
				if (entry < 0x1000 || entry >= end || end - entry < 4)
					break;
				const auto t = this->find(table + int64_t(memory.template read<int32_t>(entry)));
				if (t < 0) break;
				cases.push_back(t);
			}
			if (cases.size() >= MIN_CASES)
				for (const auto t : cases) instrs[t].flags |= IS_DATA | IS_ENTRY;
			break;
		}
	}
}

// A function begins at every call target, and after a jump that nothing
// branches across. Switch cases stay with the indirect jump before them.
template <int W>
void WasmProgram<W>::divide()
{
	const size_t n = instrs.size();
	std::vector<uint32_t> called(n + 1, 0); // call targets before i
	for (size_t i = 0; i < n; i++)
		called[i + 1] = called[i] + ((instrs[i].flags & IS_CALLED) ? 1 : 0);
	std::vector<int32_t> crossing(n + 1, 0);
	for (size_t i = 0; i < n; i++) {
		const auto& in = instrs[i];
		if (in.flow != BRANCH && in.flow != JUMP) continue;
		const auto t = this->find(in.target);
		if (t < 0) continue;
		const size_t lo = std::min<size_t>(i, t), hi = std::max<size_t>(i, t);
		if (called[hi + 1] != called[lo + 1]) continue; // To another function
		crossing[lo + 1]++;
		crossing[hi + 1]--;
	}

	bool switches = false;
	int32_t crossed = 0;
	for (size_t i = 0; i < n; i++) {
		crossed += crossing[i];
		bool begin = i == 0;
		if (!begin) {
			const auto& prev = instrs[i - 1];
			const uint32_t size = i - functions.back().first;
			const bool jumped = prev.flow == JUMP || prev.flow == JUMP_REG
				|| prev.flow == RETURN || prev.flow == STOP;
			begin = (instrs[i].flags & IS_CALLED)
				|| prev.next_pc() != instrs[i].pc
				|| (jumped && crossed == 0 && !(switches && (instrs[i].flags & IS_DATA)))
				|| (jumped && size >= WASM_FUNCTION_SOFT_MAX)
				|| size >= WASM_FUNCTION_HARD_MAX;
		}
		if (begin) {
			if (!functions.empty()) functions.back().last = i;
			functions.push_back({ uint32_t(i), uint32_t(n) });
			switches = false;
		}
		switches |= instrs[i].flow == JUMP_REG;
		instrs[i].function = functions.size() - 1;
	}
}

enum : uint32_t {
	P_CPU = 0, P_IC, P_LIMIT, P_PC, P_DEPTH,
	L_T0, L_T1, L_T2, L_T3, L_ADDR, // i64
	L_LABEL, L_ARENA, L_TI, L_CALLED, // i32
	L_F32, L_F64,
	L_FIRST, // Guest registers are given locals as they are used
};

// Emits one guest function. Registers live in locals between synchronization
// points: calls, system calls and exits. There every register that may have
// been written is stored, and afterwards only those that will be read are
// loaded. Wasm frames thus hold no guest state while another function runs, and
// a function that does not return to where it was called from (a longjmp, a
// thread switch, a full stack) just unwinds: every frame returns the PC it was
// given, until the module's enter function looks up where to continue.
template <int W>
struct WasmEmitter
{
	using address_t = address_type<W>;
	using Program = WasmProgram<W>;
	using Instr = typename Program::Instr;
	static_assert(W == 8, "The WebAssembly backend is RV64 only");

	WasmEmitter(const Program& prog, uint32_t function, const TransInfo<W>& ti,
		const WasmLayout& lay, const MachineOptions<W>& options)
		: program(prog), instrs(&prog.instrs[prog.functions[function].first]),
		  count(prog.functions[function].last - prog.functions[function].first),
		  first(prog.functions[function].first), layout(lay)
	{
		this->use_arena = ti.arena_ptr != 0 && options.translation_use_arena;
		this->arena_end   = ti.arena_size;
		this->arena_roend = ti.arena_roend;
	}

	WasmFuncOutput emit();

private:
	// Registers are numbered 0-31 (integer) and 32-63 (floating-point) in masks
	static constexpr uint64_t ireg(unsigned r) { return (r != 0) ? (uint64_t(1) << r) : 0; }
	static constexpr uint64_t freg_bit(unsigned r) { return uint64_t(1) << (32 + r); }

	enum Kind : uint8_t {
		K_NORMAL,
		K_NOP,
		K_SKIP,     // Not reachable, and not counted
		K_FLOW,     // Decided by Instr::flow
		K_SIMPLE,   // A handler that only changes its destination register
		K_CALLBACK, // A handler that can change anything
		K_SYSCALL,
		K_EBREAK,
		K_FENCEI,
		K_DYNCALL,  // A function in the dyncall table
	};
	struct Info {
		uint64_t use = 0;
		uint64_t def = 0;
		uint64_t dirty = 0; // may have been written, before this instruction
		uint64_t live = 0;  // read before being written, from this instruction
		uint64_t args = 0;    // K_DYNCALL: stored for the function
		uint64_t results = 0; // K_DYNCALL: loaded after it
		uint32_t fraw = 0;  // F-registers accessed as 64 bits of memory
		Kind kind = K_NORMAL;
		// Loads and stores
		bool memory = false;
		bool store = false;
		bool atomic = false;
		bool checks = false; // Checks the bounds for the accesses that follow
		bool writeback = false; // Stores the dirty registers first
		uint8_t base = 0;
		int32_t offset = 0;  // from the host address in host_base(base)
		int32_t imm = 0;
		int32_t bias = 0;    // host_base(base) = arena + base + bias
		int32_t load_lo = 0, load_hi = -1, store_lo = 0, store_hi = -1; // ranges
	};
	// How the function uses an F-register decides where it is kept
	enum FClass : uint8_t { F_MEMORY, F_SINGLE, F_DOUBLE };
	enum : uint8_t { SEEN_SINGLE = 1, SEEN_DOUBLE = 2 };

	struct Loop {
		uint32_t lo, hi;
		int parent = -1;
		bool dispatch = false; // Can be entered at a label inside of it
		size_t ctl = 0;
	};
	enum CtlKind : uint8_t { CTL_BLOCK, CTL_LOOP, CTL_IF, CTL_TRY };

	// --- Analysis ---
	void analyze();
	void analyze_instruction(const Instr& in, Info& info);
	bool analyze_float(const Instr& in, Info& info);
	void analyze_memory();
	void analyze_registers(bool writeback);
	void analyze_loops();
	int32_t local_target(address_t addr) const {
		const auto t = program.find(addr);
		return (t >= int32_t(first) && t < int32_t(first + count)) ? t - int32_t(first) : -1;
	}
	bool is_flow(uint32_t i, typename Program::Flow flow) const {
		return info[i].kind == K_FLOW && instrs[i].flow == flow;
	}
	// Labels that a dispatch can reach are numbered from 1, in order
	uint32_t number_of(uint32_t t) const {
		return 1 + (std::lower_bound(inner.begin(), inner.end(), t) - inner.begin());
	}
	// Whether a store of the registers precedes the instruction's effects
	bool is_sync(uint32_t i) const {
		switch (info[i].kind) {
		case K_SIMPLE: case K_CALLBACK: case K_SYSCALL: case K_EBREAK: case K_FENCEI: return true;
		case K_FLOW: return instrs[i].flow == Program::CALL || instrs[i].flow == Program::CALL_REG;
		default: return false;
		}
	}
	bool can_step(uint32_t i) const { return info[i].checks || info[i].atomic; }
	uint64_t step_mask(uint32_t i) const { return info[i].writeback ? 0 : info[i].dirty; }
	// What a dyncall leaves in locals, and has to be stored if it does not continue
	uint64_t dyncall_mask(uint32_t i) const {
		return info[i].writeback ? 0 : info[i].dirty & ~(info[i].args | info[i].def);
	}

	// --- Regions: the function itself (-1) and its loops ---
	bool contains(int loop, uint32_t i) const {
		return loop < 0 || (i >= loops[loop].lo && i < loops[loop].hi);
	}
	int region_of_label(uint32_t t) const {
		const int loop = loop_of[t];
		return (loop >= 0 && loops[loop].lo == t) ? loops[loop].parent : loop;
	}
	// The label to branch to from within a region in order to reach label t: t
	// itself or the header of the outermost loop that must be entered first.
	uint32_t visible_label(uint32_t t, uint32_t from) const {
		int region = region_of_label(t);
		while (!contains(region, from)) {
			t = loops[region].lo;
			region = loops[region].parent;
		}
		return t;
	}
	uint32_t visible_label_in(uint32_t t, int region) const {
		for (int r = region_of_label(t); r != region; r = loops[r].parent)
			t = loops[r].lo;
		return t;
	}
	// The innermost loop around the instruction that also contains t, or -1
	int common_loop(uint32_t i, uint32_t t) const {
		int loop = loop_of[i];
		while (loop >= 0 && !contains(loop, t)) loop = loops[loop].parent;
		return loop;
	}
	void open_chain(uint32_t t) {
		for (;;) {
			opened[t] = true;
			const int region = region_of_label(t);
			if (region < 0) break;
			t = loops[region].lo;
		}
	}

	// --- Control flow bookkeeping ---
	size_t push(CtlKind k) { ctl.push_back(k); return ctl.size() - 1; }
	void pop_end() { ctl.pop_back(); c.end(); }
	uint32_t depth_to(size_t ctl_index) const { return uint32_t(ctl.size() - 1 - ctl_index); }
	uint32_t depth_exit() const { return depth_to(0); }
	uint32_t depth_label(uint32_t t) const { return depth_to(label_ctl[t]); }
	void if_(uint8_t bt = BLOCK_VOID) { c.if_(bt); push(CTL_IF); }
	void else_() { c.else_(); }
	void end_if() { pop_end(); }

	// --- Registers ---
	uint32_t new_local(uint8_t type) {
		local_types.push_back(type);
		return L_FIRST + local_types.size() - 1;
	}
	uint32_t xlocal(unsigned r) {
		if (xlocals[r] == 0) xlocals[r] = new_local(I64);
		return xlocals[r];
	}
	uint32_t flocal(unsigned r) {
		if (flocals[r] == 0) flocals[r] = new_local(fclass[r] == F_DOUBLE ? F64 : F32);
		return flocals[r];
	}
	uint32_t host_base(unsigned r) {
		if (hlocals[r] == 0) hlocals[r] = new_local(I32);
		return hlocals[r];
	}
	void get(unsigned r) { if (r == 0) c.i64_const(0); else c.local_get(xlocal(r)); }
	void set(unsigned r) { c.local_set(xlocal(r)); }
	uint32_t freg(unsigned r) const { return layout.fregs_off + 8 * r; }
	void store_registers(uint64_t mask) {
		for (unsigned r = 1; r < 32; r++) {
			if (mask & ireg(r)) {
				c.local_get(P_CPU); get(r); c.i64_store(layout.regs_off + 8 * r);
			}
		}
		for (unsigned r = 0; r < 32; r++) {
			if (!(mask & freg_bit(r))) continue;
			// A single-precision write preserves the upper 32 bits
			c.local_get(P_CPU); c.local_get(flocal(r));
			if (fclass[r] == F_DOUBLE) c.f64_store(freg(r)); else c.f32_store(freg(r));
		}
	}
	void load_registers(uint64_t mask) {
		for (unsigned r = 1; r < 32; r++) {
			if (mask & ireg(r)) {
				c.local_get(P_CPU); c.i64_load(layout.regs_off + 8 * r); set(r);
			}
		}
		for (unsigned r = 0; r < 32; r++) {
			if (!(mask & freg_bit(r))) continue;
			c.local_get(P_CPU);
			if (fclass[r] == F_DOUBLE) c.f64_load(freg(r)); else c.f32_load(freg(r));
			c.local_set(flocal(r));
		}
	}
	void fget(unsigned r, bool dbl) {
		if (fclass[r] != F_MEMORY) { c.local_get(flocal(r)); return; }
		c.local_get(P_CPU);
		if (dbl) c.f64_load(freg(r)); else c.f32_load(freg(r));
	}
	template <typename F>
	void fset(unsigned r, bool dbl, F value) {
		if (fclass[r] != F_MEMORY) { value(); c.local_set(flocal(r)); return; }
		c.local_get(P_CPU); value();
		if (dbl) c.f64_store(freg(r)); else c.f32_store(freg(r));
	}
	void load_arena() {
		if (use_arena && uses_memory) {
			c.local_get(P_CPU); c.i32_load(layout.arena_off); c.local_set(L_ARENA);
		}
	}
	// Another function or a callback has executed
	void reload(uint32_t i) {
		load_arena();
		if (i + 1 < count) load_registers(info[i + 1].live);
	}

	// --- Instruction counting ---
	void flush_counter() {
		add_counter(icount);
		icount = 0;
	}
	void add_counter(uint64_t instructions) {
		if (instructions > 0) {
			c.local_get(P_IC); c.i64_const(instructions); c.op(I64_ADD); c.local_set(P_IC);
		}
	}

	// --- Exits and jumps ---
	// Bit 0 of a returned PC asks for the dispatch: something has to be done
	// there, or the PC is not translated. No caller expects such a PC.
	void set_pc(address_t pc) { c.i64_const(int64_t(pc)); c.local_set(P_PC); }
	void leave_at(address_t pc) { set_pc(pc | 1); c.br(depth_exit()); }
	// Exits are kept out of the loops they leave, so that what they store does
	// not take part in the register allocation of the loop. One for each set of
	// registers: store them, and optionally have the handler execute one
	// instruction, which either raises an exception or completes the access.
	enum Stub : uint8_t {
		STUB_LEAVE,
		STUB_STEP,    // after the handler has executed one instruction
		STUB_RETHROW, // with the exception of a dyncall
	};
	uint32_t depth_stub(uint64_t mask, Stub stub) const { return depth_to(stub_ctl.at({ stub, mask })); }

	void unwind_at_full_depth() {
		c.local_get(P_DEPTH); c.op(I32_EQZ); c.br_if(depth_exit());
	}
	void call_arguments() {
		c.local_get(P_CPU); c.local_get(P_IC); c.local_get(P_LIMIT);
		c.local_get(P_PC);
		c.local_get(P_DEPTH); c.i32_const(1); c.op(I32_SUB);
	}
	// Execute from a PC in another function. The registers have been stored.
	void call_function(address_t target) {
		const auto t = program.find(target);
		if (t < 0) { leave_at(target); return; }
		set_pc(target);
		unwind_at_full_depth();
		in_callback(true);
		call_arguments();
		out.calls.push_back({ c.size() + 1, program.instrs[t].function });
		c.call_patched(WASM_CALL_LEB);
		c.local_set(P_PC); c.local_set(P_IC);
	}
	// The same for the PC in P_PC
	void call_indirect() {
		c.local_get(P_PC); c.global_get(GLOBAL_BEGIN); c.op(I64_SUB); c.local_tee(L_T0);
		c.global_get(GLOBAL_SIZE); c.op(I64_GE_U);
		if_();
			c.local_get(P_PC); c.i64_const(1); c.op(I64_OR); c.local_set(P_PC);
			c.br(depth_exit());
		end_if();
		unwind_at_full_depth();
		in_callback(true);
		call_arguments();
		push_lookup(L_T0);
		c.i32_load16_u(offsetof(WasmLookup, function));
		c.call_indirect(TYPE_FUNC, TABLE_MODULE);
		c.local_set(P_PC); c.local_set(P_IC);
	}
	// The address of the WasmLookup for an offset from GLOBAL_BEGIN: there is
	// one for every two bytes of code.
	void push_lookup(uint32_t offset) {
		c.global_get(GLOBAL_LOOKUP); c.local_get(offset); c.op(I32_WRAP_I64);
		c.i32_const(1); c.op(I32_SHL); c.op(I32_ADD);
	}
	void check_limit(uint32_t i, address_t pc) {
		set_pc(pc | 1);
		c.local_get(P_IC); c.local_get(P_LIMIT); c.op(I64_GE_U);
		c.br_if(depth_stub(info[i].dirty, STUB_LEAVE));
	}
	void jump(uint32_t i, address_t target, bool conditional);
	void jump_register(uint32_t i);
	void emit_call(uint32_t i);

	// --- Memory ---
	static constexpr bool masked_arena = encompassing_Nbit_arena != 0;
	void emit_checks(uint32_t i);
	void step_instruction(uint32_t i);
	// Push the host address of an access, and return its offset
	uint32_t host_address(const Info& mi) {
		if constexpr (masked_arena) {
			c.local_get(L_ARENA);
			get(mi.base);
			if (mi.imm != 0) { c.i64_const(mi.imm); c.op(I64_ADD); }
			if constexpr (encompassing_Nbit_arena < 32) {
				c.i64_const(int64_t(encompassing_arena_mask)); c.op(I64_AND);
			}
			c.op(I32_WRAP_I64);
			c.op(I32_ADD);
			return 0;
		}
		c.local_get(host_base(mi.base));
		return mi.offset;
	}
	void paged_address(const Info& mi) {
		c.local_get(P_CPU);
		get(mi.base);
		if (mi.imm != 0) { c.i64_const(mi.imm); c.op(I64_ADD); }
	}
	void load_op(unsigned funct3, uint32_t off) {
		switch (funct3) {
		case 0: c.i64_load8_s(off); break;
		case 1: c.i64_load16_s(off); break;
		case 2: c.i64_load32_s(off); break;
		case 3: c.i64_load(off); break;
		case 4: c.i64_load8_u(off); break;
		case 5: c.i64_load16_u(off); break;
		case 6: c.i64_load32_u(off); break;
		}
	}
	void store_op(unsigned funct3, uint32_t off) {
		switch (funct3) {
		case 0: c.i64_store8(off); break;
		case 1: c.i64_store16(off); break;
		case 2: c.i64_store32(off); break;
		case 3: c.i64_store(off); break;
		}
	}
	void memory_load(uint32_t i, unsigned funct3) {
		if (use_arena) {
			const auto off = host_address(info[i]);
			load_op(funct3, off);
		} else {
			paged_address(info[i]); c.i32_const(funct3);
			c.i64_const(int64_t(instrs[i].pc)); c.call(IMP_LOAD);
		}
	}
	// value() pushes the (i64) value to store
	template <typename F>
	void memory_store(uint32_t i, unsigned funct3, F value) {
		if (use_arena) {
			const auto off = host_address(info[i]);
			value(); store_op(funct3, off);
		} else {
			paged_address(info[i]); value(); c.i32_const(funct3);
			c.i64_const(int64_t(instrs[i].pc)); c.call(IMP_STORE);
		}
	}
	void emit_atomic(uint32_t i);
	void emit_float(uint32_t i);
	void emit_fcvt_to_int(unsigned rd, unsigned rs1, bool dbl, unsigned type, unsigned rm);
	void emit_minmax(unsigned rd, unsigned rs1, unsigned rs2, bool dbl, bool max);
	void emit_fused(unsigned rd, unsigned rs1, unsigned rs2, unsigned rs3, bool dbl, unsigned opcode);

	// --- Calls into the emulator ---
	// Nested frames have stored their registers, and these locals are stale:
	// tell the exception handler (which exists without an arena) not to.
	void in_callback(bool value) {
		if (catches) { c.i32_const(value); c.local_set(L_CALLED); }
	}
	void push_handler(const Instr& in) {
		const auto handler = CPU<W>::decode(in.raw).handler;
		c.local_get(P_CPU); c.i32_const(int32_t(in.raw.whole));
		c.i32_const(int32_t(DecoderData<W>::handler_index_for(handler)));
		c.i64_const(int64_t(in.pc));
	}
	void finish_callback(uint32_t i);
	void emit_callback(uint32_t i);
	void emit_simple(uint32_t i);
	void emit_dyncall(uint32_t i);

	// --- Arithmetic helpers ---
	void bin64(unsigned rd, unsigned rs1, unsigned rs2, uint8_t op) {
		get(rs1); get(rs2); c.op(op); set(rd);
	}
	void bin32(unsigned rd, unsigned rs1, unsigned rs2, uint8_t op) {
		get(rs1); c.op(I32_WRAP_I64); get(rs2); c.op(I32_WRAP_I64);
		c.op(op); c.op(I64_EXTEND_I32_S); set(rd);
	}
	void zext32(unsigned r) { get(r); c.i64_const(0xFFFFFFFF); c.op(I64_AND); }
	// (rs1 op rs2) as i32 -> 0/1 in rd
	void compare64(unsigned rd, unsigned rs1, unsigned rs2, uint8_t op) {
		get(rs1); get(rs2); c.op(op); c.op(I64_EXTEND_I32_U); set(rd);
	}
	void emit_mulh(unsigned rd, unsigned rs1, unsigned rs2, unsigned funct3);
	void emit_divrem(unsigned rd, unsigned rs1, unsigned rs2, unsigned funct3, bool word);
	void select_minmax(unsigned rd, unsigned rs1, unsigned rs2, uint8_t cmp) {
		get(rs1); get(rs2); get(rs1); get(rs2); c.op(cmp); c.select(); set(rd);
	}

	bool emit_op_imm(const rv32i_instruction instr);
	bool emit_op(const rv32i_instruction instr);
	bool emit_op_imm32(const rv32i_instruction instr);
	bool emit_op32(const rv32i_instruction instr);
	bool emit_integer(const Instr& in);
	void emit_instruction(uint32_t i);
	void emit_dispatch(int region);
	void branch_table(uint32_t label, const std::vector<std::pair<uint32_t, uint32_t>>& targets);
	void emit_region(int region);

	const Program& program;
	const Instr* const instrs;
	const uint32_t count;
	const uint32_t first; // index of the first instruction in the program
	const WasmLayout& layout;
	bool use_arena = false;
	bool uses_memory = false;
	bool catches = false; // Stores registers when a load or store raises
	address_t arena_end = 0;
	address_t arena_roend = 0;

	std::vector<Info> info;
	std::vector<Loop> loops;     // sorted, outer loops first
	std::vector<int> loop_of;    // the innermost loop of each instruction
	std::vector<uint32_t> inner; // labels that a dispatch must be able to reach
	std::vector<uint32_t> table; // possible targets of indirect jumps
	std::vector<uint8_t> opened; // labels that end a block
	std::vector<size_t> label_ctl;
	std::map<std::pair<Stub, uint64_t>, size_t> stub_ctl;
	uint64_t written = 0;
	uint64_t end_dirty = 0;      // after the last instruction
	std::array<uint8_t, 32> seen {};
	std::array<FClass, 32> fclass {};
	std::array<uint32_t, 32> xlocals {}, flocals {}, hlocals {};
	std::vector<uint8_t> local_types;

	WasmFuncOutput out;
	Code& c = out.code;
	std::vector<CtlKind> ctl;
	uint64_t icount = 0;
};

template <int W>
void WasmEmitter<W>::analyze_instruction(const Instr& in, Info& mi)
{
	const auto instr = in.instr;
	if (!in.valid) {
		mi.kind = K_CALLBACK;
		return;
	}
	if (in.dyncall != 0) {
		mi.kind = K_DYNCALL;
		for (unsigned r = 10; r < 10 + Dyncall::outputs(in.dyncall); r++) mi.results |= ireg(r);
		for (unsigned r = 10; r < 10 + Dyncall::inputs(in.dyncall); r++) mi.args |= ireg(r);
		if (Dyncall::floats(in.dyncall)) {
			mi.results |= freg_bit(REG_FA0) | freg_bit(REG_FA0 + 1);
			for (unsigned r = REG_FA0; r < REG_FA0 + 8; r++) mi.args |= freg_bit(r);
		}
		// The function may leave its results alone, and may call back into the
		// guest, which begins its stack at SP.
		mi.args |= mi.results | ireg(REG_SP);
		mi.def = mi.results;
		if (in.flow == Program::CALL) mi.def |= ireg(REG_RA);
		return;
	}
	if (in.flow != Program::SEQUENTIAL) {
		mi.kind = K_FLOW;
		switch (in.flow) {
		case Program::BRANCH:
			mi.use = ireg(instr.Btype.rs1) | ireg(instr.Btype.rs2);
			break;
		case Program::CALL:
			mi.def = ireg(instr.Itype.rd); // In the same place in JAL
			break;
		case Program::CALL_REG:
			mi.def = ireg(instr.Itype.rd);
			[[fallthrough]];
		case Program::JUMP_REG:
		case Program::RETURN:
			mi.use = ireg(instr.Itype.rs1);
			break;
		default:
			break;
		}
		return;
	}
	const auto access = [&] (unsigned base, int32_t imm, bool store) {
		mi.memory = true;
		mi.store = store;
		mi.base = base;
		mi.imm = imm;
		mi.use |= ireg(base);
	};

	switch (instr.opcode()) {
	case RV32I_LOAD:
		if (instr.Itype.funct3 > 6) break;
		// Match LOAD_X_DUMMY by skipping LBU, LHU and LWU to x0.
		if (instr.Itype.rd == 0 && instr.Itype.funct3 >= 4) { mi.kind = K_NOP; return; }
		access(instr.Itype.rs1, instr.Itype.signed_imm(), false);
		mi.def = ireg(instr.Itype.rd);
		return;
	case RV32I_STORE:
		if (instr.Stype.funct3 > 3) break;
		access(instr.Stype.rs1, instr.Stype.signed_imm(), true);
		mi.use |= ireg(instr.Stype.rs2);
		return;
	case RV32I_LUI:
	case RV32I_AUIPC:
		mi.def = ireg(instr.Utype.rd);
		if (instr.Utype.rd == 0) mi.kind = K_NOP;
		return;
	case RV32I_OP_IMM:
	case RV64I_OP_IMM32:
	case RV32I_OP:
	case RV64I_OP32: {
		if (instr.Rtype.rd == 0) {
			// NOP and HINTs
			if (instr.opcode() == RV32I_OP_IMM || (instr.opcode() == RV32I_OP
				&& (instr.Rtype.funct7 == 0x00 || instr.Rtype.funct7 == 0x20))) {
				mi.kind = K_NOP;
				return;
			}
			break;
		}
		// Try to emit the instruction, and discard the result
		const size_t size = c.size();
		const bool emitted = emit_integer(in);
		c.data.resize(size);
		if (!emitted) break;
		mi.use = ireg(instr.Itype.rs1);
		if (instr.opcode() == RV32I_OP || instr.opcode() == RV64I_OP32)
			mi.use |= ireg(instr.Rtype.rs2);
		mi.def = ireg(instr.Itype.rd);
		return;
	}
	case RV32I_FENCE:
		if (instr.Itype.funct3 == 0) { mi.kind = K_NOP; return; } // Nothing to order
		if (instr.Itype.funct3 == 1) { mi.kind = K_FENCEI; return; }
		break;
	case RV32I_SYSTEM:
		if (instr.Itype.funct3 == 0 && instr.Itype.imm == 0) {
			mi.kind = K_SYSCALL;
			mi.use = ireg(REG_ECALL);
			return;
		}
		if (instr.Itype.funct3 == 0 && instr.Itype.imm == 1) { mi.kind = K_EBREAK; return; }
		break;
	case RV32A_ATOMIC: {
		const unsigned f3 = instr.Atype.funct3;
		mi.def = ireg(instr.Atype.rd);
#ifndef __EMSCRIPTEN_SHARED_MEMORY__
		switch (instr.Atype.funct5) {
		case 0x00: case 0x01: case 0x04: case 0x08: case 0x0C: // ADD, SWAP, XOR, OR, AND
		case 0x10: case 0x14: case 0x18: case 0x1C: // MIN, MAX, MINU, MAXU
			if ((f3 == 2 || f3 == 3) && use_arena && !masked_arena) {
				access(instr.Atype.rs1, 0, true);
				mi.use |= ireg(instr.Atype.rs2);
				mi.atomic = true;
				return;
			}
		}
#endif
		mi.kind = K_SIMPLE;
		return;
	}
	case RV32F_LOAD:
	case RV32F_STORE:
	case RV32F_FMADD:
	case RV32F_FMSUB:
	case RV32F_FNMADD:
	case RV32F_FNMSUB:
	case RV32F_FPFUNC:
		if (analyze_float(in, mi)) return;
		mi = {};
		break;
	}
	mi.kind = K_CALLBACK;
}

// Match rvf_instr.cpp with FCSR emulation and NaN-boxing disabled: a single-
// precision result preserves the upper 32 bits, arithmetic rounds to nearest
// even and leaves the exception flags untouched.
template <int W>
bool WasmEmitter<W>::analyze_float(const Instr& in, Info& mi)
{
	if constexpr (fcsr_emulation || nanboxing)
		return false;
	const rv32f_instruction fi { in.instr };
	const auto use = [&] (unsigned r, bool dbl) {
		mi.use |= freg_bit(r);
		seen[r] |= dbl ? SEEN_DOUBLE : SEEN_SINGLE;
	};
	const auto def = [&] (unsigned r, bool dbl) {
		mi.def |= freg_bit(r);
		seen[r] |= dbl ? SEEN_DOUBLE : SEEN_SINGLE;
	};
	const auto access = [&] (unsigned base, int32_t imm, bool store) {
		mi.memory = true;
		mi.store = store;
		mi.base = base;
		mi.imm = imm;
		mi.use |= ireg(base);
	};

	switch (fi.opcode()) {
	case RV32F_LOAD:
		if (fi.Itype.funct3 != 2 && fi.Itype.funct3 != 3) return false; // FLH, vectors
		access(fi.Itype.rs1, fi.Itype.signed_imm(), false);
		if (fi.Itype.funct3 == 2) def(fi.Itype.rd, false);
		else mi.fraw = 1u << fi.Itype.rd;
		return true;
	case RV32F_STORE:
		if (fi.Stype.funct3 != 2 && fi.Stype.funct3 != 3) return false;
		access(fi.Stype.rs1, fi.Stype.signed_imm(), true);
		if (fi.Stype.funct3 == 2) use(fi.Stype.rs2, false);
		else mi.fraw = 1u << fi.Stype.rs2;
		return true;
	}

	const unsigned fmt = fi.R4type.funct2; // 0: single, 1: double
	if (fmt > 1) return false;
	const bool dbl = fmt == 1;
	const unsigned rd = fi.R4type.rd, rs1 = fi.R4type.rs1, rs2 = fi.R4type.rs2;
	const unsigned f3 = fi.R4type.funct3;
	if (fi.opcode() != RV32F_FPFUNC) { // Fused multiply-add
		use(rs1, dbl); use(rs2, dbl); use(fi.R4type.rs3, dbl); def(rd, dbl);
		return true;
	}
	switch (in.instr.Rtype.funct7 >> 2) {
	case RV32F__FADD:
	case RV32F__FSUB:
	case RV32F__FMUL:
	case RV32F__FDIV:
		use(rs1, dbl); use(rs2, dbl); def(rd, dbl);
		return true;
	case RV32F__FSGNJ_NX:
		if (f3 > 2) return false;
		use(rs1, dbl); use(rs2, dbl); def(rd, dbl);
		return true;
	case RV32F__FMIN_MAX:
		if (f3 > 1) return false;
		use(rs1, dbl); use(rs2, dbl); def(rd, dbl);
		return true;
	case RV32F__FSQRT:
		if (rs2 != 0) return false;
		use(rs1, dbl); def(rd, dbl);
		return true;
	case RV32F__FEQ_LT_LE:
		if (f3 > 2) return false;
		if (rd == 0) { mi.kind = K_NOP; return true; }
		use(rs1, dbl); use(rs2, dbl);
		mi.def |= ireg(rd);
		return true;
	case RV32F__FCVT_SD_DS:
		if (rs2 != (fmt ^ 1)) return false;
		use(rs1, !dbl); def(rd, dbl);
		return true;
	case RV32F__FCVT_W_SD:
		if (rs2 > 3) return false;
		if (rd == 0) { mi.kind = K_NOP; return true; }
		mi.def |= ireg(rd);
		// Use the interpreter for rounding modes beyond RNE, RTZ, RDN and RUP.
		if (f3 > 3) mi.kind = K_SIMPLE;
		else use(rs1, dbl);
		return true;
	case RV32F__FCVT_SD_W:
		if (rs2 > 3) return false;
		mi.use |= ireg(rs1);
		def(rd, dbl);
		return true;
	case RV32F__FMV_X_W: // FMV.X.W, FMV.X.D and FCLASS
		if (rs2 != 0) return false;
		if (rd == 0) { mi.kind = K_NOP; return true; }
		mi.def |= ireg(rd);
		if (f3 != 0) mi.kind = K_SIMPLE;
		else use(rs1, dbl);
		return true;
	case RV32F__FMV_W_X: // FMV.W.X, FMV.D.X
		if (f3 != 0 || rs2 != 0) return false;
		mi.use |= ireg(rs1);
		def(rd, dbl);
		return true;
	}
	return false;
}

template <int W>
void WasmEmitter<W>::analyze()
{
	info.resize(count);
	bool previous_zero = false;
	for (uint32_t i = 0; i < count; i++) {
		const auto& in = instrs[i];
		// An all-zero instruction traps. Skip subsequent zeros without a label.
		const bool is_zero = in.raw.half[0] == 0;
		if (is_zero && previous_zero && in.flags == 0) {
			info[i].kind = K_SKIP;
			continue;
		}
		previous_zero = is_zero;
		analyze_instruction(in, info[i]);
	}

	// Registers used with both precisions stay in the register file, which
	// is how a program reinterprets one as the other.
	uint64_t cached = 0xFFFFFFFF;
	for (unsigned r = 0; r < 32; r++) {
		if (seen[r] == (SEEN_SINGLE | SEEN_DOUBLE)) fclass[r] = F_MEMORY;
		else fclass[r] = (seen[r] == SEEN_SINGLE) ? F_SINGLE : F_DOUBLE;
		if (fclass[r] != F_MEMORY) cached |= freg_bit(r);
	}
	for (auto& mi : info) {
		if (mi.fraw != 0) {
			const unsigned r = __builtin_ctz(mi.fraw);
			if (fclass[r] == F_DOUBLE || !mi.store)
				(mi.store ? mi.use : mi.def) |= freg_bit(r);
			if (fclass[r] != F_SINGLE) mi.fraw = 0;
		}
		mi.use &= cached;
		mi.def &= cached;
		mi.args &= cached;
		mi.results &= cached;
		written |= mi.def;
		uses_memory |= mi.memory;
	}
	this->catches = uses_memory && !use_arena;

	this->analyze_loops();
	if (use_arena && !masked_arena)
		this->analyze_memory();
	this->analyze_registers(false);
	std::set<uint64_t> exits, dyncall_exits;
	uint32_t stores = 0;
	for (uint32_t i = 0; i < count; i++) {
		if (can_step(i) && exits.insert(info[i].dirty).second)
			stores += __builtin_popcountll(info[i].dirty);
		if (info[i].kind == K_DYNCALL && dyncall_exits.insert(dyncall_mask(i)).second)
			stores += 2 * __builtin_popcountll(dyncall_mask(i));
	}
	if (stores > WASM_EXIT_STORES_MAX)
		this->analyze_registers(true);
}

template <int W>
void WasmEmitter<W>::analyze_loops()
{
	// Every backward branch closes a loop. Make them nest by extending the
	// loops that end inside of another loop.
	std::map<uint32_t, uint32_t> extents;
	for (uint32_t i = 0; i < count; i++) {
		if (!is_flow(i, Program::BRANCH) && !is_flow(i, Program::JUMP)) continue;
		const auto t = local_target(instrs[i].target);
		if (t >= 0 && t <= int32_t(i)) {
			auto& hi = extents[t];
			hi = std::max(hi, i + 1);
		}
	}
	for (const auto& [lo, hi] : extents)
		loops.push_back({ .lo = lo, .hi = hi });
	for (bool changed = true; changed; ) {
		changed = false;
		for (size_t a = 0; a < loops.size(); a++) {
			for (size_t b = a + 1; b < loops.size() && loops[b].lo < loops[a].hi; b++) {
				if (loops[b].hi > loops[a].hi) {
					loops[a].hi = loops[b].hi;
					changed = true;
				}
			}
		}
	}
	// Loops that nest deeper than any reasonable program are gotos: have the
	// loop around them dispatch to their beginning instead, as every loop is
	// another set of phis for V8. Keep those without other loops inside.
	std::vector<Loop> kept;
	std::vector<uint32_t> nest; // ends of the enclosing loops
	for (size_t l = 0; l < loops.size(); l++) {
		while (!nest.empty() && nest.back() <= loops[l].lo) nest.pop_back();
		const bool innermost = l + 1 == loops.size() || loops[l + 1].lo >= loops[l].hi;
		if (nest.size() >= WASM_LOOP_DEPTH && !innermost) continue;
		nest.push_back(loops[l].hi);
		kept.push_back(loops[l]);
	}
	loops.swap(kept);
	loop_of.assign(count, -1);
	for (size_t l = 0; l < loops.size(); l++) {
		loops[l].parent = loop_of[loops[l].lo];
		std::fill(loop_of.begin() + loops[l].lo, loop_of.begin() + loops[l].hi, int(l));
	}

	// Labels end a block that begins with their region
	opened.assign(count, false);
	label_ctl.assign(count, 0);
	for (uint32_t i = 0; i < count; i++) {
		if (i > 0 && (instrs[i].flags & Program::IS_ENTRY)) inner.push_back(i);
		if (i > 0 && (instrs[i].flags & Program::IS_DATA)) table.push_back(i);
		if (!is_flow(i, Program::BRANCH) && !is_flow(i, Program::JUMP)) continue;
		const auto t = local_target(instrs[i].target);
		if (t > int32_t(i)) {
			const auto label = visible_label(t, i);
			opened[label] = true;
			if (label != uint32_t(t)) inner.push_back(t);
		} else if (t >= 0 && loops[common_loop(i, t)].lo != uint32_t(t)) {
			inner.push_back(t);
		}
	}
	std::sort(inner.begin(), inner.end());
	inner.erase(std::unique(inner.begin(), inner.end()), inner.end());
	for (const auto t : inner) {
		open_chain(t);
		for (int l = loop_of[t]; l >= 0; l = loops[l].parent)
			if (loops[l].lo != t) loops[l].dispatch = true;
	}
}

// Check the bounds once for all accesses from the same base register that are
// certain to follow, unless there is an exception. When the check fails so
// would one of the accesses, and the interpreter gets to do them one by one.
template <int W>
void WasmEmitter<W>::analyze_memory()
{
	struct Range {
		int32_t lo = 0, hi = -1;
		bool empty() const { return hi < lo; }
		bool contains(int32_t v) const { return v >= lo && v <= hi; }
		void add(int32_t v) {
			if (empty()) lo = hi = v;
			else { lo = std::min(lo, v); hi = std::max(hi, v); }
		}
	};
	struct Checked { bool valid = false; Range load, store; int32_t bias = 0; };
	std::array<Checked, 32> checked;
	std::vector<bool> label(count, false);
	for (uint32_t i = 0; i < count; i++) label[i] = opened[i];
	for (const auto& loop : loops) label[loop.lo] = true;

	for (uint32_t i = 0; i < count; i++) {
		auto& mi = info[i];
		if (label[i]) checked.fill({});
		if (mi.memory) {
			auto& ch = checked[mi.base];
			const bool covered = ch.valid && (ch.store.contains(mi.imm)
				|| (!mi.store && ch.load.contains(mi.imm)));
			if (!covered) {
				for (uint32_t j = i; j < count; j++) {
					const auto& mj = info[j];
					if ((j > i && label[j]) || mj.kind > K_SKIP) break;
					if (mj.memory && mj.base == mi.base)
						(mj.store ? ch.store : ch.load).add(mj.imm);
					if (mj.def & ireg(mi.base)) break;
				}
				// The stack is never next to read-only memory
				if (mi.base == REG_SP && !ch.store.empty() && !ch.load.empty()) {
					ch.store.add(ch.load.lo);
					ch.store.add(ch.load.hi);
				}
				ch.valid = true;
				ch.bias = 0;
				if (!ch.load.empty())  ch.bias = std::min(ch.bias, ch.load.lo);
				if (!ch.store.empty()) ch.bias = std::min(ch.bias, ch.store.lo);
				mi.checks = true;
				mi.load_lo  = ch.load.lo;  mi.load_hi  = ch.load.hi;
				mi.store_lo = ch.store.lo; mi.store_hi = ch.store.hi;
			}
			mi.bias = ch.bias;
			mi.offset = mi.imm - ch.bias;
		}
		if ((is_sync(i) && mi.kind != K_SIMPLE) || mi.kind == K_DYNCALL) checked.fill({});
		for (unsigned r = 1; r < 32; r++)
			if (mi.def & ireg(r)) checked[r] = {};
	}
}

template <int W>
void WasmEmitter<W>::analyze_registers(bool writeback)
{
	// Forward: which registers may differ from the register file
	std::vector<uint64_t> incoming(count, 0);
	uint64_t cur = 0;
	for (bool changed = true; changed; ) {
		changed = false;
		cur = 0;
		const auto flow_to = [&] (uint32_t t) {
			if ((incoming[t] | cur) != incoming[t]) {
				incoming[t] |= cur;
				changed = true;
			}
		};
		for (uint32_t i = 0; i < count; i++) {
			auto& mi = info[i];
			cur |= incoming[i];
			mi.dirty = cur;
			if (writeback && (can_step(i) || mi.kind == K_DYNCALL) && __builtin_popcountll(cur) >= WASM_WRITEBACK_REGISTERS)
				mi.writeback = true;
			if (mi.writeback) cur = 0;
			if (is_sync(i)) {
				cur = 0;
			} else if (mi.kind == K_DYNCALL) {
				cur &= ~(mi.args | mi.def);
			} else if (mi.kind == K_FLOW) {
				if (instrs[i].flow == Program::BRANCH || instrs[i].flow == Program::JUMP) {
					if (const auto t = local_target(instrs[i].target); t >= 0) flow_to(t);
				} else if (instrs[i].flow == Program::JUMP_REG) {
					for (const auto t : table) flow_to(t);
				}
				if (instrs[i].flow != Program::BRANCH) cur = 0;
			} else {
				cur |= mi.def;
				// Loading 64 bits into a single-precision register writes both
				if (mi.fraw != 0 && !mi.store) cur &= ~(uint64_t(mi.fraw) << 32);
			}
		}
	}
	this->end_dirty = cur;

	// Backward: which registers will be read, including when storing them
	for (bool changed = true; changed; ) {
		changed = false;
		uint64_t next = end_dirty;
		for (uint32_t i = count; i-- > 0; ) {
			auto& mi = info[i];
			uint64_t live;
			if (mi.kind == K_SIMPLE) {
				live = (next & ~mi.def) | mi.dirty;
			} else if (mi.kind == K_DYNCALL) {
				live = (next & ~mi.def) | mi.dirty;
			} else if (is_sync(i)) {
				live = (mi.dirty & ~mi.def) | mi.use;
			} else if (mi.kind == K_FLOW) {
				live = mi.use;
				switch (instrs[i].flow) {
				case Program::BRANCH:
					live |= next;
					[[fallthrough]];
				case Program::JUMP: {
					const auto t = local_target(instrs[i].target);
					if (t >= 0) live |= info[t].live;
					if (t <= int32_t(i)) live |= mi.dirty; // Can exit
					break;
				}
				case Program::JUMP_REG:
					for (const auto t : table) live |= info[t].live;
					[[fallthrough]];
				default:
					live |= mi.dirty;
				}
			} else {
				live = (next & ~mi.def) | mi.use;
				if (can_step(i)) live |= mi.dirty;
				if (mi.store) live |= mi.dirty & (uint64_t(mi.fraw) << 32);
				if (mi.memory && catches) live |= written;
			}
			if (live != mi.live) {
				mi.live = live;
				changed = true;
			}
			next = live;
		}
	}
}

template <int W>
WasmFuncOutput WasmEmitter<W>::emit()
{
	this->analyze();
	c.data.clear();

	c.block(); push(CTL_BLOCK); // The exit, see depth_exit()
	for (uint32_t i = 0; i < count; i++) {
		if (can_step(i) || (!compressed_enabled && (is_flow(i, Program::CALL_REG)
			|| is_flow(i, Program::JUMP_REG) || is_flow(i, Program::RETURN))))
			stub_ctl[{ STUB_STEP, step_mask(i) }] = 0;
		if (is_flow(i, Program::JUMP_REG) || ((is_flow(i, Program::BRANCH) || is_flow(i, Program::JUMP))
			&& local_target(instrs[i].target) >= 0 && instrs[i].target <= instrs[i].pc))
			stub_ctl[{ STUB_LEAVE, info[i].dirty }] = 0;
		if (info[i].kind == K_DYNCALL) {
			stub_ctl[{ STUB_LEAVE, dyncall_mask(i) }] = 0;
			stub_ctl[{ STUB_RETHROW, dyncall_mask(i) }] = 0;
		}
	}
	for (auto& [key, index] : stub_ctl) {
		c.block(); index = push(CTL_BLOCK);
	}
	if (catches) {
		// Write back guest registers before propagating an emulator exception.
		c.try_(); push(CTL_TRY);
	}
	load_arena();
	emit_region(-1);
	const auto& last = instrs[count - 1];
	if (info[count - 1].kind != K_FLOW || last.flow == Program::BRANCH
		|| last.flow == Program::CALL || last.flow == Program::CALL_REG) {
		flush_counter();
		store_registers(end_dirty);
		call_function(last.next_pc());
		c.br(depth_exit());
	} else {
		c.unreachable();
	}
	if (catches) {
		c.catch_all();
			c.local_get(L_CALLED); c.op(I32_EQZ);
			if_();
				store_registers(written);
			end_if();
			c.rethrow(0);
		pop_end();
	}
	for (auto it = stub_ctl.rbegin(); it != stub_ctl.rend(); ++it) {
		pop_end();
		const auto [stub, mask] = it->first;
		store_registers(mask);
		if (stub == STUB_RETHROW) {
			c.local_get(P_CPU); c.call(IMP_RETHROW);
			c.unreachable();
			continue;
		}
		if (stub == STUB_STEP) {
			c.local_get(P_CPU); c.local_get(P_PC); c.local_get(P_IC);
			c.call(IMP_STEP);
			c.i64_const(1); c.op(I64_OR); c.local_set(P_PC);
		}
		c.br(depth_exit());
	}
	pop_end();
	c.local_get(P_IC); c.local_get(P_PC);
	c.end();
	if (!ctl.empty())
		throw MachineException(INVALID_PROGRAM, "wasm translator: unbalanced control flow");

	// Now that the locals are known
	Code header;
	static constexpr std::array<uint8_t, L_FIRST - L_T0> scratch
		{ I64, I64, I64, I64, I64, I32, I32, I32, I32, F32, F64 };
	local_types.insert(local_types.begin(), scratch.begin(), scratch.end());
	std::vector<std::pair<uint32_t, uint8_t>> runs;
	for (const auto type : local_types) {
		if (runs.empty() || runs.back().second != type) runs.push_back({ 0, type });
		runs.back().first++;
	}
	header.u32(runs.size());
	for (const auto& [n, type] : runs) { header.u32(n); header.u8(type); }
	out.labels = inner;
	for (auto& call : out.calls) call.first += header.size();
	header.append(c);
	c.data.swap(header.data);
	return std::move(out);
}

// Branch to one of the inner labels of a region, from its beginning
template <int W>
void WasmEmitter<W>::emit_dispatch(int region)
{
	std::vector<std::pair<uint32_t, uint32_t>> targets; // number, depth
	const auto collect = [&] {
		for (const auto t : inner) {
			if (contains(region, t) && (region < 0 || t != loops[region].lo))
				targets.push_back({ number_of(t), depth_label(visible_label_in(t, region)) });
		}
	};
	if (region >= 0) {
		c.local_get(L_LABEL);
		if_();
			collect();
			branch_table(L_LABEL, targets);
		end_if();
		return;
	}
	c.local_get(P_PC); c.i64_const(int64_t(instrs[0].pc)); c.op(I64_NE);
	if_();
		collect();
		uint64_t live = 0;
		for (const auto t : inner)
			if (instrs[t].flags & Program::IS_ENTRY) live |= info[t].live;
		load_registers(live);
		c.local_get(P_PC); c.global_get(GLOBAL_BEGIN); c.op(I64_SUB); c.local_set(L_T0);
		push_lookup(L_T0);
		c.i32_load16_u(offsetof(WasmLookup, label)); c.local_set(L_LABEL);
		branch_table(L_LABEL, targets);
	end_if();
}

// Continue after the enclosing block if the label is not one of the targets
template <int W>
void WasmEmitter<W>::branch_table(uint32_t label, const std::vector<std::pair<uint32_t, uint32_t>>& targets)
{
	const uint32_t lo = targets.front().first;
	std::vector<uint32_t> depths(targets.back().first - lo + 1, 0);
	for (const auto& [number, depth] : targets) depths[number - lo] = depth;
	c.local_get(label);
	if (lo != 0) { c.i32_const(lo); c.op(I32_SUB); }
	c.br_table(depths, 0);
}

template <int W>
void WasmEmitter<W>::emit_region(int region)
{
	const uint32_t lo = (region >= 0) ? loops[region].lo : 0;
	const uint32_t hi = (region >= 0) ? loops[region].hi : count;
	const auto ends_block = [&] (uint32_t i) {
		return opened[i] && region_of_label(i) == region;
	};
	for (uint32_t i = hi; i-- > lo; ) {
		if (ends_block(i)) { c.block(); label_ctl[i] = push(CTL_BLOCK); }
	}
	if (region < 0) {
		if (!inner.empty()) emit_dispatch(region);
		load_registers(info[0].live);
	} else if (loops[region].dispatch) {
		emit_dispatch(region);
	}

	for (uint32_t i = lo; i < hi; ) {
		if (ends_block(i)) {
			flush_counter();
			if (depth_label(i) != 0)
				throw MachineException(INVALID_PROGRAM, "wasm translator: label nesting mismatch");
			pop_end();
		}
		const int loop = loop_of[i];
		// The outermost loop beginning here, if it is not this one
		if (loop >= 0 && loop != region && loops[loop].lo == i) {
			flush_counter();
			c.loop(); loops[loop].ctl = push(CTL_LOOP);
			emit_region(loop);
			flush_counter();
			pop_end();
			i = loops[loop].hi;
			continue;
		}
		emit_instruction(i++);
	}
}

// Conditional jumps consume the condition from the operand stack.
template <int W>
void WasmEmitter<W>::jump(uint32_t i, address_t target, bool conditional)
{
	const auto t = local_target(target);
	if (t > int32_t(i)) {
		const auto label = visible_label(t, i);
		if (label == uint32_t(t)) {
			// A forward branch exits the enclosing block at the target label.
			if (conditional) c.br_if(depth_label(label));
			else c.br(depth_label(label));
			return;
		}
		// Into a loop: its header dispatches to the label
		if (conditional) if_();
		c.i32_const(number_of(t)); c.local_set(L_LABEL);
		c.br(depth_label(label));
		if (conditional) end_if();
		return;
	}
	if (conditional) if_();
	if (t >= 0) {
		const auto& loop = loops[common_loop(i, t)];
		check_limit(i, target);
		if (loop.dispatch) {
			c.i32_const((loop.lo == uint32_t(t)) ? 0 : number_of(t));
			c.local_set(L_LABEL);
		}
		c.br(depth_to(loop.ctl));
	} else {
		store_registers(info[i].dirty);
		call_function(target);
		c.br(depth_exit());
	}
	if (conditional) end_if();
}

template <int W>
void WasmEmitter<W>::jump_register(uint32_t i)
{
	std::vector<std::pair<uint32_t, uint32_t>> targets; // number, control
	bool backward = false;
	for (const auto t : table) {
		if (t > i) {
			targets.push_back({ number_of(t), label_ctl[visible_label(t, i)] });
		} else if (const int loop = common_loop(i, t); loop >= 0) {
			targets.push_back({ number_of(t), loops[loop].ctl });
			backward = true;
		}
	}
	if (backward) {
		c.local_get(P_IC); c.local_get(P_LIMIT); c.op(I64_GE_U);
		if_();
			c.local_get(P_PC); c.i64_const(1); c.op(I64_OR); c.local_set(P_PC);
			c.br(depth_stub(info[i].dirty, STUB_LEAVE));
		end_if();
	}
	if (!targets.empty()) {
		const address_t size = instrs[count - 1].next_pc() - instrs[0].pc;
		c.local_get(P_PC); c.i64_const(int64_t(instrs[0].pc)); c.op(I64_SUB);
		c.i64_const(int64_t(size)); c.op(I64_LT_U);
		if_();
			c.local_get(P_PC); c.global_get(GLOBAL_BEGIN); c.op(I64_SUB); c.local_set(L_T0);
			push_lookup(L_T0);
			c.i32_load16_u(offsetof(WasmLookup, label)); c.local_set(L_LABEL);
			for (auto& target : targets) target.second = depth_to(target.second);
			branch_table(L_LABEL, targets);
		end_if();
	}
	store_registers(info[i].dirty);
	call_indirect();
	c.br(depth_exit());
}

template <int W>
void WasmEmitter<W>::emit_call(uint32_t i)
{
	const auto& in = instrs[i];
	store_registers(info[i].dirty & ~info[i].def);
	c.local_get(P_CPU); c.i64_const(int64_t(in.next_pc()));
	c.i64_store(layout.regs_off + 8 * in.instr.Itype.rd);
	if (in.flow == Program::CALL) call_function(in.target);
	else call_indirect();
	c.local_get(P_PC); c.i64_const(int64_t(in.next_pc())); c.op(I64_NE);
	c.br_if(depth_exit());
	in_callback(false);
	reload(i);
}

// Have the interpreter execute the instruction, and leave
template <int W>
void WasmEmitter<W>::step_instruction(uint32_t i)
{
	add_counter(icount);
	set_pc(instrs[i].pc);
	c.br(depth_stub(step_mask(i), STUB_STEP));
}

template <int W>
void WasmEmitter<W>::emit_checks(uint32_t i)
{
	const auto& mi = info[i];
	const auto check = [&] (address_t begin, int32_t lo, int32_t hi) {
		// (base + lo - begin) < (end - begin) - (hi - lo)
		const address_t span = hi - lo;
		const address_t size = (arena_end > begin + span) ? arena_end - begin - span : 0;
		get(mi.base); c.i64_const(int64_t(lo) - int64_t(begin)); c.op(I64_ADD);
		c.i64_const(int64_t(size)); c.op(I64_GE_U);
		if_();
			step_instruction(i);
		end_if();
	};
	if (mi.store_hi >= mi.store_lo) // ARENA_WRITABLE, see tr_api.cpp
		check(arena_roend, mi.store_lo, mi.store_hi);
	if (mi.load_hi >= mi.load_lo && !(mi.load_lo >= mi.store_lo && mi.load_hi <= mi.store_hi)) // ARENA_READABLE
		check(0x1000, mi.load_lo, mi.load_hi);

	c.local_get(L_ARENA); get(mi.base); c.op(I32_WRAP_I64); c.op(I32_ADD);
	if (mi.bias != 0) { c.i32_const(mi.bias); c.op(I32_ADD); }
	c.local_set(host_base(mi.base));
}

template <int W>
void WasmEmitter<W>::finish_callback(uint32_t i)
{
	c.local_set(L_TI);
	in_callback(false);
	c.local_get(P_CPU); c.i64_load(layout.counter_off); c.local_set(P_IC);
	if (info[i].kind == K_FENCEI) {
		// Return to dispatch because FENCE.I can invalidate translated code.
		leave_at(instrs[i].next_pc());
		return;
	}
	c.local_get(L_TI);
	if_();
		c.local_get(P_CPU); c.i64_load(layout.pc_off); c.i64_const(1); c.op(I64_OR); c.local_set(P_PC);
		c.br(depth_exit());
	end_if();
	reload(i);
}

template <int W>
void WasmEmitter<W>::emit_callback(uint32_t i)
{
	const auto& in = instrs[i];
	flush_counter();
	store_registers(info[i].dirty);
	in_callback(true);
	if (info[i].kind == K_SYSCALL || info[i].kind == K_EBREAK) {
		c.local_get(P_CPU); c.i64_const(int64_t(in.pc)); c.local_get(P_IC);
		if (info[i].kind == K_EBREAK) c.i64_const(SYSCALL_EBREAK);
		else get(REG_ECALL);
		c.call(IMP_SYSCALL);
	} else {
		push_handler(in);
		c.local_get(P_IC);
		c.call(IMP_EXECUTE);
		out.fallbacks++;
	}
	finish_callback(i);
}

template <int W>
void WasmEmitter<W>::emit_simple(uint32_t i)
{
	store_registers(info[i].dirty);
	in_callback(true);
	push_handler(instrs[i]);
	c.call(IMP_EXECUTE_SIMPLE);
	in_callback(false);
	load_registers(info[i].def);
	out.fallbacks++;
}

// Call the function in the dyncall table, which is only written before programs
// run. Registers that are not its arguments or results stay in their locals.
template <int W>
void WasmEmitter<W>::emit_dyncall(uint32_t i)
{
	const auto& in = instrs[i];
	const auto& mi = info[i];
	const uint32_t index = in.dyncall >> 20;
	const bool stub = in.flow == Program::CALL;
	if (stub) icount += 2; // The dyncall and the return
	flush_counter();
	store_registers(mi.writeback ? mi.dirty : (mi.dirty & mi.args));
	if (stub) { // Also for the backtrace
		c.i64_const(int64_t(in.next_pc())); c.local_set(xlocal(REG_RA));
		store_registers(ireg(REG_RA));
	}
	c.local_get(P_CPU); c.local_get(P_IC); c.i64_store(layout.counter_off);
	c.local_get(P_CPU); c.i64_const(int64_t(stub ? in.target : in.pc)); c.i64_store(layout.pc_off);

	c.local_get(P_CPU);
	if (layout.machine_off != 0) { c.i32_const(layout.machine_off); c.op(I32_ADD); }
	c.i32_const(index);
	c.i32_const(int32_t(layout.dyncalls)); c.i32_load(0); c.i32_load(index * sizeof(uint32_t));
	c.call_indirect(TYPE_DYNCALL, TABLE_HOST);
	c.br_if(depth_stub(dyncall_mask(i), STUB_RETHROW));

	// The function can add to the counter, and lower the limit to stop the machine
	c.local_get(P_CPU); c.i64_load(layout.counter_off); c.local_set(P_IC);
	set_pc(in.next_pc() | 1);
	c.local_get(P_CPU); c.i64_load(layout.counter_off + 8); c.local_get(P_LIMIT); c.op(I64_LT_U);
	c.br_if(depth_stub(dyncall_mask(i), STUB_LEAVE));
	load_arena();
	load_registers(mi.results & ((i + 1 < count) ? info[i + 1].live : 0));
}

template <int W>
void WasmEmitter<W>::emit_atomic(uint32_t i)
{
	const auto instr = instrs[i].instr;
	const auto& mi = info[i];
	const unsigned rs2 = instr.Atype.rs2;
	const bool word = instr.Atype.funct3 == 2;
	get(mi.base); c.op(I32_WRAP_I64); c.i32_const(word ? 3 : 7); c.op(I32_AND);
	if_();
		step_instruction(i);
	end_if();
	const auto old = [&] { c.local_get(L_T0); };
	const auto operand = [&] { get(rs2); if (word) c.op(I64_EXTEND32_S); };
	c.local_get(host_base(mi.base));
	if (word) c.i64_load32_s(mi.offset); else c.i64_load(mi.offset);
	c.local_set(L_T0);
	c.local_get(host_base(mi.base));
	const auto minmax = [&] (uint8_t cmp) { old(); operand(); old(); operand(); c.op(cmp); c.select(); };
	switch (instr.Atype.funct5) {
	case 0x00: old(); operand(); c.op(I64_ADD); break;
	case 0x01: operand(); break;
	case 0x04: old(); operand(); c.op(I64_XOR); break;
	case 0x08: old(); operand(); c.op(I64_OR); break;
	case 0x0C: old(); operand(); c.op(I64_AND); break;
	case 0x10: minmax(I64_LT_S); break;
	case 0x14: minmax(I64_GT_S); break;
	case 0x18: minmax(I64_LT_U); break; // Sign-extension preserves the order
	case 0x1C: minmax(I64_GT_U); break;
	}
	if (word) c.i64_store32(mi.offset); else c.i64_store(mi.offset);
	if (instr.Atype.rd != 0) { old(); set(instr.Atype.rd); }
}

template <int W>
bool WasmEmitter<W>::emit_integer(const Instr& in)
{
	switch (in.instr.opcode()) {
	case RV32I_OP_IMM: return emit_op_imm(in.instr);
	case RV32I_OP: return emit_op(in.instr);
	case RV64I_OP_IMM32: return emit_op_imm32(in.instr);
	case RV64I_OP32: return emit_op32(in.instr);
	}
	return false;
}

template <int W>
void WasmEmitter<W>::emit_instruction(uint32_t i)
{
	const auto& in = instrs[i];
	const auto& mi = info[i];
	const auto instr = in.instr;
	if (mi.kind == K_SKIP) return;
	icount++;

	switch (mi.kind) {
	case K_NOP:
		return;
	case K_SIMPLE:
		emit_simple(i);
		return;
	case K_CALLBACK:
	case K_SYSCALL:
	case K_EBREAK:
	case K_FENCEI:
		emit_callback(i);
		return;
	case K_DYNCALL:
		emit_dyncall(i);
		return;
	case K_FLOW:
		break;
	default:
		if (mi.writeback) store_registers(mi.dirty);
		if (mi.checks) emit_checks(i);
		switch (instr.opcode()) {
		case RV32I_LOAD:
			memory_load(i, instr.Itype.funct3);
			if (instr.Itype.rd != 0) set(instr.Itype.rd);
			else c.drop();
			return;
		case RV32I_STORE:
			memory_store(i, instr.Stype.funct3, [&] { get(instr.Stype.rs2); });
			return;
		case RV32I_LUI:
			c.i64_const(instr.Utype.upper_imm()); set(instr.Utype.rd);
			return;
		case RV32I_AUIPC:
			c.i64_const(int64_t(in.pc + int64_t(instr.Utype.upper_imm()))); set(instr.Utype.rd);
			return;
		case RV32A_ATOMIC:
			emit_atomic(i);
			return;
		case RV32I_OP_IMM:
		case RV32I_OP:
		case RV64I_OP_IMM32:
		case RV64I_OP32:
			emit_integer(in);
			return;
		default:
			emit_float(i);
			return;
		}
	}

	// Jumps
	if (in.flow == Program::CALL_REG || in.flow == Program::JUMP_REG || in.flow == Program::RETURN) {
		get(instr.Itype.rs1);
		if (instr.Itype.signed_imm() != 0) { c.i64_const(instr.Itype.signed_imm()); c.op(I64_ADD); }
		c.i64_const(~int64_t(1)); c.op(I64_AND);
		c.local_set(P_PC);
		if constexpr (!compressed_enabled) {
			// Have the interpreter raise the alignment exception.
			c.local_get(P_PC); c.i64_const(2); c.op(I64_AND); c.op(I32_WRAP_I64);
			if_();
				step_instruction(i);
			end_if();
		}
	}
	flush_counter();
	switch (in.flow) {
	case Program::BRANCH: {
		static constexpr uint8_t ops[8] = { I64_EQ, I64_NE, 0, 0, I64_LT_S, I64_GE_S, I64_LT_U, I64_GE_U };
		get(instr.Btype.rs1); get(instr.Btype.rs2); c.op(ops[instr.Btype.funct3]);
		jump(i, in.target, true);
		return;
	}
	case Program::JUMP:
		jump(i, in.target, false);
		return;
	case Program::CALL:
	case Program::CALL_REG:
		emit_call(i);
		return;
	case Program::JUMP_REG:
		jump_register(i);
		return;
	case Program::RETURN:
		store_registers(mi.dirty);
		c.br(depth_exit());
		return;
	case Program::STOP:
		store_registers(mi.dirty);
		// A maximum of zero is how the machine stops
		c.local_get(P_CPU); c.i64_const(0); c.i64_store(layout.counter_off + 8);
		leave_at(in.next_pc());
		return;
	default:
		return;
	}
}

template <int W>
void WasmEmitter<W>::emit_fused(unsigned rd, unsigned rs1, unsigned rs2, unsigned rs3, bool dbl, unsigned opcode)
{
	// Preserve the placement of negation used by the interpreter handlers.
	const uint8_t neg = dbl ? F64_NEG : F32_NEG;
	fset(rd, dbl, [&] {
		if (layout.fused_madd) {
			const uint32_t splat = dbl ? F64X2_SPLAT : F32X4_SPLAT;
			fget(rs1, dbl); c.op_fd(splat);
			fget(rs2, dbl); c.op_fd(splat);
			fget(rs3, dbl); if (opcode == RV32F_FMSUB) c.op(neg);
			c.op_fd(splat);
			if (opcode == RV32F_FNMSUB) c.op_fd(dbl ? F64X2_RELAXED_NMADD : F32X4_RELAXED_NMADD);
			else c.op_fd(dbl ? F64X2_RELAXED_MADD : F32X4_RELAXED_MADD);
			c.op_fd_lane(dbl ? F64X2_EXTRACT_LANE : F32X4_EXTRACT_LANE, 0);
		} else {
			fget(rs1, dbl); if (opcode == RV32F_FNMSUB) c.op(neg);
			fget(rs2, dbl);
			fget(rs3, dbl); if (opcode == RV32F_FMSUB) c.op(neg);
			c.call(dbl ? IMP_FMA64 : IMP_FMA32);
		}
		if (opcode == RV32F_FNMADD) c.op(neg);
	});
}

// The number if the other operand is a NaN, and the canonical NaN if both are.
// Wasm orders the zeros like RISC-V does.
template <int W>
void WasmEmitter<W>::emit_minmax(unsigned rd, unsigned rs1, unsigned rs2, bool dbl, bool max)
{
	const uint8_t T = dbl ? F64 : F32;
	const uint8_t eq = dbl ? F64_EQ : F32_EQ;
	fset(rd, dbl, [&] {
		fget(rs1, dbl); fget(rs1, dbl); c.op(eq);
		if_(T);
			fget(rs1, dbl); fget(rs2, dbl);
			c.op(dbl ? (max ? F64_MAX : F64_MIN) : (max ? F32_MAX : F32_MIN));
			fget(rs1, dbl);
			fget(rs2, dbl); fget(rs2, dbl); c.op(eq);
			c.select();
		else_();
			fget(rs2, dbl);
			if (dbl) { c.i64_const(0x7ff8000000000000ll); c.op(F64_REINTERPRET_I64); }
			else { c.i32_const(0x7fc00000); c.op(F32_REINTERPRET_I32); }
			fget(rs2, dbl); fget(rs2, dbl); c.op(eq);
			c.select();
		end_if();
	});
}

// Match fcvt_to_integer() by mapping NaN to the integer maximum and
// sign-extending 32-bit results.
template <int W>
void WasmEmitter<W>::emit_fcvt_to_int(unsigned rd, unsigned rs1, bool dbl, unsigned type, unsigned rm)
{
	static constexpr int64_t maxval[4] = { INT32_MAX, -1 /* UINT32_MAX, sign-extended */, INT64_MAX, -1 };
	c.i64_const(maxval[type]);
	fget(rs1, dbl);
	// The saturating conversion already rounds toward zero.
	static constexpr uint8_t round32[4] = { F32_NEAREST, 0, F32_FLOOR, F32_CEIL };
	static constexpr uint8_t round64[4] = { F64_NEAREST, 0, F64_FLOOR, F64_CEIL };
	if (rm != 1) c.op(dbl ? round64[rm] : round32[rm]);
	if (dbl) c.local_tee(L_F64); else c.local_tee(L_F32);
	static constexpr uint32_t sat32[4] = { I32_TRUNC_SAT_F32_S, I32_TRUNC_SAT_F32_U, I64_TRUNC_SAT_F32_S, I64_TRUNC_SAT_F32_U };
	static constexpr uint32_t sat64[4] = { I32_TRUNC_SAT_F64_S, I32_TRUNC_SAT_F64_U, I64_TRUNC_SAT_F64_S, I64_TRUNC_SAT_F64_U };
	c.op_fc(dbl ? sat64[type] : sat32[type]);
	if (type < 2) c.op(I64_EXTEND_I32_S);
	// select(max, converted, isnan)
	if (dbl) { c.local_get(L_F64); c.local_get(L_F64); c.op(F64_NE); }
	else { c.local_get(L_F32); c.local_get(L_F32); c.op(F32_NE); }
	c.select();
	set(rd);
}

template <int W>
void WasmEmitter<W>::emit_float(uint32_t i)
{
	const auto& mi = info[i];
	const rv32f_instruction fi { instrs[i].instr };
	const unsigned rd = fi.R4type.rd, rs1 = fi.R4type.rs1, rs2 = fi.R4type.rs2;
	const unsigned f3 = fi.R4type.funct3;
	const bool dbl = fi.R4type.funct2 == 1;
	const unsigned opcode = fi.opcode();

	if (opcode == RV32F_LOAD) {
		const bool wide = f3 == 3;
		if (fclass[rd] == F_MEMORY || mi.fraw != 0) {
			c.local_get(P_CPU);
			memory_load(i, wide ? 3 : 6);
			if (wide) c.i64_store(freg(rd)); else c.i64_store32(freg(rd));
			if (mi.fraw != 0) load_registers(freg_bit(rd));
		} else if (use_arena) {
			const auto off = host_address(mi);
			if (wide) c.f64_load(off); else c.f32_load(off);
			c.local_set(flocal(rd));
		} else {
			memory_load(i, wide ? 3 : 6);
			if (wide) c.op(F64_REINTERPRET_I64);
			else { c.op(I32_WRAP_I64); c.op(F32_REINTERPRET_I32); }
			c.local_set(flocal(rd));
		}
		return;
	}
	if (opcode == RV32F_STORE) {
		const bool wide = f3 == 3;
		if (fclass[rs2] == F_MEMORY || mi.fraw != 0) {
			// Both halves are needed: write the lower one back first
			if (mi.fraw != 0) store_registers(mi.dirty & freg_bit(rs2));
			memory_store(i, f3, [&] {
				c.local_get(P_CPU);
				if (wide) c.i64_load(freg(rs2)); else c.i64_load32_u(freg(rs2));
			});
		} else if (use_arena) {
			const auto off = host_address(mi);
			c.local_get(flocal(rs2));
			if (wide) c.f64_store(off); else c.f32_store(off);
		} else {
			memory_store(i, f3, [&] {
				c.local_get(flocal(rs2));
				if (wide) c.op(I64_REINTERPRET_F64);
				else { c.op(I32_REINTERPRET_F32); c.op(I64_EXTEND_I32_U); }
			});
		}
		return;
	}
	if (opcode != RV32F_FPFUNC) {
		emit_fused(rd, rs1, rs2, fi.R4type.rs3, dbl, opcode);
		return;
	}

	const auto arith = [&] (uint8_t op32, uint8_t op64) {
		fset(rd, dbl, [&] { fget(rs1, dbl); fget(rs2, dbl); c.op(dbl ? op64 : op32); });
	};
	switch (instrs[i].instr.Rtype.funct7 >> 2) {
	case RV32F__FADD: arith(F32_ADD, F64_ADD); return;
	case RV32F__FSUB: arith(F32_SUB, F64_SUB); return;
	case RV32F__FMUL: arith(F32_MUL, F64_MUL); return;
	case RV32F__FDIV: arith(F32_DIV, F64_DIV); return;
	case RV32F__FMIN_MAX: emit_minmax(rd, rs1, rs2, dbl, f3 == 1); return;
	case RV32F__FSQRT:
		fset(rd, dbl, [&] { fget(rs1, dbl); c.op(dbl ? F64_SQRT : F32_SQRT); });
		return;
	case RV32F__FSGNJ_NX:
		// The sign operations of Wasm are bitwise, also for a NaN
		if (rs1 == rs2) { // FMV, FNEG, FABS
			fset(rd, dbl, [&] {
				fget(rs1, dbl);
				if (f3 == 1) c.op(dbl ? F64_NEG : F32_NEG);
				else if (f3 == 2) c.op(dbl ? F64_ABS : F32_ABS);
			});
		} else if (f3 < 2) {
			fset(rd, dbl, [&] {
				fget(rs1, dbl); fget(rs2, dbl);
				if (f3 == 1) c.op(dbl ? F64_NEG : F32_NEG);
				c.op(dbl ? F64_COPYSIGN : F32_COPYSIGN);
			});
		} else {
			fset(rd, dbl, [&] {
				const uint8_t bits = dbl ? I64_REINTERPRET_F64 : I32_REINTERPRET_F32;
				fget(rs1, dbl); c.op(bits);
				fget(rs2, dbl); c.op(bits);
				if (dbl) { c.i64_const(INT64_MIN); c.op(I64_AND); c.op(I64_XOR); c.op(F64_REINTERPRET_I64); }
				else { c.i32_const(INT32_MIN); c.op(I32_AND); c.op(I32_XOR); c.op(F32_REINTERPRET_I32); }
			});
		}
		return;
	case RV32F__FEQ_LT_LE: {
		static constexpr uint8_t ops32[3] = { F32_LE, F32_LT, F32_EQ };
		static constexpr uint8_t ops64[3] = { F64_LE, F64_LT, F64_EQ };
		fget(rs1, dbl); fget(rs2, dbl); c.op(dbl ? ops64[f3] : ops32[f3]);
		c.op(I64_EXTEND_I32_U); set(rd);
		return;
	}
	case RV32F__FCVT_SD_DS: // A NaN becomes the canonical NaN
		fset(rd, dbl, [&] {
			fget(rs1, !dbl);
			if (dbl) { // FCVT.D.S
				c.local_tee(L_F32); c.op(F64_PROMOTE_F32);
				c.i64_const(0x7ff8000000000000ll); c.op(F64_REINTERPRET_I64);
				c.local_get(L_F32); c.local_get(L_F32); c.op(F32_EQ);
			} else { // FCVT.S.D
				c.local_tee(L_F64); c.op(F32_DEMOTE_F64);
				c.i32_const(0x7fc00000); c.op(F32_REINTERPRET_I32);
				c.local_get(L_F64); c.local_get(L_F64); c.op(F64_EQ);
			}
			c.select();
		});
		return;
	case RV32F__FCVT_W_SD:
		emit_fcvt_to_int(rd, rs1, dbl, rs2, f3);
		return;
	case RV32F__FCVT_SD_W: {
		static constexpr uint8_t ops32[4] = { F32_CONVERT_I32_S, F32_CONVERT_I32_U, F32_CONVERT_I64_S, F32_CONVERT_I64_U };
		static constexpr uint8_t ops64[4] = { F64_CONVERT_I32_S, F64_CONVERT_I32_U, F64_CONVERT_I64_S, F64_CONVERT_I64_U };
		fset(rd, dbl, [&] {
			get(rs1);
			if (rs2 < 2) c.op(I32_WRAP_I64);
			c.op(dbl ? ops64[rs2] : ops32[rs2]);
		});
		return;
	}
	case RV32F__FMV_X_W:
		fget(rs1, dbl);
		if (dbl) c.op(I64_REINTERPRET_F64);
		else { c.op(I32_REINTERPRET_F32); c.op(I64_EXTEND_I32_S); }
		set(rd);
		return;
	case RV32F__FMV_W_X:
		fset(rd, dbl, [&] {
			get(rs1);
			if (dbl) c.op(F64_REINTERPRET_I64);
			else { c.op(I32_WRAP_I64); c.op(F32_REINTERPRET_I32); }
		});
		return;
	}
}

template <int W>
bool WasmEmitter<W>::emit_op_imm(const rv32i_instruction instr)
{
	const unsigned rd = instr.Itype.rd, rs1 = instr.Itype.rs1;
	const int64_t imm = instr.Itype.signed_imm();
	const unsigned shamt = instr.Itype.shift64_imm();
	switch (instr.Itype.funct3) {
	case 0x0: // ADDI
		get(rs1);
		if (imm != 0) { c.i64_const(imm); c.op(I64_ADD); }
		set(rd);
		return true;
	case 0x2: // SLTI
		get(rs1); c.i64_const(imm); c.op(I64_LT_S); c.op(I64_EXTEND_I32_U); set(rd);
		return true;
	case 0x3: // SLTIU
		get(rs1); c.i64_const(imm); c.op(I64_LT_U); c.op(I64_EXTEND_I32_U); set(rd);
		return true;
	case 0x4: get(rs1); c.i64_const(imm); c.op(I64_XOR); set(rd); return true;
	case 0x6: get(rs1); c.i64_const(imm); c.op(I64_OR);  set(rd); return true;
	case 0x7: get(rs1); c.i64_const(imm); c.op(I64_AND); set(rd); return true;
	case 0x1:
		switch (instr.Itype.imm) {
		case 0x600: get(rs1); c.op(I64_CLZ); set(rd); return true;    // CLZ
		case 0x601: get(rs1); c.op(I64_CTZ); set(rd); return true;    // CTZ
		case 0x602: get(rs1); c.op(I64_POPCNT); set(rd); return true; // CPOP
		case 0x604: get(rs1); c.op(I64_EXTEND8_S); set(rd); return true;  // SEXT.B
		case 0x605: get(rs1); c.op(I64_EXTEND16_S); set(rd); return true; // SEXT.H
		}
		switch (instr.Itype.high_bits()) {
		case 0x000: get(rs1); c.i64_const(shamt); c.op(I64_SHL); set(rd); return true; // SLLI
		case 0x280: get(rs1); c.i64_const(int64_t(1) << shamt); c.op(I64_OR);  set(rd); return true; // BSETI
		case 0x480: get(rs1); c.i64_const(~(int64_t(1) << shamt)); c.op(I64_AND); set(rd); return true; // BCLRI
		case 0x680: get(rs1); c.i64_const(int64_t(1) << shamt); c.op(I64_XOR); set(rd); return true; // BINVI
		}
		return false;
	case 0x5:
		switch (instr.Itype.high_bits()) {
		case 0x000: get(rs1); c.i64_const(shamt); c.op(I64_SHR_U); set(rd); return true; // SRLI
		case 0x400: get(rs1); c.i64_const(shamt); c.op(I64_SHR_S); set(rd); return true; // SRAI
		case 0x600: get(rs1); c.i64_const(shamt); c.op(I64_ROTR);  set(rd); return true; // RORI
		case 0x480: // BEXTI
			get(rs1); c.i64_const(shamt); c.op(I64_SHR_U); c.i64_const(1); c.op(I64_AND); set(rd);
			return true;
		}
		return false;
	}
	return false;
}

// The upper 64 bits of the 128-bit product, built from 32-bit halves
// (wasm has no 64x64->128 multiply). MULHU, then the signed corrections:
// MULH subtracts (rs1 < 0 ? rs2 : 0) + (rs2 < 0 ? rs1 : 0), MULHSU only the first.
template <int W>
void WasmEmitter<W>::emit_mulh(unsigned rd, unsigned rs1, unsigned rs2, unsigned funct3)
{
	// T0 = a, T1 = b
	get(rs1); c.local_set(L_T0);
	get(rs2); c.local_set(L_T1);
	// T2 = p00 = a0*b0, T3 = p01 = a0*b1
	// middle = p10 + (p00 >> 32) + (uint32)p01
	// hi = p11 + (middle >> 32) + (p01 >> 32)
	auto lo = [&] (uint32_t l) { c.local_get(l); c.i64_const(0xFFFFFFFF); c.op(I64_AND); };
	auto hi = [&] (uint32_t l) { c.local_get(l); c.i64_const(32); c.op(I64_SHR_U); };
	lo(L_T0); lo(L_T1); c.op(I64_MUL); c.local_set(L_T2);   // p00
	lo(L_T0); hi(L_T1); c.op(I64_MUL); c.local_set(L_T3);   // p01
	// middle = a1*b0 + (p00 >> 32) + (p01 & 0xFFFFFFFF), kept in T2
	hi(L_T0); lo(L_T1); c.op(I64_MUL);
	hi(L_T2); c.op(I64_ADD);
	lo(L_T3); c.op(I64_ADD);
	c.local_set(L_T2);
	// hi = a1*b1 + (middle >> 32) + (p01 >> 32)
	hi(L_T0); hi(L_T1); c.op(I64_MUL);
	hi(L_T2); c.op(I64_ADD);
	hi(L_T3); c.op(I64_ADD);
	if (funct3 == 1 || funct3 == 2) {
		// - (a < 0 ? b : 0)
		c.local_get(L_T1); c.i64_const(0);
		c.local_get(L_T0); c.i64_const(0); c.op(I64_LT_S);
		c.select(); c.op(I64_SUB);
	}
	if (funct3 == 1) {
		// - (b < 0 ? a : 0)
		c.local_get(L_T0); c.i64_const(0);
		c.local_get(L_T1); c.i64_const(0); c.op(I64_LT_S);
		c.select(); c.op(I64_SUB);
	}
	set(rd);
}

// Handle RISC-V division by zero and signed overflow before emitting Wasm
// division. Wasm rem_s already returns zero for INT_MIN % -1.
template <int W>
void WasmEmitter<W>::emit_divrem(unsigned rd, unsigned rs1, unsigned rs2, unsigned funct3, bool word)
{
	const uint8_t T = word ? I32 : I64;
	auto a = [&] { get(rs1); if (word) c.op(I32_WRAP_I64); };
	auto b = [&] { get(rs2); if (word) c.op(I32_WRAP_I64); };
	auto eqz = [&] { c.op(word ? I32_EQZ : I64_EQZ); };
	auto const_ = [&] (int64_t v) { if (word) c.i32_const(int32_t(v)); else c.i64_const(v); };

	b(); eqz();
	if_(T);
		if (funct3 == 4 || funct3 == 5) const_(-1); // DIV(U): all ones
		else a();                                  // REM(U): the dividend
	else_();
		switch (funct3) {
		case 4: // DIV: INT_MIN / -1 = INT_MIN
			a(); const_(word ? INT32_MIN : INT64_MIN); c.op(word ? I32_EQ : I64_EQ);
			b(); const_(-1); c.op(word ? I32_EQ : I64_EQ);
			c.op(I32_AND);
			if_(T);
				a();
			else_();
				a(); b(); c.op(word ? I32_DIV_S : I64_DIV_S);
			end_if();
			break;
		case 5: a(); b(); c.op(word ? I32_DIV_U : I64_DIV_U); break;
		case 6: a(); b(); c.op(word ? I32_REM_S : I64_REM_S); break;
		case 7: a(); b(); c.op(word ? I32_REM_U : I64_REM_U); break;
		}
	end_if();
	if (word) c.op(I64_EXTEND_I32_S);
	set(rd);
}

template <int W>
bool WasmEmitter<W>::emit_op(const rv32i_instruction instr)
{
	const unsigned rd = instr.Rtype.rd, rs1 = instr.Rtype.rs1, rs2 = instr.Rtype.rs2;
	const unsigned f3 = instr.Rtype.funct3;
	switch (instr.Rtype.funct7) {
	case 0x00: {
		switch (f3) {
		case 0: bin64(rd, rs1, rs2, I64_ADD); return true;
		case 1: bin64(rd, rs1, rs2, I64_SHL); return true;   // Masked by 63, like RISC-V
		case 2: compare64(rd, rs1, rs2, I64_LT_S); return true;
		case 3: compare64(rd, rs1, rs2, I64_LT_U); return true;
		case 4: bin64(rd, rs1, rs2, I64_XOR); return true;
		case 5: bin64(rd, rs1, rs2, I64_SHR_U); return true;
		case 6: bin64(rd, rs1, rs2, I64_OR); return true;
		case 7: bin64(rd, rs1, rs2, I64_AND); return true;
		}
		return false;
	}
	case 0x20:
		switch (f3) {
		case 0: bin64(rd, rs1, rs2, I64_SUB); return true;
		case 5: bin64(rd, rs1, rs2, I64_SHR_S); return true;
		case 4: get(rs1); get(rs2); c.i64_const(-1); c.op(I64_XOR); c.op(I64_XOR); set(rd); return true; // XNOR
		case 6: get(rs1); get(rs2); c.i64_const(-1); c.op(I64_XOR); c.op(I64_OR);  set(rd); return true; // ORN
		case 7: get(rs1); get(rs2); c.i64_const(-1); c.op(I64_XOR); c.op(I64_AND); set(rd); return true; // ANDN
		}
		return false;
	case 0x01: // M
		switch (f3) {
		case 0: bin64(rd, rs1, rs2, I64_MUL); return true;
		case 1: case 2: case 3: emit_mulh(rd, rs1, rs2, f3); return true;
		default: emit_divrem(rd, rs1, rs2, f3, false); return true;
		}
	case 0x10: // Zba: SH1ADD, SH2ADD, SH3ADD
		if (f3 == 2 || f3 == 4 || f3 == 6) {
			get(rs1); c.i64_const(f3 >> 1); c.op(I64_SHL); get(rs2); c.op(I64_ADD); set(rd);
			return true;
		}
		return false;
	case 0x05: // Zbb: MIN, MINU, MAX, MAXU
		switch (f3) {
		case 4: select_minmax(rd, rs1, rs2, I64_LT_S); return true;
		case 5: select_minmax(rd, rs1, rs2, I64_LT_U); return true;
		case 6: select_minmax(rd, rs1, rs2, I64_GT_S); return true;
		case 7: select_minmax(rd, rs1, rs2, I64_GT_U); return true;
		}
		return false;
	case 0x30: // Zbb: ROL, ROR
		if (f3 == 1) { bin64(rd, rs1, rs2, I64_ROTL); return true; }
		if (f3 == 5) { bin64(rd, rs1, rs2, I64_ROTR); return true; }
		return false;
	case 0x14: // Zbs: BSET
		if (f3 == 1) { get(rs1); c.i64_const(1); get(rs2); c.op(I64_SHL); c.op(I64_OR); set(rd); return true; }
		return false;
	case 0x24: // Zbs: BCLR, BEXT
		if (f3 == 1) {
			get(rs1); c.i64_const(1); get(rs2); c.op(I64_SHL); c.i64_const(-1); c.op(I64_XOR);
			c.op(I64_AND); set(rd);
			return true;
		}
		if (f3 == 5) { get(rs1); get(rs2); c.op(I64_SHR_U); c.i64_const(1); c.op(I64_AND); set(rd); return true; }
		return false;
	case 0x34: // Zbs: BINV
		if (f3 == 1) { get(rs1); c.i64_const(1); get(rs2); c.op(I64_SHL); c.op(I64_XOR); set(rd); return true; }
		return false;
	case 0x07: // Zicond: CZERO.EQZ, CZERO.NEZ
		if (f3 == 5 || f3 == 7) {
			// select(a, b, cond) is cond ? a : b. EQZ keeps rs1 when rs2 != 0,
			// NEZ keeps it when rs2 == 0.
			get(rs1); c.i64_const(0); get(rs2); c.op(I64_EQZ);
			if (f3 == 5) c.op(I32_EQZ);
			c.select();
			set(rd);
			return true;
		}
		return false;
	}
	return false;
}

template <int W>
bool WasmEmitter<W>::emit_op_imm32(const rv32i_instruction instr)
{
	const unsigned rd = instr.Itype.rd, rs1 = instr.Itype.rs1;
	const unsigned imm = instr.Itype.imm;
	switch (instr.Itype.funct3) {
	case 0x0: // ADDIW
		get(rs1);
		if (instr.Itype.signed_imm() != 0) { c.i64_const(instr.Itype.signed_imm()); c.op(I64_ADD); }
		c.op(I64_EXTEND32_S); set(rd);
		return true;
	case 0x1:
		if ((imm & 0xFE0) == 0) { // SLLIW
			get(rs1); c.op(I32_WRAP_I64); c.i32_const(imm & 31); c.op(I32_SHL); c.op(I64_EXTEND_I32_S); set(rd);
			return true;
		}
		if ((imm >> 6) == 0x02) { // SLLI.UW
			zext32(rs1); c.i64_const(imm & 63); c.op(I64_SHL); set(rd);
			return true;
		}
		switch (imm) {
		case 0x600: get(rs1); c.op(I32_WRAP_I64); c.op(I32_CLZ); c.op(I64_EXTEND_I32_U); set(rd); return true; // CLZW
		case 0x601: get(rs1); c.op(I32_WRAP_I64); c.op(I32_CTZ); c.op(I64_EXTEND_I32_U); set(rd); return true; // CTZW
		case 0x602: get(rs1); c.op(I32_WRAP_I64); c.op(I32_POPCNT); c.op(I64_EXTEND_I32_U); set(rd); return true; // CPOPW
		}
		return false;
	case 0x5: {
		uint8_t op = 0;
		switch (imm & 0xFE0) {
		case 0x000: op = I32_SHR_U; break; // SRLIW
		case 0x400: op = I32_SHR_S; break; // SRAIW
		case 0x600: op = I32_ROTR;  break; // RORIW
		default: return false;
		}
		get(rs1); c.op(I32_WRAP_I64); c.i32_const(imm & 31); c.op(op); c.op(I64_EXTEND_I32_S); set(rd);
		return true;
	}
	}
	return false;
}

template <int W>
bool WasmEmitter<W>::emit_op32(const rv32i_instruction instr)
{
	const unsigned rd = instr.Rtype.rd, rs1 = instr.Rtype.rs1, rs2 = instr.Rtype.rs2;
	const unsigned f3 = instr.Rtype.funct3;
	switch (instr.Rtype.funct7) {
	case 0x00:
		switch (f3) {
		case 0: bin32(rd, rs1, rs2, I32_ADD); return true;
		case 1: bin32(rd, rs1, rs2, I32_SHL); return true;
		case 5: bin32(rd, rs1, rs2, I32_SHR_U); return true;
		}
		return false;
	case 0x20:
		switch (f3) {
		case 0: bin32(rd, rs1, rs2, I32_SUB); return true;
		case 5: bin32(rd, rs1, rs2, I32_SHR_S); return true;
		}
		return false;
	case 0x01:
		if (f3 == 0) { bin32(rd, rs1, rs2, I32_MUL); return true; }
		if (f3 >= 4) { emit_divrem(rd, rs1, rs2, f3, true); return true; }
		return false;
	case 0x04:
		if (f3 == 0) { zext32(rs1); get(rs2); c.op(I64_ADD); set(rd); return true; } // ADD.UW
		if (f3 == 4 && rs2 == 0) { get(rs1); c.i64_const(0xFFFF); c.op(I64_AND); set(rd); return true; } // ZEXT.H
		return false;
	case 0x10: // SH1ADD.UW, SH2ADD.UW, SH3ADD.UW
		if (f3 == 2 || f3 == 4 || f3 == 6) {
			zext32(rs1); c.i64_const(f3 >> 1); c.op(I64_SHL); get(rs2); c.op(I64_ADD); set(rd);
			return true;
		}
		return false;
	case 0x30:
		if (f3 == 1) { bin32(rd, rs1, rs2, I32_ROTL); return true; }
		if (f3 == 5) { bin32(rd, rs1, rs2, I32_ROTR); return true; }
		return false;
	}
	return false;
}

// Target a module size below the browser main thread's synchronous compilation limit.
static constexpr size_t WASM_CHUNK_BYTES = 7u << 20;

struct WasmModuleChunk
{
	std::vector<uint8_t> bytes;
	// Read by the module, which has the address of this array built in
	std::vector<WasmLookup> lookup;
};

struct WasmModuleOutput
{
	std::vector<WasmModuleChunk> chunks;
	std::vector<std::pair<uint64_t, unsigned>> mappings; // entry address -> chunk
	unsigned functions = 0;
	size_t instructions = 0;
	size_t fallbacks = 0;

	size_t bytes() const noexcept {
		size_t total = 0;
		for (const auto& chunk : chunks) total += chunk.bytes.size();
		return total;
	}
};

static void wasm_functype(wasm::Buffer& b, std::initializer_list<uint8_t> params, std::initializer_list<uint8_t> results)
{
	b.u8(0x60);
	b.u32(params.size());  for (auto p : params) b.u8(p);
	b.u32(results.size()); for (auto r : results) b.u8(r);
}

static void wasm_import_func(wasm::Buffer& b, std::string_view mod, std::string_view name, uint32_t type)
{
	b.name(mod); b.name(name); b.u8(0x00); b.u32(type);
}

static void wasm_module_header(wasm::Buffer& m)
{
	static constexpr uint8_t magic[8] = { 0x00, 0x61, 0x73, 0x6D, 0x01, 0x00, 0x00, 0x00 };
	m.bytes(magic, sizeof(magic));
}

// Look up the function for a PC and call it, until there is something for the
// dispatch to do. Functions return here when they do not return to a caller.
static Code wasm_enter_function(const WasmLayout& layout, uint64_t begin, uint64_t end)
{
	enum : uint32_t { SRET, CPU, IC, MAX, PC, LIMIT, OFFSET, INDEX };
	Code c;
	c.u32(2);
	c.u32(2); c.u8(I64);
	c.u32(1); c.u8(I32);
	// Callbacks use the counters in the machine
	c.local_get(CPU); c.local_get(IC);  c.i64_store(layout.counter_off);
	c.local_get(CPU); c.local_get(MAX); c.i64_store(layout.counter_off + 8);
	// limit = min(ic + YIELD, max)
	c.local_get(IC); c.i64_const(WASM_YIELD_INSTRUCTIONS); c.op(I64_ADD); c.local_tee(LIMIT);
	c.local_get(MAX);
	c.local_get(LIMIT); c.local_get(MAX); c.op(I64_LT_U);
	c.select(); c.local_set(LIMIT);
	c.block();
	c.loop();
		c.local_get(PC); c.i64_const(int64_t(begin)); c.op(I64_SUB); c.local_tee(OFFSET);
		c.i64_const(int64_t(end - begin)); c.op(I64_GE_U);
		c.br_if(1);
		c.global_get(GLOBAL_LOOKUP); c.local_get(OFFSET); c.op(I32_WRAP_I64);
		c.i32_const(1); c.op(I32_SHL); c.op(I32_ADD);
		c.i32_load16_u(offsetof(WasmLookup, function)); c.local_tee(INDEX);
		c.op(I32_EQZ);
		c.br_if(1);
		c.local_get(CPU); c.local_get(IC); c.local_get(LIMIT); c.local_get(PC);
		c.i32_const(WASM_CALL_DEPTH); c.local_get(INDEX);
		c.call_indirect(TYPE_FUNC, TABLE_MODULE);
		c.local_set(PC); c.local_set(IC);
		c.local_get(PC); c.op(I32_WRAP_I64); c.i32_const(1); c.op(I32_AND);
		c.br_if(1);
		c.local_get(IC); c.local_get(LIMIT); c.op(I64_LT_U);
		c.br_if(0);
	c.end();
	c.end();
	c.local_get(CPU); c.local_get(PC); c.i64_const(~int64_t(1)); c.op(I64_AND);
	c.i64_store(layout.pc_off);
	c.local_get(SRET); c.local_get(IC); c.i64_store(0);
	c.local_get(SRET); c.local_get(CPU); c.i64_load(layout.counter_off + 8); c.i64_store(8);
	c.end();
	return c;
}

static std::vector<uint8_t> wasm_module_bytes(std::vector<WasmFuncOutput>& functions,
	unsigned first, unsigned count, const Code& enter, uint32_t lookup, uint64_t begin, uint64_t end, uint32_t hash)
{
	wasm::Buffer m;
	wasm_module_header(m);
	{ // Types
		wasm::Buffer s;
		s.u32(TYPE_COUNT);
		wasm_functype(s, { I32, I32, I64, I64, I64 }, {});      // TYPE_ENTER
		wasm_functype(s, { I32, I64, I64, I64, I32 }, { I64, I64 }); // TYPE_FUNC
		wasm_functype(s, { I32, I64, I32, I64 }, { I64 });      // TYPE_LOAD
		wasm_functype(s, { I32, I64, I64, I32, I64 }, {});      // TYPE_STORE
		wasm_functype(s, { I32, I64, I64, I64 }, { I32 });      // TYPE_SYSCALL
		wasm_functype(s, { I32, I32, I32, I64, I64 }, { I32 }); // TYPE_EXECUTE
		wasm_functype(s, { I32, I32, I32, I64 }, {});           // TYPE_EXECUTE_SIMPLE
		wasm_functype(s, { I32, I64, I64 }, { I64 });           // TYPE_STEP
		wasm_functype(s, { F32, F32, F32 }, { F32 });           // TYPE_FMA32
		wasm_functype(s, { F64, F64, F64 }, { F64 });           // TYPE_FMA64
		wasm_functype(s, { I32 }, {});                          // TYPE_RETHROW
		wasm_functype(s, { I32, I32 }, { I32 });                // TYPE_DYNCALL
		m.section(SEC_TYPE, s);
	}
	{
		wasm::Buffer s;
		s.u32(IMP_COUNT + 2);
		wasm_import_func(s, "api", "load", TYPE_LOAD);
		wasm_import_func(s, "api", "store", TYPE_STORE);
		wasm_import_func(s, "api", "syscall", TYPE_SYSCALL);
		wasm_import_func(s, "api", "execute", TYPE_EXECUTE);
		wasm_import_func(s, "api", "execute_simple", TYPE_EXECUTE_SIMPLE);
		wasm_import_func(s, "api", "step", TYPE_STEP);
		wasm_import_func(s, "api", "fma32", TYPE_FMA32);
		wasm_import_func(s, "api", "fma64", TYPE_FMA64);
		wasm_import_func(s, "api", "rethrow", TYPE_RETHROW);
		// TABLE_HOST, where dyncalls find their functions without a detour
		s.name("env"); s.name("table"); s.u8(0x01); s.u8(FUNCREF); s.u8(0x00); s.u32(0);
#ifdef __EMSCRIPTEN_SHARED_MEMORY__
		// Importing shared memory requires a shared declaration with a maximum.
		s.name("env"); s.name("memory"); s.u8(0x02); s.u8(0x03); s.u32(0); s.u32(65536);
#else
		s.name("env"); s.name("memory"); s.u8(0x02); s.u8(0x00); s.u32(0); // min 0, no max
#endif
		m.section(SEC_IMPORT, s);
	}
	{ // Functions
		wasm::Buffer s;
		s.u32(count + FN_FIRST - FN_LEAVE);
		s.u32(TYPE_FUNC);  // FN_LEAVE
		s.u32(TYPE_ENTER); // FN_ENTER
		for (unsigned i = 0; i < count; i++) s.u32(TYPE_FUNC);
		m.section(SEC_FUNCTION, s);
	}
	{ // TABLE_MODULE
		wasm::Buffer s;
		s.u32(1); s.u8(FUNCREF); s.u8(0x01); s.u32(count + 1); s.u32(count + 1);
		m.section(SEC_TABLE, s);
	}
	{ // See WasmGlobal
		wasm::Buffer s;
		s.u32(3);
		s.u8(I32); s.u8(0x00); s.u8(0x41); s.s32(int32_t(lookup)); s.u8(0x0B);
		s.u8(I64); s.u8(0x00); s.u8(0x42); s.s64(int64_t(begin)); s.u8(0x0B);
		s.u8(I64); s.u8(0x00); s.u8(0x42); s.s64(int64_t(end - begin)); s.u8(0x0B);
		m.section(SEC_GLOBAL, s);
	}
	{ // One export, placed in the function table of the program by the linker
		wasm::Buffer s;
		s.u32(1);
		s.name("enter"); s.u8(0x00); s.u32(FN_ENTER);
		m.section(SEC_EXPORT, s);
	}
	{ // Table elements
		wasm::Buffer s;
		s.u32(1); s.u32(2); s.u32(TABLE_MODULE); // (2: with a table index)
		s.u8(0x41); s.s32(0); s.u8(0x0B);
		s.u8(0x00); // funcref
		s.u32(count + 1);
		s.u32(FN_LEAVE);
		for (unsigned i = 0; i < count; i++) s.u32(FN_FIRST + i);
		m.section(SEC_ELEMENT, s);
	}
	{ // Code
		wasm::Buffer s;
		s.u32(count + FN_FIRST - FN_LEAVE);
		Code leave;
		leave.u32(0);
		leave.local_get(P_IC); leave.local_get(P_PC); leave.i64_const(1); leave.op(I64_OR);
		leave.end();
		s.u32(leave.size()); s.append(leave);
		s.u32(enter.size()); s.append(enter);
		for (unsigned i = first; i < first + count; i++) {
			auto& func = functions[i];
			// The dispatch continues with functions in another module
			for (const auto& [off, callee] : func.calls)
				func.code.patch_u32(off, (callee >= first && callee < first + count)
					? FN_FIRST + callee - first : uint32_t(FN_LEAVE), WASM_CALL_LEB);
			s.u32(func.code.size());
			s.append(func.code);
		}
		m.section(SEC_CODE, s);
	}
	{ // Translation hash
		wasm::Buffer s;
		s.name("libriscv.hash");
		s.bytes(&hash, sizeof(hash));
		m.section(SEC_CUSTOM, s);
	}
	return std::move(m.data);
}

template <int W>
static WasmModuleOutput wasm_emit_module(const MachineOptions<W>& options, TransBlocks<W>& discovered,
	Memory<W>& memory, const WasmLayout& layout, uint32_t hash)
{
	WasmModuleOutput result;
	const WasmProgram<W> program(discovered, memory, layout.dyncall_table_size);
	std::vector<WasmFuncOutput> functions;
	functions.reserve(program.functions.size());
	for (unsigned i = 0; i < program.functions.size(); i++) {
		WasmEmitter<W> e(program, i, discovered.blocks.front(), layout, options);
		functions.push_back(e.emit());
		result.fallbacks += functions.back().fallbacks;
	}
	result.functions = functions.size();
	result.instructions = program.instrs.size();

	unsigned first = 0;
	while (first < result.functions) {
		unsigned count = 0;
		size_t size = 0;
		while (first + count < result.functions && count < UINT16_MAX) {
			// Allow 16 bytes per body for length and section entries.
			const size_t cost = functions[first + count].code.size() + 16;
			if (count > 0 && size + cost > WASM_CHUNK_BYTES)
				break;
			size += cost;
			count++;
		}
		WasmModuleChunk chunk;
		const auto begin = program.functions[first].first, end = program.functions[first + count - 1].last;
		const uint64_t begin_pc = program.instrs[begin].pc, end_pc = program.instrs[end - 1].next_pc();
		chunk.lookup.resize((end_pc - begin_pc) >> 1);
		for (auto i = begin; i < end; i++) {
			const auto& in = program.instrs[i];
			if (!(in.flags & WasmProgram<W>::IS_ENTRY)) continue;
			chunk.lookup[(in.pc - begin_pc) >> 1].function = in.function - first + 1;
			result.mappings.push_back({ in.pc, unsigned(result.chunks.size()) });
		}
		for (unsigned f = first; f < first + count; f++) {
			uint16_t number = 0;
			for (const auto label : functions[f].labels) {
				const auto& in = program.instrs[program.functions[f].first + label];
				chunk.lookup[(in.pc - begin_pc) >> 1].label = ++number;
			}
		}
		chunk.bytes = wasm_module_bytes(functions, first, count,
			wasm_enter_function(layout, begin_pc, end_pc),
			uint32_t(uintptr_t(chunk.lookup.data())), begin_pc, end_pc, hash);
		for (unsigned i = first; i < first + count; i++)
			functions[i] = {};
		result.chunks.push_back(std::move(chunk));
		first += count;
	}
	return result;
}

#ifdef __EMSCRIPTEN__
// Relaxed SIMD leaves it to the engine whether relaxed_madd rounds once or
// twice, but it has to be consistent. Ask it, with factors that tell.
static std::vector<uint8_t> wasm_fused_madd_probe()
{
	wasm::Buffer m;
	wasm_module_header(m);
	wasm::Buffer types; types.u32(1);
	wasm_functype(types, { F32, F32, F64, F64 }, { I32 });
	m.section(SEC_TYPE, types);
	wasm::Buffer funcs; funcs.u32(1); funcs.u32(0);
	m.section(SEC_FUNCTION, funcs);
	wasm::Buffer exports; exports.u32(1); exports.name("probe"); exports.u8(0x00); exports.u32(0);
	m.section(SEC_EXPORT, exports);
	Code c;
	c.u32(0);
	// a * a + b is zero when rounded twice
	c.local_get(0); c.op_fd(F32X4_SPLAT); c.local_get(0); c.op_fd(F32X4_SPLAT); c.local_get(1); c.op_fd(F32X4_SPLAT);
	c.op_fd(F32X4_RELAXED_MADD); c.op_fd_lane(F32X4_EXTRACT_LANE, 0); c.f32_const(0.0f); c.op(F32_NE);
	c.local_get(2); c.op_fd(F64X2_SPLAT); c.local_get(2); c.op_fd(F64X2_SPLAT); c.local_get(3); c.op_fd(F64X2_SPLAT);
	c.op_fd(F64X2_RELAXED_MADD); c.op_fd_lane(F64X2_EXTRACT_LANE, 0); c.f64_const(0.0); c.op(F64_NE);
	c.op(I32_AND);
	c.end();
	wasm::Buffer code; code.u32(1); code.u32(c.size()); code.append(c);
	m.section(SEC_CODE, code);
	return std::move(m.data);
}
#endif

// Runtime imports

template <int W>
static uint64_t rvw_load(CPU<W>* cpu, uint64_t addr, uint32_t funct3, uint64_t pc)
{
	cpu->registers().pc = pc;
	auto& mem = cpu->machine().memory;
	switch (funct3) {
	case 0: return int64_t(mem.template read<int8_t>(addr));
	case 1: return int64_t(mem.template read<int16_t>(addr));
	case 2: return int64_t(mem.template read<int32_t>(addr));
	case 3: return mem.template read<uint64_t>(addr);
	case 4: return mem.template read<uint8_t>(addr);
	case 5: return mem.template read<uint16_t>(addr);
	case 6: return mem.template read<uint32_t>(addr);
	}
	CPU<W>::trigger_exception(ILLEGAL_OPERATION, addr);
}
template <int W>
static void rvw_store(CPU<W>* cpu, uint64_t addr, uint64_t value, uint32_t funct3, uint64_t pc)
{
	cpu->registers().pc = pc;
	auto& mem = cpu->machine().memory;
	switch (funct3) {
	case 0: mem.template write<uint8_t>(addr, value); return;
	case 1: mem.template write<uint16_t>(addr, value); return;
	case 2: mem.template write<uint32_t>(addr, value); return;
	case 3: mem.template write<uint64_t>(addr, value); return;
	}
	CPU<W>::trigger_exception(ILLEGAL_OPERATION, addr);
}
// Return 1 to resume dispatch at the updated PC.
template <int W>
static uint32_t rvw_syscall(CPU<W>* cpu, uint64_t pc, uint64_t ic, uint64_t sysno)
{
	auto& machine = cpu->machine();
	const uint64_t max = machine.max_instructions();
	cpu->registers().pc = pc;
	machine.set_instruction_counter(ic);
	machine.system_call(sysno);
	// Match the syscall PC adjustment in cpu_dispatch.cpp. The translated
	// functions keep a copy of the limit, which the system call can change.
	if (cpu->registers().pc != pc || machine.instruction_counter() >= machine.max_instructions()
		|| machine.max_instructions() != max || cpu->current_execute_segment().is_stale()) {
		cpu->registers().pc += 4;
		return 1;
	}
	return 0;
}
template <int W>
static uint32_t rvw_execute(CPU<W>* cpu, uint32_t instr, uint32_t handler, uint64_t pc, uint64_t ic)
{
	auto& machine = cpu->machine();
	const uint64_t max = machine.max_instructions();
	cpu->registers().pc = pc;
	machine.set_instruction_counter(ic);
	DecoderData<W>::get_handlers()[handler](*cpu, rv32i_instruction{instr});
	if (machine.instruction_counter() >= machine.max_instructions()
		|| machine.max_instructions() != max) {
		cpu->registers().pc = pc + rv32i_instruction{instr}.length();
		return 1;
	}
	return 0;
}
// Execute one instruction outside of the translation: a memory access that
// is not in the arena. Returns the address of the next instruction.
template <int W>
static uint64_t rvw_step(CPU<W>* cpu, uint64_t pc, uint64_t ic)
{
	cpu->registers().pc = pc;
	cpu->machine().set_instruction_counter(ic);
	const auto instr = cpu->read_next_instruction();
	cpu->execute(instr);
	return pc + instr.length();
}

template <int W>
static void rvw_execute_simple(CPU<W>* cpu, uint32_t instr, uint32_t handler, uint64_t pc)
{
	cpu->registers().pc = pc;
	DecoderData<W>::get_handlers()[handler](*cpu, rv32i_instruction{instr});
}

template <int W>
static void rvw_rethrow(CPU<W>* cpu) { cpu->rethrow_dyncall(); }

[[maybe_unused]] static float  rvw_fma32(float a, float b, float c) { return std::fma(a, b, c); }
[[maybe_unused]] static double rvw_fma64(double a, double b, double c) { return std::fma(a, b, c); }

#ifdef __EMSCRIPTEN__
// Keep wasmTable available to EM_JS with -fwasm-exceptions.
EM_JS_DEPS(rvw_translation_deps, "$wasmTable");

EM_JS(uint32_t, rvw_table_length, (), {
	return wasmTable.length;
});

// Install the export of a module at a slot in the calling thread's table.
// Returns -1 on a slot conflict or link failure.
EM_JS(int, rvw_place_module, (const uint8_t* bytes, uint32_t len, uint32_t slot,
	const uint32_t* imports, uint32_t nimports, int verbose), {
	// Treat slots beyond rvwTableTop as owned by the host runtime.
	const length = wasmTable.length;
	const top = Module.rvwTableTop || 0;
	if (slot < length && slot >= top) {
		err('libriscv: WebAssembly table slot ' + slot +
			' is taken on this thread (table length ' + length + ')');
		return -1;
	}
	const names = ['load', 'store', 'syscall', 'execute', 'execute_simple', 'step', 'fma32', 'fma64', 'rethrow'];
	const api = {};
	for (let i = 0; i < nimports; i++)
		api[names[i]] = wasmTable.get(HEAPU32[(imports >> 2) + i]);
	let instance;
	const t0 = performance.now();
	try {
		// WebAssembly.Module requires a buffer backed by unshared memory.
		const module = new WebAssembly.Module(HEAPU8.slice(bytes, bytes + len));
		instance = new WebAssembly.Instance(module, { env: { memory: wasmMemory, table: wasmTable }, api: api });
	} catch (e) {
		err('libriscv: WebAssembly translation failed to link: ' + e);
		return -1;
	}
	if (length <= slot) {
		wasmTable.grow(slot + 1 - length);
		Module.rvwTableTop = wasmTable.length;
	}
	wasmTable.set(slot, instance.exports.enter);
	if (typeof wasmTableMirror !== 'undefined') wasmTableMirror[slot] = undefined;
	if (verbose)
		out('libriscv: WebAssembly module of ' + len + ' bytes linked in ' +
			(performance.now() - t0).toFixed(2) + ' ms');
	return 0;
});

// False if the engine does not have relaxed SIMD
EM_JS(int, rvw_run_probe, (const uint8_t* bytes, uint32_t len), {
	try {
		const module = new WebAssembly.Module(HEAPU8.slice(bytes, bytes + len));
		const probe = new WebAssembly.Instance(module).exports.probe;
		const a = 1 + 2 ** -12, b = 1 + 2 ** -30;
		return probe(a, -(1 + 2 ** -11), b, -(1 + 2 ** -29));
	} catch (e) {
		return 0;
	}
});
static bool rvw_has_fused_madd()
{
	static const bool fused = [] {
		const auto bytes = wasm_fused_madd_probe();
		return rvw_run_probe(bytes.data(), bytes.size()) != 0;
	}();
	return fused;
}

// Clear released slots so calls through stale indices trap.
EM_JS(void, rvw_clear_slots, (uint32_t base, uint32_t count), {
	for (let i = 0; i < count; i++) {
		wasmTable.set(base + i, null);
		if (typeof wasmTableMirror !== 'undefined') wasmTableMirror[base + i] = undefined;
	}
});

// Shared decoder mappings require identical table indices on every thread.
// Reserve space below the translation slots for host table growth.
static constexpr uint32_t WASM_TABLE_HEADROOM = 65536;

struct WasmSlotAllocator
{
	std::mutex mutex;
	uint32_t end = 0;
	std::vector<std::pair<uint32_t, uint32_t>> free; // base, count
	std::set<uint64_t> live; // generations
	uint64_t next_generation = 1;
};
static WasmSlotAllocator g_wasm_slots;

struct WasmPlacedTranslation
{
	uint64_t generation;
	uint32_t base;
	uint32_t count;
};
static thread_local std::vector<WasmPlacedTranslation> t_wasm_placed;

static std::pair<uint32_t, uint64_t> rvw_allocate_slots(uint32_t count)
{
	std::scoped_lock lock(g_wasm_slots.mutex);
	const uint64_t generation = g_wasm_slots.next_generation++;
	g_wasm_slots.live.insert(generation);
	auto& free = g_wasm_slots.free;
	for (auto it = free.begin(); it != free.end(); ++it) {
		if (it->second >= count) {
			const uint32_t base = it->first;
			it->first += count;
			it->second -= count;
			if (it->second == 0)
				free.erase(it);
			return { base, generation };
		}
	}
	if (g_wasm_slots.end == 0)
		g_wasm_slots.end = rvw_table_length() + WASM_TABLE_HEADROOM;
	const uint32_t base = g_wasm_slots.end;
	g_wasm_slots.end += count;
	return { base, generation };
}

static void rvw_release_slots(uint32_t base, uint32_t count, uint64_t generation)
{
	{
		std::scoped_lock lock(g_wasm_slots.mutex);
		g_wasm_slots.live.erase(generation);
		g_wasm_slots.free.push_back({ base, count });
	}
	// Other threads clear released slots on their next attach().
	std::erase_if(t_wasm_placed, [&] (const auto& placed) {
		if (placed.generation != generation)
			return false;
		rvw_clear_slots(placed.base, placed.count);
		return true;
	});
}

struct WasmLinkedTranslation
{
	std::shared_ptr<const WasmModuleOutput> module;
	std::array<uint32_t, IMP_COUNT> imports {};
	uint32_t base = 0;
	uint64_t generation = 0;
	bool verbose = false;

	WasmLinkedTranslation(std::shared_ptr<const WasmModuleOutput> mod, const std::array<uint32_t, IMP_COUNT>& imp, bool verb)
		: module(std::move(mod)), imports(imp), verbose(verb)
	{
		std::tie(base, generation) = rvw_allocate_slots(module->chunks.size());
	}
	~WasmLinkedTranslation() {
		rvw_release_slots(base, module->chunks.size(), generation);
	}

	bool attach()
	{
		{
			// Clear slots from expired generations before reuse.
			std::scoped_lock lock(g_wasm_slots.mutex);
			std::erase_if(t_wasm_placed, [] (const auto& placed) {
				if (g_wasm_slots.live.count(placed.generation))
					return false;
				rvw_clear_slots(placed.base, placed.count);
				return true;
			});
		}
		for (const auto& placed : t_wasm_placed) {
			if (placed.generation == generation)
				return true;
		}
		for (uint32_t i = 0; i < module->chunks.size(); i++) {
			const auto& bytes = module->chunks[i].bytes;
			if (rvw_place_module(bytes.data(), bytes.size(), base + i,
				imports.data(), imports.size(), verbose) != 0) {
				rvw_clear_slots(base, i);
				return false;
			}
		}
		t_wasm_placed.push_back({ generation, base, uint32_t(module->chunks.size()) });
		return true;
	}

	static bool attach_owner(void* owner) {
		return static_cast<WasmLinkedTranslation*>(owner)->attach();
	}
};
#endif

// Block functions access machine state through offsets from the CPU pointer.
// Machines with matching translation inputs can share the emitted module bytes.
// Each thread links the module into its own function table. The cache key adds
// execution bounds, layout offsets, and block discovery settings to the translation hash.
struct WasmModuleKey
{
	uint32_t hash;
	uint64_t exec_begin;
	uint64_t exec_end;
	uint32_t regs_off, pc_off, fregs_off, arena_off, counter_off;
	uint32_t instr_max;
	uint32_t blocks_max;
	uint32_t block_split;
	bool scan_data_jump_targets;
	uint32_t jump_hints_crc;
	size_t jump_hints;

	auto operator<=>(const WasmModuleKey&) const = default;
};

// Linked segments keep the module alive through their translation owners.
struct WasmModuleCacheEntry
{
	std::mutex mutex;
	std::weak_ptr<const WasmModuleOutput> output;
};

static std::shared_ptr<WasmModuleCacheEntry> wasm_module_cache_entry(const WasmModuleKey& key)
{
	static std::mutex cache_mutex;
	static std::map<WasmModuleKey, std::shared_ptr<WasmModuleCacheEntry>> cache;
	std::scoped_lock lock(cache_mutex);
	auto& entry = cache[key];
	if (entry == nullptr) {
		// Remove unused cache entries whose modules have expired.
		std::erase_if(cache, [] (const auto& it) {
			return it.second != nullptr && it.second.use_count() == 1 && it.second->output.expired();
		});
		entry = std::make_shared<WasmModuleCacheEntry>();
	}
	return entry;
}

template <int W>
void CPU<W>::wasm_translate(const MachineOptions<W>& options,
	std::shared_ptr<DecodedExecuteSegment<W>>& shared_segment) const
{
	if constexpr (W != 8) {
		if (options.verbose_loader)
			printf("libriscv: The WebAssembly translation backend is RV64 only\n");
		return;
	} else {
	auto& exec = *shared_segment;
	using clock = std::chrono::steady_clock;
	const auto t0 = clock::now();

	auto& m = const_cast<Machine<W>&>(machine());
	const uintptr_t cpu_addr = uintptr_t(this);
	WasmLayout layout;
	layout.regs_off  = uintptr_t(&this->registers().get()[0]) - cpu_addr;
	layout.pc_off    = uintptr_t(&this->registers().pc) - cpu_addr;
	layout.fregs_off = uintptr_t(&this->registers().getfl(0)) - cpu_addr;
	layout.arena_off = uintptr_t(&m.memory.memory_arena_ptr_ref()) - cpu_addr;
	layout.counter_off = uintptr_t(&m.get_counters().first) - cpu_addr;
	if (uintptr_t(&m.get_counters().second) != uintptr_t(&m.get_counters().first) + 8)
		throw MachineException(INVALID_PROGRAM, "wasm translator: unexpected counter layout");
	layout.machine_off = uintptr_t(&m) - cpu_addr;
	layout.dyncalls = uint32_t(uintptr_t(&Machine<W>::dyncall_table_ref()));
	layout.dyncall_table_size = options.dyncall_table_size;
#ifdef __EMSCRIPTEN__
	layout.fused_madd = rvw_has_fused_madd();
#else
	layout.fused_madd = false;
#endif

	// Bypass the cache for modules with machine-specific breakpoint patches.
	std::shared_ptr<WasmModuleCacheEntry> entry;
	if (options.ebreak_locations.empty()) {
		const auto& hints = options.translator_jump_hints;
		entry = wasm_module_cache_entry(WasmModuleKey {
			.hash = exec.translation_hash(),
			.exec_begin = exec.exec_begin(),
			.exec_end = exec.exec_end(),
			.regs_off = layout.regs_off, .pc_off = layout.pc_off, .fregs_off = layout.fregs_off,
			.arena_off = layout.arena_off, .counter_off = layout.counter_off,
			.instr_max = uint32_t(options.translate_instr_max),
			.blocks_max = uint32_t(options.translate_blocks_max),
			.block_split = uint32_t(options.translate_block_split),
			.scan_data_jump_targets = options.translate_scan_data_jump_targets,
			.jump_hints_crc = hints.empty() ? 0u : crc32c(hints.data(), hints.size() * sizeof(hints[0])),
			.jump_hints = hints.size(),
		});
	}
	// Serialize block discovery and module emission for this cache key.
	std::unique_lock<std::mutex> entry_lock;
	std::shared_ptr<const WasmModuleOutput> shared_module;
	if (entry) {
		entry_lock = std::unique_lock(entry->mutex);
		shared_module = entry->output.lock();
	}
	const bool reused = shared_module != nullptr;
	if (!reused) {
		TransBlocks<W> discovered;
		timespec ts {};
		this->discover_translation_blocks(options, exec, discovered, false, ts);
		if (discovered.blocks.empty())
			return;
		shared_module = std::make_shared<const WasmModuleOutput>(
			wasm_emit_module<W>(options, discovered, m.memory, layout, exec.translation_hash()));
		if (entry)
			entry->output = shared_module;
	}
	if (entry_lock.owns_lock())
		entry_lock.unlock();
	const WasmModuleOutput& module = *shared_module;
	const auto t1 = clock::now();

	if (const char* path = getenv("RVWASM_DUMP"); path != nullptr && !reused) {
		for (size_t i = 0; i < module.chunks.size(); i++) {
			const std::string name = (i == 0) ? std::string(path) : std::string(path) + "." + std::to_string(i);
			std::ofstream ofs(name, std::ios::binary | std::ios::trunc);
			ofs.write((const char*)module.chunks[i].bytes.data(), module.chunks[i].bytes.size());
		}
	}
	if (options.verbose_loader || options.translate_timing) {
		printf("libriscv: WebAssembly translation: %u functions, %zu instructions (%zu by handler), "
			"%zu mappings, %zu bytes in %zu modules, %s in %.2f ms\n",
			module.functions, module.instructions, module.fallbacks, module.mappings.size(),
			module.bytes(), module.chunks.size(), reused ? "reused" : "generated",
			std::chrono::duration<double, std::milli>(t1 - t0).count());
	}

#ifdef __EMSCRIPTEN__
	const unsigned nfuncs = module.chunks.size();
	const std::array<uint32_t, IMP_COUNT> imports {
		uint32_t(uintptr_t(&rvw_load<W>)),
		uint32_t(uintptr_t(&rvw_store<W>)),
		uint32_t(uintptr_t(&rvw_syscall<W>)),
		uint32_t(uintptr_t(&rvw_execute<W>)),
		uint32_t(uintptr_t(&rvw_execute_simple<W>)),
		uint32_t(uintptr_t(&rvw_step<W>)),
		uint32_t(uintptr_t(&rvw_fma32)),
		uint32_t(uintptr_t(&rvw_fma64)),
		uint32_t(uintptr_t(&rvw_rethrow<W>)),
	};
	auto linked = std::make_shared<WasmLinkedTranslation>(shared_module, imports, options.verbose_loader);
	if (!linked->attach())
		return;
	const uint32_t base = linked->base;
	exec.set_translation_owner(std::move(linked), &WasmLinkedTranslation::attach_owner);

	// A function pointer is a table index in wasm32
	auto& mappings = exec.create_mappings(nfuncs + 1);
	for (unsigned i = 0; i < nfuncs; i++)
		mappings[i] = reinterpret_cast<bintr_block_func<W>>(uintptr_t(base + i));
	exec.set_mapping(nfuncs, [] (CPU<W>&, uint64_t, uint64_t, address_t) -> bintr_block_returns<W> {
		throw MachineException(INVALID_PROGRAM, "Translation mapping outside execute area");
	});
	std::vector<std::pair<address_t, unsigned>> addr_mappings;
	addr_mappings.reserve(module.mappings.size());
	for (const auto& [addr, index] : module.mappings)
		addr_mappings.push_back({ address_t(addr), index });
	CPU<W>::apply_translator_mappings(options, exec, addr_mappings, nfuncs, false);
	if (options.verbose_loader || options.translate_timing) {
		printf("libriscv: Activated WebAssembly translation with hash 0x%X at table slot %u after %.2f ms\n",
			exec.translation_hash(), base,
			std::chrono::duration<double, std::milli>(clock::now() - t0).count());
	}
#else
	if (options.verbose_loader)
		printf("libriscv: WebAssembly translations can only be linked in an Emscripten build\n");
#endif
	} // W == 8
}

#ifdef RISCV_32I
template void CPU<4>::wasm_translate(const MachineOptions<4>&, std::shared_ptr<DecodedExecuteSegment<4>>&) const;
#endif
#ifdef RISCV_64I
template void CPU<8>::wasm_translate(const MachineOptions<8>&, std::shared_ptr<DecodedExecuteSegment<8>>&) const;
#endif
#ifdef RISCV_128I
template void CPU<16>::wasm_translate(const MachineOptions<16>&, std::shared_ptr<DecodedExecuteSegment<16>>&) const;
#endif
} // riscv
