#pragma once
#include "../common.hpp"

#include <asmjit/core.h>
#if !defined(ASMJIT_NO_UJIT)
#  include <asmjit/ujit.h>
#endif
#include <optional>
#include <vector>

// The emitter is written against asmjit's universal compiler (ujit), which
// covers x86-64 and AArch64 from a single source. asmjit defines exactly one
#if defined(ASMJIT_UJIT_X86) || defined(ASMJIT_UJIT_AARCH64)
#  define RISCV_ASMJIT_HAS_BACKEND 1
#else
#  define RISCV_ASMJIT_HAS_BACKEND 0
#endif

namespace riscv
{
	struct AjCode
	{
		using alloc_t = bool (*)(size_t, AsmjitCodeMemory&);
		using free_t  = void (*)(const AsmjitCodeMemory&);

		AjCode(alloc_t alloc, free_t free);
		~AjCode();
		AjCode(const AjCode&) = delete;
		AjCode& operator=(const AjCode&) = delete;

		const asmjit::Environment& environment() const noexcept { return m_environment; }
		const asmjit::CpuFeatures& cpu_features() const noexcept { return m_cpu_features; }
		asmjit::CpuHints cpu_hints() const noexcept { return m_cpu_hints; }

		// Relocates and copies a finalized CodeHolder into executable memory.
		asmjit::Error add(void** out, asmjit::CodeHolder& code);

	private:
		void* reserve(size_t size);

		std::optional<asmjit::JitRuntime> m_rt;
		alloc_t m_alloc = nullptr;
		free_t  m_free  = nullptr;
		std::vector<AsmjitCodeMemory> m_chunks;
		size_t m_used = 0; // bytes taken from the last chunk
		asmjit::Environment m_environment;
		asmjit::CpuFeatures m_cpu_features;
		asmjit::CpuHints    m_cpu_hints {};
	};
}
