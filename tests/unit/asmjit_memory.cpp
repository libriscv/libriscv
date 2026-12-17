#include <catch2/catch_test_macros.hpp>

#include <libriscv/machine.hpp>
#include <atomic>
#include <string>
#include <vector>
#ifdef RISCV_ASMJIT
#include <sys/mman.h>
#include <unistd.h>
#endif
extern std::vector<uint8_t> build_and_load(const std::string& code,
	const std::string& args = "-O2 -static", bool cpp = false);
using namespace riscv;

#if defined(RISCV_ASMJIT) && defined(__linux__)
// asmjit_code_alloc hands out a dual mapping of one memfd: written through a
// read-write view, run from a read-execute view at another address. That is
// the shape of executable memory on hosts that never map it writable.
static std::atomic<int> g_live_chunks {0};
static std::atomic<int> g_allocations {0};

static bool dual_alloc(size_t size, AsmjitCodeMemory& memory)
{
	const int fd = memfd_create("asmjit-test", MFD_CLOEXEC);
	if (fd < 0 || ftruncate(fd, off_t(size)) != 0) {
		if (fd >= 0) close(fd);
		return false;
	}
	void* rw = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	void* rx = mmap(nullptr, size, PROT_READ | PROT_EXEC, MAP_SHARED, fd, 0);
	close(fd);
	if (rw == MAP_FAILED || rx == MAP_FAILED) {
		if (rw != MAP_FAILED) munmap(rw, size);
		if (rx != MAP_FAILED) munmap(rx, size);
		return false;
	}
	memory = { .rx = rx, .rw = rw, .size = size };
	g_live_chunks++;
	g_allocations++;
	return true;
}

static void dual_free(const AsmjitCodeMemory& memory)
{
	munmap(memory.rw, memory.size);
	munmap(memory.rx, memory.size);
	g_live_chunks--;
}

static bool refuse_alloc(size_t, AsmjitCodeMemory&)
{
	g_allocations++;
	return false;
}

// Grants the first chunk, then refuses: the segment ends up partially emitted.
static bool first_chunk_only(size_t size, AsmjitCodeMemory& memory)
{
	if (g_allocations > 0) {
		g_allocations++;
		return false;
	}
	return dual_alloc(size, memory);
}

static const char* PROGRAM = R"M(
	#include <stdio.h>
	static long fib(long n, long a, long b) {
		if (n == 0) return a;
		return fib(n - 1, b, a + b);
	}
	int main() {
		long sum = 0;
		for (long i = 0; i < 1000; i++)
			sum += fib(25, 0, 1) % (i + 1);
		printf("%ld\n", sum);
		return 0;
	})M";

static std::string g_output;

static std::string run(const std::vector<uint8_t>& binary, bool asmjit,
	bool (*alloc)(size_t, AsmjitCodeMemory&), void (*free)(const AsmjitCodeMemory&),
	bool* translated = nullptr)
{
	MachineOptions<RISCV64> options;
	options.use_shared_execute_segments = false;
#ifdef RISCV_BINARY_TRANSLATION
	options.translate_enabled = false;
#endif
	options.asmjit_enabled = asmjit;
	options.asmjit_code_alloc = alloc;
	options.asmjit_code_free = free;

	g_output.clear();
	Machine<RISCV64> machine { binary, options };
	machine.setup_linux({"asmjit_memory"}, {"LC_ALL=C"});
	machine.setup_linux_syscalls();
	machine.set_printer([] (const Machine<RISCV64>&, const char* p, size_t len) {
		g_output.append(p, len);
	});
	if (translated)
		*translated = machine.cpu.current_execute_segment().is_asmjit_translated();
	machine.simulate(20'000'000'000ULL);
	REQUIRE(machine.return_value<int>() == 0);
	return g_output;
}

TEST_CASE("asmjit code in caller-provided dual-mapped memory", "[Asmjit]")
{
	const auto binary = build_and_load(PROGRAM);
	Machine<RISCV64>::setup_minimal_syscalls();

	const std::string interpreted = run(binary, false, nullptr, nullptr);
	REQUIRE(!interpreted.empty());

	g_allocations = 0;
	bool translated = false;
	REQUIRE(run(binary, true, dual_alloc, dual_free, &translated) == interpreted);
	CHECK(translated);
	// Thousands of regions share a few chunks.
	CHECK(g_allocations > 0);
	CHECK(g_allocations < 64);
	// The segment went with the machine, and every chunk with it.
	CHECK(g_live_chunks == 0);
}

TEST_CASE("asmjit stays interpreted when the allocator refuses", "[Asmjit]")
{
	const auto binary = build_and_load(PROGRAM);
	Machine<RISCV64>::setup_minimal_syscalls();

	const std::string interpreted = run(binary, false, nullptr, nullptr);
	g_allocations = 0;
	bool translated = true;
	REQUIRE(run(binary, true, refuse_alloc, dual_free, &translated) == interpreted);
	CHECK(!translated);
	CHECK(g_allocations > 0);
}

TEST_CASE("asmjit interprets regions the allocator refused", "[Asmjit]")
{
	const auto binary = build_and_load(PROGRAM);
	Machine<RISCV64>::setup_minimal_syscalls();

	const std::string interpreted = run(binary, false, nullptr, nullptr);
	g_allocations = 0;
	bool translated = false;
	REQUIRE(run(binary, true, first_chunk_only, dual_free, &translated) == interpreted);
	// The regions that fit in the first chunk still run as native code.
	CHECK(translated);
	// A refusal happened, so some regions are interpreted.
	CHECK(g_allocations > 1);
	CHECK(g_live_chunks == 0);
}
#endif
