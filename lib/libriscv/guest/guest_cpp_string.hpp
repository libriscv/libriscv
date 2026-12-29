#pragma once
#include "guest_arena_object.hpp"
#include "guest_cpp_common.hpp"
#include <string>
#include <string_view>

namespace riscv {

// View into libstdc++'s std::string
template <int W>
struct alignas(guest_word_align<W>) GuestLibstdcppString {
	using gaddr_t = riscv::address_type<W>;
	using machine_t = riscv::Machine<W>;
	static constexpr std::size_t SSO = 15;

	gaddr_t ptr;
	gaddr_t size;
	union {
		char data[SSO + 1];
		gaddr_t capacity;
	};

	constexpr GuestLibstdcppString() noexcept : ptr(0), size(0), capacity(0) {}
	GuestLibstdcppString(machine_t& machine, std::string_view str = "")
		: ptr(0), size(0), capacity(0)
	{
		this->set_string(machine, 0, str);
	}
	GuestLibstdcppString(machine_t& machine, gaddr_t self, std::string_view str = "")
		: ptr(0), size(0), capacity(0)
	{
		this->set_string(machine, self, str);
	}

	bool empty() const noexcept { return size == 0; }

	/// libstdc++ can retain heap storage after shrinking below the SSO limit.
	/// Host-created strings without a guest address use a null ptr for inline
	/// storage. Check the SSO limit because guests can also supply a null ptr.
	std::string_view to_view(const machine_t& machine, std::size_t max_len = 16UL << 20) const
	{
		if (this->size > max_len)
			throw std::runtime_error("Guest std::string too large (size > 16MB)");
		if (this->size == 0)
			return std::string_view();
		if (this->ptr == 0) {
			if (this->size > SSO)
				throw std::runtime_error("Guest std::string with a null data pointer exceeds the SSO limit");
			return std::string_view(data, size);
		}
		return machine.memory.memview(ptr, size);
	}

	std::string to_string(const machine_t& machine, std::size_t max_len = 16UL << 20) const
	{
		const auto view = this->to_view(machine, max_len);
		return std::string(view.data(), view.size());
	}

	void set_string(machine_t& machine, gaddr_t self, const void* str, std::size_t len, bool use_memarray = true)
	{
		this->free(machine);

		if (len <= SSO)
		{
			// Leave ptr null when there is no guest address yet, instead of pointing
			// it into the guest's null page, so that to_view() can tell an unplaced
			// host-side string apart. move() fills it in once there is an address.
			this->ptr = (self != 0) ? self + offsetof(GuestLibstdcppString, data) : 0;
			this->size = len;
			std::memcpy(this->data, str, len);
			this->data[len] = '\0';
		}
		else
		{
			this->ptr = machine.arena().malloc(len+1);
			this->size = len;
			this->capacity = len;
			if (use_memarray)
			{
				char* dst = machine.memory.template memarray<char>(this->ptr, len + 1);
				std::memcpy(dst, str, len);
				dst[len] = '\0';
			}
			else
			{
				machine.memory.memcpy(this->ptr, str, len);
				machine.memory.template write<uint8_t>(this->ptr + len, 0);
			}
		}
	}
	void set_string(machine_t& machine, gaddr_t self, std::string_view str)
	{
		this->set_string(machine, self, str.data(), str.size());
	}

	/// @note Only for strings built by set_string(), which never over-allocates.
	/// A guest string shrunk below SSO is still on the heap, and re-pointing it at
	/// the inline buffer would lose it.
	void move(gaddr_t self)
	{
		if (size <= SSO) {
			this->ptr = self + offsetof(GuestLibstdcppString, data);
		}
	}

	/// @note Same caveat as move(): frees only what set_string() allocated. A
	/// guest string shrunk below SSO owns a heap block this will not release.
	void free(machine_t& machine)
	{
		if (size > SSO) {
			machine.arena().free(ptr);
		}
		this->ptr = 0;
		this->size = 0;
	}
};

static_assert(sizeof(GuestLibstdcppString<4>) == 24, "std::string is 24 bytes on a 32-bit guest");
static_assert(sizeof(GuestLibstdcppString<8>) == 32, "std::string is 32 bytes on a 64-bit guest");
static_assert(alignof(GuestLibstdcppString<8>) == 8, "Aligned like a guest word");
static_assert(std::is_standard_layout_v<GuestLibstdcppString<8>>, "Standard layout");

// libc++ std::string layouts on little-endian guests
//
//           Default                         Alternate (also used by FTLC)
//   long    capacity | 1, size, ptr         ptr, size, capacity | top bit
//   short   length << 1, characters         characters, length
template <int W, bool Alternate>
struct alignas(guest_word_align<W>) GuestLibcppString {
	using gaddr_t = riscv::address_type<W>;
	using machine_t = riscv::Machine<W>;
	// Reserve one byte each for the length and the null terminator.
	static constexpr std::size_t SSO = 3 * sizeof(gaddr_t) - 2;

	constexpr GuestLibcppString() noexcept : m_word{} {}
	GuestLibcppString(machine_t& machine, std::string_view str = "")
		: m_word{}
	{
		this->set_string(machine, 0, str);
	}
	GuestLibcppString(machine_t& machine, gaddr_t self, std::string_view str = "")
		: m_word{}
	{
		this->set_string(machine, self, str);
	}

	/// @brief True for heap storage, even after the string shrinks below the SSO limit.
	bool is_long() const noexcept { return (m_word[CapWord] & LongBit) != 0; }
	std::size_t size() const noexcept { return is_long() ? std::size_t(m_word[1]) : short_size(); }
	bool empty() const noexcept { return size() == 0; }

	std::string_view to_view(const machine_t& machine, std::size_t max_len = 16UL << 20) const
	{
		const std::size_t len = this->size();
		if (len > max_len)
			throw std::runtime_error("Guest std::string exceeds the requested length limit");
		if (len == 0)
			return std::string_view();
		if (this->is_long())
			return machine.memory.memview(m_word[PtrWord], len);
		if (len > SSO)
			throw std::runtime_error("Guest std::string length exceeds the inline buffer capacity");
		return std::string_view(this->short_data(), len);
	}

	std::string to_string(const machine_t& machine, std::size_t max_len = 16UL << 20) const
	{
		const auto view = this->to_view(machine, max_len);
		return std::string(view.data(), view.size());
	}

	void set_string(machine_t& machine, gaddr_t /*self*/, const void* str, std::size_t len, bool use_memarray = true)
	{
		this->free(machine);

		if (len <= SSO)
		{
			// free() already zeroed the terminator.
			std::memcpy(this->short_data(), str, len);
			reinterpret_cast<uint8_t*>(m_word)[LengthByte] = Alternate ? len : len << 1;
			return;
		}
		// The default layout reserves the low bit of capacity for the long flag.
		const gaddr_t capacity = (len + 1 + 15) & ~std::size_t(15);
		const gaddr_t ptr = machine.arena().malloc(capacity);
		if (use_memarray)
		{
			char* dst = machine.memory.template memarray<char>(ptr, len + 1);
			std::memcpy(dst, str, len);
			dst[len] = '\0';
		}
		else
		{
			machine.memory.memcpy(ptr, str, len);
			machine.memory.template write<uint8_t>(ptr + len, 0);
		}
		m_word[PtrWord] = ptr;
		m_word[1] = len;
		m_word[CapWord] = capacity | LongBit;
	}
	void set_string(machine_t& machine, gaddr_t self, std::string_view str)
	{
		this->set_string(machine, self, str.data(), str.size());
	}

	void move(gaddr_t) noexcept {}

	void free(machine_t& machine)
	{
		if (this->is_long())
			machine.arena().free(m_word[PtrWord]);
		for (auto& word : m_word) word = 0;
	}

private:
	static constexpr unsigned PtrWord = Alternate ? 0 : 2;
	static constexpr unsigned CapWord = Alternate ? 2 : 0;
	static constexpr unsigned LengthByte = Alternate ? 3 * sizeof(gaddr_t) - 1 : 0;
	static constexpr gaddr_t LongBit = Alternate ? gaddr_t(1) << (8 * sizeof(gaddr_t) - 1) : gaddr_t(1);

	std::size_t short_size() const noexcept {
		const uint8_t len = reinterpret_cast<const uint8_t*>(m_word)[LengthByte];
		return Alternate ? len : len >> 1;
	}
	char* short_data() noexcept { return reinterpret_cast<char*>(m_word) + (Alternate ? 0 : 1); }
	const char* short_data() const noexcept { return reinterpret_cast<const char*>(m_word) + (Alternate ? 0 : 1); }

	gaddr_t m_word[3];
};

static_assert(sizeof(GuestLibcppString<4, false>) == 12, "libc++ std::string is 12 bytes on a 32-bit guest");
static_assert(sizeof(GuestLibcppString<8, false>) == 24, "libc++ std::string is 24 bytes on a 64-bit guest");
static_assert(alignof(GuestLibcppString<8, true>) == 8, "Aligned like a guest word");
static_assert(std::is_standard_layout_v<GuestLibcppString<8, true>>, "Standard layout");

// libstdc++ stores the length first. libc++ and FTLC store the pointer first.
template <int W>
struct alignas(guest_word_align<W>) GuestLibstdcppStringView {
	using gaddr_t = riscv::address_type<W>;
	gaddr_t size = 0;
	gaddr_t ptr = 0;

	bool empty() const noexcept { return size == 0; }
	std::string_view to_view(const riscv::Machine<W>& machine) const {
		return size == 0 ? std::string_view() : machine.memory.memview(ptr, size);
	}
	std::string to_string(const riscv::Machine<W>& machine) const {
		return std::string(this->to_view(machine));
	}
};
template <int W>
struct alignas(guest_word_align<W>) GuestLibcppStringView {
	using gaddr_t = riscv::address_type<W>;
	gaddr_t ptr = 0;
	gaddr_t size = 0;

	bool empty() const noexcept { return size == 0; }
	std::string_view to_view(const riscv::Machine<W>& machine) const {
		return size == 0 ? std::string_view() : machine.memory.memview(ptr, size);
	}
	std::string to_string(const riscv::Machine<W>& machine) const {
		return std::string(this->to_view(machine));
	}
};
static_assert(sizeof(GuestLibstdcppStringView<4>) == 8 && sizeof(GuestLibstdcppStringView<8>) == 16);
static_assert(sizeof(GuestLibcppStringView<4>) == 8 && sizeof(GuestLibcppStringView<8>) == 16);

#if defined(RISCV_GUEST_STRING_LIBCPP) || defined(RISCV_GUEST_STRING_LIBCPP_ALT)
template <int W> using GuestStdStringView = GuestLibcppStringView<W>;
#else
template <int W> using GuestStdStringView = GuestLibstdcppStringView<W>;
#endif

/// @brief A guest std::string that lives in the arena, and which frees
/// itself (and its characters) at the end of the scope.
template <int W>
using ScopedGuestStdString = ScopedArenaObject<W, GuestStdString<W>>;

} // riscv
