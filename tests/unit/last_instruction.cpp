#include <catch2/catch_test_macros.hpp>
#include <libriscv/machine.hpp>
#include <vector>
using namespace riscv;

// With compressed instructions the last instruction of an execute segment can
// be two bytes long, eg. the C.RET of the last function. Jumping to it is
// valid. The programs are encoded by hand, so that no RISC-V compiler is needed.

#ifdef RISCV_EXT_COMPRESSED
static void jump_to_last(const std::vector<uint16_t>& program)
{
	static constexpr uint64_t BASE = 0x1000;
	Machine<RISCV64> machine { std::string_view{}, { .memory_max = 65536 } };
	const uint64_t length = program.size() * sizeof(program[0]);
	machine.cpu.init_execute_area(program.data(), BASE, length);
	machine.cpu.jump(BASE);

	// The last instruction jumps to itself, until the limit is reached
	REQUIRE(machine.simulate<false>(1000) == false);
	REQUIRE(machine.cpu.pc() == BASE + length - 2);
	REQUIRE(machine.instruction_counter() >= 1000);
}

static constexpr uint16_t C_NOP = 0x0001;
static constexpr uint16_t C_J_SELF = 0xA001;

TEST_CASE("Jump to a compressed instruction at the end", "[Compressed]")
{
	SECTION("C.J +4")            { jump_to_last({0xA011, C_NOP, C_J_SELF}); }
	SECTION("JAL zero, +6")      { jump_to_last({0x006F, 0x0060, C_NOP, C_J_SELF}); }
	SECTION("JAL ra, +6")        { jump_to_last({0x00EF, 0x0060, C_NOP, C_J_SELF}); }
	SECTION("JAL t0, +6")        { jump_to_last({0x02EF, 0x0060, C_NOP, C_J_SELF}); }
	SECTION("BEQ zero, zero, +6"){ jump_to_last({0x0363, 0x0000, C_NOP, C_J_SELF}); }
	SECTION("C.BEQZ a0, +4")     { jump_to_last({0xC111, C_NOP, C_J_SELF}); }
	SECTION("C.J +0")            { jump_to_last({C_NOP, C_J_SELF}); }
}

TEST_CASE("Jumps out of the execute segment stay illegal", "[Compressed]")
{
	Machine<RISCV64> machine { std::string_view{}, { .memory_max = 65536 } };
	const std::vector<uint16_t> program {0xA011, C_NOP}; // C.J +4, to the end
	machine.cpu.init_execute_area(program.data(), 0x1000, 4);
	machine.cpu.jump(0x1000);
	REQUIRE_THROWS_AS(machine.simulate<false>(1000), MachineException);
}
#endif
