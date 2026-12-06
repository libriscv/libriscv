#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <libriscv/machine.hpp>
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <memory>
extern std::vector<uint8_t> build_and_load(const std::string& code,
	const std::string& args = "-O2 -static", bool cpp = false);
using namespace riscv;
static const std::vector<uint8_t> empty;
static constexpr uint32_t V = 0x1000;
static constexpr uint32_t VLEN = 16*Page::size();

TEST_CASE("Basic page protections", "[Memory]")
{
	Machine<RISCV32> machine { empty, {.use_memory_arena = false} };

	machine.memory.set_page_attr(V, VLEN, {.read = false, .write = true, .exec = false});
	machine.memory.memset(V, 0, VLEN);
	machine.memory.set_page_attr(V, VLEN, {.read = false, .write = false, .exec = true});

	machine.cpu.jump(V);
	REQUIRE(machine.cpu.pc() == V);
	// The data at V is all zeroes, which forms an
	// illegal instruction in RISC-V.
	REQUIRE_THROWS_WITH([&] {
		machine.simulate(25'000);
	}(), Catch::Matchers::ContainsSubstring("Illegal opcode executed"));

	// V is not readable anymore
	REQUIRE_THROWS_WITH([&] {
		machine.memory.membuffer(V, VLEN);
	}(), Catch::Matchers::ContainsSubstring("Protection fault"));

	REQUIRE_THROWS_WITH([&] {
		machine.memory.memview(V, VLEN);
	}(), Catch::Matchers::ContainsSubstring("Protection fault"));

	REQUIRE_THROWS_WITH([&] {
		machine.memory.memstring(V);
	}(), Catch::Matchers::ContainsSubstring("Protection fault"));

	// V is not writable anymore
	REQUIRE_THROWS_WITH([&] {
		machine.memory.memset(V, 0, VLEN);
	}(), Catch::Matchers::ContainsSubstring("Protection fault"));

	REQUIRE_THROWS_WITH([&] {
		machine.memory.memcpy(V, "1234", 4);
	}(), Catch::Matchers::ContainsSubstring("Protection fault"));
}

TEST_CASE("Trigger guard pages", "[Memory]")
{
	Machine<RISCV32> machine { empty };

	machine.memory.install_shared_page(0, riscv::Page::guard_page());
	machine.memory.install_shared_page(17, riscv::Page::guard_page());
	machine.memory.memset(V, 0, VLEN);

	// V is not executable
	REQUIRE_THROWS_WITH([&] {
		machine.cpu.jump(V);
		machine.simulate(1);
	}(), Catch::Matchers::ContainsSubstring("Execution space protection fault"));

	// Guard pages are not writable
	REQUIRE_THROWS_WITH([&] {
		machine.memory.memset(V-4, 0, 4);
	}(), Catch::Matchers::ContainsSubstring("Protection fault"));
	REQUIRE_THROWS_WITH([&] {
		machine.memory.memset(V+16*Page::size(), 0, 4);
	}(), Catch::Matchers::ContainsSubstring("Protection fault"));
}

TEST_CASE("Test misaligned page attributes", "[Memory]")
{
	Machine<RISCV32> machine { empty };

	machine.memory.memset(V, 0, VLEN);
	machine.memory.set_page_attr(V + 4095, 2,
		{.read = false, .write = false, .exec = false});
	REQUIRE(machine.memory.get_page(V + 0).attr.read == false);
	REQUIRE(machine.memory.get_page(V + 4095).attr.read == false);
	REQUIRE(machine.memory.get_page(V + 4096).attr.read == false);
	REQUIRE(machine.memory.get_page(V + 8191).attr.read == false);
	REQUIRE(machine.memory.get_page(V + 8192).attr.read == true);
	machine.memory.set_page_attr(V + 4095, 1,
		{.read = true, .write = true, .exec = true});
	REQUIRE(machine.memory.get_page(V + 0).attr.read == true);
	REQUIRE(machine.memory.get_page(V + 4095).attr.read == true);
	REQUIRE(machine.memory.get_page(V + 4096).attr.read == false);
	REQUIRE(machine.memory.get_page(V + 8191).attr.read == false);
	REQUIRE(machine.memory.get_page(V + 8192).attr.read == true);
}

TEST_CASE("Caches must be invalidated", "[Memory]")
{
	// Test not supported on flat read-write arena
	if constexpr (riscv::flat_readwrite_arena)
		return;

	Machine<RISCV32> machine { empty };

	// Force creation of writable pages
	machine.memory.memset(V, 0, VLEN);
	// Read data from page, causing cached read
	REQUIRE(machine.memory.read<uint32_t> (V) == 0x0);
	// Make page completely unpresented, which drops it from the caches
	machine.memory.set_page_attr(V, Page::size(), {.read = false, .write = false, .exec = false});

	// We can no longer read from the page
	REQUIRE_THROWS_WITH([&] {
		machine.memory.read<uint32_t> (V);
	}(), Catch::Matchers::ContainsSubstring("Protection fault"));
}


TEST_CASE("Writes to read-only segment", "[Memory]")
{
	static const uint64_t MAX_MEMORY = 8ul << 20; /* 8MB */
	static const uint64_t MAX_INSTRUCTIONS = 10'000'000ul;

	const auto binary = build_and_load(R"M(
	static const int array[4] = {1, 2, 3, 4};
	__attribute__((optimize("-O0")))
	int main() {
		*(volatile int *)array = 1234;

		if (array[0] != 1234)
			return -1;
		return 666;
	}
	__attribute__((used, retain))
	void write_to(char* dst) {
		*dst = 1;
	}
	__attribute__((used, retain))
	int read_from(char* dst) {
		return *dst;
	})M");

	riscv::Machine<RISCV64> machine { binary, { .memory_max = MAX_MEMORY } };
	// We need to install Linux system calls for maximum gucciness
	machine.setup_linux_syscalls();
	// We need to create a Linux environment for runtimes to work well
	machine.setup_linux(
		{"rodata"},
		{"LC_TYPE=C", "LC_ALL=C", "USER=root"});

	REQUIRE_THROWS_WITH([&] {
		machine.memory.write<uint8_t>(machine.cpu.pc(), 0);
	}(), Catch::Matchers::ContainsSubstring("Protection fault"));

	// Guard pages are not writable
	REQUIRE_THROWS_WITH([&] {
		machine.simulate(MAX_INSTRUCTIONS);
	}(), Catch::Matchers::ContainsSubstring("Protection fault"));

	REQUIRE(machine.return_value<int>() != 666);

	const auto write_addr = machine.address_of("write_to");
	REQUIRE(write_addr != 0x0);
	const auto read_addr = machine.address_of("read_from");
	REQUIRE(read_addr != 0x0);

	// Reads and writes to invalid locations
	REQUIRE_THROWS_WITH([&] {
		machine.vmcall<MAX_INSTRUCTIONS>(read_addr, 0);
	}(), Catch::Matchers::ContainsSubstring("Protection fault"));

	machine.vmcall<MAX_INSTRUCTIONS>(read_addr, 0x1000);

	for (uint64_t addr = machine.memory.start_address(); addr < machine.memory.initial_rodata_end(); addr += 0x1000) {
		REQUIRE_THROWS_WITH([&] {
			machine.vmcall<MAX_INSTRUCTIONS>(write_addr, addr);
		}(), Catch::Matchers::ContainsSubstring("Protection fault"));
	}
}

TEST_CASE("Page attributes are bounded by memory_max", "[Memory]")
{
	static constexpr uint64_t MEMORY_MAX = 8ul << 20; /* 8MB */
	static constexpr size_t PAGES_MAX =
		(MEMORY_MAX / Page::size()) * Memory<RISCV64>::PAGE_TABLE_OVERCOMMIT;

	Machine<RISCV64> machine { empty, {
		.memory_max = MEMORY_MAX, .use_memory_arena = false
	} };
	REQUIRE(machine.memory.pages_max() == PAGES_MAX);

	// Setting attributes on an enormous range must not be able to
	// exhaust host memory by creating one page per page in the range.
	REQUIRE_THROWS_WITH([&] {
		machine.memory.set_page_attr(0x100000, 1ull << 40, {.read = true, .write = false});
	}(), Catch::Matchers::ContainsSubstring("Out of memory"));

	REQUIRE(machine.memory.pages_active() <= PAGES_MAX);
}

TEST_CASE("mprotect cannot exhaust host memory", "[Memory]")
{
	static constexpr uint64_t MEMORY_MAX = 8ul << 20; /* 8MB */
	static constexpr size_t PAGES_MAX =
		(MEMORY_MAX / Page::size()) * Memory<RISCV64>::PAGE_TABLE_OVERCOMMIT;
	static constexpr unsigned SYSCALL_MPROTECT = 226;

	Machine<RISCV64> machine { empty, {
		.memory_max = MEMORY_MAX, .use_memory_arena = false
	} };
	machine.setup_linux_syscalls(false, false);
	auto& cpu = machine.cpu;

	// Unaligned address is rejected outright
	cpu.reg(riscv::REG_ARG0) = 0x100001;
	cpu.reg(riscv::REG_ARG1) = Page::size();
	cpu.reg(riscv::REG_ARG2) = 0x3; // PROT_READ | PROT_WRITE
	machine.system_call(SYSCALL_MPROTECT);
	REQUIRE(machine.return_value<int>() == -EINVAL);

	// A length that overflows the address space is rejected
	cpu.reg(riscv::REG_ARG0) = 0x100000;
	cpu.reg(riscv::REG_ARG1) = ~uint64_t(0) - 0x1000;
	cpu.reg(riscv::REG_ARG2) = 0x3;
	machine.system_call(SYSCALL_MPROTECT);
	REQUIRE(machine.return_value<int>() == -ENOMEM);

	// A huge, but non-overflowing length runs out of memory instead of
	// allocating a page-table entry for every page in the range.
	cpu.reg(riscv::REG_ARG0) = 0x100000;
	cpu.reg(riscv::REG_ARG1) = 1ull << 40;
	cpu.reg(riscv::REG_ARG2) = 0x1; // PROT_READ (non-default, creates pages)
	REQUIRE_THROWS_WITH([&] {
		machine.system_call(SYSCALL_MPROTECT);
	}(), Catch::Matchers::ContainsSubstring("Out of memory"));

	REQUIRE(machine.memory.pages_active() <= PAGES_MAX);
}

TEST_CASE("Freeing an enormous range only frees the range", "[Memory]")
{
	static constexpr uint64_t MEMORY_MAX = 8ul << 20; /* 8MB */
	static constexpr uint64_t A = 0x100000;
	static constexpr uint64_t B = 1ull << 42;

	Machine<RISCV64> machine { empty, {
		.memory_max = MEMORY_MAX, .use_memory_arena = false
	} };
	const size_t before = machine.memory.pages_active();

	machine.memory.set_page_attr(A, 4 * Page::size(), {.read = true, .write = false});
	machine.memory.set_page_attr(B, 2 * Page::size(), {.read = true, .write = false});
	REQUIRE(machine.memory.pages_active() == before + 6);

	// Freeing a range much larger than the page table must not visit every
	// page in the range, and must leave pages outside the range alone.
	machine.memory.free_pages(A, 1ull << 40);
	REQUIRE(machine.memory.pages_active() == before + 2);
	REQUIRE(machine.memory.get_page(B).attr.read == true);

	machine.memory.free_pages(B, 2 * Page::size());
	REQUIRE(machine.memory.pages_active() == before);
}

TEST_CASE("Discarding memory zeroes it everywhere", "[Memory]")
{
	static constexpr uint64_t MEMORY_MAX = 8ul << 20; /* 8MB */
	static constexpr uint64_t INSIDE  = 0x500000;
	static constexpr uint64_t OUTSIDE = 0x40000000;

	Machine<RISCV64> machine { empty, { .memory_max = MEMORY_MAX } };
	REQUIRE(INSIDE < machine.memory.memory_arena_size());
	REQUIRE(OUTSIDE > machine.memory.memory_arena_size());

	const std::vector<uint8_t> pattern(Page::size(), 0x41);
	for (const auto addr : {INSIDE, OUTSIDE})
	{
		machine.copy_to_guest(addr, pattern.data(), pattern.size());
		REQUIRE(machine.memory.read<uint8_t>(addr) == 0x41);
		REQUIRE(machine.memory.read<uint8_t>(addr + Page::size() - 1) == 0x41);

		// Pages outside the memory arena come from the heap, which has no
		// host page alignment, so they cannot be discarded with madvise
		machine.memory.memdiscard(addr, Page::size(), true);
		REQUIRE(machine.memory.read<uint8_t>(addr) == 0x00);
		REQUIRE(machine.memory.read<uint8_t>(addr + Page::size() - 1) == 0x00);
	}
}

TEST_CASE("MAP_FIXED_NOREPLACE reserves an exact address", "[Memory]")
{
	const auto binary = build_and_load(R"M(
	#include <errno.h>
	#include <stdio.h>
	#include <sys/mman.h>

	#ifndef MAP_FIXED_NOREPLACE
	#define MAP_FIXED_NOREPLACE 0x100000
	#endif

	int main() {
		const unsigned long SIZE = 0x100000UL;
		/* A hint the kernel is free to ignore, to find the arena */
		char *probe = mmap(0, SIZE, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (probe == MAP_FAILED)
			return -1;
		char *ADDR = probe + 16 * SIZE;

		void *first = mmap(ADDR, SIZE, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
		if (first != (void *)ADDR)
			return -2;
		*(volatile int *)first = 1234;
		if (*(volatile int *)first != 1234)
			return -3;

		/* The region is taken now, so the same request must fail */
		void *again = mmap(ADDR, SIZE, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
		if (again != MAP_FAILED || errno != EEXIST)
			return -4;

		/* A kernel-chosen mapping must not come out of the reservation */
		char *anon = mmap(0, SIZE, PROT_READ | PROT_WRITE,
			MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
		if (anon == MAP_FAILED)
			return -5;
		if (anon + SIZE > ADDR && anon < ADDR + SIZE)
			return -6;
		if (*(volatile int *)first != 1234)
			return -7;

		return 666;
	})M");

	Machine<RISCV64> machine { binary, { .memory_max = 32ul << 20 } };
	machine.setup_linux_syscalls(false, false);
	machine.setup_linux({"noreplace"}, {});
	machine.simulate(10'000'000ul);

	REQUIRE(machine.return_value<int>() == 666);
}

TEST_CASE("Discarding an enormous range only visits existing pages", "[Memory]")
{
	static constexpr uint64_t MEMORY_MAX = 8ul << 20; /* 8MB */
	static constexpr uint64_t A = 0x40000000;
	static constexpr uint64_t B = 0x80000000;
	static constexpr uint64_t HUGE = 4ull << 40; /* 4TB */

	Machine<RISCV64> machine { empty, { .memory_max = MEMORY_MAX } };
	const std::vector<uint8_t> pattern(Page::size(), 0x41);
	machine.copy_to_guest(A, pattern.data(), pattern.size());
	machine.copy_to_guest(B, pattern.data(), pattern.size());
	const size_t before = machine.memory.pages_active();

	// A range this large must not be walked page by page
	const auto t0 = std::chrono::steady_clock::now();
	machine.memory.memdiscard(A, HUGE, true);
	const auto ms = std::chrono::duration<double, std::milli>(
		std::chrono::steady_clock::now() - t0).count();

	REQUIRE(ms < 1000.0);
	REQUIRE(machine.memory.pages_active() == before);
	REQUIRE(machine.memory.read<uint8_t>(A) == 0x00);
	REQUIRE(machine.memory.read<uint8_t>(B) == 0x00);

	// Pages outside the range are left alone
	machine.copy_to_guest(A, pattern.data(), pattern.size());
	machine.memory.memdiscard(B, HUGE, true);
	REQUIRE(machine.memory.read<uint8_t>(A) == 0x41);
	REQUIRE(machine.memory.read<uint8_t>(B) == 0x00);
}

TEST_CASE("Setting attributes on an enormous range only visits existing pages", "[Memory]")
{
	static constexpr uint64_t MEMORY_MAX = 8ul << 20; /* 8MB */
	static constexpr uint64_t B = 0x40000000;
	static constexpr uint64_t A = 0x80000000;
	static constexpr uint64_t HUGE = 1ull << 46;
	static constexpr PageAttributes RO {.read = true, .write = false};

	Machine<RISCV64> machine { empty, { .memory_max = MEMORY_MAX } };
	machine.memory.set_page_attr(A, Page::size(), RO);
	machine.memory.set_page_attr(B, Page::size(), RO);
	REQUIRE_THROWS(machine.memory.write<uint8_t>(A, 1));
	REQUIRE_THROWS(machine.memory.write<uint8_t>(B, 1));
	const size_t before = machine.memory.pages_active();

	// A guest can mmap() a range this large, which must not be walked page by page
	auto timed = [&] (uint64_t dst, uint64_t len) {
		const auto t0 = std::chrono::steady_clock::now();
		machine.memory.set_page_attr(dst, len, {});
		return std::chrono::duration<double, std::milli>(
			std::chrono::steady_clock::now() - t0).count();
	};
	REQUIRE(timed(A, HUGE) < 1000.0);
	REQUIRE(machine.memory.pages_active() == before);
	// The existing page in the range got the new attributes
	REQUIRE_NOTHROW(machine.memory.write<uint8_t>(A, 1));
	REQUIRE(machine.memory.read<uint8_t>(A) == 1);
	// The page outside the range was left alone
	REQUIRE_THROWS(machine.memory.write<uint8_t>(B, 1));

	// A range that wraps around the address space reaches the low pages
	REQUIRE(timed(0xFFFF000000000000ull, 1ull << 62) < 1000.0);
	REQUIRE_NOTHROW(machine.memory.write<uint8_t>(B, 1));
	REQUIRE(machine.memory.read<uint8_t>(B) == 1);
}

TEST_CASE("Page attributes on a range that wraps around", "[Memory]")
{
	static constexpr PageAttributes RO {.read = true, .write = false};
	Machine<RISCV32> machine { empty, { .use_memory_arena = false } };

	// The last page of the address space, and then the first page
	const size_t before = machine.memory.pages_active();
	machine.memory.set_page_attr(0u - Page::size(), 2 * Page::size(), RO);
	REQUIRE(machine.memory.pages_active() == before + 2);
	REQUIRE(machine.memory.get_page(0u - Page::size()).attr.write == false);
	REQUIRE(machine.memory.get_page(0).attr.write == false);
}

static const char* answer_program = R"M(
__attribute__((used, retain))
int answer() { return 42; }
int main() { return 0; }
)M";

static bool host_page_intact()
{
	// The default exit stub executes STOP followed by JMP -4.
	static constexpr uint8_t exit_code[] = {
		0x73, 0x00, 0xf0, 0x7f, 0x6f, 0xf0, 0xdf, 0xff };
	return std::memcmp(Page::host_page().data(), exit_code, sizeof(exit_code)) == 0;
}

static std::unique_ptr<Machine<RISCV64>> answer_machine(
	const std::vector<uint8_t>& binary, uint64_t memory_max)
{
	auto machine = std::make_unique<Machine<RISCV64>>(binary, MachineOptions<RISCV64>{
		.memory_max = memory_max });
	REQUIRE(machine->memory.get_page(machine->memory.exit_address()).data()
		== Page::host_page().data());
	return machine;
}

static int answer_of(Machine<RISCV64>& machine)
{
	return machine.vmcall<1'000'000ul>("answer");
}

// Arena sizes that place the exit page inside and outside the arena, respectively.
static constexpr uint64_t EXIT_PAGE_MEMORY_SIZES[] = { 64ul << 20, 16ul << 20 };

TEST_CASE("Discarding the host exit page preserves shared backing", "[Memory]")
{
	const auto binary = build_and_load(answer_program);

	for (const uint64_t memory_max : EXIT_PAGE_MEMORY_SIZES)
	{
		DYNAMIC_SECTION("memory_max " << (memory_max >> 20) << "MB")
		{
			auto a = answer_machine(binary, memory_max);
			const auto exit_addr = a->memory.exit_address();

			a->memory.memdiscard(exit_addr, Page::size(), true);
			REQUIRE(host_page_intact());

			const auto& page = a->memory.get_page(exit_addr);
			REQUIRE(page.data() != Page::host_page().data());
			REQUIRE(page.data()[0] == 0x0);
			if constexpr (flat_readwrite_arena) {
				if (exit_addr < a->memory.memory_arena_size()) {
					REQUIRE(page.data() ==
						(uint8_t *)a->memory.memory_arena_ptr() + exit_addr);
				}
			}

			auto b = answer_machine(binary, memory_max);
			REQUIRE(answer_of(*b) == 42);
		}
	}
}

TEST_CASE("Writing to the host exit page preserves shared backing", "[Memory]")
{
	const auto binary = build_and_load(answer_program);

	for (const uint64_t memory_max : EXIT_PAGE_MEMORY_SIZES)
	{
		DYNAMIC_SECTION("memory_max " << (memory_max >> 20) << "MB")
		{
			auto before = answer_machine(binary, memory_max);
			auto a = answer_machine(binary, memory_max);
			const auto exit_addr = a->memory.exit_address();

			a->memory.set_page_attr(exit_addr, Page::size(),
				{ .read = true, .write = true, .exec = true });
			// LI a0, 1337 followed by STOP.
			static constexpr uint32_t injected[] = { 0x53900513, 0x7ff00073 };
			a->copy_to_guest(exit_addr, injected, sizeof(injected));
			a->memory.write<uint32_t>(exit_addr + 8, 0x7ff00073);
			REQUIRE(host_page_intact());

			REQUIRE(a->memory.read<uint32_t>(exit_addr) == injected[0]);
			REQUIRE(a->memory.read<uint32_t>(exit_addr + 8) == 0x7ff00073);

			auto after = answer_machine(binary, memory_max);
			REQUIRE(answer_of(*before) == 42);
			REQUIRE(answer_of(*after) == 42);
		}
	}
}

TEST_CASE("Stores to the read-only host exit page fault", "[Memory]")
{
	const auto binary = build_and_load(answer_program);

	for (const uint64_t memory_max : EXIT_PAGE_MEMORY_SIZES)
	{
		DYNAMIC_SECTION("memory_max " << (memory_max >> 20) << "MB")
		{
			auto a = answer_machine(binary, memory_max);
			const auto exit_addr = a->memory.exit_address();
			// Flat arena stores bypass page-table permissions.
			if (flat_readwrite_arena && exit_addr < a->memory.memory_arena_size())
				continue;

			REQUIRE_THROWS_WITH([&] {
				a->memory.write<uint32_t>(exit_addr, 0);
			}(), Catch::Matchers::ContainsSubstring("Protection fault"));
			REQUIRE(host_page_intact());
			REQUIRE(answer_of(*a) == 42);
		}
	}
}

TEST_CASE("Revoking write access clears copy-on-write", "[Memory]")
{
	static constexpr uint64_t OUTSIDE = 0x40000000;
	Machine<RISCV64> machine { empty, { .memory_max = 8ul << 20 } };
	REQUIRE(OUTSIDE >= machine.memory.memory_arena_size());

	// Request RWX to create explicit page entries backed by the shared zero page.
	machine.memory.set_page_attr(OUTSIDE, 2 * Page::size(),
		{ .read = true, .write = true, .exec = true });
	REQUIRE(machine.memory.get_page(OUTSIDE).attr.is_cow);
	machine.memory.set_page_attr(OUTSIDE, Page::size(), { .read = true, .write = false });

	REQUIRE_THROWS_WITH([&] {
		machine.memory.write<uint8_t>(OUTSIDE, 1);
	}(), Catch::Matchers::ContainsSubstring("Protection fault"));
	REQUIRE(machine.memory.read<uint8_t>(OUTSIDE) == 0);
	REQUIRE(Page::cow_page().data()[0] == 0);

	machine.memory.write<uint8_t>(OUTSIDE + Page::size(), 1);
	REQUIRE(machine.memory.read<uint8_t>(OUTSIDE + Page::size()) == 1);

	machine.memory.set_page_attr(OUTSIDE, Page::size(), { .read = true, .write = true });
	REQUIRE(machine.memory.get_page(OUTSIDE).attr.is_cow);
	machine.memory.write<uint8_t>(OUTSIDE, 2);
	REQUIRE(machine.memory.read<uint8_t>(OUTSIDE) == 2);
	REQUIRE(Page::cow_page().data()[0] == 0);
}

TEST_CASE("A fork cannot modify its master's read-only pages", "[Memory]")
{
	static constexpr unsigned SYSCALL_MMAP = 222;
	static constexpr unsigned SYSCALL_MPROTECT = 226;
	static constexpr unsigned SYSCALL_MADVISE = 233;
	const auto binary = build_and_load(R"M(
	__attribute__((used, retain))
	const int array[2048] = { [0] = 1, [512] = 2, [1024] = 3, [1536] = 4 };
	int main() { return 0; }
	)M");

	Machine<RISCV64> master { binary, {
		.memory_max = 16ul << 20, .use_memory_arena = false } };
	master.setup_linux_syscalls(false, false);
	const auto array = master.address_of("array");
	REQUIRE(array != 0x0);
	// Align up to select a full page within the 8 KiB array.
	const uint64_t rodata = (array + Page::size() - 1) & ~uint64_t(Page::size() - 1);
	REQUIRE(master.memory.get_page(rodata).attr.write == false);

	std::vector<uint8_t> original(Page::size());
	master.copy_from_guest(original.data(), rodata, original.size());
	auto master_intact = [&] {
		std::vector<uint8_t> now(Page::size());
		master.copy_from_guest(now.data(), rodata, now.size());
		return now == original;
	};
	REQUIRE(size_t(std::count(original.begin(), original.end(), 0)) < Page::size());

	auto syscall = [] (Machine<RISCV64>& m, unsigned n,
		uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3 = 0, int64_t a4 = 0)
	{
		m.cpu.reg(REG_ARG0) = a0;
		m.cpu.reg(REG_ARG1) = a1;
		m.cpu.reg(REG_ARG2) = a2;
		m.cpu.reg(REG_ARG3) = a3;
		m.cpu.reg(REG_ARG4) = a4;
		m.cpu.reg(REG_ARG5) = 0;
		m.system_call(n);
		return m.return_value<int64_t>();
	};

	SECTION("Store to read-only backing")
	{
		Machine<RISCV64> fork { master, { .use_memory_arena = false } };
		REQUIRE_THROWS_WITH([&] {
			fork.memory.write<uint32_t>(rodata, 0xDEADBEEF);
		}(), Catch::Matchers::ContainsSubstring("Protection fault"));
		REQUIRE(master_intact());
	}
	SECTION("Store after mprotect(PROT_READ | PROT_WRITE)")
	{
		Machine<RISCV64> fork { master, { .use_memory_arena = false } };
		REQUIRE(syscall(fork, SYSCALL_MPROTECT, rodata, Page::size(), 0x3) == 0);
		fork.memory.write<uint32_t>(rodata, 0xDEADBEEF);
		REQUIRE(fork.memory.read<uint32_t>(rodata) == 0xDEADBEEF);
		REQUIRE(master_intact());

		Machine<RISCV64> fork2 { master, { .use_memory_arena = false } };
		REQUIRE(fork2.memory.read<uint32_t>(rodata) == master.memory.read<uint32_t>(rodata));
	}
	SECTION("madvise(MADV_DONTNEED)")
	{
		Machine<RISCV64> fork { master, { .use_memory_arena = false } };
		REQUIRE(syscall(fork, SYSCALL_MADVISE, rodata, Page::size(), 4) == 0);
		REQUIRE(fork.memory.read<uint32_t>(rodata) == 0);
		REQUIRE(fork.memory.get_page(rodata).attr.write == false);
		REQUIRE(master_intact());
	}
	SECTION("Replace mapping with mmap(MAP_FIXED | MAP_ANONYMOUS)")
	{
		Machine<RISCV64> fork { master, { .use_memory_arena = false } };
		const int64_t res = syscall(fork, SYSCALL_MMAP, rodata, Page::size(),
			0x3, 0x10 | 0x20 | 0x02, -1); // RW, MAP_FIXED | MAP_ANONYMOUS | MAP_PRIVATE
		REQUIRE(uint64_t(res) == rodata);
		REQUIRE(fork.memory.read<uint32_t>(rodata) == 0);
		fork.memory.write<uint32_t>(rodata, 0xDEADBEEF);
		REQUIRE(master_intact());
	}
}
