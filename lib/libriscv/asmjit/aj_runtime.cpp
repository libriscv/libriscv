#include "aj_runtime.hpp"

#include <cstring>

namespace riscv
{
	using namespace asmjit;
	static constexpr size_t CHUNK_GRANULE = 64u << 10;
	static constexpr size_t CHUNK_MIN     = 1u << 20;
	static constexpr size_t FUNC_ALIGN    = 64;

	AjCode::AjCode(alloc_t alloc, free_t free)
		: m_alloc(alloc), m_free(free)
	{
		if (m_alloc == nullptr) {
			m_rt.emplace();
			m_environment  = m_rt->environment();
			m_cpu_features = m_rt->cpu_features();
			m_cpu_hints    = m_rt->cpu_hints();
			return;
		}
		// What JitRuntime would describe, without its allocator touching memory.
		m_environment = Environment::host();
		m_environment.set_object_format(ObjectFormat::kJIT);
		const CpuInfo& host_cpu = CpuInfo::host();
		m_cpu_features = host_cpu.features();
		m_cpu_hints    = host_cpu.hints();
	}

	AjCode::~AjCode()
	{
		if (m_free != nullptr) {
			for (const AsmjitCodeMemory& chunk : m_chunks)
				m_free(chunk);
		}
	}

	void* AjCode::reserve(size_t size)
	{
		if (!m_chunks.empty()) {
			const AsmjitCodeMemory& last = m_chunks.back();
			const size_t at = (m_used + FUNC_ALIGN - 1) & ~(FUNC_ALIGN - 1);
			if (at <= last.size && size <= last.size - at) {
				m_used = at;
				return static_cast<uint8_t*>(last.rx) + at;
			}
		}
		size_t want = (size + CHUNK_GRANULE - 1) & ~(CHUNK_GRANULE - 1);
		if (want < CHUNK_MIN)
			want = CHUNK_MIN;
		AsmjitCodeMemory chunk;
		if (!m_alloc(want, chunk) || chunk.rx == nullptr || chunk.rw == nullptr || chunk.size < want) {
			if (chunk.rx != nullptr && m_free != nullptr)
				m_free(chunk);
			return nullptr;
		}
		m_chunks.push_back(chunk);
		m_used = 0;
		return chunk.rx;
	}

	Error AjCode::add(void** out, CodeHolder& code)
	{
		*out = nullptr;
		if (m_rt)
			return m_rt->add(out, &code);

		ASMJIT_PROPAGATE(code.flatten());
		ASMJIT_PROPAGATE(code.resolve_cross_section_fixups());
		const size_t estimated = code.code_size();
		if (estimated == 0)
			return make_error(Error::kNoCodeGenerated);

		void* rx = reserve(estimated);
		if (rx == nullptr)
			return make_error(Error::kOutOfMemory);

		// Relocation can only shrink the code (address-table entries that were
		// not needed). Hence, the reservation above stays large enough...
		ASMJIT_PROPAGATE(code.relocate_to_base(uintptr_t(rx)));
		const size_t final_size = code.code_size();

		const AsmjitCodeMemory& chunk = m_chunks.back();
		const uintptr_t offset = uintptr_t(rx) - uintptr_t(chunk.rx);
		void* rw = static_cast<uint8_t*>(chunk.rw) + offset;
		ASMJIT_PROPAGATE(code.copy_flattened_data(rw, final_size, CopySectionFlags::kPadSectionBuffer | CopySectionFlags::kPadTargetBuffer));
		VirtMem::flush_instruction_cache(rx, final_size);

		m_used = offset + final_size;
		*out = rx;
		return Error::kOk;
	}
}
