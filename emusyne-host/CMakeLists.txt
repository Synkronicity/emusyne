# Frontend-independent host execution backends. Keeping this outside either
# frontend lets headless correctness and GUI gameplay use the same runtime.

# macOS on AArch64 runs the machines under Apple's EL1 (hvf/); there the seam's definitions are
# hvf/el1_host_hvf.cpp. Every other host takes them from resident/el1_host.cpp: forwarders to WHP or
# KVM, or stubs.
set(_hvf_host OFF)
if(APPLE AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$")
    set(_hvf_host ON)
endif()
if(_hvf_host)
    set(_el1_host hvf/el1_host_hvf.cpp)
else()
    set(_el1_host resident/el1_host.cpp)
endif()
add_library(emusyne-el1-runtime STATIC
    ${_el1_host}
    hvf/el1_exception.cpp
    hvf/el1_physical.cpp
    hvf/el1_stage1.cpp
    hvf/el1_mapping_audit.cpp
    hvf/el1_heap_memory.cpp
    hvf/el1_identity_memory.cpp
    hvf/el1_code_memory.cpp)
if(_hvf_host)
    # HVF's table of the host interface (services.h).
    target_sources(emusyne-el1-runtime PRIVATE hvf/host_hvf.cpp)
endif()
target_compile_features(emusyne-el1-runtime PUBLIC cxx_std_23)
target_include_directories(emusyne-el1-runtime PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/resident
    ${CMAKE_CURRENT_SOURCE_DIR}/hvf ${CMAKE_CURRENT_SOURCE_DIR}/boards)
# helpers/test_env.h and the emusyne_build_config.h it reads, for the test-only switches.
target_include_directories(emusyne-el1-runtime PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src ${EMUSYNE_GENERATED_DIR})
target_include_directories(emusyne-el1-runtime SYSTEM PRIVATE
    ${CMAKE_SOURCE_DIR}/emusyne-lib/vendor/mimalloc/include
    ${CMAKE_SOURCE_DIR}/emusyne-lib/src/vendor/mir)

# SysV (ELF) .eh_frame caller-frame walk for X86::native_recovery::unwind_return_pc: the Linux
# analogue of the PE unwind walks (KVM resident backend, and the native-tier tests' process run).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$")
    add_library(emusyne-sysv-unwind STATIC linux/sysv_unwind.cpp)
    target_compile_features(emusyne-sysv-unwind PUBLIC cxx_std_23)
    target_include_directories(emusyne-sysv-unwind PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/linux)
    target_link_libraries(emusyne-sysv-unwind PUBLIC ${CMAKE_DL_LIBS})
endif()

# The Linux KVM resident runtime (kvm/): para's host on Linux, behind the el1 seam as WHP is on
# Windows. docs/KVM_RESIDENT_BACKEND.md.
if(TARGET emusyne-sysv-unwind)
    enable_language(ASM)
    add_library(emusyne-kvm-runtime STATIC kvm/kvm_runtime.cpp kvm/kvm_entry.S kvm/kvm_code_memory.cpp)
    target_compile_features(emusyne-kvm-runtime PUBLIC cxx_std_23)
    target_include_directories(emusyne-kvm-runtime PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/kvm)
    target_include_directories(emusyne-kvm-runtime SYSTEM PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src/vendor/mir)
    target_include_directories(emusyne-kvm-runtime PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src ${EMUSYNE_GENERATED_DIR})
    target_link_libraries(emusyne-kvm-runtime PUBLIC emusyne-sysv-unwind ${CMAKE_DL_LIBS})
    add_executable(kvm-guard-pages-smoke EXCLUDE_FROM_ALL resident/guard_pages_smoke.cpp)
    target_link_libraries(kvm-guard-pages-smoke PRIVATE emusyne-kvm-runtime)
    add_executable(kvm-vps-smoke EXCLUDE_FROM_ALL resident/vps_smoke.cpp)
    target_link_libraries(kvm-vps-smoke PRIVATE emusyne-kvm-runtime)
    target_compile_definitions(emusyne-el1-runtime PUBLIC EMUSYNE_HAS_KVM=1)
    target_compile_definitions(emusyne-lib PUBLIC NVXX_KEPT_VERTICES=1)
    target_link_libraries(emusyne-el1-runtime PUBLIC emusyne-kvm-runtime)
endif()

# The far end of an emulated network cable (component/net/link.h): a router on the host's sockets,
# on its own thread, for any machine with a network adapter.
add_library(emusyne-net STATIC net/router.cpp net/router.h)
target_compile_features(emusyne-net PUBLIC cxx_std_23)
target_include_directories(emusyne-net PUBLIC ${CMAKE_CURRENT_SOURCE_DIR} ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
if(WIN32)
    target_link_libraries(emusyne-net PUBLIC ws2_32 winmm)
endif()

# The resident glue of the built machines (cmake/EmusyneCores.cmake): the PC and the Xbox share
# hvf/pc_el1.cpp on macOS on AArch64 and boards/pc_el1_forwarders.cpp on every other host, the
# Dreamcast has dc_el1.cpp, the Xbox 360 x360_el1.cpp. With neither, frontends link an empty interface.
emusyne_core_selected(EMUSYNE_X86_MACHINES pc xbox)
emusyne_core_selected(EMUSYNE_DREAMCAST_MACHINE dreamcast)
emusyne_core_selected(EMUSYNE_XBOX360_MACHINE xbox360)
set(_resident_glue)
if(EMUSYNE_X86_MACHINES)
    if(_hvf_host)
        list(APPEND _resident_glue hvf/pc_el1.cpp)
    else()
        list(APPEND _resident_glue boards/pc_el1_forwarders.cpp)
    endif()
endif()
if(EMUSYNE_DREAMCAST_MACHINE)
    list(APPEND _resident_glue hvf/dc_el1.cpp)
endif()
if(EMUSYNE_XBOX360_MACHINE)
    list(APPEND _resident_glue hvf/x360_el1.cpp thread_placement.cpp)
endif()
if(EMUSYNE_X86_MACHINES AND TARGET emusyne-kvm-runtime)
    list(APPEND _resident_glue kvm/pc_kvm.cpp)
endif()
# The process host (process/): dynamic timing where the machine runs in this process with no resident
# VM, Linux and Android on AArch64.
set(_process_host OFF)
if(EMUSYNE_X86_MACHINES AND NOT APPLE AND CMAKE_SYSTEM_NAME MATCHES "^(Linux|Android)$" AND
   CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
    list(APPEND _resident_glue process/process_host.cpp process/pc_process.cpp)
    set(_process_host ON)
endif()
if(_resident_glue)
    add_library(emusyne-pc-el1 STATIC ${_resident_glue})
    target_link_libraries(emusyne-pc-el1 PUBLIC emusyne-el1-runtime emusyne-lib)
    target_include_directories(emusyne-pc-el1 PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    target_include_directories(emusyne-pc-el1 SYSTEM PRIVATE
        ${CMAKE_SOURCE_DIR}/emusyne-lib/src/vendor/mir)
    if(_process_host)
        target_compile_definitions(emusyne-pc-el1 PUBLIC EMUSYNE_HAS_PROCESS_HOST=1)
        target_include_directories(emusyne-pc-el1 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/process)
    endif()
else()
    add_library(emusyne-pc-el1 INTERFACE)
    target_link_libraries(emusyne-pc-el1 INTERFACE emusyne-el1-runtime emusyne-lib)
endif()

if(APPLE AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$")
    target_link_libraries(emusyne-el1-runtime PUBLIC "-framework Hypervisor")
endif()

# Attach the process-wide allocator override to the EXECUTABLE, not a static
# archive whose zone-registration constructor the linker could discard. This
# function is shared by frontends and the real-VM component tests. Merely
# linking the runtime does not enter EL1 or change a frontend's execution mode.
function(emusyne_enable_el1 target)
    target_link_libraries(${target} PRIVATE emusyne-el1-runtime)
    if(TARGET emusyne-whp-allocator)
        target_sources(${target} PRIVATE
            ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/whp/whp_new_delete.cpp
            ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/whp/whp_malloc.cpp
            ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/whp/whp_longjmp.cpp)
        target_link_libraries(${target} PRIVATE emusyne-whp-allocator)
        target_link_options(${target} PRIVATE -static-libstdc++ -static-libgcc "-Wl,-Map,$<TARGET_FILE:${target}>.map")
    endif()
    if(APPLE AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(arm64|aarch64)$")
        # First in the link, so mimalloc's zone takes over (a constructor, run in link order) before any
        # of the target's own static initializers: what libc allocates for them, atexit's blocks among
        # them, is then mimalloc's, which EL1 owns and which is never given back. Its static.c through
        # hvf/el1_allocator.c: each thread's heap from a pool in the executable's data (the VM's).
        get_target_property(_el1_sources ${target} SOURCES)
        set_property(TARGET ${target} PROPERTY SOURCES
            ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/hvf/el1_allocator.c
            ${CMAKE_SOURCE_DIR}/emusyne-lib/vendor/mimalloc/src/prim/osx/alloc-override-zone.c
            ${_el1_sources})
        target_include_directories(${target} SYSTEM PRIVATE
            ${CMAKE_SOURCE_DIR}/emusyne-lib/vendor/mimalloc/include)
        set_source_files_properties(
            ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/hvf/el1_allocator.c
            ${CMAKE_SOURCE_DIR}/emusyne-lib/vendor/mimalloc/src/prim/osx/alloc-override-zone.c
            TARGET_DIRECTORY ${target}
            # The allocator's own debug level is chosen explicitly: its level-2 default without
            # NDEBUG (assertions, padding, statistics) cost EL1 Debug runs a third of their time.
            PROPERTIES COMPILE_DEFINITIONS "MI_OSX_ZONE=1;MI_OSX_INTERPOSE=1;MI_MALLOC_OVERRIDE=1;$<IF:$<BOOL:${EMUSYNE_MI_DEBUG_FILL}>,MI_DEBUG=3,MI_DEBUG=0>" COMPILE_OPTIONS "-w")
        # Signed with EL1's entitlements, or a target's own that include them (EMUSYNE_ENTITLEMENTS: the GUI's,
        # with its microphone).
        set(_el1_entitlements ${CMAKE_CURRENT_FUNCTION_LIST_DIR}/hvf/el1.entitlements)
        set(_own_entitlements $<TARGET_PROPERTY:${target},EMUSYNE_ENTITLEMENTS>)
        add_custom_command(TARGET ${target} POST_BUILD
            COMMAND codesign --force --sign - --entitlements
                $<IF:$<BOOL:${_own_entitlements}>,${_own_entitlements},${_el1_entitlements}> $<TARGET_FILE:${target}>)
    endif()
    # Linux (the KVM resident runtime): the same allocator as the macOS EL1 build, overriding
    # malloc/free process-wide from the executable. glibc's arenas take a futex whenever the CPU
    # thread and the renderer/compile threads meet on one, and each contended futex from the VM is a
    # user-space exit; mimalloc's thread heaps and lock-free cross-thread frees take none.
    # MI_NO_THP: no madvise(MADV_HUGEPAGE) on its regions. Under the usual defrag=madvise (SteamOS) that
    # advice makes the first touch of a region page compact memory synchronously for a huge page, moving
    # guest RAM and its KVM mappings with it: 10-75 ms in whatever thread touched (Ninja Gaiden's pull job,
    # its vblanks waiting on it). THP=always still backs the regions when a huge page is free.
    if(TARGET emusyne-kvm-runtime)
        target_sources(${target} PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/vendor/mimalloc/src/static.c)
        target_include_directories(${target} SYSTEM PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/vendor/mimalloc/include)
        set_source_files_properties(${CMAKE_SOURCE_DIR}/emusyne-lib/vendor/mimalloc/src/static.c
            TARGET_DIRECTORY ${target}
            PROPERTIES COMPILE_DEFINITIONS "MI_MALLOC_OVERRIDE=1;MI_NO_THP=1;$<IF:$<BOOL:${EMUSYNE_MI_DEBUG_FILL}>,MI_DEBUG=3,MI_DEBUG=0>" COMPILE_OPTIONS "-w")
    endif()
endfunction()

# The Windows Hypervisor Platform: winhvplatform.h and the import library of WinHvPlatform.dll. mingw-w64 ships
# both; a Windows SDK has them as Include/<version>/um/WinHvPlatform.h and Lib/<version>/um/x64/WinHvPlatform.lib.
# Taken from the SDK version named here when it has them, else from the toolchain, else from the newest SDK.
if(WIN32 AND CMAKE_SIZEOF_VOID_P EQUAL 8 AND MINGW AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    set(EMUSYNE_WHP_SDK_ROOT "C:/Program Files (x86)/Windows Kits/10" CACHE PATH "Windows SDK root searched for WHP")
    set(EMUSYNE_WHP_SDK_VERSION "" CACHE STRING "Windows SDK version to take WHP from (empty: the toolchain's, else the newest SDK's)")
    set(_whp_include)
    set(_whp_library)
    set(_whp_source)
    macro(_emusyne_whp_try_sdk version)
        if(NOT _whp_library AND EXISTS "${EMUSYNE_WHP_SDK_ROOT}/Include/${version}/um/WinHvPlatform.h" AND
           EXISTS "${EMUSYNE_WHP_SDK_ROOT}/Lib/${version}/um/x64/WinHvPlatform.lib")
            set(_whp_include "${EMUSYNE_WHP_SDK_ROOT}/Include/${version}/um")
            set(_whp_library "${EMUSYNE_WHP_SDK_ROOT}/Lib/${version}/um/x64/WinHvPlatform.lib")
            set(_whp_source "Windows SDK ${version} in ${EMUSYNE_WHP_SDK_ROOT}")
        endif()
    endmacro()
    if(EMUSYNE_WHP_SDK_VERSION)
        _emusyne_whp_try_sdk("${EMUSYNE_WHP_SDK_VERSION}")
    endif()
    if(NOT _whp_library)
        include(CheckCXXSourceCompiles)
        set(CMAKE_REQUIRED_LIBRARIES winhvplatform)
        set(CMAKE_REQUIRED_QUIET ON)
        check_cxx_source_compiles([[
#include <windows.h>
#include <winhvplatform.h>
int main() {
    WHV_CAPABILITY capability;
    UINT32 written;
    return WHvGetCapability(WHvCapabilityCodeHypervisorPresent, &capability, sizeof(capability), &written) != S_OK;
}]] EMUSYNE_WHP_IN_TOOLCHAIN)
        unset(CMAKE_REQUIRED_LIBRARIES)
        unset(CMAKE_REQUIRED_QUIET)
        if(EMUSYNE_WHP_IN_TOOLCHAIN)
            set(_whp_library winhvplatform)
            set(_whp_source "the toolchain's winhvplatform.h and libwinhvplatform.a")
        else()
            unset(EMUSYNE_WHP_IN_TOOLCHAIN CACHE)
        endif()
    endif()
    file(GLOB _whp_sdk_headers "${EMUSYNE_WHP_SDK_ROOT}/Include/*/um/WinHvPlatform.h")
    set(_whp_sdk_versions)
    foreach(_whp_header IN LISTS _whp_sdk_headers)
        string(REGEX REPLACE "^.*/Include/([^/]+)/um/WinHvPlatform\\.h$" "\\1" _whp_version "${_whp_header}")
        list(APPEND _whp_sdk_versions "${_whp_version}")
    endforeach()
    list(SORT _whp_sdk_versions COMPARE NATURAL ORDER DESCENDING)
    foreach(_whp_version IN LISTS _whp_sdk_versions)
        _emusyne_whp_try_sdk("${_whp_version}")
    endforeach()
    if(_whp_library)
        message(STATUS "Windows Hypervisor Platform: ${_whp_source}")
        add_library(emusyne-whp-runtime STATIC
            whp/whp_runtime.cpp whp/whp_profile_stack.cpp whp/whp_stage1.cpp whp/whp_entry.S whp/whp_environment.cpp whp/whp_crt_thread.cpp whp/whp_stdio.cpp whp/whp_time.cpp whp/whp_sync.cpp whp/whp_exceptions.cpp whp/whp_crt_lifetime.cpp)
        target_compile_features(emusyne-whp-runtime PUBLIC cxx_std_23)
        target_include_directories(emusyne-whp-runtime PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/whp")
        target_include_directories(emusyne-whp-runtime PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src ${EMUSYNE_GENERATED_DIR})
        if(_whp_include)
            target_compile_options(emusyne-whp-runtime PRIVATE "SHELL:-idirafter \"${_whp_include}\"")
        endif()
        target_link_libraries(emusyne-whp-runtime PUBLIC "${_whp_library}" advapi32 delayimp)
        # WinHvPlatform.dll comes with the Windows Hypervisor Platform feature. Loaded only when a machine needs it
        # (whp::available looks for it first), Emusyne starts without the feature and says why where it matters.
        target_link_options(emusyne-whp-runtime INTERFACE "-Wl,--delayload=winhvplatform.dll")
        # The runtime owns libc++ system_clock even for standalone WHP probes.
        target_link_options(emusyne-whp-runtime INTERFACE "-Wl,--wrap=_ZNSt3__16chrono12system_clock3nowEv")
        # And its sleeps (whp_time.cpp: Windows' Sleep is a millisecond at best).
        target_link_options(emusyne-whp-runtime INTERFACE
                "-Wl,--wrap=_ZNSt3__111this_thread9sleep_forERKNS_6chrono8durationIxNS_5ratioILx1ELx1000000000EEEEE")
        add_library(emusyne-whp-allocator STATIC whp/whp_allocator.c)
        target_include_directories(emusyne-whp-allocator PUBLIC
            ${CMAKE_SOURCE_DIR}/emusyne-lib/vendor/mimalloc/include)
        target_compile_options(emusyne-whp-allocator PRIVATE -fno-emulated-tls -w)
        # Its commits in the heap's arena are the runtime's (whp_commit_memory).
        target_link_libraries(emusyne-whp-allocator PUBLIC emusyne-whp-runtime psapi bcrypt)
        add_library(emusyne-whp-code-memory STATIC whp/whp_code_memory.cpp)
        target_link_libraries(emusyne-whp-code-memory PUBLIC emusyne-whp-runtime)
        target_include_directories(emusyne-whp-code-memory PUBLIC
            ${CMAKE_SOURCE_DIR}/emusyne-lib/src/vendor/mir)
        target_include_directories(emusyne-whp-code-memory PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
        add_library(emusyne-whp-heap STATIC whp/whp_heap_memory.cpp)
        target_link_libraries(emusyne-whp-heap PUBLIC emusyne-whp-runtime emusyne-whp-allocator)
        target_include_directories(emusyne-whp-heap PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
        add_library(emusyne-pc-whp STATIC whp/pc_whp.cpp whp/whp_unwind.cpp whp/whp_unwind.S)
        target_link_libraries(emusyne-pc-whp PUBLIC emusyne-whp-runtime emusyne-whp-heap emusyne-whp-code-memory emusyne-lib)
        target_include_directories(emusyne-pc-whp PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src ${CMAKE_CURRENT_SOURCE_DIR}/boards)
        target_compile_definitions(emusyne-el1-runtime PUBLIC EMUSYNE_HAS_WHP=1)
        target_compile_definitions(emusyne-lib PUBLIC NVXX_KEPT_VERTICES=1)
        # el1_host's code memory is WHP's on every board, not only the PC's.
        target_link_libraries(emusyne-el1-runtime PUBLIC emusyne-whp-runtime emusyne-whp-heap emusyne-whp-code-memory)
        if(EMUSYNE_X86_MACHINES)
            target_link_libraries(emusyne-pc-el1 PUBLIC emusyne-pc-whp)
        endif()
        emusyne_core_selected(_whp_pc pc)
        if(_whp_pc)
            add_executable(whp-pc-smoke EXCLUDE_FROM_ALL
                whp/whp_pc_smoke.cpp whp/whp_new_delete.cpp whp/whp_malloc.cpp)
            target_link_libraries(whp-pc-smoke PRIVATE emusyne-pc-whp)
            target_include_directories(whp-pc-smoke PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
            # libc++ static, as in the frontends (emusyne_enable_el1): from its DLL a std::thread's state
            # (allocated here, by the override) went back to the CRT's heap at the thread's exit.
            target_link_options(whp-pc-smoke PRIVATE -static-libstdc++ -static-libgcc "-Wl,-Map,whp-pc-smoke.map")
        endif()
        add_executable(whp-arena-smoke EXCLUDE_FROM_ALL whp/whp_arena_smoke.cpp)
        target_link_libraries(whp-arena-smoke PRIVATE emusyne-whp-heap)
        emusyne_enable_el1(whp-arena-smoke)
        add_executable(whp-crt-smoke EXCLUDE_FROM_ALL whp/whp_crt_smoke.cpp)
        target_link_libraries(whp-crt-smoke PRIVATE emusyne-whp-runtime)
        emusyne_enable_el1(whp-crt-smoke)
        add_executable(whp-ci-fault-smoke EXCLUDE_FROM_ALL whp/whp_ci_fault_smoke.cpp)
        target_link_libraries(whp-ci-fault-smoke PRIVATE emusyne-whp-runtime)
        target_include_directories(whp-ci-fault-smoke PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
        target_link_options(whp-ci-fault-smoke PRIVATE -static-libstdc++ -static-libgcc -Wl,--gc-sections)
        emusyne_enable_el1(whp-ci-fault-smoke)
        add_executable(whp-x64-bank-smoke EXCLUDE_FROM_ALL
            whp/whp_x64_bank_smoke.cpp whp/whp_x64_bank_smoke.S)
        target_link_libraries(whp-x64-bank-smoke PRIVATE emusyne-whp-code-memory emusyne-x64-entry)
        target_include_directories(whp-x64-bank-smoke PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
        emusyne_enable_el1(whp-x64-bank-smoke)
        add_executable(whp-x64-mir-bridge-tests EXCLUDE_FROM_ALL
            ${CMAKE_SOURCE_DIR}/emusyne-tests/src/cpu-tests/x64_mir_bridge_tests.cpp)
        target_compile_definitions(whp-x64-mir-bridge-tests PRIVATE X64_BRIDGE_WHP=1)
        target_link_libraries(whp-x64-mir-bridge-tests PRIVATE
            emusyne-mir emusyne-x64-entry emusyne-whp-code-memory)
        target_include_directories(whp-x64-mir-bridge-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src ${EMUSYNE_GENERATED_DIR})
        emusyne_enable_el1(whp-x64-mir-bridge-tests)
        add_executable(whp-workpool-smoke EXCLUDE_FROM_ALL
            whp/whp_workpool_smoke.cpp ${CMAKE_SOURCE_DIR}/emusyne-lib/src/helpers/work_pool.cpp)
        target_link_libraries(whp-workpool-smoke PRIVATE emusyne-whp-code-memory emusyne-whp-heap)
        target_include_directories(whp-workpool-smoke PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
        emusyne_enable_el1(whp-workpool-smoke)
        add_executable(whp-code-smoke EXCLUDE_FROM_ALL whp/whp_code_smoke.cpp)
        target_link_libraries(whp-code-smoke PRIVATE emusyne-whp-code-memory emusyne-mir)
        emusyne_enable_el1(whp-code-smoke)
        add_executable(whp-profile-stack-tests EXCLUDE_FROM_ALL whp/whp_profile_stack_tests.cpp)
        target_link_libraries(whp-profile-stack-tests PRIVATE emusyne-whp-runtime)
        emusyne_enable_el1(whp-profile-stack-tests)
        add_executable(whp-runtime-smoke EXCLUDE_FROM_ALL whp/whp_runtime_smoke.cpp)
        target_link_libraries(whp-runtime-smoke PRIVATE emusyne-whp-runtime)
        emusyne_enable_el1(whp-runtime-smoke)
        add_executable(whp-guard-pages-smoke EXCLUDE_FROM_ALL resident/guard_pages_smoke.cpp)
        target_link_libraries(whp-guard-pages-smoke PRIVATE emusyne-whp-runtime)
        emusyne_enable_el1(whp-guard-pages-smoke)
        add_executable(whp-vps-smoke EXCLUDE_FROM_ALL resident/vps_smoke.cpp)
        target_link_libraries(whp-vps-smoke PRIVATE emusyne-whp-runtime)
        emusyne_enable_el1(whp-vps-smoke)
        add_executable(whp-stage1-smoke EXCLUDE_FROM_ALL whp/whp_stage1_smoke.cpp)
        target_link_libraries(whp-stage1-smoke PRIVATE emusyne-whp-runtime)
        emusyne_enable_el1(whp-stage1-smoke)
        target_include_directories(whp-stage1-smoke PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src ${EMUSYNE_GENERATED_DIR})
        add_executable(whp-pc-alias-smoke EXCLUDE_FROM_ALL whp/whp_pc_alias_smoke.cpp)
        target_link_libraries(whp-pc-alias-smoke PRIVATE emusyne-pc-whp)
        target_include_directories(whp-pc-alias-smoke PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
        emusyne_enable_el1(whp-pc-alias-smoke)
        add_executable(whp-heap-smoke EXCLUDE_FROM_ALL whp/whp_heap_smoke.cpp)
        target_link_libraries(whp-heap-smoke PRIVATE emusyne-whp-runtime emusyne-whp-allocator)
        target_link_options(whp-heap-smoke PRIVATE "-Wl,-Map,whp-heap-smoke.map")
        emusyne_enable_el1(whp-heap-smoke)
    elseif(EMUSYNE_X86_MACHINES)
        if(NOT _whp_sdk_versions)
            set(_whp_sdk_versions "none")
        endif()
        string(REPLACE ";" ", " _whp_sdk_versions "${_whp_sdk_versions}")
        message(WARNING
            "No Windows Hypervisor Platform (WHP) found: the PC and Xbox will not run in this build.\n"
            "Looked for winhvplatform.h and libwinhvplatform.a in the toolchain (${CMAKE_CXX_COMPILER}), and for "
            "Include/<version>/um/WinHvPlatform.h with Lib/<version>/um/x64/WinHvPlatform.lib in the Windows SDK "
            "under EMUSYNE_WHP_SDK_ROOT (${EMUSYNE_WHP_SDK_ROOT}; versions with the header: ${_whp_sdk_versions}).\n"
            "llvm-mingw has both files. With another toolchain, install the Windows SDK "
            "(winget install -e --id Microsoft.WindowsSDK.10.0.26100) and configure again.")
    endif()
elseif(WIN32 AND EMUSYNE_X86_MACHINES)
    message(WARNING
        "No Windows Hypervisor Platform (WHP) in this build: it is built only with the 64-bit clang-mingw toolchain "
        "(llvm-mingw), so the PC and Xbox will not run.")
endif()
