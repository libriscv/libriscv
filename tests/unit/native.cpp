#include <catch2/catch_test_macros.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>

#include <libriscv/machine.hpp>
#include <libriscv/native_heap.hpp>
extern std::vector<uint8_t> build_and_load(const std::string& code,
	const std::string& args = "-O2 -static", bool cpp = false);
static const uint64_t MAX_INSTRUCTIONS = 10'000'000ul;
static const std::string cwd {SRCDIR};
static bool is_zig() {
	const char* rcc = getenv("RCC");
	if (rcc == nullptr)
		return false;
	return std::string(rcc).find("zig") != std::string::npos;
}
using namespace riscv;

static const int HEAP_SYSCALLS_BASE	  = 470;
static const int MEMORY_SYSCALLS_BASE = 475;
static const int THREADS_SYSCALL_BASE = 490;

// GCC guests use libstdc++ regardless of the host's RISCV_GUEST_STRING setting.
using CppString = GuestLibstdcppString<RISCV64>;
template <typename T>
using CppVector = GuestStdVector<RISCV64, T>;
template <typename K, typename V>
using CppMap = GuestStdUnorderedMap<RISCV64, K, V>;
using ScopedCppString = ScopedArenaObject<RISCV64, CppString>;
template <typename T>
using ScopedCppVector = ScopedArenaObject<RISCV64, CppVector<T>>;
template <typename K, typename V>
using ScopedCppMap = ScopedArenaObject<RISCV64, CppMap<K, V>>;
template <typename... Types>
using CppVariant = GuestStdVariant<RISCV64, Types...>;
template <typename... Types>
using ScopedCppVariant = ScopedArenaObject<RISCV64, CppVariant<Types...>>;

// A mix of types, like a glm::vec3
struct Vec3 {
	float x, y, z;
	bool operator==(const Vec3& o) const { return x == o.x && y == o.y && z == o.z; }
};
// The variant that the guest programs in this file use
using CppValue = CppVariant<bool, int, double, Vec3, CppString>;

template <int W>
static void setup_native_system_calls(riscv::Machine<W>& machine, size_t heap_size = 65536)
{
	// Syscall-backed heap
	auto heap = machine.memory.mmap_allocate(heap_size);

	machine.setup_native_heap(HEAP_SYSCALLS_BASE, heap, heap_size);
	machine.setup_native_memory(MEMORY_SYSCALLS_BASE);
	machine.setup_native_threads(THREADS_SYSCALL_BASE);
}

TEST_CASE("Activate native helper syscalls", "[Native]")
{
	const auto binary = build_and_load(R"M(
	#include <stdlib.h>
	#include <stdio.h>
	int main(int argc, char** argv)
	{
		const char *hello = (const char*)atol(argv[1]);
		printf("%s\n", hello);
		return 666;
	})M");

	riscv::Machine<RISCV64> machine { binary };
	machine.setup_linux_syscalls();

	setup_native_system_calls(machine);

	// Allocate string on heap
	static const std::string hello = "Hello World!";
	auto addr = machine.arena().malloc(64);
	machine.copy_to_guest(addr, hello.data(), hello.size()+1);

	// Pass string address to guest as main argument
	machine.setup_linux(
		{"native", std::to_string(addr)},
		{"LC_TYPE=C", "LC_ALL=C", "USER=root"});

	// Catch output from machine
	struct State {
		bool output_is_hello_world = false;
	} state;

	machine.set_userdata(&state);
	machine.set_printer([] (const auto& m, const char* data, size_t size) {
		auto* state = m.template get_userdata<State> ();
		std::string text{data, data + size};
		// musl writev:
		state->output_is_hello_world = state->output_is_hello_world || (text == "Hello World!");
		// glibc write:
		state->output_is_hello_world = state->output_is_hello_world || (text == "Hello World!\n");
	});

	// Run simulation
	machine.simulate(MAX_INSTRUCTIONS);

	REQUIRE(machine.return_value() == 666);
	REQUIRE(state.output_is_hello_world);
}

TEST_CASE("Use native helper syscalls", "[Native]")
{
	const auto binary = build_and_load(R"M(
	#include <include/native_libc.h>
	#include <stdlib.h>
	#include <stdio.h>
	int main()
	{
		char* hello = malloc(13);
		memcpy(hello, "Hello World!", 13);
		hello = realloc(hello, 128);
		printf("%s\n", hello);
		free(hello);
		return 666;
	})M", "-O2 -static -I" + cwd);

	riscv::Machine<RISCV64> machine { binary };

	setup_native_system_calls(machine);

	machine.setup_linux_syscalls();
	machine.setup_linux(
		{"native"},
		{"LC_TYPE=C", "LC_ALL=C", "USER=root"});

	// Catch output from machine
	struct State {
		bool output_is_hello_world = false;
	} state;

	machine.set_userdata(&state);
	machine.set_printer([] (const auto& m, const char* data, size_t size) {
		auto* state = m.template get_userdata<State> ();
		std::string text{data, data + size};
		// musl writev:
		state->output_is_hello_world = state->output_is_hello_world || (text == "Hello World!");
		// glibc write:
		state->output_is_hello_world = state->output_is_hello_world || (text == "Hello World!\n");
	});

	// Run simulation
	machine.simulate(MAX_INSTRUCTIONS);

	REQUIRE(machine.return_value() == 666);
	REQUIRE(state.output_is_hello_world);
}

TEST_CASE("Free unknown causes exception", "[Native]")
{
	const auto binary = build_and_load(R"M(
	#include <include/native_libc.h>
	int main()
	{
		free((void *)0x1234);
		return 666;
	})M", "-O2 -static -I" + cwd);

	riscv::Machine<RISCV64> machine { binary };
	setup_native_system_calls(machine);

	machine.setup_linux_syscalls();
	machine.setup_linux(
		{"native"},
		{"LC_TYPE=C", "LC_ALL=C", "USER=root"});

	bool error = false;
	try {
		machine.simulate(MAX_INSTRUCTIONS);
	} catch (const std::exception& e) {
		// Libtcc does not forward the real exception (instead throws a generic SYSTEM_CALL_FAILED)
		if constexpr (!libtcc_enabled)
			REQUIRE(std::string(e.what()) == "Possible double-free for freed pointer");
		error = true;
	}
	REQUIRE(error);
}

TEST_CASE("VM calls with std::string and std::vector", "[Native]")
{
	if (is_zig()) // We don't support libc++ std::string yet
		return;

	const auto binary = build_and_load(R"M(
	#include <string>
	#include <vector>
	#include <cassert>

	void* operator new(size_t size) {
		return malloc(size);
	}
	void operator delete(void* ptr) {
		free(ptr);
	}

	extern "C" __attribute__((used, retain))
	void test(std::string& str,
		const std::vector<int>& ints,
		const std::vector<std::string>& strings)
	{
		std::string result = "Hello, " + str + "! Integers:";
		for (auto i : ints)
			result += " " + std::to_string(i);
		result += " Strings:";
		for (const auto& s : strings)
			result += " " + s;
		str = result;
	}

	struct Data {
		int a, b, c, d;
	};

	extern "C" __attribute__((used, retain))
	void test2(Data* data) {
		assert(data->a == 1);
		assert(data->b == 2);
		assert(data->c == 3);
		assert(data->d == 4);
		data->a = 5;
		data->b = 6;
		data->c = 7;
		data->d = 8;
	}

	extern "C" __attribute__((used, retain))
	int test3(std::vector<std::vector<int>>& vec) {
		assert(vec.size() == 2);
		assert(vec[0].size() == 3);
		assert(vec[1].size() == 2);
		assert(vec[0][0] == 1);
		assert(vec[0][1] == 2);
		assert(vec[0][2] == 3);
		assert(vec[1][0] == 4);
		assert(vec[1][1] == 5);

		vec.at(1).push_back(666);
		return 666;
	}

	int main() {
		return 666;
	})M", "-O2 -static -x c " + cwd + "/include/native_libc.h -x c++ ", true);

	riscv::Machine<RISCV64> machine { binary };
	setup_native_system_calls(machine);
	machine.setup_linux_syscalls();
	machine.setup_linux(
		{"vmcall"},
		{"LC_TYPE=C", "LC_ALL=C", "USER=root"});

	machine.simulate(MAX_INSTRUCTIONS);
	REQUIRE(machine.return_value<int>() == 666);

	// Define the test6 function, which has a std::string& argument in the guest,
	// and a std::vector<int>& and std::vector<std::string>&. The stack is writable,
	// so the guest can choose whether or not to use const references.
	const unsigned allocs_before = machine.arena().allocation_counter() - machine.arena().deallocation_counter();

	for (int i = 0; i < 10; i++) {
		// Create a GuestStdString object with a string
		ScopedCppString str(machine);
		REQUIRE(str->empty());
		str = "C++ World ..SSO..";
		REQUIRE(str->to_string(machine) == "C++ World ..SSO..");

		// Create a GuestStdVector object with a vector of integers
		ScopedCppVector<int> ivec(machine);
		REQUIRE(ivec->empty());
		ivec = std::vector<int>{ 1, 2, 3 };
		REQUIRE(ivec->size() == 3);
		ivec->assign(machine, std::vector<int>{ 1, 2, 3, 4, 5 });
		REQUIRE(ivec->size() == 5);

		// Create a vector of strings using a specialization for std::string
		ScopedCppVector<CppString> svec(machine,
			std::vector<std::string>{ "Hello,", "World!", "This string is long :)" });
		REQUIRE(svec->size() == 3);

		machine.vmcall("test", str, ivec, svec);

		// Check that the string was modified
		REQUIRE(str->to_string(machine) == "Hello, C++ World ..SSO..! Integers: 1 2 3 4 5 Strings: Hello, World! This string is long :)");
	}

	// Check that the number of active allocations is the same as before the test
	const unsigned allocs_now = machine.arena().allocation_counter() -
		machine.arena().deallocation_counter();
	REQUIRE(allocs_now == allocs_before);

	// Test the second function
	for (int i = 0; i < 10; i++) {
		// Scoped arena objects are guest-heap allocated, which means we can read back data
		// from the guest after the function call
		struct Data {
			int a, b, c, d;
		};
		ScopedArenaObject<RISCV64, Data> data(machine, Data{1, 2, 3, 4});

		machine.vmcall("test2", data);

		// Check that the struct was modified
		REQUIRE(data->a == 5);
		REQUIRE(data->b == 6);
		REQUIRE(data->c == 7);
		REQUIRE(data->d == 8);
	}

	const unsigned allocs_after2 = machine.arena().allocation_counter() -
		machine.arena().deallocation_counter();
	REQUIRE(allocs_after2 == allocs_before);

	// Test the third function
	for (int i = 0; i < 10; i++) {
		ScopedCppVector<CppVector<int>> vec(machine);
		vec->push_back(machine, std::vector<int>{1, 2, 3});
		vec->push_back(machine, std::vector<int>{4, 5});
		REQUIRE(vec->size() == 2);
		REQUIRE(vec->capacity() >= 2);
		vec->clear(machine);
		REQUIRE(vec->empty());
		REQUIRE(vec->capacity() >= 2);
		vec->push_back(machine, std::vector<int>{1, 2, 3});
		vec->push_back(machine, std::vector<int>{4, 5});
		REQUIRE(vec->size() == 2);
		// Using reserve increases the capacity, but not the size
		vec->reserve(machine, 16);
		REQUIRE(vec->capacity() >= 16);
		REQUIRE(vec->size() == 2);
		// Check that the vectors were correctly initialized
		REQUIRE(vec->at(machine, 0).size() == 3);
		REQUIRE(vec->at(machine, 1).size() == 2);
		REQUIRE(vec->at(machine, 0).at(machine, 0) == 1);
		REQUIRE(vec->at(machine, 0).at(machine, 1) == 2);
		REQUIRE(vec->at(machine, 0).at(machine, 2) == 3);
		REQUIRE(vec->at(machine, 1).at(machine, 0) == 4);
		REQUIRE(vec->at(machine, 1).at(machine, 1) == 5);

		const int ret = machine.vmcall("test3", vec);

		// Check that the function returned the expected value
		REQUIRE(ret == 666);
		REQUIRE(vec->size() == 2);
		// We modified the second vector, adding an element
		REQUIRE(vec->at(machine, 1).size() == 3);
		REQUIRE(vec->at(machine, 1).at(machine, 2) == 666);

		// Test iterators (slightly more complex)
		size_t count = 0;
		auto begin = vec->begin(machine);
		auto end = vec->end(machine);
		for (auto it = begin; it != end; ++it) {
			auto& v = *it;
			for (size_t i = 0; i < v.size(); i++) {
				count += v.at(machine, i);
			}
		}
		REQUIRE(count == 1 + 2 + 3 + 4 + 5 + 666);
	}

	const unsigned allocs_after3 = machine.arena().allocation_counter() -
		machine.arena().deallocation_counter();
	REQUIRE(allocs_after3 == allocs_before);
}

// libstdc++ decides where a std::string lives by looking at _M_p, not at the
// size: a string that was allocated large and then shrunk below the SSO limit
// keeps its heap block, and its inline union then holds the capacity instead of
// characters. Reading such a string must follow the pointer.
TEST_CASE("Guest std::string storage states", "[Native]")
{
	if (is_zig()) // We don't support libc++ std::string yet
		return;

	static_assert(sizeof(CppString) == 32, "libstdc++ std::string layout");

	const auto binary = build_and_load(R"M(
	#include <string>
	#define STRINGIFY_HELPER(x) #x
	#define STRINGIFY(x) STRINGIFY_HELPER(x)

	#define GENERATE_SYSCALL_WRAPPER(name, number) \
		__asm__(".global " #name "\n" #name ":\n  li a7, " STRINGIFY(number) "\n  ecall\n  ret\n");
	GENERATE_SYSCALL_WRAPPER(sys_strings, 1);
	extern "C" int sys_strings(const std::string&, const std::string&, const std::string&,
		const std::string&, const std::string&, const std::string&);

	int main() {
		// Inline from the start
		std::string empty;
		std::string sso = "short";
		// Long enough to stay on the heap
		std::string heap = "this string is far too long for the inline buffer";
		// Heap-allocated, then resized below the SSO limit
		std::string shrunk(64, 'x');
		shrunk.resize(5);
		// Heap-allocated, then assigned a short string (the capacity is kept)
		std::string reassigned(64, 'y');
		reassigned = "brief";
		// Heap-allocated, then emptied
		std::string cleared(64, 'z');
		cleared.clear();

		return sys_strings(empty, sso, heap, shrunk, reassigned, cleared);
	})M", "-O2 -static -x c " + cwd + "/include/native_libc.h -x c++ ", true);

	riscv::Machine<RISCV64> machine { binary };
	setup_native_system_calls(machine);
	machine.setup_linux_syscalls();
	machine.setup_linux(
		{"vmcall"},
		{"LC_TYPE=C", "LC_ALL=C", "USER=root"});

	static bool syscall_was_called = false;
	machine.install_syscall_handler(1,
	[] (riscv::Machine<RISCV64>& machine) {
		auto [empty, sso, heap, shrunk, reassigned, cleared] =
			machine.sysargs<CppString*, CppString*, CppString*, CppString*, CppString*, CppString*>();

		REQUIRE(empty->empty());
		REQUIRE(empty->to_string(machine) == "");
		REQUIRE(sso->size == 5);
		REQUIRE(sso->to_string(machine) == "short");
		REQUIRE(heap->to_string(machine) == "this string is far too long for the inline buffer");

		// Short, but still on the heap, which is where the characters must be read
		// from. The pointer check keeps the test honest: if the guest compiler ever
		// turns these into inline strings, they stop covering anything.
		INFO("The shrunk strings must still be heap-allocated in the guest");
		const auto shrunk_addr = machine.sysarg<uint64_t>(3);
		REQUIRE(shrunk->ptr != shrunk_addr + offsetof(CppString, data));
		REQUIRE(shrunk->size == 5);
		REQUIRE(shrunk->to_string(machine) == "xxxxx");
		REQUIRE(shrunk->to_view(machine) == "xxxxx");

		const auto reassigned_addr = machine.sysarg<uint64_t>(4);
		REQUIRE(reassigned->ptr != reassigned_addr + offsetof(CppString, data));
		REQUIRE(reassigned->to_string(machine) == "brief");

		REQUIRE(cleared->empty());
		REQUIRE(cleared->to_string(machine) == "");

		// Cross-reference against the arena, which is the guest heap here (see
		// setup_native_system_calls): every string we believe is heap-allocated
		// must point at a live allocation large enough to hold its characters,
		// and every inline one must not point at an allocation at all.
		const auto& arena = machine.arena();
		REQUIRE(arena.size(empty->ptr) == 0);
		REQUIRE(arena.size(sso->ptr) == 0);
		REQUIRE(arena.size(heap->ptr) >= heap->size + 1);
		REQUIRE(arena.size(shrunk->ptr) >= 64 + 1);
		REQUIRE(arena.size(reassigned->ptr) >= 64 + 1);
		REQUIRE(arena.size(cleared->ptr) >= 64 + 1);

		syscall_was_called = true;
		machine.set_result(666);
	});

	machine.simulate(MAX_INSTRUCTIONS);
	REQUIRE(machine.return_value<int>() == 666);
	REQUIRE(syscall_was_called);

	const unsigned live_allocs = machine.arena().allocation_counter() -
		machine.arena().deallocation_counter();
	{
		// A host-built string is inline until it outgrows the buffer, and is always
		// pointed at its own guest address
		ScopedCppString str(machine, "inline");
		REQUIRE(str->size == 6);
		REQUIRE(str->ptr == str.address() + offsetof(CppString, data));
		REQUIRE(str->to_string(machine) == "inline");
		// Inline characters live inside the object, not in an allocation of their own
		REQUIRE(machine.arena().size(str->ptr) == 0);

		str = "a string too long for the inline buffer";
		REQUIRE(str->ptr != str.address() + offsetof(CppString, data));
		REQUIRE(str->to_string(machine) == "a string too long for the inline buffer");
		REQUIRE(machine.arena().size(str->ptr) >= str->size + 1);

		// And back down to an inline string, which returns the block to the arena
		const auto heap_ptr = str->ptr;
		str = "tiny";
		REQUIRE(str->ptr == str.address() + offsetof(CppString, data));
		REQUIRE(str->to_string(machine) == "tiny");
		REQUIRE(machine.arena().size(heap_ptr) == 0);
	}
	// The string object itself is returned to the arena as well
	REQUIRE(machine.arena().allocation_counter() -
		machine.arena().deallocation_counter() == live_allocs);

	// A host-side string with no guest address at all holds its characters inline
	CppString unplaced(machine, "no address");
	REQUIRE(unplaced.ptr == 0);
	REQUIRE(unplaced.to_string(machine) == "no address");

	// The length limit is checked before any guest memory is touched
	CppString bogus;
	bogus.size = 32768;
	REQUIRE_THROWS(bogus.to_view(machine, 1024));

	CppString nullptr_string;
	nullptr_string.size = 16;
	REQUIRE_THROWS(nullptr_string.to_view(machine));
	REQUIRE_THROWS(nullptr_string.to_string(machine));
	nullptr_string.size = 1UL << 20;
	REQUIRE_THROWS(nullptr_string.to_view(machine));
	nullptr_string.size = CppString::SSO;
	REQUIRE(nullptr_string.to_view(machine).size() == CppString::SSO);
}

TEST_CASE("Guest std::string rejects oversized inline lengths", "[Native]")
{
	if (is_zig()) // Requires the libstdc++ string layout.
		return;

	const auto binary = build_and_load(R"M(
	#include <string>
	#include <vector>
	#include <cstring>
	#define STRINGIFY_HELPER(x) #x
	#define STRINGIFY(x) STRINGIFY_HELPER(x)

	#define GENERATE_SYSCALL_WRAPPER(name, number) \
		__asm__(".global " #name "\n" #name ":\n  li a7, " STRINGIFY(number) "\n  ecall\n  ret\n");
	GENERATE_SYSCALL_WRAPPER(sys_string, 1);
	GENERATE_SYSCALL_WRAPPER(sys_vector, 2);
	extern "C" int sys_string(const std::string&);
	extern "C" int sys_vector(const std::vector<std::string>&);

	struct Forged { void* ptr; unsigned long size; char data[16]; };
	static_assert(sizeof(Forged) == sizeof(std::string));

	int main() {
		std::vector<std::string> vec(4, std::string("some string that is not inline"));
		for (auto& str : vec) {
			Forged forged { nullptr, 16UL << 20, {} };
			std::memcpy((void*)&str, &forged, sizeof(forged));
		}
		int result = sys_string(vec[0]);
		result += sys_vector(vec);
		// Skip destruction of the malformed string objects.
		new (&vec) std::vector<std::string>();
		return result;
	})M", "-O2 -static -x c " + cwd + "/include/native_libc.h -x c++ ", true);

	riscv::Machine<RISCV64> machine { binary };
	setup_native_system_calls(machine);
	machine.setup_linux_syscalls();
	machine.setup_linux(
		{"vmcall"},
		{"LC_TYPE=C", "LC_ALL=C", "USER=root"});

	machine.install_syscall_handler(1,
	[] (riscv::Machine<RISCV64>& machine) {
		auto [str] = machine.sysargs<CppString*>();
		REQUIRE(str->ptr == 0);
		REQUIRE(str->size == 16UL << 20);
		REQUIRE_THROWS(str->to_view(machine));
		REQUIRE_THROWS(str->to_string(machine));
		REQUIRE_THROWS(riscv::GuestStdHash<RISCV64, CppString>::hash(machine, *str));
		machine.set_result(1);
	});
	machine.install_syscall_handler(2,
	[] (riscv::Machine<RISCV64>& machine) {
		auto [vec] = machine.sysargs<CppVector<CppString>*>();
		REQUIRE(vec->size() == 4);
		REQUIRE_THROWS(vec->to_string_vector(machine));
		for (const auto& copy : vec->to_vector(machine))
			REQUIRE_THROWS(copy.to_view(machine));
		machine.set_result(10);
	});

	machine.simulate(MAX_INSTRUCTIONS);
	REQUIRE(machine.return_value<int>() == 11);
}

TEST_CASE("Guest std::string_view layouts", "[Native]")
{
	const auto binary = build_and_load("int main() { return 666; }");
	riscv::Machine<RISCV64> machine { binary };
	setup_native_system_calls(machine);
	const uint64_t chars = machine.arena().malloc(64);
	machine.copy_to_guest(chars, "HelloWorld", 10);

	const auto check = [&]<typename View>(View, std::array<uint64_t, 4> words) {
		const uint64_t array = machine.arena().malloc(sizeof(words));
		machine.copy_to_guest(array, words.data(), sizeof(words));
		const auto views = machine.memory.memspan<View>(array, 2);
		REQUIRE(views[0].to_view(machine) == "Hello");
		REQUIRE(views[1].to_string(machine) == "World");
		REQUIRE(!views[0].empty());
		machine.arena().free(array);
	};
	check(GuestLibstdcppStringView<RISCV64>{}, {5, chars, 5, chars + 5});
	check(GuestLibcppStringView<RISCV64>{}, {chars, 5, chars + 5, 5});

	// An empty view must never dereference its pointer.
	GuestLibcppStringView<RISCV64> empty;
	empty.ptr = 0x7;
	REQUIRE(empty.empty());
	REQUIRE(empty.to_view(machine).empty());
	machine.arena().free(chars);
}

// Captured from LLVM 21 libc++ on a 64-bit little-endian host.
// LONG_PTR stands in for the heap address. The test supplies the capacity.
static constexpr uint64_t LONG_PTR = 0xFEEDFEEDFEEDFEED;
struct LibcppReference {
	const char* str;
	uint64_t words[3];
	uint64_t alternate[3];
};
static const LibcppReference libcpp_references[] {
	{"", {0, 0, 0}, {0, 0, 0}},
	{"abc", {0x63626106, 0, 0}, {0x636261, 0, 0x0300000000000000}},
	{"0123456789abcdefghijkl",
		{0x363534333231302c, 0x6564636261393837, 0x006c6b6a69686766},
		{0x3736353433323130, 0x6665646362613938, 0x16006c6b6a696867}},
	{"0123456789abcdefghijklm", {1, 23, LONG_PTR}, {LONG_PTR, 23, 1ULL << 63}},
};

template <bool Alternate>
static void test_libcpp_string_layout()
{
	using String = GuestLibcppString<RISCV64, Alternate>;
	using ScopedString = ScopedArenaObject<RISCV64, String>;
	static_assert(sizeof(String) == 24, "libc++ std::string layout");
	static_assert(sizeof(GuestLibcppString<RISCV32, Alternate>) == 12, "libc++ std::string layout");
	static_assert(String::SSO == 22);
	static_assert(GuestLibcppString<RISCV32, Alternate>::SSO == 10);
	static constexpr unsigned ptr_word = Alternate ? 0 : 2;
	static constexpr unsigned cap_word = Alternate ? 2 : 0;
	static constexpr uint64_t long_bit = Alternate ? 1ULL << 63 : 1ULL;

	const auto binary = build_and_load("int main() { return 666; }");
	riscv::Machine<RISCV64> machine { binary };
	setup_native_system_calls(machine);
	const auto live = [&] {
		return machine.arena().allocation_counter() - machine.arena().deallocation_counter();
	};
	const unsigned live_allocs = live();

	for (const auto& ref : libcpp_references) {
		const uint64_t* expected = Alternate ? ref.alternate : ref.words;
		const std::string_view text { ref.str };
		// Compare the host's encoding with the libc++ reference.
		{
			ScopedString str(machine, text);
			uint64_t words[3];
			std::memcpy(words, &*str, sizeof(words));
			REQUIRE(str->is_long() == (text.size() > String::SSO));
			if (str->is_long()) {
				const uint64_t capacity = words[cap_word] & ~long_bit;
				REQUIRE((words[cap_word] & long_bit) != 0);
				REQUIRE(capacity % 2 == 0);
				REQUIRE(capacity >= text.size() + 1);
				REQUIRE(machine.arena().size(words[ptr_word]) >= capacity);
				REQUIRE(words[1] == expected[1]);
				REQUIRE(machine.memory.memstring(words[ptr_word]) == text);
			} else {
				for (int i = 0; i < 3; i++)
					REQUIRE(words[i] == expected[i]);
			}
			REQUIRE(str->size() == text.size());
			REQUIRE(str->empty() == text.empty());
			REQUIRE(str->to_string(machine) == text);
		}
		REQUIRE(live() == live_allocs);

		// Decode the reference with a real guest allocation for long strings.
		uint64_t words[3];
		std::memcpy(words, expected, sizeof(words));
		uint64_t chars = 0;
		if (words[ptr_word] == LONG_PTR) {
			chars = machine.arena().malloc(64);
			machine.copy_to_guest(chars, text.data(), text.size() + 1);
			words[ptr_word] = chars;
			words[cap_word] |= 64;
		}
		String str;
		std::memcpy(static_cast<void*>(&str), words, sizeof(words));
		REQUIRE(str.size() == text.size());
		REQUIRE(str.to_view(machine) == text);
		REQUIRE(GuestStdHash<RISCV64, String>::equals(machine, str, text));
		str.free(machine);
		REQUIRE(str.empty());
		REQUIRE(live() == live_allocs);
	}

	{
		ScopedString str(machine);
		REQUIRE(str->empty());
		for (std::size_t len = 0; len < 64; len++) {
			const std::string text(len, char('0' + len % 64));
			str = text;
			REQUIRE(str->to_string(machine) == text);
			REQUIRE(str->is_long() == (len > String::SSO));
		}
		str = "tiny";
		REQUIRE(!str->is_long());
		REQUIRE(str->to_string(machine) == "tiny");
		REQUIRE(live() == live_allocs + 1);
	}
	REQUIRE(live() == live_allocs);

	{
		// Simulate a guest that shortened the string without releasing its buffer.
		String str(machine, "a string too long for the inline buffer");
		uint64_t words[3];
		std::memcpy(words, &str, sizeof(words));
		words[1] = 5;
		std::memcpy(static_cast<void*>(&str), words, sizeof(words));
		REQUIRE(str.is_long());
		REQUIRE(str.to_view(machine) == "a str");
		str.free(machine);
		REQUIRE(live() == live_allocs);
	}

	{
		const String str(machine, "inline");
		String copy = str;
		copy.move(0x1000);
		REQUIRE(copy.to_view(machine) == "inline");
	}

	{
		const std::vector<std::string> strings { "Hello,", "World!", "This string is long, not inline" };
		ScopedCppVector<String> vec(machine, strings);
		vec->push_back(machine, "0123456789abcdefghijkl");
		REQUIRE(vec->size() == 4);
		REQUIRE(vec->to_string_vector(machine)[2] == strings[2]);
		REQUIRE(vec->to_string_vector(machine)[3] == "0123456789abcdefghijkl");

		ScopedCppVariant<int, String> var(machine, std::string("a variant with a long string"));
		REQUIRE(var->template get<String>().to_view(machine) == "a variant with a long string");

		ScopedCppMap<String, String> map(machine);
		for (const auto& s : strings)
			map->insert_or_assign(machine, map.address(), s, s + s);
		REQUIRE(map->at(machine, std::string_view(strings[2])).to_view(machine) == strings[2] + strings[2]);
	}
	REQUIRE(live() == live_allocs);

	// Forge an inline length one byte above the SSO limit.
	uint8_t bytes[24] {};
	bytes[Alternate ? 23 : 0] = Alternate ? 23 : 23 << 1;
	String bogus;
	std::memcpy(static_cast<void*>(&bogus), bytes, sizeof(bytes));
	REQUIRE_THROWS(bogus.to_view(machine));
	uint64_t words[3] {};
	words[ptr_word] = 0x1000;
	words[1] = 32768;
	words[cap_word] = 32768 | long_bit;
	std::memcpy(static_cast<void*>(&bogus), words, sizeof(words));
	REQUIRE_THROWS(bogus.to_view(machine, 1024));
}

TEST_CASE("Guest libc++ std::string layout", "[Native]")
{
	test_libcpp_string_layout<false>();
	test_libcpp_string_layout<true>();
}

TEST_CASE("Selected guest std::string", "[Native]")
{
#if defined(RISCV_GUEST_STRING_LIBCPP)
	static_assert(std::is_same_v<GuestStdString<RISCV64>, GuestLibcppString<RISCV64, false>>);
#elif defined(RISCV_GUEST_STRING_LIBCPP_ALT)
	static_assert(std::is_same_v<GuestStdString<RISCV64>, GuestLibcppString<RISCV64, true>>);
#else
	static_assert(std::is_same_v<GuestStdString<RISCV64>, GuestLibstdcppString<RISCV64>>);
#endif
}

TEST_CASE("VM calls with libc++ std::string", "[Native]")
{
	if (!is_zig()) // Zig links the guest against libc++.
		return;

	const auto binary = build_and_load(R"M(
	#include <string>
	#include <vector>

	// Both sides must use the same arena so either can free the other's buffers.
	static long heap_syscall(long number, long arg) {
		register long a0 __asm__("a0") = arg;
		register long a7 __asm__("a7") = number;
		__asm__ volatile("ecall" : "+r"(a0) : "r"(a7) : "memory");
		return a0;
	}
	void* operator new(size_t size) {
		return (void*)heap_syscall(470, size);
	}
	void operator delete(void* ptr) noexcept {
		heap_syscall(473, (long)ptr);
	}
	void operator delete(void* ptr, size_t) noexcept {
		heap_syscall(473, (long)ptr);
	}

	extern "C" __attribute__((used, retain))
	int test(std::string& str, std::vector<std::string>& strings)
	{
		for (const auto& s : strings)
			str += " " + s;
		for (auto& s : strings)
			s += s;
		// Force a heap allocation, then shrink the string below the SSO limit.
		strings.at(0).resize(100, 'x');
		strings.at(0).resize(3);
		strings.push_back("0123456789abcdefghijkl");
		strings.push_back("0123456789abcdefghijklm");
		return str.size();
	}

	int main() {
		return 666;
	})M", "-O2 -static", true);

	riscv::Machine<RISCV64> machine { binary };
	setup_native_system_calls(machine);
	machine.setup_linux_syscalls();
	machine.setup_linux(
		{"vmcall"},
		{"LC_TYPE=C", "LC_ALL=C", "USER=root"});
	machine.simulate(MAX_INSTRUCTIONS);
	REQUIRE(machine.return_value<int>() == 666);

	using String = GuestLibcppString<RISCV64, false>;
	const auto live = [&] {
		return machine.arena().allocation_counter() - machine.arena().deallocation_counter();
	};
	const unsigned live_allocs = live();
	for (int i = 0; i < 10; i++) {
		ScopedArenaObject<RISCV64, String> str(machine, "Hello");
		ScopedCppVector<String> vec(machine,
			std::vector<std::string>{ "Hello,", "World!", "This string is long, not inline" });

		const std::string expected = "Hello Hello, World! This string is long, not inline";
		REQUIRE(machine.vmcall("test", str, vec) == int64_t(expected.size()));
		REQUIRE(str->to_string(machine) == expected);
		REQUIRE(vec->to_string_vector(machine) == std::vector<std::string>{
			"Hel", "World!World!",
			"This string is long, not inlineThis string is long, not inline",
			"0123456789abcdefghijkl", "0123456789abcdefghijklm" });
		REQUIRE(vec->at(machine, 0).is_long());
		REQUIRE(!vec->at(machine, 3).is_long());
		REQUIRE(vec->at(machine, 4).is_long());
	}
	REQUIRE(live() == live_allocs);
}

TEST_CASE("Guest std::hash matches libstdc++", "[Native]")
{
	// std::hash<std::string> is a MurmurHash2 variant, and the 64-bit variant
	// can be verified directly against the hosts libstdc++
	const std::vector<std::string> strings {
		"", "a", "ab", "abc", "abcd", "Hello", "Hello, World!",
		"0123456789abcdefghij", std::string(1000, 'x')
	};
	for (const auto& str : strings) {
		REQUIRE(GuestStdHashBytes<RISCV64>::hash(str.data(), str.size())
			== std::hash<std::string>{}(str));
	}

	// The 32-bit variant is verified against reference values produced by a
	// 32-bit RISC-V guest using libstdc++ std::hash<std::string>
	const struct { const char* str; uint32_t hash; } references[] = {
		{"", 3990065800u},
		{"a", 2167009006u},
		{"ab", 2805137849u},
		{"abc", 3350977461u},
		{"abcd", 804720481u},
		{"Hello", 101669370u},
		{"Hello, World!", 192903281u},
		{"0123456789abcdefghij", 3446580841u},
	};
	for (const auto& ref : references) {
		REQUIRE(GuestStdHashBytes<RISCV32>::hash(ref.str, strlen(ref.str)) == ref.hash);
	}

	// std::hash of a floating-point value hashes the bytes, except zeroes
	const double value = 3.5;
	REQUIRE(GuestStdHashBytes<RISCV64>::hash(&value, sizeof(value))
		== std::hash<double>{}(value));
	REQUIRE(GuestStdHashBytes<RISCV32>::hash(&value, sizeof(value)) == 3508813564u);

	// The nodes of a map with a std::string key store the hash code, and
	// the nodes of a map with an integer key do not
	static_assert(CppMap<CppString, int>::cache_hash_code == true);
	static_assert(CppMap<long, long>::cache_hash_code == false);
	static_assert(sizeof(CppMap<CppString, int>::node_type) == 56);
	static_assert(sizeof(CppMap<CppString, CppString>::node_type) == 80);
	static_assert(sizeof(CppMap<long, long>::node_type) == 24);
}

TEST_CASE("VM calls with std::variant", "[Native]")
{
	if (is_zig()) // We don't support libc++ std::string yet
		return;

	// The variant is the union of its alternatives, followed by the index
	static_assert(sizeof(CppValue) == sizeof(CppString) + 8);
	static_assert(alignof(CppValue) == 8);
	static_assert(CppValue::index_of<bool>() == 0);
	static_assert(CppValue::index_of<Vec3>() == 3);
	static_assert(CppValue::index_of<CppString>() == 4);
	// A map of variants stores the hash code of every key
	static_assert(CppMap<CppString, CppValue>::cache_hash_code == true);
	static_assert(sizeof(CppMap<CppString, CppValue>::node_type) == 88);

	const auto binary = build_and_load(R"M(
	#include <string>
	#include <unordered_map>
	#include <variant>
	#include <vector>
	#include <cassert>

	void* operator new(size_t size) {
		return malloc(size);
	}
	void operator delete(void* ptr) {
		free(ptr);
	}
	void operator delete(void* ptr, size_t) {
		free(ptr);
	}

	struct Vec3 { float x, y, z; };
	using Value = std::variant<bool, int, double, Vec3, std::string>;
	using ValueMap = std::unordered_map<std::string, Value>;

	static_assert(sizeof(Value) == sizeof(std::string) + 8, "Variant layout");

	// A variant that the host created, passed by reference
	extern "C" __attribute__((used, retain))
	long test_variant(Value& value) {
		if (value.index() != 4)
			return -1;
		if (std::get<std::string>(value) != "a long string that is not SSO")
			return -2;
		// Replace the string with a Vec3, freeing the hosts allocation
		value = Vec3 { 1.0f, 2.0f, 3.0f };
		return 42;
	}

	// A variant that the host passed by value, on the guests own stack
	extern "C" __attribute__((used, retain))
	long test_variant_vec3(Value& value) {
		if (!std::holds_alternative<Vec3>(value))
			return -1;
		const Vec3& v = std::get<Vec3>(value);
		if (v.x != 4.0f || v.y != 5.0f || v.z != 6.0f)
			return -2;
		// Modify the copy that lives on the stack
		value = 123;
		return 42;
	}

	// A variant holding a small string, which points back into itself
	extern "C" __attribute__((used, retain))
	long test_variant_sso(Value& value) {
		if (!std::holds_alternative<std::string>(value))
			return -1;
		if (std::get<std::string>(value) != "SSO string")
			return -2;
		if (std::get<std::string>(value).size() != 10)
			return -3;
		return 42;
	}

	// A map of variants that the host created
	extern "C" __attribute__((used, retain))
	long test_variant_map(ValueMap& map) {
		if (map.size() != 5)
			return -1;
		if (std::get<bool>(map.at("flag")) != true)
			return -2;
		if (std::get<int>(map.at("count")) != 42)
			return -3;
		if (std::get<double>(map.at("ratio")) != 0.5)
			return -4;
		const Vec3& v = std::get<Vec3>(map.at("position"));
		if (v.x != 1.0f || v.y != 2.0f || v.z != 3.0f)
			return -5;
		if (std::get<std::string>(map.at("name")) != "a long name that is not SSO")
			return -6;
		if (map.count("missing") != 0)
			return -7;

		// Modify the map, which the host verifies afterwards
		map.at("count") = 43;
		map.at("name") = std::string("another long name that is not SSO");
		map["extra"] = Vec3 { 7.0f, 8.0f, 9.0f };
		map.erase("flag");
		return (long)map.size();
	}

	// A variant with alternatives that own memory of their own
	using Nested = std::variant<bool, int, double, std::string,
		std::vector<int>, std::unordered_map<std::string, int>>;
	static_assert(sizeof(Nested) == sizeof(std::unordered_map<std::string, int>) + 8,
		"Nested variant layout");

	extern "C" __attribute__((used, retain))
	long test_nested_variant(Nested& value) {
		if (!std::holds_alternative<std::vector<int>>(value))
			return -1;
		const std::vector<int>& vec = std::get<std::vector<int>>(value);
		if (vec.size() != 5)
			return -2;
		long sum = 0;
		for (int v : vec)
			sum += v;
		// Replace the vector with a map, which frees the vector
		value = std::unordered_map<std::string, int> { {"a", 1}, {"b", 2} };
		return sum;
	}

	// A map of variants that the guest builds from scratch
	extern "C" __attribute__((used, retain))
	long build_variant_map(ValueMap& map) {
		for (int i = 0; i < 64; i++) {
			const std::string key = "key" + std::to_string(i);
			switch (i % 4) {
			case 0: map.emplace(key, i); break;
			case 1: map.emplace(key, double(i)); break;
			case 2: map.emplace(key, Vec3 { float(i), 0.0f, 0.0f }); break;
			case 3: map.emplace(key, "a long variant value " + std::to_string(i)); break;
			}
		}
		return (long)map.size();
	}

	int main() {
		return 666;
	})M", "-O2 -static -x c " + cwd + "/include/native_libc.h -x c++ ", true);

	riscv::Machine<RISCV64> machine { binary };
	// The maps in this test need a larger heap than the default
	setup_native_system_calls(machine, 4UL << 20);
	machine.setup_linux_syscalls();
	machine.setup_linux(
		{"vmcall"},
		{"LC_TYPE=C", "LC_ALL=C", "USER=root"});

	machine.simulate(MAX_INSTRUCTIONS);
	REQUIRE(machine.return_value<int>() == 666);

	const unsigned allocs_before = machine.arena().allocation_counter()
		- machine.arena().deallocation_counter();

	// A variant on the guest heap, holding each alternative in turn
	{
		ScopedCppVariant<bool, int, double, Vec3, CppString> value(machine);
		// A default-constructed variant holds the first alternative
		REQUIRE(value->index() == 0);
		REQUIRE(value->holds_alternative<bool>());
		REQUIRE(value->get<bool>() == false);
		REQUIRE(value->get_if<int>() == nullptr);
		REQUIRE_THROWS(value->get<int>());

		value = true;
		REQUIRE(value->get<bool>() == true);
		value = 42;
		REQUIRE(value->index() == 1);
		REQUIRE(*value->get_if<int>() == 42);
		value = 0.5;
		REQUIRE(value->index() == 2);
		REQUIRE(value->get<double>() == 0.5);
		value = Vec3 { 1.0f, 2.0f, 3.0f };
		REQUIRE(value->index() == 3);
		REQUIRE((value->get<Vec3>() == Vec3 { 1.0f, 2.0f, 3.0f }));
		// A float converts to the only alternative it fits in
		value->set(machine, value.address(), 0.25f);
		REQUIRE(value->get<double>() == 0.25);

		// A string alternative, long enough to be heap-allocated
		value = "a long string that is not SSO";
		REQUIRE(value->index() == 4);
		REQUIRE(value->get<CppString>().to_string(machine) == "a long string that is not SSO");

		// The guest replaces the string with a Vec3, freeing the string
		REQUIRE(int64_t(machine.vmcall<MAX_INSTRUCTIONS>("test_variant", value)) == 42);
		REQUIRE(value->index() == 3);
		REQUIRE((value->get<Vec3>() == Vec3 { 1.0f, 2.0f, 3.0f }));

		// Reading the whole variant on the host
		const auto host_value = value->to_variant(machine);
		REQUIRE(std::holds_alternative<Vec3>(host_value));
		REQUIRE((std::get<Vec3>(host_value) == Vec3 { 1.0f, 2.0f, 3.0f }));

		// Freeing a variant leaves it valueless
		value->free(machine);
		REQUIRE(value->valueless_by_exception());
		REQUIRE(value->index() == std::size_t(-1));
		REQUIRE_THROWS(value->to_variant(machine));
	}

	REQUIRE(machine.arena().allocation_counter()
		- machine.arena().deallocation_counter() == allocs_before);

	// A variant passed by value on the guest stack
	{
		CppValue value;
		value.set(machine, 0, Vec3 { 4.0f, 5.0f, 6.0f });
		REQUIRE(int64_t(machine.vmcall<MAX_INSTRUCTIONS>("test_variant_vec3", value)) == 42);
		// The guest modified its own copy on the stack, so the host still
		// sees the value that it passed in
		REQUIRE(value.index() == 3);
		value.free(machine);

		// A small string points back into the variant, so the variant is
		// told where on the stack it ends up (see Machine::setup_call)
		value.set(machine, 0, "SSO string");
		REQUIRE(value.get<CppString>().to_string(machine) == "SSO string");
		REQUIRE(int64_t(machine.vmcall<MAX_INSTRUCTIONS>("test_variant_sso", value)) == 42);
		value.free(machine);
	}

	REQUIRE(machine.arena().allocation_counter()
		- machine.arena().deallocation_counter() == allocs_before);

	// std::unordered_map<std::string, std::variant<...>>
	{
		ScopedCppMap<CppString, CppValue> map(machine);
		const auto self = map.address();
		map->insert_or_assign(machine, self, "flag", true);
		map->insert_or_assign(machine, self, "count", 42);
		map->insert_or_assign(machine, self, "ratio", 0.5);
		map->insert_or_assign(machine, self, "position", Vec3 { 1.0f, 2.0f, 3.0f });
		map->insert_or_assign(machine, self, "name", "a long name that is not SSO");
		REQUIRE(map->size() == 5);
		REQUIRE(map->at(machine, "count").get<int>() == 42);
		REQUIRE(map->at(machine, "name").get<CppString>().to_string(machine)
			== "a long name that is not SSO");

		// Overwriting a string alternative frees the old string
		map->insert_or_assign(machine, self, "name", "a temporary long value that is freed");
		map->insert_or_assign(machine, self, "name", "a long name that is not SSO");
		REQUIRE(map->size() == 5);

		// A host std::variant selects the alternative at run-time
		using HostValue = std::variant<bool, int, double, Vec3, std::string>;
		map->insert_or_assign(machine, self, "temporary", HostValue { 3.5 });
		REQUIRE(map->at(machine, "temporary").get<double>() == 3.5);
		map->insert_or_assign(machine, self, "temporary",
			HostValue { std::string("a long value from a host variant") });
		REQUIRE(map->at(machine, "temporary").get<CppString>().to_string(machine)
			== "a long value from a host variant");
		REQUIRE(map->erase(machine, self, "temporary"));
		REQUIRE(map->size() == 5);

		REQUIRE(int64_t(machine.vmcall<MAX_INSTRUCTIONS>("test_variant_map", map)) == 5);

		// The guest erased "flag", added "extra" and modified two values
		REQUIRE(map->size() == 5);
		REQUIRE(!map->contains(machine, "flag"));
		REQUIRE(map->at(machine, "count").get<int>() == 43);
		REQUIRE(map->at(machine, "name").get<CppString>().to_string(machine)
			== "another long name that is not SSO");
		REQUIRE((map->at(machine, "extra").get<Vec3>() == Vec3 { 7.0f, 8.0f, 9.0f }));

		// Visiting every value in the map
		std::size_t strings = 0, vec3s = 0, others = 0;
		map->for_each(machine, [&] (const CppString& key, CppValue& value) {
			REQUIRE(!key.to_view(machine).empty());
			value.visit([&] (auto& alt) {
				using T = std::decay_t<decltype(alt)>;
				if constexpr (std::is_same_v<T, CppString>)
					strings += !alt.to_view(machine).empty();
				else if constexpr (std::is_same_v<T, Vec3>)
					vec3s += 1;
				else
					others += 1;
			});
		});
		REQUIRE(strings == 1);
		REQUIRE(vec3s == 2);
		REQUIRE(others == 2);
	}

	REQUIRE(machine.arena().allocation_counter()
		- machine.arena().deallocation_counter() == allocs_before);

	// A map of variants that the guest builds, read back by the host
	{
		ScopedCppMap<CppString, CppValue> map(machine);
		REQUIRE(int64_t(machine.vmcall<MAX_INSTRUCTIONS>("build_variant_map", map)) == 64);
		REQUIRE(map->size() == 64);

		for (int i = 0; i < 64; i++) {
			CppValue* value = map->find(machine, "key" + std::to_string(i));
			REQUIRE(value != nullptr);
			switch (i % 4) {
			case 0:
				REQUIRE(value->get<int>() == i);
				break;
			case 1:
				REQUIRE(value->get<double>() == double(i));
				break;
			case 2:
				REQUIRE((value->get<Vec3>() == Vec3 { float(i), 0.0f, 0.0f }));
				break;
			case 3:
				REQUIRE(value->get<CppString>().to_string(machine)
					== "a long variant value " + std::to_string(i));
				break;
			}
		}
		REQUIRE(map->find(machine, "key64") == nullptr);
	}

	REQUIRE(machine.arena().allocation_counter()
		- machine.arena().deallocation_counter() == allocs_before);

	// Variants inside a std::vector, which relocates them when it grows
	{
		ScopedCppVector<CppValue> vec(machine);
		for (int i = 0; i < 16; i++) {
			CppValue value;
			// A long string is heap-allocated, so it does not need its own address
			value.set(machine, 0, "a long string value " + std::to_string(i));
			vec->push_back(machine, value);
			// Growing the vector relocates every variant in it
			vec->reserve(machine, 24 + i);
			for (int j = 0; j <= i; j++) {
				REQUIRE(vec->at(machine, j).get<CppString>().to_string(machine)
					== "a long string value " + std::to_string(j));
			}
		}
		REQUIRE(vec->size() == 16);
	}

	REQUIRE(machine.arena().allocation_counter()
		- machine.arena().deallocation_counter() == allocs_before);

	// A variant with alternatives that own guest memory of their own,
	// which is freed recursively
	{
		ScopedCppVariant<bool, int, double, CppString,
			CppVector<int>, CppMap<CppString, int>> value(machine);
		static_assert(sizeof(*value) == sizeof(CppMap<CppString, int>) + 8);

		// The only std::vector alternative is selected for a host vector
		value = std::vector<int> { 1, 2, 3, 4, 5 };
		REQUIRE(value->index() == 4);
		REQUIRE(value->get<CppVector<int>>().size() == 5);

		// The guest reads the vector, and replaces it with a map
		REQUIRE(int64_t(machine.vmcall<MAX_INSTRUCTIONS>("test_nested_variant", value)) == 15);
		REQUIRE(value->index() == 5);
		auto& map = value->get<CppMap<CppString, int>>();
		REQUIRE(map.size() == 2);
		REQUIRE(map.at(machine, "a") == 1);
		REQUIRE(map.at(machine, "b") == 2);

		// The only std::unordered_map alternative is selected for a host map
		value = std::unordered_map<std::string, int> { {"x", 1}, {"y", 2}, {"z", 3} };
		REQUIRE(value->index() == 5);
		REQUIRE(value->get<CppMap<CppString, int>>().size() == 3);
		REQUIRE(value->get<CppMap<CppString, int>>().at(machine, "z") == 3);
	}

	REQUIRE(machine.arena().allocation_counter()
		- machine.arena().deallocation_counter() == allocs_before);
}

TEST_CASE("VM calls with std::unordered_map", "[Native]")
{
	if (is_zig()) // We don't support libc++ std::string yet
		return;

	const auto binary = build_and_load(R"M(
	#include <string>
	#include <unordered_map>
	#include <cassert>

	void* operator new(size_t size) {
		return malloc(size);
	}
	void operator delete(void* ptr) {
		free(ptr);
	}

	// Verify that every element sits in the bucket that its hash says it
	// should be in, and that every element is reachable from the buckets.
	template <typename Map>
	static long check_buckets(Map& map) {
		size_t counted = 0;
		for (size_t b = 0; b < map.bucket_count(); b++) {
			for (auto it = map.begin(b); it != map.end(b); ++it) {
				if (map.bucket(it->first) != b)
					return -1;
				counted += 1;
			}
			if (map.bucket_size(b) != (size_t)std::distance(map.begin(b), map.end(b)))
				return -2;
		}
		if (counted != map.size())
			return -3;
		// The whole element list must be reachable from begin() as well
		if ((size_t)std::distance(map.begin(), map.end()) != map.size())
			return -4;
		return (long)map.size();
	}

	extern "C" __attribute__((used, retain))
	long test_smap(std::unordered_map<std::string, int>& map) {
		if (check_buckets(map) != 3)
			return -10;
		assert(map.size() == 3);
		assert(map.at("one") == 1);
		assert(map.at("two") == 2);
		assert(map.at("three and a long key that is not SSO") == 3);
		assert(map.count("four") == 0);
		assert(map.find("four") == map.end());

		long sum = 0;
		for (const auto& entry : map)
			sum += entry.second + entry.first.size();

		// Modify the map, which the host verifies afterwards
		map["four"] = 4;
		map.erase("one");
		assert(map.size() == 3);
		if (check_buckets(map) != 3)
			return -11;
		return sum;
	}

	extern "C" __attribute__((used, retain))
	long test_ssmap(std::unordered_map<std::string, std::string>& map) {
		if (check_buckets(map) != 2)
			return -10;
		assert(map.at("hello") == "world");
		assert(map.at("a long key that is not SSO") == "a long value that is not SSO");
		map["extra"] = "a long value that will be allocated";
		return check_buckets(map);
	}

	extern "C" __attribute__((used, retain))
	long test_imap(std::unordered_map<long, long>& map) {
		const long buckets = check_buckets(map);
		if (buckets != 100)
			return -10;
		long sum = 0;
		for (long i = 0; i < 100; i++) {
			auto it = map.find(i);
			if (it == map.end() || it->second != i * 10)
				return -11;
			sum += it->second;
		}
		// Erase every third element, and add one new element
		for (long i = 0; i < 100; i += 3)
			map.erase(i);
		map[1000] = 10000;
		if (check_buckets(map) != (long)map.size())
			return -12;
		return sum;
	}

	// Insert many elements into a map created by the host, which forces
	// the guest to rehash a bucket array that the host allocated.
	extern "C" __attribute__((used, retain))
	long test_grow(std::unordered_map<std::string, int>& map) {
		for (int i = 0; i < 200; i++)
			map[std::to_string(i)] = i;
		for (int i = 0; i < 200; i++) {
			if (map.at(std::to_string(i)) != i)
				return -1;
		}
		return check_buckets(map);
	}

	// A map that is built entirely by the guest, and read by the host
	extern "C" __attribute__((used, retain))
	long build_map(std::unordered_map<std::string, std::string>& map) {
		for (int i = 0; i < 64; i++)
			map.emplace("key" + std::to_string(i), "value" + std::to_string(i * 3));
		return check_buckets(map);
	}

	int main() {
		return 666;
	})M", "-O2 -static -x c " + cwd + "/include/native_libc.h -x c++ ", true);

	riscv::Machine<RISCV64> machine { binary };
	// The maps in this test need a larger heap than the default
	setup_native_system_calls(machine, 4UL << 20);
	machine.setup_linux_syscalls();
	machine.setup_linux(
		{"vmcall"},
		{"LC_TYPE=C", "LC_ALL=C", "USER=root"});

	machine.simulate(MAX_INSTRUCTIONS);
	REQUIRE(machine.return_value<int>() == 666);

	const unsigned allocs_before = machine.arena().allocation_counter()
		- machine.arena().deallocation_counter();

	// std::unordered_map<std::string, int>
	for (int i = 0; i < 10; i++) {
		ScopedCppMap<CppString, int> map(machine);
		REQUIRE(map->empty());
		REQUIRE(map->bucket_count() == 1);

		map->insert_or_assign(machine, map.address(), "one", 1);
		map->insert_or_assign(machine, map.address(), std::string("two"), 2);
		map->insert_or_assign(machine, map.address(), "three and a long key that is not SSO", 3);
		REQUIRE(map->size() == 3);
		REQUIRE(*map->find(machine, "one") == 1);
		REQUIRE(map->at(machine, "two") == 2);
		REQUIRE(map->contains(machine, "three and a long key that is not SSO"));
		REQUIRE(!map->contains(machine, "four"));
		REQUIRE(map->find(machine, "four") == nullptr);

		// Overwriting an existing key does not add an element
		map->insert_or_assign(machine, map.address(), "two", 22);
		REQUIRE(map->size() == 3);
		REQUIRE(map->at(machine, "two") == 22);
		map->insert_or_assign(machine, map.address(), "two", 2);

		// try_emplace() keeps the value of an existing key
		map->try_emplace(machine, map.address(), "two", 222);
		REQUIRE(map->size() == 3);
		REQUIRE(map->at(machine, "two") == 2);
		map->try_emplace(machine, map.address(), "temporary", 5);
		REQUIRE(map->size() == 4);
		REQUIRE(map->erase(machine, map.address(), "temporary"));
		REQUIRE(map->size() == 3);
		REQUIRE(map->max_load_factor() == 1.0f);

		const int64_t sum = machine.vmcall<MAX_INSTRUCTIONS>("test_smap", map);
		// (1 + 3) + (2 + 3) + (3 + 36)
		REQUIRE(sum == 4 + 5 + 39);

		// The guest added "four" and erased "one"
		REQUIRE(map->size() == 3);
		REQUIRE(!map->contains(machine, "one"));
		REQUIRE(map->at(machine, "four") == 4);

		auto host_map = map->to_map(machine);
		REQUIRE(host_map.size() == 3);
		REQUIRE(host_map.at("two") == 2);
		REQUIRE(host_map.at("three and a long key that is not SSO") == 3);
		REQUIRE(host_map.at("four") == 4);
		REQUIRE(host_map.count("one") == 0);
	}

	REQUIRE(machine.arena().allocation_counter()
		- machine.arena().deallocation_counter() == allocs_before);

	// std::unordered_map<std::string, std::string>
	{
		ScopedCppMap<CppString, CppString> map(machine,
			std::unordered_map<std::string, std::string> {
				{"hello", "world"},
				{"a long key that is not SSO", "a long value that is not SSO"}
			});
		REQUIRE(map->size() == 2);
		REQUIRE(map->at(machine, "hello").to_string(machine) == "world");

		REQUIRE(int64_t(machine.vmcall<MAX_INSTRUCTIONS>("test_ssmap", map)) == 3);
		REQUIRE(map->size() == 3);
		REQUIRE(map->at(machine, "extra").to_string(machine)
			== "a long value that will be allocated");

		const auto host_map = map->to_map(machine);
		REQUIRE(host_map.size() == 3);
		REQUIRE(host_map.at("a long key that is not SSO") == "a long value that is not SSO");

		// Assigning a new host map frees the old keys and values
		map = std::unordered_map<std::string, std::string> { {"only", "one"} };
		REQUIRE(map->size() == 1);
		REQUIRE(map->at(machine, "only").to_string(machine) == "one");
	}

	REQUIRE(machine.arena().allocation_counter()
		- machine.arena().deallocation_counter() == allocs_before);

	// std::unordered_map<long, long>, which does not store hash codes
	{
		ScopedCppMap<long, long> map(machine);
		std::unordered_map<long, long> host_map;
		// The bucket growth must match libstdc++ exactly, or the guest will
		// compute other bucket indices than we do
		for (long i = 0; i < 300; i++) {
			map->insert_or_assign(machine, map.address(), i, i * 10);
			host_map.emplace(i, i * 10);
			REQUIRE(map->size() == host_map.size());
			REQUIRE(map->bucket_count() == host_map.bucket_count());
		}
		map->reserve(machine, map.address(), 1000);
		host_map.reserve(1000);
		REQUIRE(map->bucket_count() == host_map.bucket_count());
		map->rehash(machine, map.address(), 4096);
		host_map.rehash(4096);
		REQUIRE(map->bucket_count() == host_map.bucket_count());
		REQUIRE(map->to_map(machine) == host_map);

		// Erasing elements host-side
		for (long i = 0; i < 300; i++) {
			if (i % 2 == 0) {
				REQUIRE(map->erase(machine, map.address(), i));
				REQUIRE(!map->erase(machine, map.address(), i));
				host_map.erase(i);
			}
		}
		REQUIRE(map->size() == 150);
		REQUIRE(map->to_map(machine) == host_map);

		map->clear(machine);
		REQUIRE(map->empty());
		REQUIRE(map->to_map(machine).empty());

		for (long i = 0; i < 100; i++)
			map->insert_or_assign(machine, map.address(), i, i * 10);
		// 0 + 10 + ... + 990
		REQUIRE(int64_t(machine.vmcall<MAX_INSTRUCTIONS>("test_imap", map)) == 49500);
		// The guest erased 34 elements and added one
		REQUIRE(map->size() == 100 - 34 + 1);
		REQUIRE(map->at(machine, 1000) == 10000);
		REQUIRE(!map->contains(machine, 0));
		REQUIRE(!map->contains(machine, 99));
		REQUIRE(map->at(machine, 1) == 10);
	}

	REQUIRE(machine.arena().allocation_counter()
		- machine.arena().deallocation_counter() == allocs_before);

	// The guest inserts 200 elements into a host-created map
	{
		ScopedCppMap<CppString, int> map(machine);
		for (int i = 0; i < 50; i++)
			map->insert_or_assign(machine, map.address(), std::to_string(i), i);
		REQUIRE(map->size() == 50);

		REQUIRE(int64_t(machine.vmcall<MAX_INSTRUCTIONS>("test_grow", map)) == 200);
		REQUIRE(map->size() == 200);

		const auto host_map = map->to_map(machine);
		REQUIRE(host_map.size() == 200);
		for (int i = 0; i < 200; i++)
			REQUIRE(host_map.at(std::to_string(i)) == i);
	}

	// Nested containers: the maps point back into themselves, and they must
	// survive being moved around by the vector
	{
		ScopedCppVector<CppMap<CppString, int>> vec(machine);
		for (int i = 0; i < 8; i++) {
			// push_back() tells the map where in the vector it ended up
			vec->push_back(machine, CppMap<CppString, int>{});
			const auto address = vec->address_at(i);
			vec->at(machine, i).insert_or_assign(machine, address, "index", i);
			vec->at(machine, i).insert_or_assign(machine, address, "double", i * 2);
			// Growing the vector relocates every map in it
			vec->reserve(machine, 16 + i);
			for (int j = 0; j <= i; j++) {
				auto& moved = vec->at(machine, j);
				REQUIRE(moved.size() == 2);
				REQUIRE(moved.at(machine, "index") == j);
				REQUIRE(moved.at(machine, "double") == j * 2);
			}
		}
		REQUIRE(vec->size() == 8);
	}

	REQUIRE(machine.arena().allocation_counter()
		- machine.arena().deallocation_counter() == allocs_before);

	// A map inside a map, freed recursively
	{
		ScopedCppMap<CppString, CppMap<CppString, int>> map(machine);
		map->insert_or_assign(machine, map.address(), "inner",
			std::unordered_map<std::string, int> { {"x", 1}, {"y", 2} });
		auto& inner = map->at(machine, "inner");
		REQUIRE(inner.size() == 2);
		REQUIRE(inner.at(machine, "x") == 1);
		REQUIRE(inner.at(machine, "y") == 2);
	}

	REQUIRE(machine.arena().allocation_counter()
		- machine.arena().deallocation_counter() == allocs_before);

	// A map that the guest builds from scratch, read back by the host
	{
		ScopedCppMap<CppString, CppString> map(machine);
		REQUIRE(int64_t(machine.vmcall<MAX_INSTRUCTIONS>("build_map", map)) == 64);
		REQUIRE(map->size() == 64);

		// Both the iteration and the bucket lookups must work on a map
		// whose nodes and buckets were allocated by the guest
		std::size_t visited = 0;
		map->for_each(machine, [&] (const CppString& key, CppString& value) {
			REQUIRE(key.to_view(machine).substr(0, 3) == "key");
			REQUIRE(value.to_view(machine).substr(0, 5) == "value");
			visited += 1;
		});
		REQUIRE(visited == 64);

		for (int i = 0; i < 64; i++) {
			const auto key = "key" + std::to_string(i);
			CppString* value = map->find(machine, key);
			REQUIRE(value != nullptr);
			REQUIRE(value->to_string(machine) == "value" + std::to_string(i * 3));
		}
		REQUIRE(!map->contains(machine, "key64"));
	}

	REQUIRE(machine.arena().allocation_counter()
		- machine.arena().deallocation_counter() == allocs_before);
}

TEST_CASE("Scoped arena objects handle corrupted guest containers", "[Native]")
{
	if (is_zig()) // Requires the libstdc++ container layouts.
		return;

	const auto binary = build_and_load(R"M(
	#include <string>
	#include <vector>
	#include <unordered_map>
	#include <cstdlib>

	extern "C" __attribute__((used, retain))
	void corrupt_vector(std::vector<std::string>& vec) {
		((unsigned long*)&vec)[0] = 0x10; // begin
	}
	extern "C" __attribute__((used, retain))
	void corrupt_vector_capacity(std::vector<int>& vec) {
		((unsigned long*)&vec)[2] = ((unsigned long*)&vec)[0]; // Set the capacity to zero.
	}
	extern "C" __attribute__((used, retain))
	void corrupt_vector_end(std::vector<unsigned char>& vec) {
		((unsigned long*)&vec)[1] = ((unsigned long*)&vec)[0] - 16; // Set end to 16 bytes before begin.
	}
	extern "C" __attribute__((used, retain))
	void corrupt_map(std::unordered_map<std::string, int>& map) {
		((unsigned long*)&map)[3] = 0; // _M_element_count
	}
	extern "C" __attribute__((used, retain))
	void free_object(void* object) {
		free(object);
	}
	extern "C" __attribute__((used, retain))
	void corrupt_vector_and_fault(std::vector<std::string>& vec) {
		corrupt_vector(vec);
		*(volatile int*)0x10 = 0;
	}

	int main() {
		return 666;
	})M", "-O2 -static -x c " + cwd + "/include/native_libc.h -x c++ ", true);

	riscv::Machine<RISCV64> machine { binary };
	setup_native_system_calls(machine, 1UL << 20);
	machine.setup_linux_syscalls();
	machine.setup_linux(
		{"vmcall"},
		{"LC_TYPE=C", "LC_ALL=C", "USER=root"});

	machine.simulate(MAX_INSTRUCTIONS);
	REQUIRE(machine.return_value<int>() == 666);

	const std::vector<std::string> strings {
		"a string that is too long to be inline", "another string that is not inline" };

	{
		ScopedCppVector<CppString> vec(machine, strings);
		machine.vmcall("corrupt_vector", vec);
		REQUIRE_THROWS(vec->free(machine));
	}
	{
		// Reject growth if the new buffer cannot hold all 2048 elements.
		ScopedCppVector<int> vec(machine, std::vector<int>(2048, 1234));
		machine.vmcall("corrupt_vector_capacity", vec);
		REQUIRE(vec->size() == 2048);
		REQUIRE(vec->capacity() == 0);
		const auto data = vec->data();
		REQUIRE_THROWS_WITH(vec->push_back(machine, 1),
			Catch::Matchers::ContainsSubstring("Requested capacity is smaller than the guest std::vector size"));
		REQUIRE_THROWS_WITH(vec->reserve(machine, 2047),
			Catch::Matchers::ContainsSubstring("Requested capacity is smaller than the guest std::vector size"));
		// Both calls leave the data pointer and size unchanged.
		REQUIRE(vec->data() == data);
		REQUIRE(vec->size() == 2048);
		// Reserving space for all elements preserves their values.
		vec->reserve(machine, 2049);
		REQUIRE(vec->to_vector(machine) == std::vector<int>(2048, 1234));
	}
	{
		// If the size wraps, append could write before the start of the buffer.
		ScopedCppVector<uint8_t> vec(machine, std::vector<uint8_t>(64, 1));
		const auto end = vec->ptr_end;
		const std::vector<uint8_t> more(32, 2);
		machine.vmcall("corrupt_vector_end", vec);
		REQUIRE(vec->size() == size_t(0) - 16);
		REQUIRE_THROWS_WITH(vec->append(machine, more.data(), more.size()),
			Catch::Matchers::ContainsSubstring("would overflow the guest std::vector size"));
		// Leave room for the first append. The second requires a larger buffer.
		vec->ptr_end = end - 32;
		vec->append(machine, more.data(), more.size());
		vec->append(machine, more.data(), more.size());
		std::vector<uint8_t> expected(32, 1);
		expected.resize(96, 2);
		REQUIRE(vec->to_vector(machine) == expected);
	}
	{
		// Place the vector header inside the buffer. Overwriting the end pointer
		// during append must not change the remaining write offsets.
		using Vec = CppVector<uint8_t>;
		const auto buffer = machine.arena().malloc(256);
		machine.memory.memset(buffer, 0, 256);
		auto* vec = machine.memory.memarray<Vec>(buffer + 8, 1);
		vec->ptr_begin = buffer;
		vec->ptr_end = buffer;
		vec->ptr_capacity = buffer + 256;
		// Overwrite the end pointer so the vector reports a size of 128 bytes.
		uint64_t words[8] {0, buffer, buffer + 128, buffer + 256, 5, 6, 7, 8};
		vec->append(machine, (const uint8_t*)words, sizeof(words));
		for (size_t i = 3; i < 8; i++)
			REQUIRE(machine.memory.read<uint64_t>(buffer + i * 8) == words[i]);
		REQUIRE(vec->size() == sizeof(words));
		machine.arena().free(buffer);
	}
	{
		// The string length and inline data overwrite the vector's begin and end
		// pointers. Relocation must use the original insertion index.
		using Vec = CppVector<CppString>;
		const auto buffer = machine.arena().malloc(256);
		machine.memory.memset(buffer, 0, 256);
		auto* vec = machine.memory.memarray<Vec>(buffer + 8, 1);
		auto push = [&] (auto&& push_value) {
			vec->ptr_begin = buffer;
			vec->ptr_end = buffer;
			vec->ptr_capacity = buffer + 256;
			push_value();
			// Check that the bytes after the first string remain zero.
			for (size_t i = sizeof(CppString); i < 256; i += 8)
				REQUIRE(machine.memory.read<uint64_t>(buffer + i) == 0);
		};
		const uint64_t end = 8 + 2 * sizeof(CppString);
		const CppString str(machine, 0, std::string_view((const char*)&end, sizeof(end)));
		push([&] { vec->push_back(machine, str); });
		push([&] { vec->push_back(machine, CppString(str)); });
		machine.arena().free(buffer);
	}
	{
		// Adding one to SIZE_MAX would wrap the size to zero.
		ScopedCppVector<uint8_t> vec(machine, std::vector<uint8_t>(64, 1));
		const auto end = vec->ptr_end;
		vec->ptr_end = vec->ptr_begin - 1;
		vec->ptr_capacity = vec->ptr_begin - 1;
		const uint8_t value = 2;
		REQUIRE_THROWS_WITH(vec->push_back(machine, value),
			Catch::Matchers::ContainsSubstring("would overflow the guest std::vector size"));
		vec->ptr_end = end;
		vec->ptr_capacity = end;
	}
	{
		ScopedCppMap<CppString, int> map(machine);
		for (int i = 0; i < 8; i++)
			map->insert_or_assign(machine, map.address(), "key that is not SSO " + std::to_string(i), i);
		machine.vmcall("corrupt_map", map);
		REQUIRE_THROWS(map->clear(machine));
	}
	{
		ScopedCppString str(machine, "a string that is too long to be inline");
		machine.vmcall("free_object", str.address());
	}
	// Exercise cleanup during exception unwinding.
	REQUIRE_THROWS([&] {
		ScopedCppVector<CppString> vec(machine, strings);
		machine.vmcall("corrupt_vector_and_fault", vec);
	}());
	{
		ScopedCppString a(machine, "a string that is too long to be inline");
		ScopedCppString b(machine, "short");
		const auto addr = a.address();
		b = std::move(a);
		REQUIRE(b.address() == addr);
		REQUIRE(a.address() == 0);
		REQUIRE(b->to_string(machine) == "a string that is too long to be inline");
	}

	ScopedCppVector<CppString> vec(machine, strings);
	REQUIRE(vec->to_string_vector(machine) == strings);
}

TEST_CASE("GuestStdVector::reserve frees an empty vector's old buffer", "[Native]")
{
	riscv::Machine<RISCV64> machine { std::string_view{} };
	// Reserve the first page so the heap starts above the null address.
	machine.memory.mmap_allocate(4096);
	setup_native_system_calls(machine, 1UL << 20);

	const auto bytes_used = machine.arena().bytes_used();
	{
		CppVector<int> vec;
		// Grow the buffer before inserting any elements.
		vec.reserve(machine, 16);
		vec.reserve(machine, 64);
		// Grow the buffer again after clear() resets the size.
		vec.push_back(machine, 1);
		vec.clear(machine);
		REQUIRE(vec.capacity() == 64);
		vec.reserve(machine, 256);
		vec.push_back(machine, 2);
		REQUIRE(vec.to_vector(machine) == std::vector<int>{ 2 });
		vec.free(machine);
	}
	REQUIRE(machine.arena().bytes_used() == bytes_used);
}

TEST_CASE("Unordered map system call", "[Native]")
{
	if (is_zig()) // We don't support libc++ std::string yet
		return;

	const auto binary = build_and_load(R"M(
	#include <string>
	#include <unordered_map>
	#include <cassert>
	#define STRINGIFY_HELPER(x) #x
	#define STRINGIFY(x) STRINGIFY_HELPER(x)

	#define GENERATE_SYSCALL_WRAPPER(name, number) \
		__asm__(".global " #name "\n" #name ":\n  li a7, " STRINGIFY(number) "\n  ecall\n  ret\n");
	GENERATE_SYSCALL_WRAPPER(sys_map, 1);
	extern "C" int sys_map(std::unordered_map<std::string, std::string>&);

	void* operator new(size_t size) {
		return malloc(size);
	}
	void operator delete(void* ptr) {
		free(ptr);
	}

	int main() {
		// A map created by the guest, filled in by the host
		std::unordered_map<std::string, std::string> map;
		int ret = sys_map(map);
		assert(ret == 0);
		assert(map.size() == 5);
		assert(map.at("one") == "1");
		assert(map.at("two") == "2");
		assert(map.at("three") == "3");
		assert(map.at("four") == "4");
		assert(map.at("a long key that is not SSO") == "a long value that is not SSO");
		assert(map.find("five") == map.end());

		// Every element must be in the right bucket
		size_t counted = 0;
		for (size_t b = 0; b < map.bucket_count(); b++) {
			for (auto it = map.begin(b); it != map.end(b); ++it) {
				assert(map.bucket(it->first) == b);
				counted += 1;
			}
		}
		assert(counted == map.size());

		// The guest must be able to keep using the map afterwards
		map["five"] = "5";
		map.erase("one");
		assert(map.size() == 5);
		assert(map.at("five") == "5");
		assert(map.find("one") == map.end());

		std::string combined;
		for (const auto& entry : map)
			combined += entry.first + "=" + entry.second + " ";
		assert(combined.size() > 0);

		// Erase everything, so that the destructor has nothing left to do
		map.clear();
		assert(map.empty());
		printf("Unordered map works!\n");
		fflush(stdout);
		return 666;
	})M", "-O2 -static -x c " + cwd + "/include/native_libc.h -x c++ ", true);

	riscv::Machine<RISCV64> machine { binary };
	setup_native_system_calls(machine);
	machine.setup_linux_syscalls();
	machine.setup_linux(
		{"vmcall"},
		{"LC_TYPE=C", "LC_ALL=C", "USER=root"});
	machine.install_syscall_handler(1,
	[] (riscv::Machine<RISCV64>& machine) {
		// The address of the guests own std::unordered_map
		const auto self = machine.sysarg<address_type<RISCV64>>(0);
		auto& map = *machine.memory.memarray<CppMap<CppString, CppString>>(self, 1);
		REQUIRE(map.empty());

		map.assign(machine, self, std::unordered_map<std::string, std::string> {
			{"one", "1"}, {"two", "2"}, {"three", "3"}, {"four", "4"},
			{"a long key that is not SSO", "a long value that is not SSO"}
		});
		REQUIRE(map.size() == 5);
		REQUIRE(map.at(machine, "two").to_string(machine) == "2");
		machine.set_result(0);
	});

	bool output_ok = false;
	machine.set_userdata(&output_ok);
	machine.set_printer([] (const auto& m, const char* data, size_t size) {
		std::string text{data, data + size};
		bool* ok = m.template get_userdata<bool> ();
		*ok = *ok || text.find("Unordered map works!") != std::string::npos;
	});

	machine.simulate(MAX_INSTRUCTIONS);
	REQUIRE(machine.return_value<int>() == 666);
	REQUIRE(output_ok);
}

TEST_CASE("Vector of strings system call", "[Native]")
{
	if (is_zig()) // We don't support libc++ std::string yet
		return;

	const auto binary = build_and_load(R"M(
	#include <string>
	#include <vector>
	#include <cassert>
	#define STRINGIFY_HELPER(x) #x
	#define STRINGIFY(x) STRINGIFY_HELPER(x)

	#define GENERATE_SYSCALL_WRAPPER(name, number) \
		__asm__(".global " #name "\n" #name ":\n  li a7, " STRINGIFY(number) "\n  ecall\n  ret\n");
	GENERATE_SYSCALL_WRAPPER(sys_vector, 1);
	extern "C" int sys_vector(const std::vector<std::string>&);

	int main() {
		std::vector<std::string> vec;
		int ret = sys_vector(vec);
		assert(ret == 0);
		assert(vec.size() == 5);
		assert(vec[0] == "Syscall");
		assert(vec[1] == "vector");
		assert(vec[2] == "of");
		assert(vec[3] == "strings");
		assert(vec[4] == "works!");

		std::string combined;
		for (const auto& s : vec) {
			combined += s + " ";
		}
		printf("Combined string: %s\n", combined.c_str());
		fflush(stdout);
		return 666;
	})M", "-O2 -static -x c " + cwd + "/include/native_libc.h -x c++ ", true);

	riscv::Machine<RISCV64> machine { binary };
	setup_native_system_calls(machine);
	machine.setup_linux_syscalls();
	machine.setup_linux(
		{"vmcall"},
		{"LC_TYPE=C", "LC_ALL=C", "USER=root"});
	machine.install_syscall_handler(1,
	[] (riscv::Machine<RISCV64>& machine) {
		// Syscall to test std::vector<std::string>
		auto [vec] = machine.sysargs<CppVector<CppString>*>();
		vec->assign(machine,
			std::vector<std::string>{ "Syscall", "vector", "of", "strings", "works!" });
		machine.set_result(0);
	});

	machine.set_printer([] (const auto&, const char* data, size_t size) {
		std::string text{data, data + size};
		printf("%s", text.c_str());
		fflush(stdout);
		REQUIRE(text == "Combined string: Syscall vector of strings works! \n");
	});

	machine.simulate(MAX_INSTRUCTIONS);
	REQUIRE(machine.return_value<int>() == 666);
}

// A map with a custom hash function: libstdc++ only stores the hash code of a
// key in its node when the hash function is one it considers slow, so a map
// that hashes with anything else has a different node layout (see the
// CacheHashCode argument of GuestStdUnorderedMap).
template <typename K, typename V>
using CppFastHashMap = GuestStdUnorderedMap<RISCV64, K, V, false>;
template <typename K, typename V>
using ScopedCppFastHashMap = ScopedArenaObject<RISCV64, CppFastHashMap<K, V>>;

static_assert(sizeof(CppMap<CppString, int>::node_type) == 56, "Cached hash code");
static_assert(sizeof(CppFastHashMap<CppString, int>::node_type) == 48, "No cached hash code");

TEST_CASE("VM calls with a custom hash function", "[Native]")
{
	if (is_zig()) // We don't support libc++ std::string yet
		return;

	const auto binary = build_and_load(R"M(
	#include <string>
	#include <string_view>
	#include <unordered_map>
	#include <variant>
	#include <cassert>

	void* operator new(size_t size) {
		return malloc(size);
	}
	void operator delete(void* ptr) {
		free(ptr);
	}

	// A transparent hash function, which allows looking up a std::string key
	// with a std::string_view. libstdc++ considers every hash function fast
	// except the ones it marks as slow itself, so this map does not store the
	// hash code of its keys in its nodes.
	struct string_hash {
		using is_transparent = void;
		size_t operator()(std::string_view str) const noexcept {
			return std::hash<std::string_view>{}(str);
		}
	};
	static_assert(!std::__cache_default<std::string, string_hash>::value,
		"A custom hash function does not cache hash codes");
	static_assert(std::__cache_default<std::string, std::hash<std::string>>::value,
		"std::hash<std::string> caches hash codes");

	struct Vec3 { float x, y, z; };
	using Value = std::variant<bool, int, double, Vec3, std::string>;
	using FastMap = std::unordered_map<std::string, int, string_hash, std::equal_to<>>;
	using AttrMap = std::unordered_map<std::string, Value, string_hash, std::equal_to<>>;

	template <typename Map>
	static long check_buckets(Map& map) {
		size_t counted = 0;
		for (size_t b = 0; b < map.bucket_count(); b++) {
			for (auto it = map.begin(b); it != map.end(b); ++it) {
				if (map.bucket(it->first) != b)
					return -1;
				counted += 1;
			}
		}
		if (counted != map.size())
			return -3;
		if ((size_t)std::distance(map.begin(), map.end()) != map.size())
			return -4;
		return (long)map.size();
	}

	extern "C" __attribute__((used, retain))
	long test_fastmap(FastMap& map) {
		if (check_buckets(map) != 3)
			return -10;
		assert(map.at("one") == 1);
		assert(map.at("two") == 2);
		assert(map.at("a long key that is not SSO") == 3);
		assert(map.find("nope") == map.end());
		// Heterogeneous lookup, which is the reason for the custom hash function
		assert(map.find(std::string_view("two"))->second == 2);

		map["four"] = 4;
		map.erase("one");
		return check_buckets(map);
	}

	// A std::unordered_map<std::string, std::variant<...>> with a custom hash
	extern "C" __attribute__((used, retain))
	long test_attrs(AttrMap& map) {
		if (check_buckets(map) != 4)
			return -10;
		assert(std::get<bool>(map.at("flag")) == true);
		assert(std::get<int>(map.at("count")) == 42);
		assert(std::get<Vec3>(map.at("position")).y == 2.0f);
		assert(std::get<std::string>(map.at("name")) == "a long name that is not SSO");
		// Heterogeneous lookup, which is the reason for the custom hash function
		assert(std::get<std::string>(map.find(std::string_view("name"))->second).size() == 27);

		map["added"] = 3.5;
		map.erase("flag");
		return check_buckets(map);
	}

	// A map that is filled in entirely by the guest, and read by the host
	extern "C" __attribute__((used, retain))
	long build_fastmap(FastMap& map) {
		for (int i = 0; i < 64; i++)
			map.emplace("key" + std::to_string(i), i);
		return check_buckets(map);
	}

	int main() {
		return 666;
	})M", // Heterogeneous lookup in unordered containers needs C++20
		"-std=c++20 -O2 -static -x c " + cwd + "/include/native_libc.h -x c++ ", true);

	riscv::Machine<RISCV64> machine { binary };
	setup_native_system_calls(machine, 4UL << 20);
	machine.setup_linux_syscalls();
	machine.setup_linux(
		{"vmcall"},
		{"LC_TYPE=C", "LC_ALL=C", "USER=root"});

	machine.simulate(MAX_INSTRUCTIONS);
	REQUIRE(machine.return_value<int>() == 666);

	const unsigned allocs_before = machine.arena().allocation_counter()
		- machine.arena().deallocation_counter();

	// std::unordered_map<std::string, int, string_hash, std::equal_to<>>
	{
		ScopedCppFastHashMap<CppString, int> map(machine);
		map->insert_or_assign(machine, map.address(), "one", 1);
		map->insert_or_assign(machine, map.address(), "two", 2);
		map->insert_or_assign(machine, map.address(), "a long key that is not SSO", 3);
		REQUIRE(map->size() == 3);
		REQUIRE(map->at(machine, "two") == 2);

		REQUIRE(int64_t(machine.vmcall<MAX_INSTRUCTIONS>("test_fastmap", map)) == 3);
		// The guest added "four" and erased "one"
		REQUIRE(map->size() == 3);
		REQUIRE(map->at(machine, "four") == 4);
		REQUIRE(!map->contains(machine, "one"));
		REQUIRE(map->at(machine, "a long key that is not SSO") == 3);
	}

	REQUIRE(machine.arena().allocation_counter()
		- machine.arena().deallocation_counter() == allocs_before);

	// std::unordered_map<std::string, std::variant<...>, string_hash, ...>
	{
		ScopedCppFastHashMap<CppString, CppValue> map(machine);
		const auto self = map.address();
		map->insert_or_assign(machine, self, "flag", true);
		map->insert_or_assign(machine, self, "count", 42);
		map->insert_or_assign(machine, self, "position", Vec3{1, 2, 3});
		map->insert_or_assign(machine, self, "name", "a long name that is not SSO");
		REQUIRE(map->size() == 4);
		REQUIRE(map->at(machine, "count").get<int>() == 42);

		REQUIRE(int64_t(machine.vmcall<MAX_INSTRUCTIONS>("test_attrs", map)) == 4);
		// The guest added "added" and erased "flag"
		REQUIRE(map->size() == 4);
		REQUIRE(map->at(machine, "added").get<double>() == 3.5);
		REQUIRE(!map->contains(machine, "flag"));
		REQUIRE(map->at(machine, "name").get<CppString>().to_string(machine)
			== "a long name that is not SSO");

		map->free(machine);
		map->move(machine, self);
	}

	REQUIRE(machine.arena().allocation_counter()
		- machine.arena().deallocation_counter() == allocs_before);

	// The bucket growth must match libstdc++ exactly, and it does not depend
	// on the hash function
	{
		ScopedCppFastHashMap<CppString, int> map(machine);
		std::unordered_map<std::string, int> host_map;
		for (int i = 0; i < 200; i++) {
			map->insert_or_assign(machine, map.address(), std::to_string(i), i);
			host_map.emplace(std::to_string(i), i);
			REQUIRE(map->bucket_count() == host_map.bucket_count());
		}
		REQUIRE(map->to_map(machine) == host_map);
	}

	// A map the guest fills in, read by the host
	{
		ScopedCppFastHashMap<CppString, int> map(machine);
		REQUIRE(int64_t(machine.vmcall<MAX_INSTRUCTIONS>("build_fastmap", map)) == 64);
		REQUIRE(map->size() == 64);
		const auto host_map = map->to_map(machine);
		for (int i = 0; i < 64; i++)
			REQUIRE(host_map.at("key" + std::to_string(i)) == i);
	}

	REQUIRE(machine.arena().allocation_counter()
		- machine.arena().deallocation_counter() == allocs_before);
}
