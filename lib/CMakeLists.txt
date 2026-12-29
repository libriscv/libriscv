#
# C++20 RISC-V emulator library
#

# DEBUG allows memory alignment checks and other things
option(RISCV_DEBUG  "Enable extra checks in the RISC-V machine" OFF)
# Enable and disable various RISC-V instruction
# set extensions. Not recommended to disable any.
option(RISCV_EXT_A  "Enable RISC-V atomic instructions" ON)
option(RISCV_EXT_C  "Enable RISC-V compressed instructions" ON)
option(RISCV_EXT_V  "Enable RISC-V vector instructions" ON)
# Enable 32-, 64- and 128-bit architecture emulation
option(RISCV_32I    "Enable 32-bit RISC-V" ON)
option(RISCV_64I    "Enable 64-bit RISC-V" ON)
option(RISCV_128I   "Enable 128-bit RISC-V" OFF)
# Enable Floating-point Control and Status Register emulation
option(RISCV_FCSR   "Enable FCSR emulation" OFF)
# Enable logging of system calls, multi-threading and sockets
option(RISCV_VERBOSE_SYSCALLS "Enable verbose system call logging" OFF)
# EXPERIMENTAL enables some high-performance interpreter
# features that may be unstable.
option(RISCV_EXPERIMENTAL  "Enable experimental features" OFF)
# MEMORY_TRAPS allows you to trap writes to uncacheable
# pages in memory. Cached pages can only be trapped once.
option(RISCV_MEMORY_TRAPS  "Enable memory page traps" ON)
# BINARY_TRANSLATION will make libriscv generate portable C-code,
# and invoke a system compiler to execute a program much faster.
option(RISCV_BINARY_TRANSLATION  "Enable exp. binary translation" ON)
# ASMJIT enables an experimental native code generator using asmjit.
# It is completely independent of RISCV_BINARY_TRANSLATION and can be
# enabled alongside it for runtime A/B comparison.
option(RISCV_ASMJIT "Enable exp. native code generation with asmjit" OFF)
# DYNCALL_PC enables publishing the exact PC of a dyncall instruction before
# calling the handler. Some overhead, but improves debugging and error reporting.
option(RISCV_DYNCALL_PC "Publish the exact PC of dyncalls to their handlers" OFF)
# GuestStdString layout: libc++-fltc for FTLC or libc++ with _LIBCPP_ABI_ALTERNATE_STRING_LAYOUT
set(RISCV_GUEST_STRING "libstdc++" CACHE STRING "Guest std::string layout")
set_property(CACHE RISCV_GUEST_STRING PROPERTY STRINGS "libstdc++" "libc++" "libc++-fltc")
if (RISCV_GUEST_STRING STREQUAL "libc++")
	set(RISCV_GUEST_STRING_LIBCPP ON)
elseif (RISCV_GUEST_STRING STREQUAL "libc++-fltc")
	set(RISCV_GUEST_STRING_LIBCPP_ALT ON)
elseif (NOT RISCV_GUEST_STRING STREQUAL "libstdc++")
	message(FATAL_ERROR "libriscv: RISCV_GUEST_STRING must be libstdc++, libc++ or libc++-fltc")
endif()
# FLAT_RW_ARENA simplifies the program arena, making the heap area always read-write.
# Memory before the heap and outside of the arena behaves like before.
option(RISCV_FLAT_RW_ARENA       "Enable performant flat read-write arena" ON)
# VIRTUAL_PAGING enables virtual paging with a page table. When disabled, all
# memory access goes through the flat arena only, reducing attack surface.
# Requires RISCV_FLAT_RW_ARENA to be enabled.
if (RISCV_FLAT_RW_ARENA)
	option(RISCV_VIRTUAL_PAGING "Enable virtual paging with page table" ON)
else()
	set(RISCV_VIRTUAL_PAGING ON CACHE BOOL "Enable virtual paging with page table" FORCE)
endif()

set(THREADED_IS_DEFAULT OFF)
# Threaded simulation uses computed goto, and is not supported
# on all compilers/systems.
if ("${CMAKE_CXX_COMPILER_ID}" STREQUAL "Clang"
	OR "${CMAKE_CXX_COMPILER_ID}" STREQUAL "GNU")
	option(RISCV_THREADED "Enable fastest simulation mode" ON)
else()
	option(RISCV_THREADED "Enable fastest simulation mode" OFF)
endif()

# TAILCALL_DISPATCH enables clang-based compilers to use musttail dispatch.
option(RISCV_TAILCALL_DISPATCH   "Enable exp. tailcall dispatch" OFF)
# WASM_DISPATCH replaces the RV64 C++ dispatch with one written in
# WebAssembly (libriscv/wasm/dispatch_rv64.py), when building with
# Emscripten for wasm32. RV32 and RV128 keep the C++ dispatch.
if (EMSCRIPTEN AND CMAKE_SIZEOF_VOID_P EQUAL 4)
	option(RISCV_WASM_DISPATCH   "Enable WebAssembly dispatch (Emscripten, RV64)" ON)
else()
	option(RISCV_WASM_DISPATCH   "Enable WebAssembly dispatch (Emscripten, RV64)" OFF)
endif()
if (RISCV_WASM_DISPATCH AND NOT RISCV_64I)
	set(RISCV_WASM_DISPATCH OFF)
endif()

if (RISCV_EXPERIMENTAL)
	# RISCV_ENCOMPASSING_ARENA allows the memory arena to encompass
	# the entire memory space, allowing for more efficient memory
	# accesses, but is only available for 32-bit RISC-V.
	option(RISCV_ENCOMPASSING_ARENA  "Enable encompassing memory arena" OFF)
	if (RISCV_ENCOMPASSING_ARENA)
		# Encompassing arena defaults to 32-bit address space, but it is configurable (power of 2).
		set(RISCV_ENCOMPASSING_ARENA_BITS "32" CACHE STRING "Encompassing arena address space bits")
		# Encompassing arena implies flat read-write arena
		set(RISCV_FLAT_RW_ARENA ON)
	else()
		unset(RISCV_ENCOMPASSING_ARENA_BITS CACHE)
	endif()
	# RISCV_ASM_DISPATCH enables a custom assembly dispatch
	option(RISCV_ASM_DISPATCH        "Enable assembly dispatch" OFF)
else()
	unset(RISCV_ENCOMPASSING_ARENA CACHE)
	unset(RISCV_ENCOMPASSING_ARENA_BITS CACHE)
endif()
if (RISCV_BINARY_TRANSLATION)
	# LIBTCC will embed the TCC compiler library, using it for binary translation.
	option(RISCV_LIBTCC              "Enable binary translation with libtcc" ON)
endif()

# Version information from git tags
set(RISCV_VERSION_MAJOR 1)
set(RISCV_VERSION_MINOR 11)

set (SOURCES
		libriscv/cpu.cpp
		libriscv/debug.cpp
		libriscv/decode_bytecodes.cpp
		libriscv/decoder_cache.cpp
		libriscv/machine.cpp
		libriscv/machine_defaults.cpp
		libriscv/memory.cpp
		libriscv/memory_elf.cpp
		libriscv/memory_mmap.cpp
		libriscv/memory_rw.cpp
		libriscv/native_libc.cpp
		libriscv/native_threads.cpp
		libriscv/posix/minimal.cpp
		libriscv/posix/signals.cpp
		libriscv/posix/threads.cpp
		libriscv/posix/socket_calls.cpp
		libriscv/serialize.cpp
		libriscv/shared_rodata.cpp
		libriscv/util/crc32c.cpp
	)
if (RISCV_32I)
	list(APPEND SOURCES
		${CMAKE_CURRENT_LIST_DIR}/libriscv/rv32i.cpp
	)
endif()
if (RISCV_64I)
	list(APPEND SOURCES
		${CMAKE_CURRENT_LIST_DIR}/libriscv/rv64i.cpp
	)
endif()
if (RISCV_128I)
	list(APPEND SOURCES
		${CMAKE_CURRENT_LIST_DIR}/libriscv/rv128i.cpp
	)
endif()

if (MINGW_TOOLCHAIN OR MINGW OR WIN32)
	list(APPEND SOURCES
		libriscv/win32/system_calls.cpp
	)
elseif(UNIX OR NINTENDO_SWITCH)
	list(APPEND SOURCES
		libriscv/linux/system_calls.cpp
	)
endif()
if (RISCV_EXPERIMENTAL AND RISCV_ASM_DISPATCH)
	# ASM_DISPATCH uses assembly to dispatch instructions.
	# It is available on AMD64 (x86_64) Linux and 64-bit MinGW (Win64 ABI),
	# on AArch64 Linux, and on 32-bit ARM Linux/Android.
	# The decoder cache layout differs with the C-extension (one entry per
	# 2 bytes, and icount), and there are handlers for compressed bytecodes
	if (RISCV_EXT_C)
		set(RVASM_COMPRESSED 1)
	else()
		set(RVASM_COMPRESSED 0)
	endif()
	# The MinGW toolchain file does not set CMAKE_SYSTEM_NAME, so WIN32 is
	# not always set when cross-compiling: MINGW_TOOLCHAIN is
	if (MINGW_TOOLCHAIN OR MINGW OR WIN32)
		set(RVASM_WINDOWS ON)
		if (MSVC)
			message(FATAL_ERROR "libriscv: Assembly dispatch requires MinGW on Windows")
		endif()
		set(RVASM_FORMAT -f win64)
	else()
		set(RVASM_WINDOWS OFF)
		set(RVASM_FORMAT -f elf64 -g -F dwarf)
	endif()
	if ((CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64"
	  OR CMAKE_SYSTEM_PROCESSOR STREQUAL "amd64"
	  OR CMAKE_SYSTEM_PROCESSOR STREQUAL "AMD64")
	 AND NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
		set(RVASM_ARCH amd64)
		find_program(NASM_EXECUTABLE nasm REQUIRED)
		set(RVASM_SRC ${CMAKE_CURRENT_SOURCE_DIR}/libriscv/amd64/dispatch_rv.nasm)
	elseif (CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)$"
	 AND NOT CMAKE_SIZEOF_VOID_P EQUAL 4 AND NOT RVASM_WINDOWS AND NOT APPLE)
		# Assembled by the C++ compiler, through the C preprocessor
		set(RVASM_ARCH arm64)
		set(RVASM_SRC ${CMAKE_CURRENT_SOURCE_DIR}/libriscv/arm64/dispatch_rv.S)
	elseif (CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm|armv7.*|armv8l|ARM)$"
	 AND CMAKE_SIZEOF_VOID_P EQUAL 4 AND NOT RVASM_WINDOWS AND NOT APPLE)
		# ARMv7-A (ARM state) with VFP
		set(RVASM_ARCH arm32)
		set(RVASM_SRC ${CMAKE_CURRENT_SOURCE_DIR}/libriscv/arm32/dispatch_rv.S)
		if (RISCV_ENCOMPASSING_ARENA AND RISCV_ENCOMPASSING_ARENA_BITS GREATER 31)
			message(FATAL_ERROR "libriscv: 32-bit ARM assembly dispatch needs RISCV_ENCOMPASSING_ARENA_BITS <= 31")
		endif()
	else()
		message(FATAL_ERROR "libriscv: Assembly dispatch not supported on this platform")
	endif()
	message(STATUS "libriscv: Assembly dispatch enabled (${RVASM_ARCH})")
	list(APPEND SOURCES
		libriscv/amd64/asm_dispatch.cpp
		libriscv/threaded_dispatch.cpp
		libriscv/threaded_inaccurate_dispatch.cpp
	)
	# With an encompassing arena, loads and stores mask the address
	# instead of bounds-checking it. The bits are in the object name,
	# so that changing them can never link a stale dispatch.
	# RISCV_ENCOMPASSING_ARENA_BITS=0 is the regular arena in C++ too.
	if (RISCV_ENCOMPASSING_ARENA AND NOT RISCV_ENCOMPASSING_ARENA_BITS EQUAL 0)
		set(RVASM_ARENA_BITS ${RISCV_ENCOMPASSING_ARENA_BITS})
		set(RVASM_SUFFIX "_a${RVASM_ARENA_BITS}")
	else()
		set(RVASM_ARENA_BITS 0)
		set(RVASM_SUFFIX "")
	endif()
	# The assembly is built by a custom command, which does not inherit the
	# cross-compilation target and sysroot (Android NDK, other clang cross builds)
	set(RVASM_CROSS)
	if (CMAKE_CXX_COMPILER_TARGET)
		list(APPEND RVASM_CROSS --target=${CMAKE_CXX_COMPILER_TARGET})
	endif()
	if (CMAKE_SYSROOT)
		list(APPEND RVASM_CROSS --sysroot=${CMAKE_SYSROOT})
	endif()
	set(RVASM_XLENS)
	if (RISCV_32I)
		list(APPEND RVASM_XLENS 32)
	endif()
	if (RISCV_64I)
		list(APPEND RVASM_XLENS 64)
	endif()
	# One assembly source, assembled once per register width and mode:
	# COUNTING=1 is CPU::simulate, COUNTING=0 CPU::simulate_inaccurate
	foreach(XLEN ${RVASM_XLENS})
		foreach(COUNTING 0 1)
			set(RVASM_OBJ ${CMAKE_CURRENT_BINARY_DIR}/dispatch_rv${XLEN}_${COUNTING}${RVASM_SUFFIX}.o)
			set(RVASM_DEFS -DXLEN=${XLEN} -DCOUNTING=${COUNTING} -DCOMPRESSED=${RVASM_COMPRESSED} -DARENA_BITS=${RVASM_ARENA_BITS})
			if (RVASM_ARCH STREQUAL "amd64")
				set(RVASM_COMMAND ${NASM_EXECUTABLE} ${RVASM_FORMAT} ${RVASM_DEFS} -I${CMAKE_CURRENT_SOURCE_DIR}/libriscv/ ${RVASM_SRC} -o ${RVASM_OBJ})
			else()
				set(RVASM_COMMAND ${CMAKE_CXX_COMPILER} ${RVASM_CROSS} -c -x assembler-with-cpp -g ${RVASM_DEFS} -I${CMAKE_CURRENT_SOURCE_DIR}/libriscv/ ${RVASM_SRC} -o ${RVASM_OBJ})
			endif()
			add_custom_command(
				OUTPUT ${RVASM_OBJ}
				COMMAND ${RVASM_COMMAND}
				DEPENDS ${RVASM_SRC} ${CMAKE_CURRENT_SOURCE_DIR}/libriscv/fused_pairs.inc
			)
			set_source_files_properties(${RVASM_OBJ} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
			list(APPEND SOURCES ${RVASM_OBJ})
		endforeach()
	endforeach()
elseif (RISCV_WASM_DISPATCH)
	# WASM_DISPATCH generates the RV64 dispatch in WebAssembly (see
	# wasm/dispatch_rv64.py). RV32 and RV128 use the threaded C++ dispatch.
	if (NOT EMSCRIPTEN OR NOT CMAKE_SIZEOF_VOID_P EQUAL 4)
		message(FATAL_ERROR "libriscv: WebAssembly dispatch requires Emscripten and wasm32 (not MEMORY64)")
	endif()
	message(STATUS "libriscv: WebAssembly dispatch enabled")
	find_package(Python3 REQUIRED COMPONENTS Interpreter)
	set(RVWASM_GEN ${CMAKE_CURRENT_SOURCE_DIR}/libriscv/wasm/dispatch_rv64.py)
	# The generated code depends on these settings: 1 or 0
	macro(rvwasm_setting VAR)
		if (${ARGN})
			set(${VAR} 1)
		else()
			set(${VAR} 0)
		endif()
	endmacro()
	rvwasm_setting(RVWASM_COMPRESSED RISCV_EXT_C)
	rvwasm_setting(RVWASM_TRANSLATOR RISCV_BINARY_TRANSLATION)
	rvwasm_setting(RVWASM_ASMJIT RISCV_ASMJIT)
	rvwasm_setting(RVWASM_FCSR RISCV_FCSR)
	# NaN-boxing rides along with FCSR emulation (see common.hpp)
	rvwasm_setting(RVWASM_NANBOXING RISCV_FCSR OR RISCV_DEBUG)
	# With an encompassing arena, loads and stores mask the address instead
	# of bounds-checking it (see RVASM_ARENA_BITS). 0 = the regular arena.
	if (RISCV_EXPERIMENTAL AND RISCV_ENCOMPASSING_ARENA AND NOT RISCV_ENCOMPASSING_ARENA_BITS EQUAL 0)
		set(RVWASM_ARENA_BITS ${RISCV_ENCOMPASSING_ARENA_BITS})
	else()
		set(RVWASM_ARENA_BITS 0)
	endif()
	# The settings are part of the file names, so that changing one of them
	# always generates the dispatch again
	set(RVWASM_TAG c${RVWASM_COMPRESSED}t${RVWASM_TRANSLATOR}a${RVWASM_ASMJIT}f${RVWASM_FCSR}n${RVWASM_NANBOXING}b${RVWASM_ARENA_BITS})
	set(RVWASM_ASM ${CMAKE_CURRENT_BINARY_DIR}/rv64wasm_dispatch_${RVWASM_TAG}.s)
	set(RVWASM_OBJ ${CMAKE_CURRENT_BINARY_DIR}/rv64wasm_dispatch_${RVWASM_TAG}.o)
	set(RVWASM_HDR_DIR ${CMAKE_CURRENT_BINARY_DIR}/rv64wasm_${RVWASM_TAG})
	set(RVWASM_HDR ${RVWASM_HDR_DIR}/rv64wasm_layout.h)
	file(MAKE_DIRECTORY ${RVWASM_HDR_DIR})
	add_custom_command(
		OUTPUT ${RVWASM_ASM} ${RVWASM_HDR}
		COMMAND ${Python3_EXECUTABLE} ${RVWASM_GEN}
			--compressed ${RVWASM_COMPRESSED} --translator ${RVWASM_TRANSLATOR}
			--asmjit ${RVWASM_ASMJIT} --fcsr ${RVWASM_FCSR} --nanboxing ${RVWASM_NANBOXING}
			--arena-bits ${RVWASM_ARENA_BITS}
			--fused ${CMAKE_CURRENT_SOURCE_DIR}/libriscv/fused_pairs.inc
			-o ${RVWASM_ASM} --header ${RVWASM_HDR}
		DEPENDS ${RVWASM_GEN} ${CMAKE_CURRENT_SOURCE_DIR}/libriscv/fused_pairs.inc
	)
	add_custom_command(
		OUTPUT ${RVWASM_OBJ}
		COMMAND ${CMAKE_CXX_COMPILER} -c ${RVWASM_ASM} -o ${RVWASM_OBJ}
		DEPENDS ${RVWASM_ASM}
	)
	set_source_files_properties(${RVWASM_OBJ} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
	set_source_files_properties(${RVWASM_HDR} PROPERTIES GENERATED TRUE)
	list(APPEND SOURCES
		libriscv/wasm/wasm_dispatch.cpp
		libriscv/threaded_dispatch.cpp
		libriscv/threaded_inaccurate_dispatch.cpp
		${RVWASM_OBJ}
		${RVWASM_HDR}
	)
elseif (RISCV_THREADED OR RISCV_TAILCALL_DISPATCH)
	if (CMAKE_CXX_COMPILER_ID STREQUAL "Clang"
	 AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 13.0
	 AND RISCV_TAILCALL_DISPATCH)
	 	# Experimental tail-call dispatch
		message(STATUS "libriscv: Tail-call dispatch enabled")
		list(APPEND SOURCES
			libriscv/tailcall_dispatch.cpp
		)
	else()
		message(STATUS "libriscv: Threaded dispatch enabled")
		list(APPEND SOURCES
			libriscv/threaded_dispatch.cpp
			libriscv/threaded_inaccurate_dispatch.cpp
		)
	endif()
else()
	message(STATUS "libriscv: Switch-based dispatch enabled")
	list(APPEND SOURCES
		libriscv/bytecode_dispatch.cpp
	)
endif()
if (RISCV_BINARY_TRANSLATION)
	list(APPEND SOURCES
		libriscv/tr_api.cpp
		libriscv/tr_emit.cpp
		libriscv/wasm/wasm_emit.cpp
		libriscv/tr_translate.cpp
	)
	if (MSVC)
		list(APPEND SOURCES libriscv/win32/tr_msvc.cpp)
	else()
		list(APPEND SOURCES libriscv/tr_compiler.cpp)
		if (RISCV_LIBTCC)
			list(APPEND SOURCES libriscv/tr_tcc.cpp)
		endif()
	endif()
endif()
if (RISCV_ASMJIT)
	list(APPEND SOURCES
		libriscv/asmjit/aj_api.cpp
		libriscv/asmjit/aj_runtime.cpp
		libriscv/asmjit/aj_translate.cpp
		libriscv/asmjit/aj_emit.cpp
	)
endif()

# Generate the settings header
# RISCV_VERSION_MAJOR and RISCV_VERSION_MINOR are required by libriscv_settings.h.in
configure_file(libriscv_settings.h.in ${CMAKE_CURRENT_BINARY_DIR}/libriscv_settings.h)
configure_file(libriscv.pc.in ${CMAKE_CURRENT_BINARY_DIR}/libriscv.pc)

add_library(riscv ${SOURCES})
if (COSMOPOLITAN)
	target_compile_options(riscv PUBLIC -fexceptions)
endif()

if(APPLE)
    find_library(SECURITY_FRAMEWORK Security)
    find_library(FOUNDATION_FRAMEWORK Foundation)
    mark_as_advanced(SECURITY_FRAMEWORK FOUNDATION_FRAMEWORK)

    target_link_libraries(riscv PUBLIC 
        "${SECURITY_FRAMEWORK}"
        "${FOUNDATION_FRAMEWORK}"
    )
endif()

target_compile_features(riscv PUBLIC cxx_std_20)
target_include_directories(riscv PUBLIC .)
target_include_directories(riscv PUBLIC ${CMAKE_CURRENT_BINARY_DIR})

if (NOT WIN32 OR MINGW_TOOLCHAIN)
	target_compile_options(riscv PRIVATE -Wall -Wextra)
endif()

if (RISCV_EXPERIMENTAL AND RISCV_ENCOMPASSING_ARENA)
	target_compile_definitions(riscv PUBLIC
		RISCV_ENCOMPASSING_ARENA_BITS=${RISCV_ENCOMPASSING_ARENA_BITS}
	)
endif()
if (RISCV_EXPERIMENTAL AND RISCV_ASM_DISPATCH)
	target_compile_definitions(riscv PUBLIC
		RISCV_ASM_DISPATCH=1
	)
endif()
if (RISCV_WASM_DISPATCH AND NOT (RISCV_EXPERIMENTAL AND RISCV_ASM_DISPATCH))
	target_compile_definitions(riscv PUBLIC
		RISCV_WASM_DISPATCH=1
	)
	# rv64wasm_layout.h for wasm_dispatch.cpp
	target_include_directories(riscv PRIVATE ${RVWASM_HDR_DIR})
endif()
if (RISCV_BINARY_TRANSLATION AND EMSCRIPTEN)
	# The Wasm linker allocates function table slots at runtime.
	target_link_options(riscv PUBLIC -sALLOW_TABLE_GROWTH=1)
endif()
if (RISCV_VERBOSE_SYSCALLS)
	message(STATUS "libriscv: Verbose system calls enabled")
	target_compile_definitions(riscv PUBLIC
		SYSCALL_VERBOSE=1
		THREADS_DEBUG=1
		SOCKETCALL_VERBOSE=1
	)
endif()

if (RISCV_MULTIPROCESS)
	find_package(Threads REQUIRED)
	target_link_libraries(riscv PUBLIC Threads::Threads)
endif()

if (WIN32 OR MINGW_TOOLCHAIN)
	target_link_libraries(riscv PUBLIC wsock32 ws2_32)
	if (RISCV_BINARY_TRANSLATION)
		target_sources(riscv PRIVATE libriscv/win32/dlfcn.cpp)
	endif()
elseif (RISCV_BINARY_TRANSLATION AND NOT NINTENDO_SWITCH)
	# Switch homebrew has no dynamic loader (tr_dylib.hpp).
	target_link_libraries(riscv PUBLIC dl)
endif()


if (RISCV_BINARY_TRANSLATION AND RISCV_LIBTCC)
	enable_language(C)
	include(FetchContent)
	FetchContent_Declare(tinycc
		GIT_REPOSITORY https://github.com/fwsGonzo/tinycc.git
		GIT_TAG        mob
	)
	FetchContent_MakeAvailable(tinycc)

  set(TINYCC_LOCATION "${tinycc_SOURCE_DIR}")
  set(CONFIG_H_LOCATION "${TINYCC_LOCATION}/config.h")
  configure_file(${CMAKE_CURRENT_SOURCE_DIR}/config.h.in ${CONFIG_H_LOCATION})
  set_source_files_properties(${CONFIG_H_LOCATION} PROPERTIES GENERATED TRUE)
  file(COPY "${TINYCC_LOCATION}/libtcc.h" DESTINATION "${CMAKE_CURRENT_BINARY_DIR}")
  file(COPY "${TINYCC_LOCATION}/libtcc1.h" DESTINATION "${CMAKE_CURRENT_BINARY_DIR}")
  file(COPY "${TINYCC_LOCATION}/lib-arm64.h" DESTINATION "${CMAKE_CURRENT_BINARY_DIR}")

	target_sources(riscv PRIVATE
		${tinycc_SOURCE_DIR}/libtcc.c
		${tinycc_SOURCE_DIR}/libtcc.h
		${CONFIG_H_LOCATION}
	)
	target_compile_definitions(riscv PRIVATE
		CONFIG_TCC_PREDEFS=1
		TCC_VERSION="0.9.27"
		TCC_IS_NATIVE=1
		CONFIG_TCC_BACKTRACE=0
		CONFIG_TCC_BCHECK=0
	)
	# We support: Windows, Linux, macOS and Android
	if (ANDROID_TOOLCHAIN AND ANDROID_ABI STREQUAL "armeabi-v7a")
		# EABI with VFP instructions and the softfp calling convention Android uses
		target_compile_definitions(riscv PRIVATE
			TARGETOS_ANDROID=1
			TCC_TARGET_ARM=1
			TCC_ARM_EABI=1
			TCC_ARM_VFP=1
		)
	elseif (ANDROID_TOOLCHAIN)
		target_compile_definitions(riscv PRIVATE
			TARGETOS_ANDROID=1
			TCC_TARGET_ARM64=1
		)
	elseif (CMAKE_HOST_APPLE OR APPLE)
		target_compile_definitions(riscv PRIVATE
			TARGETOS_Darwin=1
			TCC_TARGET_MACHO=1
			TCC_TARGET_ARM64=1
		)
	elseif (CMAKE_HOST_WIN32 OR MINGW_TOOLCHAIN)
		target_compile_definitions(riscv PRIVATE
			TARGETOS_Windows=1
			TCC_TARGET_PE=1
			TCC_TARGET_X86_64=1
		)
	elseif (CMAKE_SYSTEM_NAME STREQUAL FreeBSD)
		target_compile_definitions(riscv PRIVATE
			TARGETOS_FreeBSD=1
			TCC_TARGET_X86_64=1
		)
	elseif (RISCV_TOOLCHAIN)
		target_compile_definitions(riscv PRIVATE
			TARGETOS_Linux=1
			TCC_TARGET_RISCV64=1
		)
	elseif (CMAKE_HOST_UNIX)
		target_compile_definitions(riscv PRIVATE
			TARGETOS_Linux=1
			TCC_TARGET_X86_64=1
		)
	endif()
	target_include_directories(riscv PUBLIC
		"${CMAKE_CURRENT_BINARY_DIR}"
	)
endif()

if (RISCV_ASMJIT)
	# The emitter needs ujit's emit_3i() to be aliasing-correct on x86, which
	# upstream is not: AND/OR/XOR, the non-BMI2 shift fallback and SBound all
	# destroy src2 when the destination is the same register. The fork carries
	# the fix. Point RISCV_ASMJIT_SOURCE_DIR at a local checkout to build
	# against working-tree asmjit instead of fetching.
	set(RISCV_ASMJIT_REPOSITORY "https://github.com/fwsGonzo/asmjit.git"
		CACHE STRING "Git repository to fetch asmjit from")
	set(RISCV_ASMJIT_TAG "master"
		CACHE STRING "Git tag/branch of asmjit to fetch")
	set(RISCV_ASMJIT_SOURCE_DIR ""
		CACHE PATH "Local asmjit checkout to build against (overrides the fetch)")

	include(FetchContent)
	set(ASMJIT_STATIC ON CACHE BOOL "" FORCE)
	set(ASMJIT_NO_DEPRECATED ON CACHE BOOL "" FORCE)
	set(ASMJIT_TEST OFF CACHE BOOL "" FORCE)
	if (RISCV_ASMJIT_SOURCE_DIR)
		FetchContent_Declare(asmjit
			SOURCE_DIR "${RISCV_ASMJIT_SOURCE_DIR}"
		)
	else()
		FetchContent_Declare(asmjit
			GIT_REPOSITORY "${RISCV_ASMJIT_REPOSITORY}"
			GIT_TAG        "${RISCV_ASMJIT_TAG}"
		)
	endif()
	FetchContent_MakeAvailable(asmjit)
	# asmjit adds -fmerge-all-constants to its own sources in every non-Debug
	# config, which does not work with AddressSanitizer on GCC: the constexpr
	# lookup tables inside its always_inline helpers (RegUtils::signature_of()
	# and friends) get merged into shared .rodata objects, but GCC still emits
	# use-after-scope poisoning for the inlined scope. The first caller poisons
	# the merged table on the way out and every later read of it aborts with a
	# bogus "stack-use-after-scope" on a global.
	#if (NOT MSVC)
	#	target_compile_options(asmjit PRIVATE -fno-merge-all-constants)
	#endif()
	# NOTE: Do not set ASMJIT_NO_COMPILER: the Compiler API provides the
	# register allocator and the ABI handling that the emitter relies on.
	target_link_libraries(riscv PRIVATE asmjit::asmjit)
endif()

if (${CMAKE_PROJECT_NAME} STREQUAL "libriscv")
	install(TARGETS riscv)
	install(FILES
		${CMAKE_CURRENT_BINARY_DIR}/libriscv_settings.h
		DESTINATION include/${PROJECT_NAME}
	)
	install(FILES
		libriscv/cached_address.hpp
		libriscv/common.hpp
		libriscv/cpu.hpp
		libriscv/cpu_inline.hpp
		libriscv/debug.hpp
		libriscv/decoded_exec_segment.hpp
		libriscv/decoder_cache.hpp
		libriscv/elf.hpp
		libriscv/guest_datatypes.hpp
		libriscv/instr_helpers.hpp
		libriscv/instruction_counter.hpp
		libriscv/instruction_list.hpp
		libriscv/machine.hpp
		libriscv/machine_inline.hpp
		libriscv/machine_vmcall.hpp
		libriscv/memory.hpp
		libriscv/memory_helpers_paging.hpp
		libriscv/memory_inline.hpp
		libriscv/memory_inline_pages.hpp
		libriscv/mmap_cache.hpp
		libriscv/native_heap.hpp
		libriscv/page.hpp
		libriscv/prepared_call.hpp
		libriscv/registers.hpp
		libriscv/rvv_registers.hpp
		libriscv/riscvbase.hpp
		libriscv/rv32i_instr.hpp
		libriscv/rva.hpp
		libriscv/rvc.hpp
		libriscv/rvfd.hpp
		libriscv/rsp_server.hpp
		libriscv/shared_rodata.hpp
		libriscv/threads.hpp
		libriscv/types.hpp

		DESTINATION include/${PROJECT_NAME}
	)
	install(FILES
		libriscv/guest/guest_arena_object.hpp
		libriscv/guest/guest_common.hpp
		libriscv/guest/guest_cpp_common.hpp
		libriscv/guest/guest_cpp_hash.hpp
		libriscv/guest/guest_cpp_string.hpp
		libriscv/guest/guest_cpp_unordered_map.hpp
		libriscv/guest/guest_cpp_variant.hpp
		libriscv/guest/guest_cpp_vector.hpp
		libriscv/guest/guest_rust_attributes.hpp
		libriscv/guest/guest_rust_box.hpp
		libriscv/guest/guest_rust_common.hpp
		libriscv/guest/guest_rust_enum.hpp
		libriscv/guest/guest_rust_string.hpp
		libriscv/guest/guest_rust_vec.hpp

		DESTINATION include/${PROJECT_NAME}/guest
	)
	install(FILES
		libriscv/linux/rsp_server.hpp

		DESTINATION include/${PROJECT_NAME}/linux
	)
	install(FILES
		libriscv/posix/filedesc.hpp
		libriscv/posix/signals.hpp

		DESTINATION include/${PROJECT_NAME}/posix
	)
	install(FILES
		libriscv/util/buffer.hpp
		libriscv/util/function.hpp

		DESTINATION include/${PROJECT_NAME}/util
	)
	install(
		FILES ${CMAKE_CURRENT_BINARY_DIR}/libriscv.pc
		DESTINATION lib/pkgconfig
	)
endif()
