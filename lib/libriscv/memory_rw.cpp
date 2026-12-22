#include "machine.hpp"
#include "decoder_cache.hpp"

#include "internal_common.hpp"
#include <cinttypes>
#ifdef __linux__
#include <sys/mman.h>
static constexpr bool MADVISE_ENABLED = true;
#else
extern "C" int madvise(void*, size_t, int);
static constexpr bool MADVISE_ENABLED = false;
#endif
#ifndef MADV_DONTNEED
static constexpr int MADV_DONTNEED = 0x4;
#endif

namespace riscv
{
#ifdef RISCV_VIRTUAL_PAGING
	template <int W>
	const Page& Memory<W>::get_readable_pageno(const address_t pageno) const
	{
		const auto& page = get_pageno(pageno);
		if (LIKELY(page.attr.read))
			return page;
		this->protection_fault(pageno * Page::size());
	}

	template <int W>
	Page& Memory<W>::create_writable_pageno(const address_t pageno, bool init)
	{
		auto it = m_pages.find(pageno);
		if (LIKELY(it != m_pages.end())) {
			Page& page = it->second;
			if (LIKELY(page.attr.write)) {
				return page;
			} else if (page.attr.is_cow) {
				m_page_write_handler(*this, pageno, page);
				// The page may be read-cached at this time
				// and the page data has likely changed now.
				this->invalidate_cache(pageno, &page);
				return page;
			}
		} else {
			// Handler must produce a new page, or throw
			Page& page = m_page_fault_handler(*this, pageno, init);
			if (LIKELY(page.attr.write)) {
				this->invalidate_cache(pageno, &page);
				return page;
			}
		}
		this->protection_fault(pageno * Page::size());
	}

	template <int W>
	void Memory<W>::set_pageno_attr(const address_t pageno, PageAttributes attr)
	{
		// A cached page bypasses its protections, and a page that does not
		// exist yet may be cached as the zero-page the read fault handler gave.
		this->invalidate_cache(pageno, nullptr);

		auto it = pages().find(pageno);
		if (it != pages().end()) {
			auto& page = it->second;
			const bool was_writable = page.attr.write;
			const bool was_cow = page.attr.is_cow;
			const bool foreign = this->is_foreign_page(pageno, page);
			page.attr.apply_regular_attributes(attr);
			page.attr.is_cow = false;
			// CoW requires write permission. Keep direct writes enabled for
			// existing writable mappings.
			if (attr.write && !was_writable && (was_cow || foreign)) {
				page.attr.is_cow = true;
				page.attr.write = false;
			}
			// A trapped page must stay uncacheable, or the trap is bypassed
			if (page.has_trap())
				page.attr.cacheable = false;
			return;
		}

		// Create arena-page
		if (flat_readwrite_arena && pageno < this->m_arena.pages)
		{
			auto& page = this->create_writable_pageno(pageno);
			page.attr.apply_regular_attributes(attr);
			if (page.has_trap())
				page.attr.cacheable = false;
			return;
		}

		// Don't create any pages if the defaults apply
		const bool is_default = attr.is_default();
		if (is_default)
			return;

		// These pages are not created by the page fault handler, so they
		// have to be bounded here, otherwise a guest can exhaust host memory
		// by giving mmap() or mprotect() an enormous length.
		if (UNLIKELY(m_pages.size() >= this->m_pages_max))
			throw MachineException(OUT_OF_MEMORY, "Out of memory (page attributes)", this->m_pages_max);

		// Writable: Create a non-owning copy-on-write zero-page
		// Read-only: Create a non-owning zero-page
		// Unmapped: Create hidden non-owning zero-page, which can become copy-on-write
		attr.is_cow = attr.write;
		attr.write = false;
		attr.non_owning = true;
		m_pages.try_emplace(pageno, attr, Page::cow_page().m_page.get());
	}
#endif // RISCV_VIRTUAL_PAGING

	template <int W>
	void Memory<W>::set_page_attr(address_t dst, size_t len, PageAttributes attr)
	{
		if constexpr (!virtual_paging_enabled) {
			(void)dst; (void)len; (void)attr;
			return;
		}
#ifdef RISCV_VIRTUAL_PAGING
		if (len == 0)
			return;
		// No range covers more than the whole address space
		if constexpr (sizeof(address_t) < sizeof(size_t))
			len = std::min(len, size_t(std::numeric_limits<address_t>::max()) + 1);
		// A range that wraps around is two ranges
		const address_t last = dst + address_t(len - 1);
		if (last < dst) {
			const size_t head = size_t(address_t(0) - dst);
			this->set_page_attr(dst, head, attr);
			this->set_page_attr(0, len - head, attr);
			return;
		}

		// A guest can mmap() or mprotect() an enormous range, so we
		// visit the arena pages in range (and only the pages that exist)
		const address_t firstpage = page_number(dst);
		const address_t endpage   = page_number(last) + 1;
		if (attr.is_default() && size_t(endpage - firstpage) > m_pages.size())
		{
			address_t arena_end = 0;
			if constexpr (flat_readwrite_arena)
				arena_end = std::min(endpage, address_t(this->m_arena.pages));
			const address_t outside = std::max(firstpage, arena_end);
			for (auto& it : m_pages) {
				if (it.first >= outside && it.first < endpage)
					this->set_pageno_attr(it.first, attr);
			}
			// Arena pages are created, so the page table changes from here
			for (address_t pageno = firstpage; pageno < arena_end; pageno++)
				this->set_pageno_attr(pageno, attr);
			// A page that does not exist may be cached as the zero-page
			this->invalidate_reset_cache();
			return;
		}

		while (len > 0)
		{
			const size_t offset = dst & (Page::size()-1); // offset within page
			const size_t size = std::min(Page::size() - offset, len);
			const address_t pageno = page_number(dst);
			this->set_pageno_attr(pageno, attr);

			dst += size;
			len -= size;
		}
#endif
	}

	template <int W>
	void Memory<W>::free_pages(address_t dst, size_t len)
	{
		if constexpr (!virtual_paging_enabled) {
			(void)dst; (void)len;
			return;
		}
#ifdef RISCV_VIRTUAL_PAGING
		address_t pageno = page_number(dst);
		address_t end = pageno + page_number((len + (Page::size() - 1)) & ~(Page::size() - 1));
		// A guest can free an enormous range, so when the range is larger
		// than the page table it's cheaper to iterate the page table instead
		if (size_t(end - pageno) > m_pages.size())
		{
			for (auto it = m_pages.begin(); it != m_pages.end(); )
			{
				if (it->first >= pageno && it->first < end)
					it = m_pages.erase(it);
				else
					++it;
			}
			this->invalidate_reset_cache();
		}
		else
		{
			// Invalidates each page it frees
			while (pageno < end)
			{
				this->free_pageno(pageno);
				pageno ++;
			}
		}
#endif
	}

#ifdef RISCV_VIRTUAL_PAGING
	template <int W>
	void Memory<W>::discard_page(Memory<W>& memory, Page& page,
		address_t pageno, address_t addr, size_t size, bool ignore_protections)
	{
		if (page.is_cow_page()) {
			// This is the zero-page
			return;
		}
		if (page.attr.is_cow) {
			memory.m_page_write_handler(memory, pageno, page);
			// The page has new data now, and the old data may be cached
			memory.invalidate_cache(pageno, &page);
		} else if (!page.attr.write && memory.is_foreign_page(pageno, page)) {
			if (!ignore_protections)
				protection_fault(addr);
			// Detach shared backing before zeroing and restore the original protections.
			const PageAttributes attr = page.attr;
			memory.detach_page(pageno, page);
			page.attr.apply_regular_attributes(attr);
			memory.invalidate_cache(pageno, &page);
		}
		const size_t offset = addr & (Page::size()-1);
		if (page.attr.write || ignore_protections) {
			bool discarded = false;
			if constexpr (MADVISE_ENABLED) {
				// madvise "fast-path" (XXX: doesn't scale on busy server)
				// Only whole, host-page-aligned pages qualify: madvise rejects
				// anything else, and page data comes from the heap, which
				// carries no such alignment guarantee.
				if (offset == 0 && size == Page::size()
					&& (uintptr_t(page.data()) & (Page::size()-1)) == 0) {
					discarded = madvise(page.data(), Page::size(), MADV_DONTNEED) == 0;
				}
			}
			if (!discarded) {
				// Zero the existing writable page
				std::memset(page.data() + offset, 0, size);
			}
		} else if (!ignore_protections) {
			protection_fault(addr);
		}
	}
#endif // RISCV_VIRTUAL_PAGING

	template <int W>
	void Memory<W>::memdiscard(address_t dst, size_t len, bool ignore_protections)
	{
		if constexpr (!virtual_paging_enabled) {
			(void)ignore_protections;
			if (UNLIKELY(dst + len > memory_arena_size() || dst + len < dst))
				protection_fault(dst);
			// Never discard read-only memory: it can be a shared mapping, and
			// discarding a file mapping restores the original bytes anyway.
			// Rounded up, as the page at the boundary still holds rodata.
			const address_t roend =
				(initial_rodata_end() + Page::size()-1) & ~address_t(Page::size()-1);
			if (dst < roend) {
				const size_t skip = std::min(len, size_t(roend - dst));
				dst += skip;
				len -= skip;
				if (len == 0)
					return;
			}
			if constexpr (MADVISE_ENABLED) {
				auto* baseptr = &((uint8_t *)m_arena.data)[dst];
				madvise(baseptr, len, MADV_DONTNEED);
			} else {
				std::memset(&((char*)m_arena.data)[dst], 0, len);
			}
			return;
		}

#ifdef RISCV_VIRTUAL_PAGING
		if (len == 0)
			return;
		const address_t room = address_t(~address_t(0)) - dst;
		if (len - 1 > room)
			len = size_t(room) + 1;
		const address_t last = dst + address_t(len - 1);

		// A guest can discard an enormous range, so when the range spans more
		// pages than the page table holds, it is cheaper to bulk-discard the
		// part inside the arena and then visit only the pages that exist
		const address_t firstpage = page_number(dst);
		const address_t endpage   = page_number(last) + 1;
		if (size_t(endpage - firstpage) > m_pages.size())
		{
			if constexpr (flat_readwrite_arena) {
				if (dst < memory_arena_size()) {
					const address_t alast =
						std::min(last, address_t(memory_arena_size() - 1));
					auto* baseptr = &((uint8_t *)m_arena.data)[dst];
					const size_t bytes = size_t(alast - dst) + 1;
					if constexpr (MADVISE_ENABLED) {
						if (madvise(baseptr, bytes, MADV_DONTNEED) != 0)
							std::memset(baseptr, 0, bytes);
					} else {
						std::memset(baseptr, 0, bytes);
					}
				}
			}
			for (auto& entry : m_pages)
			{
				const address_t pageno = entry.first;
				if (pageno < firstpage || pageno >= endpage)
					continue;
				const address_t pstart = address_t(pageno * Page::size());
				const address_t pbegin = std::max(dst, pstart);
				const address_t plast = std::min(last, address_t(pstart + (Page::size() - 1)));
				discard_page(*this, entry.second, pageno, pbegin,
					size_t(plast - pbegin) + 1, ignore_protections);
			}
			return;
		}

		while (len > 0)
		{
			const size_t offset = dst & (Page::size()-1); // offset within page
			const size_t size = std::min(Page::size() - offset, len);
			const address_t pageno = page_number(dst);

			// We only use the page table now because we have previously
			// checked special regions.
			auto it = m_pages.find(pageno);
			// If we don't find a page, we can treat it as a CoW zero page
			if (it != m_pages.end()) {
				discard_page(*this, it->second, pageno, dst, size, ignore_protections);
			} else {
				// Create arena-page
				if (flat_readwrite_arena && pageno < this->m_arena.pages)
				{
					// Fast-path using madvise
					if constexpr (MADVISE_ENABLED) {
						// XXX: doesn't scale on busy server
						if (offset == 0 && size == Page::size()) {
							const size_t new_size = std::min(len & ~size_t(Page::size()-1),
								size_t(memory_arena_size() - dst));

							auto* baseptr = &((uint8_t *)m_arena.data)[dst];
							if (madvise(baseptr, new_size, MADV_DONTNEED) != 0)
								std::memset(baseptr, 0, new_size);

							dst += new_size;
							len -= new_size;
							continue;
						}
					}

					auto& page = this->create_writable_pageno(pageno);
					// Unfortunately we don't know if this page is untouched,
					// but we can use MADV_DONTNEED
					if (page.attr.write || ignore_protections) {
						std::memset(page.data() + offset, 0, size);
					} else if (!ignore_protections) {
						this->protection_fault(dst);
					}
				}
				else {
					// Assume this page is lazily created (zero-page)
				}
			}

			dst += size;
			len -= size;
		}
#endif // RISCV_VIRTUAL_PAGING
	}

#ifdef RISCV_VIRTUAL_PAGING
	template <int W>
	bool Memory<W>::free_pageno(address_t pageno)
	{
		this->invalidate_cache(pageno, nullptr);
		return m_pages.erase(pageno) != 0;
	}

	template <int W>
	void Memory<W>::default_page_write(Memory<W>& memory, address_t pageno, Page& page)
	{
		memory.detach_page(pageno, page);
	}

	template <int W>
	void Memory<W>::detach_page(address_t pageno, Page& page)
	{
		if (this->is_own_arena_page(pageno, page)) {
			page.attr.write = true;
			page.attr.is_cow = false;
			return;
		}
		// Flat arena accesses bypass the page table, so copy into the arena slot.
		if (flat_readwrite_arena && m_arena.data != nullptr && pageno < m_arena.pages) {
			page.write_to_another(&m_arena.data[pageno]);
			return;
		}
		page.make_writable();
	}

	template <int W>
	bool Memory<W>::is_own_arena_page(address_t pageno, const Page& page) const noexcept
	{
		return m_arena.data != nullptr && pageno < m_arena.pages
			&& page.m_page.get() == &m_arena.data[pageno];
	}

	template <int W>
	bool Memory<W>::is_foreign_page(address_t pageno, const Page& page) const noexcept
	{
		return page.is_cow_page()
			|| (page.attr.non_owning && !this->is_own_arena_page(pageno, page));
	}

	template <int W>
	const Page& Memory<W>::default_page_read(const Memory<W>& mem, address_t pageno)
	{
		// This is a copy-on-write zeroed area, but we must respect the underlying arena
		if (flat_readwrite_arena && pageno < mem.m_arena.pages) {
			return const_cast<Memory<W>&> (mem).create_writable_pageno(pageno);
		}
		return Page::cow_page();
	}
#endif // RISCV_VIRTUAL_PAGING

	// The zero-page and guarded page share backing
	static const Page zeroed_page {
		PageAttributes {
			.read   = true,
			.write  = false,
			.exec   = false,
			.is_cow = true
		}
	};
	static const Page guarded_page {
		PageAttributes {
			.read   = false,
			.write  = false,
			.exec   = false,
			.is_cow = false,
			.non_owning = true
		}, zeroed_page.m_page.get()
	};
	static const Page host_codepage {
		PageAttributes {
			.read   = false,
			.write  = false,
			.exec   = true,
			.is_cow = false,
			.non_owning = true
		}, std::array<uint8_t, PageSize> {
			// STOP: 0x7ff00073
			0x73, 0x00, 0xf0, 0x7f,
			// JMP -4 (jump back to STOP): 0xffdff06f
			0x6f, 0xf0, 0xdf, 0xff,
			// Signal trampoline, at Memory::SIGRETURN_OFFSET.
			// Linux points the return address of a signal handler at a
			// trampoline like this one, instead of at the interrupted code.
			// LI a7, 139 (rt_sigreturn): 0x08b00893
			0x93, 0x08, 0xb0, 0x08,
			// ECALL: 0x00000073
			0x73, 0x00, 0x00, 0x00,
			// JMP -4 (a sigreturn never returns here): 0xffdff06f
			0x6f, 0xf0, 0xdf, 0xff,
			0x0
		}
	};
	const Page& Page::cow_page() noexcept {
		return zeroed_page; // read-only, zeroed page
	}
	const Page& Page::guard_page() noexcept {
		return guarded_page; // inaccessible page
	}
	const Page& Page::host_page() noexcept {
		return host_codepage; // host code page
	}

#ifdef RISCV_VIRTUAL_PAGING
	template <int W>
	Page& Memory<W>::install_shared_page(address_t pageno, const Page& shared_page)
	{
		auto& already_there = get_pageno(pageno);
		if (!already_there.is_cow_page() && !already_there.attr.non_owning)
			throw MachineException(ILLEGAL_OPERATION,
				"There was a page at the specified location already", pageno);

		auto attr = shared_page.attr;
		attr.non_owning = true;
		// NOTE: If you insert a const Page, DON'T modify it! The machine
		// won't, unless system-calls do or manual intervention happens!
		auto res = m_pages.try_emplace(
			pageno,
			attr, const_cast<PageData*> (shared_page.m_page.get())
		);
		// TODO: Can be improved by invalidating more intelligently
		this->invalidate_reset_cache();
		// try overwriting instead, if emplace failed
		if (res.second == false) {
			Page& page = res.first->second;
			new (&page) Page{attr, const_cast<PageData*> (shared_page.m_page.get())};
			return page;
		}
		return res.first->second;
	}

	template <int W>
	void Memory<W>::insert_non_owned_memory(
		address_t dst, void* src, size_t size, PageAttributes attr)
	{
		assert(dst % Page::size() == 0);
		assert((dst + size) % Page::size() == 0);
		attr.non_owning = true;

		for (size_t i = 0; i < size; i += Page::size())
		{
			const auto pageno = (dst + i) / Page::size();
			PageData* pdata = reinterpret_cast<PageData*> ((char*) src + i);
			m_pages.try_emplace(
				pageno,
				attr, pdata
			);
		}
		// TODO: Can be improved by invalidating more intelligently
		this->invalidate_reset_cache();
	}
#endif // RISCV_VIRTUAL_PAGING

	template <int W>
	uint64_t Memory<W>::memory_usage_total() const noexcept
	{
		uint64_t total = 0;
		total += sizeof(Machine<W>);

#ifdef RISCV_VIRTUAL_PAGING
		// Pages
		for (const auto& it : m_pages) {
			const auto page_number = it.first;
			const auto& page = it.second;
			total += sizeof(page);
			// Regular owned page (that is not the shared zero-page)
			if ((!page.attr.non_owning && !page.is_cow_page()) ||
				// Arena page
				(page.attr.non_owning && page_number < m_arena.pages))
					total += Page::size();
		}
#else
		total += memory_arena_size();
#endif

		for (const auto& exec : m_exec) {
			if (exec)
				total += exec->size_bytes();
		}

		return total;
	}

	template <int W>
	std::string Memory<W>::get_page_info(address_t addr) const
	{
		char buffer[1024];
		int len;
#ifdef RISCV_VIRTUAL_PAGING
		if constexpr (W == 4) {
			len = snprintf(buffer, sizeof(buffer),
				"[0x%08" PRIX32 "] %s", addr, get_page(addr).to_string().c_str());
		} else if constexpr (W == 8) {
			len = snprintf(buffer, sizeof(buffer),
				"[0x%016" PRIX64 "] %s", addr, get_page(addr).to_string().c_str());
		} else if constexpr (W == 16) {
			len = snprintf(buffer, sizeof(buffer),
				"[0x%016" PRIX64 "] %s", (uint64_t)addr, get_page(addr).to_string().c_str());
		}
#else
		const char* zone = "guard";
		if (addr >= memory_arena_size())
			zone = "out-of-bounds";
		else if (addr >= initial_rodata_end())
			zone = "read-write";
		else if (addr >= RWREAD_BEGIN)
			zone = "read-only";
		if constexpr (W == 4)
			len = snprintf(buffer, sizeof(buffer), "[0x%08" PRIX32 "] %s", addr, zone);
		else if constexpr (W == 8)
			len = snprintf(buffer, sizeof(buffer), "[0x%016" PRIX64 "] %s", addr, zone);
		else
			len = snprintf(buffer, sizeof(buffer), "[0x%016" PRIX64 "] %s", (uint64_t)addr, zone);
#endif
		return std::string(buffer, len);
	}

	INSTANTIATE_32_IF_ENABLED(Memory);
	INSTANTIATE_64_IF_ENABLED(Memory);
	INSTANTIATE_128_IF_ENABLED(Memory);
}
