cmake_minimum_required(VERSION 3.31.0)

# --- macOS: prefer real upstream (Homebrew) clang for the SH-4 interpreter's and x86 recompiler's fast dispatch ---
# Apple clang SILENTLY disables the preserve_none tail-dispatch (see sh4_interpreter_opcodes.h), making the
# cached interpreter ~4x slower (uncached-like; Soul Calibur ~120 MIPS instead of ~600). If the user hasn't
# pinned a compiler, auto-pick Homebrew LLVM so a fresh `cmake -B build` is fast by default. Existing build
# dirs (compiler already cached) are left alone -- the post-project() warning below catches those.
if(APPLE AND NOT DEFINED CMAKE_CXX_COMPILER AND NOT DEFINED ENV{CXX} AND NOT DEFINED CMAKE_TOOLCHAIN_FILE)
    find_program(EMUSYNE_BREW_CLANGXX clang++ PATHS /opt/homebrew/opt/llvm/bin /usr/local/opt/llvm/bin NO_DEFAULT_PATH)
    find_program(EMUSYNE_BREW_CLANG   clang   PATHS /opt/homebrew/opt/llvm/bin /usr/local/opt/llvm/bin NO_DEFAULT_PATH)
    if(EMUSYNE_BREW_CLANGXX AND EMUSYNE_BREW_CLANG)
        set(CMAKE_C_COMPILER   "${EMUSYNE_BREW_CLANG}"   CACHE FILEPATH "C compiler (auto: Homebrew LLVM for preserve_none)")
        set(CMAKE_CXX_COMPILER "${EMUSYNE_BREW_CLANGXX}" CACHE FILEPATH "C++ compiler (auto: Homebrew LLVM for preserve_none)")
        message(STATUS "emusyne: auto-selected Homebrew clang for the SH-4 and x86 preserve_none fast dispatch: ${EMUSYNE_BREW_CLANGXX}")
    endif()
endif()

project(emusyne-emu C CXX ASM)
include(CTest)

# The project has no C++ modules. Left to scan for them, CMake 4.5 also sets up `import std` from the standard
# library's modules manifest, and apt.llvm.org's libc++ (the Linux Docker image's) lists module sources it does not
# install (/lib/share/libc++/v1/std.cppm): the generate step fails ("No SOURCES given to target:
# @cmake_cxx_std@synth_0", issue #111).
set(CMAKE_CXX_SCAN_FOR_MODULES OFF)

# Explicit opt-out for the hard compiler guard below. Default OFF = refuse anything but upstream clang>=21.
# Set -DEMUSYNE_ALLOW_SLOW_COMPILER=ON to CONFIGURE / CLEAN / BUILD with Apple clang or older clang anyway
# (e.g. to clean an old IDE build dir, let an IDE index, or make a one-off debug build). The cached
# interpreter then drops preserve_none -> ~4x slower, but stays correct.
option(EMUSYNE_ALLOW_SLOW_COMPILER "Allow a non-clang>=21 compiler (Apple/older clang); ~4x slower SH-4, slower x86 recompiler" OFF)

# --- HARD guard: require real upstream Clang >= 21 (the SH-4 and x86 preserve_none fast dispatch needs it). ---
# Apple clang miscompiles preserve_none and older clang lacks it -> a ~4x-slower, uncached-like interpreter.
# Refuse to configure rather than silently build a crippled emulator (override: EMUSYNE_ALLOW_SLOW_COMPILER).
# Mirrors the #error in sh4_interpreter_opcodes.h so both the build system and the compiler enforce it.
if(NOT (CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND CMAKE_CXX_COMPILER_VERSION VERSION_GREATER_EQUAL 21))
    if(EMUSYNE_ALLOW_SLOW_COMPILER)
        message(WARNING
            "emusyne: configuring with ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION} because "
            "EMUSYNE_ALLOW_SLOW_COMPILER=ON. The SH-4 cached interpreter and the x86 recompiler drop preserve_none; the SH-4 runs "
            "~4x slower (Soul Calibur ~122 MIPS vs 516). Use upstream clang>=21 for the fast path.")
        add_compile_definitions(EMUSYNE_ALLOW_SLOW_COMPILER)
    else()
        message(FATAL_ERROR
            "\n==================================================================\n"
            "emusyne requires upstream Clang >= 21 -- got ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}.\n"
            "The SH-4 cached interpreter and the x86 recompiler need musttail + preserve_none; Apple clang\n"
            "MISCOMPILES preserve_none and older/other compilers lack it -> ~4x slower\n"
            "(Soul Calibur 122 MIPS vs 516). Build refused.\n"
            "Fix (macOS) -- use a FRESH build dir:\n"
            "  brew install llvm\n"
            "  cmake -S . -B <build-dir> -G Ninja \\\n"
            "    -DCMAKE_C_COMPILER=/opt/homebrew/opt/llvm/bin/clang \\\n"
            "    -DCMAKE_CXX_COMPILER=/opt/homebrew/opt/llvm/bin/clang++\n"
            "Or, to CONFIGURE/CLEAN/build with this compiler anyway (slow path):\n"
            "  cmake -S . -B <build-dir> -DEMUSYNE_ALLOW_SLOW_COMPILER=ON\n"
            "==================================================================\n")
    endif()
endif()

# A signed char everywhere: x86-64 and Apple's AArch64, the hosts the code is written and tested on,
# have one; Linux and Android on AArch64 default to unsigned, under which a char holding -1 holds 255
# (MIR's AArch64 opcode parser never ended its hex digits: an endless loop at the first compile).
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$" AND NOT APPLE)
    add_compile_options(-fsigned-char)
endif()

option(EMUSYNE_DREAMCAST "Build Dreamcast targets" OFF)
option(EMUSYNE_ASAN "Enable AddressSanitizer" OFF)
option(EMUSYNE_AUDIO_CAPTURE
       "Build the audio watch: stderr lines for late, dropped and misplaced audio frames" OFF)
if(EMUSYNE_AUDIO_CAPTURE)
    # For every target: it adds fields to audio_output_ring.
    add_compile_definitions(EMUSYNE_AUDIO_CAPTURE)
endif()
option(EMUSYNE_PC_LOCKSTEP_DIAG
       "Build the PC interpreter/JIT memory-access capture instrumentation" OFF)
option(EMUSYNE_PC_MEMORY_TIMING
       "Build observational CI P6 cache/TLB diagnostics (no guest timing feedback)" OFF)
option(EMUSYNE_PC_NATIVE_LINKED_CI_DIAG
       "Build PC native artifacts as CI-executing wrappers while retaining native links/boundaries" OFF)
option(EMUSYNE_PC_SCHEDULER_DIAG
       "Build opt-in PC scheduler deadline diagnostics (excluded from benchmarks)" OFF)
option(EMUSYNE_PC_EVENT_PROFILE
       "Build the PC scheduler event-boundary profiler" OFF)
option(EMUSYNE_PC_AUDIO_STATE_PROFILE
       "Build the PC per-frame audio mutation/barrier profiler" OFF)
option(EMUSYNE_PC_NONRAM_CENSUS
       "Build the PC CPU non-RAM/MMIO access census" OFF)
option(EMUSYNE_PC_FETCH_A_PROFILE
       "Build counters for the instruction-fetch A-bit convergence cache" OFF)
# These experiments have no implementation. Fail explicitly for old command lines/caches
# which still request them instead of silently producing a different execution policy.
foreach(retired_pc_option IN ITEMS
        EMUSYNE_PC_NATIVE_EAGER_INVALIDATION
        EMUSYNE_PC_NATIVE_EAGER_EXACT_SPAN
        EMUSYNE_PC_NATIVE_EAGER_QUARANTINE
        EMUSYNE_PC_NATIVE_HOST_DISPATCH_CI_OWNER
        EMUSYNE_PC_NATIVE_HOST_DISPATCH_TWO_PLANE
        EMUSYNE_PC_NATIVE_HOST_DISPATCH_ONE_PLANE
        EMUSYNE_PC_CI_HOST_DISPATCH_CI_OWNER_LINK
)
    if(${retired_pc_option})
        message(FATAL_ERROR "${retired_pc_option} was retired; use the standard dispatch/invalidation policy")
    endif()
endforeach()
option(EMUSYNE_YMF262_ACTIVE_SKIP
       "Skip silent YMF262 operators and use an all-idle timebase-only path" OFF)
option(EMUSYNE_PC_AUDIO_PER_SAMPLE
       "Opt in to experimental PC per-sample audio scheduling instead of normal frame/I/O catch-up" OFF)
mark_as_advanced(EMUSYNE_PC_AUDIO_PER_SAMPLE)
# An old build directory must not silently re-enable the expensive path.
if(DEFINED EMUSYNE_PC_AUDIO_FRAME_CATCHUP)
    message(STATUS "Ignoring retired EMUSYNE_PC_AUDIO_FRAME_CATCHUP; audio catch-up is the default. Per-sample requires EMUSYNE_PC_AUDIO_PER_SAMPLE=ON.")
    unset(EMUSYNE_PC_AUDIO_FRAME_CATCHUP CACHE)
endif()
option(EMUSYNE_PC_CI_RUNTIME_PROFILES
       "Build x86 CI/TLB/flag and native-to-C runtime profiling instrumentation" OFF)
option(EMUSYNE_PC_NATIVE_RAW_BLOCK_BASE
       "Load raw read/write aperture bases once per compiled native block" OFF)
option(EMUSYNE_PC_NATIVE_X87_D9_SIMPLE_CONST_INLINE
       "Inline exact D9 FLD1/FLDZ pushes in mode-2 native x87 blocks" OFF)
option(EMUSYNE_PC_CODE_WRITE_PROFILE
       "Build per-frame decoded-code-page write and protection-fault instrumentation" OFF)
option(EMUSYNE_PC_CODE_WRITE_CENSUS
       "Build the x86 code-write, block-entry and dispatch-publication census; the PC_CODE_WRITE_CENSUS environment variable turns it on" OFF)
option(EMUSYNE_PC_CHURN_CENSUS
       "Build the x86 block churn and native-to-C seam counters (printed with PC_BENCH_PROGRESS_EVERY)" OFF)
option(EMUSYNE_PC_IRQ_CENSUS
       "Build the PC interrupt census (PIT and PIC edge, merge and ack counts, IRQ0 edge-to-ack latency) and the ATA command counters, printed at teardown" OFF)
option(EMUSYNE_XBOX_DIAG
       "Build the Xbox diagnostics: stall watch (XBOX_STALL_MS), EIP census (XBOX_EIP_CENSUS), GPU register time, APU window and DSP JIT helper counts" OFF)
option(EMUSYNE_PC_NATIVE_CCALL_PROFILE
       "Build the x86 native-tier dynamic C-trampoline census" OFF)
option(EMUSYNE_PC_GLIDE_TEXTURE_PROFILE
       "Build the PC Glide texture copy/decode/cache census" OFF)
if(APPLE OR WIN32)
    set(EMUSYNE_BUILD_GUI_DEFAULT ON)
else()
    set(EMUSYNE_BUILD_GUI_DEFAULT OFF)
endif()
option(EMUSYNE_BUILD_GUI "Build Emusyne GUI" ${EMUSYNE_BUILD_GUI_DEFAULT})
option(EMUSYNE_BUILD_VULKAN "Build the Vulkan renderer module (emusyne-vulkan)" ${EMUSYNE_BUILD_GUI_DEFAULT})

# Local third-party dependency directory (SDL3, MoltenVK, ...) shared by the Vulkan renderer module
# and the GUI/headless executables that link it.
set(EMUSYNE_LOCAL_LIBS_DIR "$ENV{HOME}/dev/libs" CACHE PATH "Local dependency directory")
set(EMUSYNE_SDL3_LIBRARY "SDL3" CACHE STRING "SDL3 library name or path")

if(EMUSYNE_ASAN)
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -fsanitize=address -fno-omit-frame-pointer -O1")
    set(CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fsanitize=address -fno-omit-frame-pointer -O1")
endif()

# Define DEBUG in Debug build
set(CMAKE_C_FLAGS_DEBUG "${CMAKE_C_FLAGS_DEBUG} -DDEBUG")

# Executables keep only the code and data their call graphs reach: every core is in one library,
# and an executable uses a fraction of it (213 MB GUI -> 116 MB with nothing else changed).
option(EMUSYNE_DEAD_STRIP "Drop unreferenced functions and data from executables" ON)
if(EMUSYNE_DEAD_STRIP AND NOT (EMUSYNE_DREAMCAST OR CMAKE_SYSTEM_NAME STREQUAL "Dreamcast"))
    if(APPLE)
        add_link_options(-Wl,-dead_strip)
        # Nothing looks up our executables' symbols by name (dladdr reads the symbol table, not
        # the exports), and exporting every global cost the GUI a 9 MB exports trie and strings.
        string(APPEND CMAKE_EXE_LINKER_FLAGS " -Wl,-no_exported_symbols")
    elseif(NOT MSVC)
        add_compile_options(-ffunction-sections -fdata-sections)
        add_link_options(-Wl,--gc-sections)
    endif()
endif()

# A Linux executable systems older than the build machine run (SteamOS, a Flatpak's runtime): libc++
# linked in (SteamOS has none), and the glibc symbols the build machine's glibc versioned after theirs
# bound to their first versions (helpers/glibc_compat.cpp). SDL3 and the Vulkan loader stay the
# system's.
option(EMUSYNE_LINUX_DIST "Linux: an executable older systems (SteamOS) run: libc++ linked in, newer glibc symbols bound to earlier versions" OFF)
set(EMUSYNE_LINUX_DIST_ACTIVE OFF)
if(EMUSYNE_LINUX_DIST AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    set(EMUSYNE_LINUX_DIST_ACTIVE ON)
    # libc++ and its ABI library both static, at the link line's end (they need each other's symbols
    # in that order); the driver's own -lc++ dropped. Kept out of the executable's exports (-rdynamic
    # exports our own names, for the crash handler): RADV, the Steam overlay and MangoHud then find
    # their C++ runtime, not ours. emusyne-lib carries the glibc wrappers and their --wrap list.
    add_link_options(-nostdlib++ -Wl,--exclude-libs=libc++.a:libc++abi.a)
    string(APPEND CMAKE_CXX_STANDARD_LIBRARIES " -Wl,-Bstatic -lc++ -lc++abi -Wl,-Bdynamic")
endif()
# The C driver given as the C++ compiler (-DCMAKE_CXX_COMPILER=clang or gcc, not clang++ or g++) compiles C++ but names
# neither the C++ standard library nor the maths library at the link: every program ends in thousands of undefined references
# to std:: (Arch Linux, clang with libc++). The library the sources are compiled against is named at each link's end then.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT EMUSYNE_LINUX_DIST_ACTIVE)
    set(_emusyne_cxx_library_named OFF)
    foreach(_emusyne_library IN LISTS CMAKE_CXX_IMPLICIT_LINK_LIBRARIES)
        if(_emusyne_library MATCHES "c\\+\\+")
            set(_emusyne_cxx_library_named ON)
        endif()
    endforeach()
    if(NOT _emusyne_cxx_library_named)
        include(CheckCXXSourceCompiles)
        check_cxx_source_compiles("#include <version>\n#ifndef _LIBCPP_VERSION\n#error not libc++\n#endif\nint main() { return 0; }"
                                  EMUSYNE_COMPILES_AGAINST_LIBCXX)
        if(EMUSYNE_COMPILES_AGAINST_LIBCXX)
            string(APPEND CMAKE_CXX_STANDARD_LIBRARIES " -lc++ -lm")
        else()
            string(APPEND CMAKE_CXX_STANDARD_LIBRARIES " -lstdc++ -lm")
        endif()
        message(STATUS "emusyne: ${CMAKE_CXX_COMPILER} links no C++ standard library by itself (a C driver?):${CMAKE_CXX_STANDARD_LIBRARIES} named at each link")
    endif()
endif()
# An executable built EMUSYNE_LINUX_DIST needs no glibc newer than this: a newer one fails the build
# (cmake/glibc_floor.cmake, after each link) rather than the systems it is for.
set(EMUSYNE_LINUX_DIST_GLIBC_FLOOR "2.38")
function(emusyne_linux_dist_check target)
    if(EMUSYNE_LINUX_DIST_ACTIVE)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND ${CMAKE_COMMAND} -DFILE=$<TARGET_FILE:${target}> -DFLOOR=${EMUSYNE_LINUX_DIST_GLIBC_FLOOR}
                    -DOBJDUMP=${CMAKE_OBJDUMP} -P ${CMAKE_SOURCE_DIR}/cmake/glibc_floor.cmake
            VERBATIM)
    endif()
endfunction()

# Android: the C and C++ laid out and inlined by a profile of real gameplay (emusyne-android/pgo; its
# refresh.sh remakes it). A function changed since the profile just goes without its share.
if(ANDROID)
    option(EMUSYNE_PGO_GENERATE "Android: instrument, for emusyne-android/pgo/refresh.sh" OFF)
    set(EMUSYNE_PGO_PROFILE "${CMAKE_SOURCE_DIR}/emusyne-android/pgo/xbox-quest.profdata" CACHE FILEPATH
        "Android: the profile to compile with; empty for none")
    if(EMUSYNE_PGO_GENERATE)
        add_compile_options(-fprofile-generate)
        add_link_options(-fprofile-generate)
    elseif(EMUSYNE_PGO_PROFILE AND EXISTS "${EMUSYNE_PGO_PROFILE}")
        # The hash in the flags: a new profile at the same path rebuilds all it shapes.
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${EMUSYNE_PGO_PROFILE}")
        file(SHA256 "${EMUSYNE_PGO_PROFILE}" emusyne_pgo_hash)
        add_compile_options(-fprofile-use=${EMUSYNE_PGO_PROFILE} -DEMUSYNE_PGO_HASH=${emusyne_pgo_hash}
            -Wno-profile-instr-unprofiled -Wno-profile-instr-out-of-date -Wno-backend-plugin)
    endif()
endif()

# Which cores this build includes (EMUSYNE_CORES) and the product it makes of them.
include(cmake/EmusyneCores.cmake)
include(cmake/EmusyneProduct.cmake)

if(EMUSYNE_DREAMCAST OR CMAKE_SYSTEM_NAME STREQUAL "Dreamcast")
    add_compile_definitions(FOR_DREAMCAST)

    add_compile_options(
            -Os
            -ffunction-sections
            -fdata-sections
    )

    add_link_options(
            -Wl,--gc-sections
    )
endif()

add_subdirectory(emusyne-lib)

if(EMUSYNE_DREAMCAST OR CMAKE_SYSTEM_NAME STREQUAL "Dreamcast")
    add_subdirectory(emusyne-cast)
else()
    # miniz, once for every program: the front ends' zip and .emachine code, the qcow2 library's inflater and
    # libchdr's zlib codec. Defined before libchdr is added, so libchdr links this copy instead of building its
    # own cut-down one, whose tinfl_* would clash with this copy's at link time.
    set(EMUSYNE_MINIZ_DIR ${CMAKE_SOURCE_DIR}/emusyne-gui/vendor/miniz)
    add_library(miniz STATIC
            ${EMUSYNE_MINIZ_DIR}/miniz.c
            ${EMUSYNE_MINIZ_DIR}/miniz_tdef.c
            ${EMUSYNE_MINIZ_DIR}/miniz_tinfl.c
            ${EMUSYNE_MINIZ_DIR}/miniz_zip.c)
    target_include_directories(miniz PUBLIC
            ${EMUSYNE_MINIZ_DIR}
            ${CMAKE_SOURCE_DIR}/emusyne-frontend/src)  # miniz_export.h
    set_target_properties(miniz PROPERTIES C_STANDARD 11 POSITION_INDEPENDENT_CODE ON)

    add_subdirectory(emusyne-host)
    if(EMUSYNE_BUILD_VULKAN)
        add_subdirectory(emusyne-vulkan)
    endif()
    if(EMUSYNE_BUILD_GUI)
        add_subdirectory(emusyne-gui)
    endif()

    if(BUILD_TESTING)
        # Legacy process tests require an explicit target build and --legacy.
        add_subdirectory(emusyne-tests EXCLUDE_FROM_ALL)
    endif()

    # Both front ends link it; after emusyne-gui, which adds libchdr when it is built.
    add_subdirectory(emusyne-frontend)
    add_subdirectory(emusyne-headless)

    # The test programs that the default build leaves out (emusyne-tests' all, which ctest lists and cannot run unbuilt; of the
    # others, most need a VM or a machine of their own): built by one name, or they stop compiling with nobody the wiser.
    set(_unlisted_tests)
    foreach(_directory emusyne-host emusyne-headless)
        get_property(_targets DIRECTORY ${_directory} PROPERTY BUILDSYSTEM_TARGETS)
        foreach(_target IN LISTS _targets)
            get_target_property(_type ${_target} TYPE)
            get_target_property(_excluded ${_target} EXCLUDE_FROM_ALL)
            if(_type STREQUAL "EXECUTABLE" AND _excluded)
                list(APPEND _unlisted_tests ${_target})
            endif()
        endforeach()
    endforeach()
    if(BUILD_TESTING)
        get_property(_targets DIRECTORY emusyne-tests PROPERTY BUILDSYSTEM_TARGETS)
        foreach(_target IN LISTS _targets)
            get_target_property(_type ${_target} TYPE)
            # (emusyne-tests itself, the legacy process tests, is written for POSIX.)
            get_target_property(_lacks_core ${_target} EMUSYNE_LACKS_CORE)
            if(_type STREQUAL "EXECUTABLE" AND NOT _lacks_core AND NOT (WIN32 AND _target STREQUAL "emusyne-tests"))
                list(APPEND _unlisted_tests ${_target})
            endif()
        endforeach()
    endif()
    if(_unlisted_tests)
        add_custom_target(unlisted-tests DEPENDS ${_unlisted_tests})
    endif()
endif()
