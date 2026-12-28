#include <catch2/catch_test_macros.hpp>
#include <libriscv/machine.hpp>
#include <array>
#include <cmath>
#include <limits>
using namespace riscv;

// Results that used to depend on the host: on how wide its long double is, and
// on whether the compiler fuses the negation in -fma(a, b, c), and on which
// 128-bit multiplication the compiler offers. The instructions
// are encoded by hand, so that no RISC-V compiler is needed (eg. on Windows).
static constexpr uint32_t FA0 = 10, FA1 = 11, FA2 = 12, A0 = 10, A1 = 11;
enum : uint32_t { RNE = 0, RTZ, RDN, RUP, RMM };

static constexpr uint32_t fnmadd(uint32_t fmt) {
	return FA2 << 27 | fmt << 25 | FA1 << 20 | FA0 << 15 | FA0 << 7 | 0x4F;
}
static constexpr uint32_t fcvt_from_int64(uint32_t fmt, bool is_unsigned, uint32_t rm) {
	return (0x68 | fmt) << 25 | (is_unsigned ? 3u : 2u) << 20 | A0 << 15 | rm << 12 | FA0 << 7 | 0x53;
}

enum : uint32_t { MULH = 1, MULHSU, MULHU };
static constexpr uint32_t multiply_high(uint32_t funct3) {
	return 1 << 25 | A1 << 20 | A0 << 15 | funct3 << 12 | A0 << 7 | 0x33;
}

static void execute(Machine<RISCV64>& machine, uint32_t instruction)
{
	const std::array<uint32_t, 1> program { instruction };
	machine.cpu.init_execute_area(program.data(), 0x1000, sizeof(program));
	machine.cpu.jump(0x1000);
	machine.cpu.step_one();
}

static double fnmadd_d(double a, double b, double c)
{
	Machine<RISCV64> machine { std::string_view{}, { .memory_max = 65536 } };
	machine.cpu.registers().getfl(FA0).set_double(a);
	machine.cpu.registers().getfl(FA1).set_double(b);
	machine.cpu.registers().getfl(FA2).set_double(c);
	execute(machine, fnmadd(1));
	return machine.cpu.registers().getfl(FA0).f64;
}
static float fnmadd_s(float a, float b, float c)
{
	Machine<RISCV64> machine { std::string_view{}, { .memory_max = 65536 } };
	machine.cpu.registers().getfl(FA0).set_float(a);
	machine.cpu.registers().getfl(FA1).set_float(b);
	machine.cpu.registers().getfl(FA2).set_float(c);
	execute(machine, fnmadd(0));
	return machine.cpu.registers().getfl(FA0).f32[0];
}
static double to_double(uint64_t value, bool is_unsigned, uint32_t rm)
{
	Machine<RISCV64> machine { std::string_view{}, { .memory_max = 65536 } };
	machine.cpu.reg(A0) = value;
	execute(machine, fcvt_from_int64(1, is_unsigned, rm));
	return machine.cpu.registers().getfl(FA0).f64;
}
static float to_float(uint64_t value, bool is_unsigned, uint32_t rm)
{
	Machine<RISCV64> machine { std::string_view{}, { .memory_max = 65536 } };
	machine.cpu.reg(A0) = value;
	execute(machine, fcvt_from_int64(0, is_unsigned, rm));
	return machine.cpu.registers().getfl(FA0).f32[0];
}
static uint64_t high_half(uint32_t funct3, uint64_t a, uint64_t b)
{
	Machine<RISCV64> machine { std::string_view{}, { .memory_max = 65536 } };
	machine.cpu.reg(A0) = a;
	machine.cpu.reg(A1) = b;
	execute(machine, multiply_high(funct3));
	return machine.cpu.reg(A0);
}

TEST_CASE("FNMADD keeps the sign of an exact zero", "[FP]")
{
	// -(0 * -0) - 0 is +0, not the negation of a rounded zero
	REQUIRE(fnmadd_d(0.0, -0.0, 0.0) == 0.0);
	REQUIRE(!std::signbit(fnmadd_d(0.0, -0.0, 0.0)));
	REQUIRE(!std::signbit(fnmadd_d(0.0, -1.0, 0.0)));
	REQUIRE(!std::signbit(fnmadd_s(0.0f, -0.0f, 0.0f)));
	// -(0 * 0) - 0 is -0
	REQUIRE(std::signbit(fnmadd_d(0.0, 0.0, 0.0)));
	REQUIRE(fnmadd_d(2.0, 3.0, 4.0) == -10.0);
}

TEST_CASE("FMA stays infinite when the product exceeds the range of double", "[FP]")
{
	constexpr double inf = std::numeric_limits<double>::infinity();
	constexpr double max = std::numeric_limits<double>::max();
	REQUIRE(fnmadd_d(1.0000000000000002, -max, inf) == -inf);
	// An invalid operation is still NaN
	REQUIRE(std::isnan(fnmadd_d(inf, -1.0, inf)));
}

TEST_CASE("64-bit integers convert in every rounding mode", "[FP]")
{
	if constexpr (!fcsr_emulation) {
		SKIP("Static rounding modes require RISCV_FCSR");
	}
	constexpr uint64_t odd = 9007199254740993; // 2^53 + 1, halfway between two doubles
	constexpr double below = 9007199254740992.0, above = 9007199254740994.0;
	REQUIRE(to_double(odd, false, RNE) == below);
	REQUIRE(to_double(odd, false, RTZ) == below);
	REQUIRE(to_double(odd, false, RDN) == below);
	REQUIRE(to_double(odd, false, RUP) == above);
	REQUIRE(to_double(odd, false, RMM) == above);
	REQUIRE(to_double(-odd, false, RNE) == -below);
	REQUIRE(to_double(-odd, false, RTZ) == -below);
	REQUIRE(to_double(-odd, false, RDN) == -above);
	REQUIRE(to_double(-odd, false, RUP) == -below);
	REQUIRE(to_double(-odd, false, RMM) == -above);
	// 2^63 + 1 is not halfway
	REQUIRE(to_double((1ull << 63) + 1, true, RMM) == 9223372036854775808.0);
	// The nearest double or float is 2^64, which does not fit in an integer
	REQUIRE(to_double(UINT64_MAX, true, RNE) == 18446744073709551616.0);
	REQUIRE(to_double(UINT64_MAX, true, RTZ) == 18446744073709549568.0);
	REQUIRE(to_double(UINT64_MAX, true, RUP) == 18446744073709551616.0);
	REQUIRE(to_float(UINT64_MAX, true, RDN) == 18446742974197923840.0f);
	// Halfway between the largest double below 2^64 and 2^64
	REQUIRE(to_double(UINT64_MAX - 1023, true, RMM) == 18446744073709551616.0);
	REQUIRE(to_double(uint64_t(INT64_MIN), false, RDN) == -9223372036854775808.0);
}

TEST_CASE("High half of a 64-bit multiplication", "[Integer]")
{
	constexpr uint64_t min = 1ull << 63; // INT64_MIN when signed
	constexpr uint64_t max = INT64_MAX;
	constexpr uint64_t neg = -1ull; // UINT64_MAX when unsigned
	// Both operands are signed
	REQUIRE(high_half(MULH, neg, 3) == neg);
	REQUIRE(high_half(MULH, 3, neg) == neg);
	REQUIRE(high_half(MULH, neg, neg) == 0);
	REQUIRE(high_half(MULH, min, min) == 1ull << 62);
	REQUIRE(high_half(MULH, min, max) == 0xC000000000000000);
	REQUIRE(high_half(MULH, max, max) == 0x3FFFFFFFFFFFFFFF);
	REQUIRE(high_half(MULH, neg, 0) == 0);
	// Only the first operand is signed
	REQUIRE(high_half(MULHSU, neg, 3) == neg);
	REQUIRE(high_half(MULHSU, 3, neg) == 2);
	REQUIRE(high_half(MULHSU, neg, neg) == neg);
	REQUIRE(high_half(MULHSU, min, 2) == neg);
	REQUIRE(high_half(MULHSU, min, neg) == min);
	REQUIRE(high_half(MULHSU, max, min) == 0x3FFFFFFFFFFFFFFF);
	REQUIRE(high_half(MULHSU, neg, 0) == 0);
	// Neither operand is signed
	REQUIRE(high_half(MULHU, neg, 3) == 2);
	REQUIRE(high_half(MULHU, neg, neg) == neg - 1);
	REQUIRE(high_half(MULHU, min, min) == 1ull << 62);
	// Carries between the 32-bit partial products
	REQUIRE(high_half(MULHU, 0xFFFFFFFF, 0x100000001) == 0);
	REQUIRE(high_half(MULHU, 0x1FFFFFFFF, 0x1FFFFFFFF) == 3);
}
