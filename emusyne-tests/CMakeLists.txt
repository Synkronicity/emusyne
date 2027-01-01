set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(EMUSYNE_PC_MEMORY_TIMING)
    add_executable(x86-memory-observer-tests src/system-tests/x86_memory_observer_tests.cpp)
    target_link_libraries(x86-memory-observer-tests PRIVATE emusyne-pc-el1)
    emusyne_enable_el1(x86-memory-observer-tests)
    target_include_directories(x86-memory-observer-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET x86-memory-observer-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
endif()

add_executable(x86-region-tests src/system-tests/x86_region_tests.cpp)
target_include_directories(x86-region-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src ${EMUSYNE_GENERATED_DIR})
target_compile_definitions(x86-region-tests PRIVATE PC_LOCKSTEP_DIAG=1)
set_property(TARGET x86-region-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
if(BUILD_TESTING)
    add_test(NAME x86-region COMMAND x86-region-tests)
    set_tests_properties(x86-region PROPERTIES LABELS "x86;offline;diagnostic" TIMEOUT 30)
endif()

# An x86 test builds only where the CPUs it runs are (emusyne_x86_built): the Pentium-class ones come
# with PC (Pentium+), the 8086-486 with PC (Early).
emusyne_x86_built(_tests_x86_every)
emusyne_x86_built(_tests_x86_pentium v80586 v80686_p2 v80686_p3)
emusyne_x86_built(_tests_x86_fastmem v80386 v80486 v80586)

if(_tests_x86_pentium)
    add_executable(x86-region-decode-tests src/system-tests/x86_region_decode_tests.cpp)
    target_link_libraries(x86-region-decode-tests PRIVATE emusyne-lib)
    target_include_directories(x86-region-decode-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET x86-region-decode-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    add_executable(x86-wait-call-tests src/cpu-tests/x86_wait_call_tests.cpp)
    target_link_libraries(x86-wait-call-tests PRIVATE emusyne-lib)
    target_include_directories(x86-wait-call-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET x86-wait-call-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
endif()

if(MINGW)
    add_executable(roundevenf-smoke src/system-tests/roundevenf_smoke.c)
    target_link_libraries(roundevenf-smoke PRIVATE emusyne-mir)
    target_compile_options(roundevenf-smoke PRIVATE -fno-builtin-roundevenf)
endif()

if(TARGET emusyne-x64-entry)
    add_executable(x64-pinned-mir-tests src/cpu-tests/x64_pinned_mir_tests.cpp)
    target_link_libraries(x64-pinned-mir-tests PRIVATE emusyne-mir emusyne-x64-entry)
    target_include_directories(x64-pinned-mir-tests PRIVATE
        ${CMAKE_SOURCE_DIR}/emusyne-lib/src ${CMAKE_SOURCE_DIR}/emusyne-lib/src/vendor/mir ${EMUSYNE_GENERATED_DIR})
    add_executable(x64-mir-bridge-tests src/cpu-tests/x64_mir_bridge_tests.cpp)
    target_link_libraries(x64-mir-bridge-tests PRIVATE emusyne-mir emusyne-x64-entry)
    target_include_directories(x64-mir-bridge-tests PRIVATE
        ${CMAKE_SOURCE_DIR}/emusyne-lib/src ${CMAKE_SOURCE_DIR}/emusyne-lib/src/vendor/mir ${EMUSYNE_GENERATED_DIR})
    add_test(NAME x64-pinned-mir COMMAND x64-pinned-mir-tests)
    add_test(NAME x64-mir-bridge COMMAND x64-mir-bridge-tests)
    set_tests_properties(x64-pinned-mir x64-mir-bridge PROPERTIES LABELS "x86;offline" TIMEOUT 120)
endif()

set(SOURCE_LIST
        #"src/cpu-test-generators/sh4_test_generator.c"
        #"src/cpu-test-generators/sh4_test_generator.h"
        #"src/cpu-test-generators/myrandom.h"
        #"src/cpu-test-generators/myrandom.c"
        "src/cpu-tests/arm7tdmi_tests.cpp"
        "src/cpu-tests/arm7tdmi_tests.h"
        "src/cpu-tests/cpu-test-helpers.cpp"
        "src/cpu-tests/cpu-test-helpers.h"
        #"src/cpu-tests/json_tests.c"
        #"src/cpu-tests/json_tests.h"
        #"src/cpu-tests/huc6280_tests.c"
        "src/cpu-tests/m6502_tests.cpp"
        "src/cpu-tests/m6502_tests.h"
        "src/cpu-tests/rfb.cpp"
        "src/cpu-tests/rfb.h"
        # sh4-tests.cpp references SH4::core::cycles; test_sh4() is gated off. Excluded until ported.
        #"src/cpu-tests/sh4-tests.cpp"
        #"src/cpu-tests/sh4-tests.h"
        "src/cpu-tests/sm83-tests.cpp"
        "src/cpu-tests/sm83-tests.h"
        "src/cpu-tests/spc700_tests.cpp"
        "src/cpu-tests/spc700_tests.h"
        #"src/cpu-tests/wdc65816_tests.c"
        #"src/cpu-tests/wdc65816_tests.h"
        "src/cpu-tests/x86_tests.cpp"
        "src/cpu-tests/x86_tests.h"
        "src/cpu-tests/x86_486_tests.cpp"
        "src/cpu-tests/x86_486_tests.h"
        "src/cpu-tests/x86_fastmem_tests.cpp"
        "src/cpu-tests/x86_fastmem_tests.h"
        "src/cpu-tests/x86_native_tests.cpp"
        "src/cpu-tests/x86_native_tests.h"
        "src/cpu-tests/z80-tests.cpp"
        "src/cpu-tests/z80-tests.h"
        #"src/helper-tests/scheduler-tests.c"
        #"src/helper-tests/scheduler-tests.h"
        #"src/helper-tests/dasm-range-tests.c"
        #"src/helper-tests/dasm-range-tests.h"
        "src/emusyne-tests.cpp"
        "src/emusyne-tests.h"
        #"src/z80_drag_race.c"
        #"src/z80_drag_race.h"
        ".editorconfig"
        src/cpu-tests/arm7tdmi_cached_tests.cpp
        src/cpu-tests/arm7tdmi_cached_tests.h
        src/cpu-tests/cdp1802_tests.cpp
        src/cpu-tests/cdp1802_tests.h
        src/cpu-tests/r3000_tests.cpp
        src/cpu-tests/r3000_tests.h
        src/cpu-tests/tlcs900h_tests.cpp
        src/cpu-tests/tlcs900h_tests.h
        src/cpu-tests/m680x0-tests.cpp
        src/cpu-tests/m680x0-tests.h
)

# macOS runs the native-tier suite under EL1 (el1-x86-native-tests), not in this process.
if(APPLE)
    list(REMOVE_ITEM SOURCE_LIST "src/cpu-tests/x86_native_tests.cpp")
endif()
# The x86 suites run every x86 CPU: a build without them all (no PC) leaves them out.
if(NOT _tests_x86_every)
    list(REMOVE_ITEM SOURCE_LIST "src/cpu-tests/x86_tests.cpp" "src/cpu-tests/x86_486_tests.cpp"
         "src/cpu-tests/x86_fastmem_tests.cpp" "src/cpu-tests/x86_native_tests.cpp")
endif()
add_executable(emusyne-tests ${SOURCE_LIST})
if(_tests_x86_every)
    target_compile_definitions(emusyne-tests PRIVATE EMUSYNE_TESTS_X86=1)
else()
    target_compile_definitions(emusyne-tests PRIVATE EMUSYNE_TESTS_X86=0)
endif()

# The native-tier suite has its own runner, apart from the monolithic test binary.
# macOS runs this suite under EL1 as el1-x86-native-tests (emusyne-headless).
if(NOT APPLE AND _tests_x86_every)
    add_executable(x86-native-tests
            "src/cpu-tests/x86_native_tests.cpp"
            "src/cpu-tests/x86_native_main.cpp")
    target_link_libraries(x86-native-tests PRIVATE emusyne-lib)
    if(TARGET emusyne-sysv-unwind)
        target_link_libraries(x86-native-tests PRIVATE emusyne-sysv-unwind)
    endif()
    if(WIN32 AND MINGW)
        target_sources(x86-native-tests PRIVATE src/cpu-tests/windows_mir_jret.S)
        target_link_options(x86-native-tests PRIVATE "-Wl,-Map,$<TARGET_FILE:x86-native-tests>.map")
    endif()
    target_include_directories(x86-native-tests PRIVATE
            ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    # stencil.h (stencil-constant32) includes mir.h.
    target_include_directories(x86-native-tests SYSTEM PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src/vendor/mir)
    set_property(TARGET x86-native-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
endif()

if(_tests_x86_fastmem)
    add_executable(x86-fastmem-tests
            "src/cpu-tests/x86_fastmem_tests.cpp"
            "src/cpu-tests/x86_fastmem_main.cpp")
    target_link_libraries(x86-fastmem-tests PRIVATE emusyne-lib)
    target_include_directories(x86-fastmem-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET x86-fastmem-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
endif()

add_executable(x87-unit-tests "src/cpu-tests/x87_unit_tests.cpp")
target_link_libraries(x87-unit-tests PRIVATE emusyne-lib)
target_include_directories(x87-unit-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set_property(TARGET x87-unit-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)

add_executable(audio-ring-smoke "src/audio-tests/audio_ring_smoke.cpp")
target_include_directories(audio-ring-smoke PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set_property(TARGET audio-ring-smoke PROPERTY COMPILE_WARNING_AS_ERROR ON)

add_executable(head-pose-smoke "src/audio-tests/head_pose_smoke.cpp")
target_include_directories(head-pose-smoke PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-gui/src ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set_property(TARGET head-pose-smoke PROPERTY COMPILE_WARNING_AS_ERROR ON)

# The C64 runs on its interpreter alone, so its smoke test is an ordinary process test.
emusyne_core_selected(_tests_c64 commodore64)
if(_tests_c64)
    add_executable(c64-vic2-smoke "src/system-tests/c64_vic2_smoke.cpp")
    target_link_libraries(c64-vic2-smoke PRIVATE emusyne-lib)
    target_include_directories(c64-vic2-smoke PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET c64-vic2-smoke PROPERTY COMPILE_WARNING_AS_ERROR ON)
endif()

add_executable(ymf262-smoke "src/audio-tests/ymf262_smoke.cpp")
target_link_libraries(ymf262-smoke PRIVATE emusyne-lib)
target_include_directories(ymf262-smoke PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set_property(TARGET ymf262-smoke PROPERTY COMPILE_WARNING_AS_ERROR ON)

add_executable(pc-fastmem-runs-test "src/system-tests/pc_fastmem_runs_test.cpp")
target_include_directories(pc-fastmem-runs-test PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set_property(TARGET pc-fastmem-runs-test PROPERTY COMPILE_WARNING_AS_ERROR ON)

add_executable(pc-ram-protection-test "src/system-tests/pc_ram_protection_test.cpp")
target_include_directories(pc-ram-protection-test PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set_property(TARGET pc-ram-protection-test PROPERTY COMPILE_WARNING_AS_ERROR ON)

# The RAM write log's armed marks, with a host of the test's own.
add_executable(ram-write-log-tests "src/helper-tests/ram_write_log_tests.cpp")
target_link_libraries(ram-write-log-tests PRIVATE emusyne-lib)
target_include_directories(ram-write-log-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set_property(TARGET ram-write-log-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)

add_executable(host-memory-layer-test "src/system-tests/host_memory_layer_test.cpp")
target_include_directories(host-memory-layer-test PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set_property(TARGET host-memory-layer-test PROPERTY COMPILE_WARNING_AS_ERROR ON)
# The same with a slot per 4-byte instruction (SLOT_SHIFT 1), as a fixed-width guest binds it.
add_executable(host-memory-layer-word-test "src/system-tests/host_memory_layer_test.cpp")
target_include_directories(host-memory-layer-word-test PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
target_compile_definitions(host-memory-layer-word-test PRIVATE LAYER_TEST_SLOT_SHIFT=1)
set_property(TARGET host-memory-layer-word-test PROPERTY COMPILE_WARNING_AS_ERROR ON)
# The same with four vCPUs, as a guest with several hardware threads binds it.
add_executable(host-memory-layer-vcpus-test "src/system-tests/host_memory_layer_test.cpp")
target_include_directories(host-memory-layer-vcpus-test PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
target_compile_definitions(host-memory-layer-vcpus-test PRIVATE LAYER_TEST_VCPUS=4)
set_property(TARGET host-memory-layer-vcpus-test PROPERTY COMPILE_WARNING_AS_ERROR ON)
# The four-vCPU test under the thread sanitizer, where the toolchain has one.
if(NOT WIN32 AND CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    add_executable(host-memory-layer-tsan-test "src/system-tests/host_memory_layer_test.cpp")
    target_include_directories(host-memory-layer-tsan-test PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    target_compile_definitions(host-memory-layer-tsan-test PRIVATE LAYER_TEST_VCPUS=4)
    target_compile_options(host-memory-layer-tsan-test PRIVATE -fsanitize=thread -O1 -g)
    target_link_options(host-memory-layer-tsan-test PRIVATE -fsanitize=thread)
    set_property(TARGET host-memory-layer-tsan-test PROPERTY COMPILE_WARNING_AS_ERROR ON)
endif()

add_executable(resident-mappings-test "src/system-tests/resident_mappings_test.cpp")
target_include_directories(resident-mappings-test PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src
    ${CMAKE_SOURCE_DIR}/emusyne-host/boards)
set_property(TARGET resident-mappings-test PROPERTY COMPILE_WARNING_AS_ERROR ON)

add_executable(dynamic-switch-smoke "src/system-tests/dynamic_switch_smoke.cpp")
target_include_directories(dynamic-switch-smoke PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set_property(TARGET dynamic-switch-smoke PROPERTY COMPILE_WARNING_AS_ERROR ON)

add_executable(dynamic-grid-smoke "src/system-tests/dynamic_grid_smoke.cpp")
target_include_directories(dynamic-grid-smoke PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set_property(TARGET dynamic-grid-smoke PROPERTY COMPILE_WARNING_AS_ERROR ON)

add_executable(dynamic-pacer-smoke "src/system-tests/dynamic_pacer_smoke.cpp")
target_include_directories(dynamic-pacer-smoke PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set_property(TARGET dynamic-pacer-smoke PROPERTY COMPILE_WARNING_AS_ERROR ON)

add_executable(net-router-smoke "src/system-tests/net_router_smoke.cpp")
target_link_libraries(net-router-smoke PRIVATE emusyne-net)
set_property(TARGET net-router-smoke PROPERTY COMPILE_WARNING_AS_ERROR ON)

add_executable(pc-dynamic-clock-smoke "src/system-tests/pc_dynamic_clock_smoke.cpp")
target_link_libraries(pc-dynamic-clock-smoke PRIVATE emusyne-lib)
target_include_directories(pc-dynamic-clock-smoke PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set_property(TARGET pc-dynamic-clock-smoke PROPERTY COMPILE_WARNING_AS_ERROR ON)

if(TARGET emusyne-mir)
    if(WIN32)
        add_executable(mir-licm-shared-dag-smoke EXCLUDE_FROM_ALL
            "${CMAKE_SOURCE_DIR}/emusyne-lib/src/vendor/mir/mir-tests/licm-shared-dag.c")
        target_link_libraries(mir-licm-shared-dag-smoke PRIVATE emusyne-mir)
    endif()
    add_executable(x86-cold-exit-sharing-smoke "src/system-tests/x86_cold_exit_sharing_smoke.cpp")
    target_link_libraries(x86-cold-exit-sharing-smoke PRIVATE emusyne-mir)
    target_include_directories(x86-cold-exit-sharing-smoke PRIVATE
        ${CMAKE_SOURCE_DIR}/emusyne-lib/src ${CMAKE_SOURCE_DIR}/emusyne-lib/src/vendor/mir)
    set_property(TARGET x86-cold-exit-sharing-smoke PROPERTY COMPILE_WARNING_AS_ERROR ON)
    add_executable(mir-threaded-global-join-smoke
        "${CMAKE_SOURCE_DIR}/emusyne-lib/src/vendor/mir/mir-tests/threaded-global-join.c")
    target_link_libraries(mir-threaded-global-join-smoke PRIVATE emusyne-mir)
    target_include_directories(mir-threaded-global-join-smoke PRIVATE
        ${CMAKE_SOURCE_DIR}/emusyne-lib/src/vendor/mir)
    set_property(TARGET mir-threaded-global-join-smoke PROPERTY COMPILE_WARNING_AS_ERROR ON)
    add_executable(mir-label-scaling-smoke "src/system-tests/mir_label_scaling_smoke.c")
    target_link_libraries(mir-label-scaling-smoke PRIVATE emusyne-mir)
    target_include_directories(mir-label-scaling-smoke PRIVATE
            ${CMAKE_SOURCE_DIR}/emusyne-lib/src/vendor/mir)
    set_property(TARGET mir-label-scaling-smoke PROPERTY COMPILE_WARNING_AS_ERROR ON)
    add_executable(mir-branch-range-smoke "src/system-tests/mir_branch_range_smoke.c")
    target_link_libraries(mir-branch-range-smoke PRIVATE emusyne-mir)
    target_include_directories(mir-branch-range-smoke PRIVATE
            ${CMAKE_SOURCE_DIR}/emusyne-lib/src/vendor/mir)
    set_property(TARGET mir-branch-range-smoke PROPERTY COMPILE_WARNING_AS_ERROR ON)
    add_executable(mir-pstate-loop-smoke "src/system-tests/mir_pstate_loop_smoke.c")
    target_link_libraries(mir-pstate-loop-smoke PRIVATE emusyne-mir)
    target_include_directories(mir-pstate-loop-smoke PRIVATE
            ${CMAKE_SOURCE_DIR}/emusyne-lib/src/vendor/mir)
    set_property(TARGET mir-pstate-loop-smoke PROPERTY COMPILE_WARNING_AS_ERROR ON)
    add_executable(mir-bitfield-insert-smoke "src/system-tests/mir_bitfield_insert_smoke.c")
    target_link_libraries(mir-bitfield-insert-smoke PRIVATE emusyne-mir)
    target_include_directories(mir-bitfield-insert-smoke PRIVATE
            ${CMAKE_SOURCE_DIR}/emusyne-lib/src/vendor/mir)
    set_property(TARGET mir-bitfield-insert-smoke PROPERTY COMPILE_WARNING_AS_ERROR ON)
    add_executable(mir-x87-compare-smoke "src/system-tests/mir_x87_compare_smoke.c")
    target_link_libraries(mir-x87-compare-smoke PRIVATE emusyne-mir)
    target_include_directories(mir-x87-compare-smoke PRIVATE
            ${CMAKE_SOURCE_DIR}/emusyne-lib/src/vendor/mir)
    set_property(TARGET mir-x87-compare-smoke PROPERTY COMPILE_WARNING_AS_ERROR ON)
    add_executable(mir-alloc-order-smoke "src/system-tests/mir_alloc_order_smoke.c")
    target_include_directories(mir-alloc-order-smoke PRIVATE
            ${CMAKE_SOURCE_DIR}/emusyne-lib/src/vendor/mir)
    set_property(TARGET mir-alloc-order-smoke PROPERTY COMPILE_WARNING_AS_ERROR ON)
    add_executable(mir-burst-scratch-smoke "src/system-tests/mir_burst_scratch_smoke.c")
    add_executable(mir-logical-immediate-smoke "src/system-tests/mir_logical_immediate_smoke.c")
    target_link_libraries(mir-logical-immediate-smoke PRIVATE emusyne-mir)
    target_include_directories(mir-logical-immediate-smoke PRIVATE
            ${CMAKE_SOURCE_DIR}/emusyne-lib/src/vendor/mir)
    set_property(TARGET mir-logical-immediate-smoke PROPERTY COMPILE_WARNING_AS_ERROR ON)
    target_link_libraries(mir-burst-scratch-smoke PRIVATE emusyne-mir)
    target_include_directories(mir-burst-scratch-smoke PRIVATE
            ${CMAKE_SOURCE_DIR}/emusyne-lib/src/vendor/mir)
    set_property(TARGET mir-burst-scratch-smoke PROPERTY COMPILE_WARNING_AS_ERROR ON)
    add_executable(mir-thunk-prefix-smoke "src/system-tests/mir_thunk_prefix_smoke.c")
    target_link_libraries(mir-thunk-prefix-smoke PRIVATE emusyne-mir)
    target_include_directories(mir-thunk-prefix-smoke PRIVATE
            ${CMAKE_SOURCE_DIR}/emusyne-lib/src/vendor/mir)
    set_property(TARGET mir-thunk-prefix-smoke PROPERTY COMPILE_WARNING_AS_ERROR ON)
endif()

add_executable(pc-storage-smoke "src/system-tests/pc_storage_smoke.cpp")
target_link_libraries(pc-storage-smoke PRIVATE emusyne-lib)
target_include_directories(pc-storage-smoke PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set_property(TARGET pc-storage-smoke PROPERTY COMPILE_WARNING_AS_ERROR ON)

add_executable(hardware-catalog-smoke "src/system-tests/hardware_catalog_smoke.cpp")
target_link_libraries(hardware-catalog-smoke PRIVATE emusyne-lib)
target_include_directories(hardware-catalog-smoke PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set_property(TARGET hardware-catalog-smoke PROPERTY COMPILE_WARNING_AS_ERROR ON)

add_executable(hardware-session-smoke "src/system-tests/hardware_session_smoke.cpp")
target_link_libraries(hardware-session-smoke PRIVATE emusyne-lib)
target_include_directories(hardware-session-smoke PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set_property(TARGET hardware-session-smoke PROPERTY COMPILE_WARNING_AS_ERROR ON)

add_executable(catalog-overscan-smoke "src/system-tests/catalog_overscan_smoke.cpp")
target_link_libraries(catalog-overscan-smoke PRIVATE emusyne-lib)
target_include_directories(catalog-overscan-smoke PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set_property(TARGET catalog-overscan-smoke PROPERTY COMPILE_WARNING_AS_ERROR ON)

add_executable(input-record-smoke "src/system-tests/input_record_smoke.cpp")
target_link_libraries(input-record-smoke PRIVATE emusyne-lib)

target_include_directories(input-record-smoke PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set_property(TARGET input-record-smoke PROPERTY COMPILE_WARNING_AS_ERROR ON)

add_executable(scheduler-identity-smoke
        "src/system-tests/scheduler_identity_smoke.cpp")
target_link_libraries(scheduler-identity-smoke PRIVATE emusyne-lib)
target_include_directories(scheduler-identity-smoke PRIVATE
        ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set_property(TARGET scheduler-identity-smoke
        PROPERTY COMPILE_WARNING_AS_ERROR ON)

# CMake 3.24 adds CMAKE_COMPILE_WARNING_AS_ERROR; it is ignored on lower versions.
set_property(TARGET emusyne-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)

include_directories(${CMAKE_SOURCE_DIR}/emusyne-lib/src ${CMAKE_SOURCE_DIR}/emusyne-tests/lib)

# Compiler-specific options
if (CMAKE_CXX_COMPILER_ID STREQUAL "AppleClang")
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Werror")
elseif (CMAKE_CXX_COMPILER_ID STREQUAL "Clang") # Linux Clang
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Werror -Wno-format")
    target_link_libraries(emusyne-tests PRIVATE m) # link against maths library (-lm) for sh4_interpreter_opcodes.c sqrt/sqrtf
elseif (CMAKE_CXX_COMPILER_ID STREQUAL "GNU") # GCC
    set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Werror -Wno-format -Wno-unused-result")
    target_link_libraries(emusyne-tests PRIVATE m) # link against maths library (-lm) for sh4_interpreter_opcodes.c sqrt/sqrtf
elseif (CMAKE_CXX_COMPILER_ID STREQUAL "MSVC")
    target_compile_options(
        emusyne-tests
        PRIVATE

        # TODO: Remove these and fix all warnings
        /wd4244 # warning C4244: '=': conversion from 'u64' to 'u8', possible loss of data
        /wd4018 # warning C4018: '<': signed/unsigned mismatch
        /wd4101 # warning C4101: 'pc2': unreferenced local variable
    )

    # Allow use of portable fopen (fopen_s is Windows only)
	target_compile_definitions(emusyne-tests PUBLIC _CRT_SECURE_NO_WARNINGS)
else()
	message(FATAL_ERROR, "Unknown compiler")
endif()

link_directories(${CMAKE_SOURCE_DIR}/emusyne-tests/lib)

target_link_libraries(emusyne-tests PRIVATE emusyne-lib)# jansson)

install(TARGETS emusyne-tests RUNTIME DESTINATION bin)

# Define grouping for source files in IDE project generation. This is just for Visual Studio IDE convenience.
# Without this, all .cpp files are in the "Source Files" filter, and all .h files are in the "Header files" filter.
source_group(TREE ${CMAKE_CURRENT_SOURCE_DIR} FILES ${SOURCE_LIST}) # Requires CMake 3.8

# Unit tests that run no guest code through the JIT: ordinary processes on every host.
set(_process_unit_tests hardware-catalog-smoke hardware-session-smoke input-record-smoke catalog-overscan-smoke
    audio-ring-smoke head-pose-smoke ymf262-smoke pc-dynamic-clock-smoke dynamic-switch-smoke dynamic-grid-smoke dynamic-pacer-smoke pc-fastmem-runs-test pc-ram-protection-test ram-write-log-tests host-memory-layer-test host-memory-layer-word-test host-memory-layer-vcpus-test host-memory-layer-tsan-test resident-mappings-test x86-cold-exit-sharing-smoke net-router-smoke c64-vic2-smoke
    x86-region-decode-tests x86-wait-call-tests x86-fastmem-tests x87-unit-tests)
if(BUILD_TESTING)
    foreach(target IN LISTS _process_unit_tests)
        if(TARGET ${target})
            add_test(NAME ${target} COMMAND ${target})
        endif()
    endforeach()
endif()

# CPU execution tests exercise the old process backend. Pure graph/model tests
# execute no guest instructions and do not need a backend override.
get_property(_legacy_test_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(target IN LISTS _legacy_test_targets)
    get_target_property(kind ${target} TYPE)
    if(kind STREQUAL "EXECUTABLE" AND
       NOT target STREQUAL "x86-memory-observer-tests" AND
       NOT target STREQUAL "x86-region-tests" AND
       NOT target STREQUAL "pc-storage-smoke" AND
       NOT target STREQUAL "scheduler-identity-smoke" AND
       NOT target IN_LIST _process_unit_tests)
        target_sources(${target} PRIVATE src/legacy_test_guard.cpp)
    endif()
endforeach()

# Xenia's PowerPC instruction tests on the Xbox 360's CPU core. That core has no EL1 backend:
# its in-process interpreter is the backend, so it runs without --legacy. The vectors come from
# tools/ppc_xenia_tests.py into ~/dev/ppc_xenia; without them the test skips.
emusyne_core_selected(_tests_xbox360 xbox360)
if(_tests_xbox360)
    add_executable(ppc-xenia-tests "src/cpu-tests/ppc_xenia_tests.cpp")
    target_link_libraries(ppc-xenia-tests PRIVATE emusyne-lib)
    target_include_directories(ppc-xenia-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET ppc-xenia-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    # A PPC::core (~550 KB) on the stack in main: past Windows' 1 MB default stack.
    if(MINGW)
        target_link_options(ppc-xenia-tests PRIVATE -Wl,--stack,8388608)
    endif()
    if(BUILD_TESTING)
        add_test(NAME ppc-xenia COMMAND ppc-xenia-tests)
        set_tests_properties(ppc-xenia PROPERTIES LABELS "cpu;offline" TIMEOUT 300 SKIP_RETURN_CODE 77)
        # The same vectors with the direct JIT tier's native code, against the interpreter (--jit:
        # AArch64 hosts; elsewhere it skips).
        add_test(NAME ppc-xenia-jit COMMAND ppc-xenia-tests --jit)
        set_tests_properties(ppc-xenia-jit PROPERTIES LABELS "cpu;offline" TIMEOUT 300 SKIP_RETURN_CODE 77)
    endif()
    # The finder of a function's blocks (jit/ppc_region.h): what it says instructions read and write, against the interpreter.
    add_executable(ppc-region-tests "src/cpu-tests/ppc_region_tests.cpp")
    target_link_libraries(ppc-region-tests PRIVATE emusyne-lib)
    target_include_directories(ppc-region-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET ppc-region-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    if(BUILD_TESTING)
        add_test(NAME ppc-region COMMAND ppc-region-tests)
        set_tests_properties(ppc-region PROPERTIES LABELS "cpu;offline" TIMEOUT 120)
    endif()
    # LZX, which the console's own files are packed with, on streams made by hand.
    add_executable(lzx-tests "src/helper-tests/lzx_tests.cpp")
    target_include_directories(lzx-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET lzx-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    if(BUILD_TESTING)
        add_test(NAME lzx COMMAND lzx-tests)
        set_tests_properties(lzx PROPERTIES LABELS "offline" TIMEOUT 60)
    endif()
    # LZMA, which some games' archives are packed with, on streams a reference packer made.
    add_executable(lzma-tests "src/helper-tests/lzma_tests.cpp")
    target_include_directories(lzma-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET lzma-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    if(BUILD_TESTING)
        add_test(NAME lzma COMMAND lzma-tests)
        set_tests_properties(lzma PROPERTIES LABELS "offline" TIMEOUT 60)
    endif()
    # LZO1X, which Unreal Engine 3 packs its packages with, on streams written out by hand.
    add_executable(lzo-tests "src/helper-tests/lzo_tests.cpp")
    target_include_directories(lzo-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET lzo-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    if(BUILD_TESTING)
        add_test(NAME lzo COMMAND lzo-tests)
        set_tests_properties(lzo PROPERTIES LABELS "offline" TIMEOUT 60)
    endif()
    # The hypervisors' SHA-1 run natively: SHA-1 itself, and with hypervisor images (X360_HV_IMAGES)
    # their own update and transform on the interpreter against the native ones and the cycle model.
    add_executable(x360-sha-hook-tests "src/cpu-tests/xbox360_sha_hook_tests.cpp")
    target_link_libraries(x360-sha-hook-tests PRIVATE emusyne-lib)
    target_include_directories(x360-sha-hook-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET x360-sha-hook-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    if(BUILD_TESTING)
        add_test(NAME x360-sha-hook COMMAND x360-sha-hook-tests)
        set_tests_properties(x360-sha-hook PROPERTIES LABELS "cpu;offline" TIMEOUT 120)
    endif()
    # The PowerPC core's floating point: the FPSCR, rounding, NaNs, conversions and interrupts.
    add_executable(ppc-fpu-tests "src/cpu-tests/ppc_fpu_tests.cpp")
    target_link_libraries(ppc-fpu-tests PRIVATE emusyne-lib)
    target_include_directories(ppc-fpu-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET ppc-fpu-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    # A PPC::core (~550 KB) on the stack in main: past Windows' 1 MB default stack.
    if(MINGW)
        target_link_options(ppc-fpu-tests PRIVATE -Wl,--stack,8388608)
    endif()
    if(BUILD_TESTING)
        add_test(NAME ppc-fpu COMMAND ppc-fpu-tests)
        set_tests_properties(ppc-fpu PROPERTIES LABELS "cpu;offline" TIMEOUT 60)
    endif()
    # The PowerPC core's vector unit: VSCR, saturation, non-Java mode, VMX128's forms and packs.
    add_executable(ppc-vmx-tests "src/cpu-tests/ppc_vmx_tests.cpp")
    target_link_libraries(ppc-vmx-tests PRIVATE emusyne-lib)
    target_include_directories(ppc-vmx-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET ppc-vmx-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    # A PPC::core (~550 KB) on the stack in main: past Windows' 1 MB default stack.
    if(MINGW)
        target_link_options(ppc-vmx-tests PRIVATE -Wl,--stack,8388608)
    endif()
    if(BUILD_TESTING)
        add_test(NAME ppc-vmx COMMAND ppc-vmx-tests)
        set_tests_properties(ppc-vmx PROPERTIES LABELS "cpu;offline" TIMEOUT 60)
    endif()
    # The shared EHCI host controller with no device attached.
    add_executable(ehci-tests "src/system-tests/ehci_tests.cpp")
    target_link_libraries(ehci-tests PRIVATE emusyne-lib)
    target_include_directories(ehci-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET ehci-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    if(BUILD_TESTING)
        add_test(NAME ehci COMMAND ehci-tests)
        set_tests_properties(ehci PROPERTIES LABELS "usb;offline" TIMEOUT 30)
    endif()
    # The Xbox 360 audio controller's engines over a descriptor ring.
    add_executable(xbox360-audio-tests "src/system-tests/xbox360_audio_tests.cpp")
    target_link_libraries(xbox360-audio-tests PRIVATE emusyne-lib)
    target_include_directories(xbox360-audio-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET xbox360-audio-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    if(BUILD_TESTING)
        add_test(NAME xbox360-audio COMMAND xbox360-audio-tests)
        set_tests_properties(xbox360-audio PROPERTIES LABELS "xbox360;offline" TIMEOUT 30)
    endif()
    # An Xbox 360 built for an install from J-Runner with Extras' package: the keyvault always, the whole console
    # where EMUSYNE_X360_PACKAGE names the zip.
    add_executable(xbox360-setup-tests "src/system-tests/xbox360_setup_tests.cpp")
    target_link_libraries(xbox360-setup-tests PRIVATE emusyne-frontend emusyne-lib)
    target_include_directories(xbox360-setup-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src
        ${CMAKE_SOURCE_DIR}/emusyne-lib/vendor/nanosha256)
    set_property(TARGET xbox360-setup-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    if(BUILD_TESTING)
        add_test(NAME xbox360-setup COMMAND xbox360-setup-tests)
        set_tests_properties(xbox360-setup PROPERTIES LABELS "xbox360;offline" TIMEOUT 60)
    endif()
    # The Xbox 360's settings written into its flash.
    add_executable(xbox360-disc-reader-tests "src/system-tests/xbox360_disc_reader_tests.cpp")
    target_include_directories(xbox360-disc-reader-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET xbox360-disc-reader-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    if(BUILD_TESTING)
        add_test(NAME xbox360-disc-reader COMMAND xbox360-disc-reader-tests)
        set_tests_properties(xbox360-disc-reader PROPERTIES LABELS "xbox360;offline" TIMEOUT 30)
    endif()
    add_executable(xbox360-flip-catcher-tests "src/system-tests/xbox360_flip_catcher_tests.cpp")
    target_include_directories(xbox360-flip-catcher-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET xbox360-flip-catcher-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    if(BUILD_TESTING)
        add_test(NAME xbox360-flip-catcher COMMAND xbox360-flip-catcher-tests)
        set_tests_properties(xbox360-flip-catcher PROPERTIES LABELS "xbox360;offline" TIMEOUT 30)
    endif()
    add_executable(xbox360-wait-loop-tests "src/system-tests/xbox360_wait_loop_tests.cpp")
    target_link_libraries(xbox360-wait-loop-tests PRIVATE emusyne-lib)
    target_include_directories(xbox360-wait-loop-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET xbox360-wait-loop-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    # PPC::cores on the stack: past Windows' 1 MB default stack.
    if(MINGW)
        target_link_options(xbox360-wait-loop-tests PRIVATE -Wl,--stack,8388608)
    endif()
    if(BUILD_TESTING)
        add_test(NAME xbox360-wait-loop COMMAND xbox360-wait-loop-tests)
        set_tests_properties(xbox360-wait-loop PROPERTIES LABELS "xbox360;offline" TIMEOUT 30)
    endif()
    add_executable(xenos-shader-scan-tests "src/system-tests/xbox360_xenos_shader_scan_tests.cpp")
    target_link_libraries(xenos-shader-scan-tests PRIVATE emusyne-lib)
    target_include_directories(xenos-shader-scan-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET xenos-shader-scan-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    if(BUILD_TESTING)
        add_test(NAME xenos-shader-scan COMMAND xenos-shader-scan-tests)
        set_tests_properties(xenos-shader-scan PROPERTIES LABELS "xbox360;offline" TIMEOUT 30)
    endif()
    add_executable(xbox360-settings-tests "src/system-tests/xbox360_settings_tests.cpp")
    target_link_libraries(xbox360-settings-tests PRIVATE emusyne-lib)
    target_include_directories(xbox360-settings-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET xbox360-settings-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    if(BUILD_TESTING)
        add_test(NAME xbox360-settings COMMAND xbox360-settings-tests)
        set_tests_properties(xbox360-settings PROPERTIES LABELS "xbox360;offline" TIMEOUT 30)
    endif()
    # The Xbox 360's hard drive image preparation.
    add_executable(xbox360-hdd-tests "src/system-tests/xbox360_hdd_tests.cpp")
    target_link_libraries(xbox360-hdd-tests PRIVATE emusyne-lib)
    target_include_directories(xbox360-hdd-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET xbox360-hdd-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    if(BUILD_TESTING)
        add_test(NAME xbox360-hdd COMMAND xbox360-hdd-tests)
        set_tests_properties(xbox360-hdd PROPERTIES LABELS "xbox360;offline" TIMEOUT 30)
    endif()
    # The XMA decoder: frames built from known coefficients, and the decoder's contexts.
    add_executable(xma-tests "src/system-tests/xma_tests.cpp")
    target_link_libraries(xma-tests PRIVATE emusyne-lib)
    target_include_directories(xma-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET xma-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    if(BUILD_TESTING)
        add_test(NAME xma COMMAND xma-tests)
        set_tests_properties(xma PROPERTIES LABELS "xbox360;offline" TIMEOUT 30)
    endif()
    # The Xbox 360 wired controller as a USB device.
    add_executable(xbox360-controller-tests "src/system-tests/xbox360_controller_tests.cpp")
    target_link_libraries(xbox360-controller-tests PRIVATE emusyne-lib)
    target_include_directories(xbox360-controller-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET xbox360-controller-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    if(BUILD_TESTING)
        add_test(NAME xbox360-controller COMMAND xbox360-controller-tests)
        set_tests_properties(xbox360-controller PROPERTIES LABELS "xbox360;offline" TIMEOUT 30)
    endif()
    # The Xbox 360's Fast Ethernet controller with its cable unplugged.
    add_executable(xbox360-ethernet-tests "src/system-tests/xbox360_ethernet_tests.cpp")
    target_link_libraries(xbox360-ethernet-tests PRIVATE emusyne-lib)
    target_include_directories(xbox360-ethernet-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET xbox360-ethernet-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    if(BUILD_TESTING)
        add_test(NAME xbox360-ethernet COMMAND xbox360-ethernet-tests)
        set_tests_properties(xbox360-ethernet PROPERTIES LABELS "xbox360;offline" TIMEOUT 30)
    endif()
    # The Xenos GPU's display line counter and viewport size.
    add_executable(xbox360-gpu-display-tests "src/system-tests/xbox360_gpu_display_tests.cpp")
    target_link_libraries(xbox360-gpu-display-tests PRIVATE emusyne-lib)
    target_include_directories(xbox360-gpu-display-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET xbox360-gpu-display-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    if(BUILD_TESTING)
        add_test(NAME xbox360-gpu-display COMMAND xbox360-gpu-display-tests)
        set_tests_properties(xbox360-gpu-display PROPERTIES LABELS "xbox360;offline" TIMEOUT 30)
    endif()
    # Xenos's command processor: the ring, PM4 packets, writebacks and waits.
    add_executable(xbox360-xenos-cp-tests "src/system-tests/xbox360_xenos_cp_tests.cpp")
    target_link_libraries(xbox360-xenos-cp-tests PRIVATE emusyne-lib)
    target_include_directories(xbox360-xenos-cp-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET xbox360-xenos-cp-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    if(BUILD_TESTING)
        add_test(NAME xbox360-xenos-cp COMMAND xbox360-xenos-cp-tests)
        set_tests_properties(xbox360-xenos-cp PROPERTIES LABELS "xbox360;offline" TIMEOUT 30)
    endif()
    # Xenos's EDRAM link: its register bus, the training's eye and the CRC ports.
    add_executable(xbox360-xenos-edram-tests "src/system-tests/xbox360_xenos_edram_tests.cpp")
    target_link_libraries(xbox360-xenos-edram-tests PRIVATE emusyne-lib)
    target_include_directories(xbox360-xenos-edram-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET xbox360-xenos-edram-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    if(BUILD_TESTING)
        add_test(NAME xbox360-xenos-edram COMMAND xbox360-xenos-edram-tests)
        set_tests_properties(xbox360-xenos-edram PROPERTIES LABELS "xbox360;offline" TIMEOUT 30)
    endif()
    # Xenos's DXT textures: blocks built with known texels, every endian mode, tiled and linear.
    add_executable(xbox360-xenos-texture-tests "src/system-tests/xbox360_xenos_texture_tests.cpp")
    target_link_libraries(xbox360-xenos-texture-tests PRIVATE emusyne-lib)
    target_include_directories(xbox360-xenos-texture-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET xbox360-xenos-texture-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    if(BUILD_TESTING)
        add_test(NAME xbox360-xenos-texture COMMAND xbox360-xenos-texture-tests)
        set_tests_properties(xbox360-xenos-texture PROPERTIES LABELS "xbox360;offline" TIMEOUT 30)
    endif()
    # Xenos's microcode parse and tiled layout: the 1888 kernel's EDRAM training shaders.
    add_executable(xbox360-xenos-ucode-tests "src/system-tests/xbox360_xenos_ucode_tests.cpp")
    target_link_libraries(xbox360-xenos-ucode-tests PRIVATE emusyne-lib)
    target_include_directories(xbox360-xenos-ucode-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET xbox360-xenos-ucode-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    if(BUILD_TESTING)
        add_test(NAME xbox360-xenos-ucode COMMAND xbox360-xenos-ucode-tests)
        set_tests_properties(xbox360-xenos-ucode PROPERTIES LABELS "xbox360;offline" TIMEOUT 30)
    endif()
    # The SMC's clock interrupt: one for every millisecond, however late the timeline steps.
    add_executable(xbox360-smc-clock-tests "src/system-tests/xbox360_smc_clock_tests.cpp")
    target_link_libraries(xbox360-smc-clock-tests PRIVATE emusyne-lib)
    target_include_directories(xbox360-smc-clock-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET xbox360-smc-clock-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    if(BUILD_TESTING)
        add_test(NAME xbox360-smc-clock COMMAND xbox360-smc-clock-tests)
        set_tests_properties(xbox360-smc-clock PROPERTIES LABELS "xbox360;offline" TIMEOUT 30)
    endif()
    # The PPE's TLB and SLB, loaded with the second boot stage's own entries.
    add_executable(ppc-tlb-tests "src/cpu-tests/ppc_tlb_tests.cpp")
    target_link_libraries(ppc-tlb-tests PRIVATE emusyne-lib)
    target_include_directories(ppc-tlb-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET ppc-tlb-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    # A PPC::core (~550 KB) on the stack in main: past Windows' 1 MB default stack.
    if(MINGW)
        target_link_options(ppc-tlb-tests PRIVATE -Wl,--stack,8388608)
    endif()
    if(BUILD_TESTING)
        add_test(NAME ppc-tlb COMMAND ppc-tlb-tests)
        set_tests_properties(ppc-tlb PROPERTIES LABELS "cpu;offline" TIMEOUT 60)
    endif()
    # The PowerPC binding of the host memory layer: a physical page revoked leaves every context's window.
    add_executable(ppc-host-mmu-tests "src/cpu-tests/ppc_host_mmu_tests.cpp")
    target_link_libraries(ppc-host-mmu-tests PRIVATE emusyne-lib)
    target_include_directories(ppc-host-mmu-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET ppc-host-mmu-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    if(BUILD_TESTING)
        add_test(NAME ppc-host-mmu COMMAND ppc-host-mmu-tests)
        set_tests_properties(ppc-host-mmu PROPERTIES LABELS "cpu;offline" TIMEOUT 60)
    endif()
endif()

# The shared ATA parts (bus master, SATA link) that the PC, Xbox and Xbox 360 controllers use.
emusyne_core_selected(_tests_ata pc xbox xbox360)
if(_tests_ata)
    add_executable(ata-shared-tests "src/system-tests/ata_shared_tests.cpp")
    target_link_libraries(ata-shared-tests PRIVATE emusyne-lib)
    target_include_directories(ata-shared-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET ata-shared-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    if(BUILD_TESTING)
        add_test(NAME ata-shared COMMAND ata-shared-tests)
        set_tests_properties(ata-shared PROPERTIES LABELS "offline" TIMEOUT 60)
    endif()
endif()

# Instruction decoding for the debugger views; executes no guest code.
add_executable(x86-disassembler-tests src/system-tests/x86_disassembler_tests.cpp
        ${CMAKE_SOURCE_DIR}/emusyne-lib/src/component/cpu/x86/x86_disassembler.cpp
        ${CMAKE_SOURCE_DIR}/emusyne-lib/src/helpers/jsm_string.cpp)
target_include_directories(x86-disassembler-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set_property(TARGET x86-disassembler-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
if(BUILD_TESTING)
    add_test(NAME x86-disassembler COMMAND x86-disassembler-tests)
    set_tests_properties(x86-disassembler PROPERTIES LABELS "x86;offline" TIMEOUT 30)
endif()

# The PlayStation pad's button bytes and the main volume's registers; runs no guest code.
add_executable(ps1-pad-tests src/system-tests/ps1_pad_tests.cpp)
target_link_libraries(ps1-pad-tests PRIVATE emusyne-lib)
set_property(TARGET ps1-pad-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
if(BUILD_TESTING)
    add_test(NAME ps1-pad COMMAND ps1-pad-tests)
    set_tests_properties(ps1-pad PROPERTIES LABELS "ps1;offline" TIMEOUT 30)
endif()

# The list of a title's code kept between plays; executes no guest code.
add_executable(x86-look-ahead-tests src/system-tests/x86_look_ahead_tests.cpp)
target_include_directories(x86-look-ahead-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set_property(TARGET x86-look-ahead-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
if(BUILD_TESTING)
    add_test(NAME x86-look-ahead COMMAND x86-look-ahead-tests)
    set_tests_properties(x86-look-ahead PROPERTIES LABELS "x86;offline" TIMEOUT 30)
endif()

# Deterministic disk mechanics/transfer model, independent of the guest CPU.
add_executable(ata-timing-tests src/system-tests/ata_timing_tests.cpp)
target_include_directories(ata-timing-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set_property(TARGET ata-timing-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
if(BUILD_TESTING)
    add_test(NAME ata-timing COMMAND ata-timing-tests)
    add_test(NAME pc-storage COMMAND pc-storage-smoke)
    set_tests_properties(ata-timing pc-storage PROPERTIES LABELS "storage;offline" TIMEOUT 30)
endif()

# Chipset/configuration tests exercise no guest instructions or legacy backend.
add_executable(piix4-smbus-tests src/system-tests/piix4_smbus_tests.cpp
    ${CMAKE_SOURCE_DIR}/emusyne-lib/src/component/misc/piix4/smbus.cpp)
target_include_directories(piix4-smbus-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set_property(TARGET piix4-smbus-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
add_executable(kbc8042-bx6-tests src/system-tests/kbc8042_bx6_tests.cpp)
target_include_directories(kbc8042-bx6-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set_property(TARGET kbc8042-bx6-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
add_executable(mc146818-extended-tests src/system-tests/mc146818_extended_tests.cpp)
target_include_directories(mc146818-extended-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set_property(TARGET mc146818-extended-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
add_executable(sst29ee010-tests src/system-tests/sst29ee010_tests.cpp)
target_include_directories(sst29ee010-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set_property(TARGET sst29ee010-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
# Both PC modes' machines (every x86 CPU).
if(_tests_x86_every)
    add_executable(pc-board-configuration-tests src/system-tests/pc_board_configuration_tests.cpp)
    target_link_libraries(pc-board-configuration-tests PRIVATE emusyne-lib)
    target_include_directories(pc-board-configuration-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_property(TARGET pc-board-configuration-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
endif()
add_executable(pc-geforce3-tests src/system-tests/pc_geforce3_tests.cpp)
target_link_libraries(pc-geforce3-tests PRIVATE emusyne-lib)
target_include_directories(pc-geforce3-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set_property(TARGET pc-geforce3-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
# A card (a PC::geforce3, ~370 KB) twice in main and once in vga_side: past Windows' 1 MB default stack.
if(MINGW)
    target_link_options(pc-geforce3-tests PRIVATE -Wl,--stack,8388608)
endif()
add_executable(nvxx-core-tests src/system-tests/nvxx_core_tests.cpp)
target_link_libraries(nvxx-core-tests PRIVATE emusyne-lib)
target_include_directories(nvxx-core-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set_property(TARGET nvxx-core-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
# Its checks keep a board (an NVxx::core, ~370 KB) each on the stack, inlined into main: past
# Windows' 1 MB default stack.
if(MINGW)
    target_link_options(nvxx-core-tests PRIVATE -Wl,--stack,8388608)
endif()
add_executable(usb-tests src/system-tests/usb_tests.cpp)
target_link_libraries(usb-tests PRIVATE emusyne-lib)
target_include_directories(usb-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src
        ${CMAKE_SOURCE_DIR}/emusyne-frontend/src)  # host_usb_steel_battalion.h's report checks
set_property(TARGET usb-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
if(BUILD_TESTING)
    add_test(NAME piix4-smbus COMMAND piix4-smbus-tests)
    add_test(NAME kbc8042-bx6 COMMAND kbc8042-bx6-tests)
    add_test(NAME mc146818-extended COMMAND mc146818-extended-tests)
    add_test(NAME sst29ee010 COMMAND sst29ee010-tests)
    add_test(NAME pc-geforce3 COMMAND pc-geforce3-tests)
    add_test(NAME nvxx-core COMMAND nvxx-core-tests)
    set_tests_properties(piix4-smbus kbc8042-bx6 mc146818-extended sst29ee010 pc-geforce3 nvxx-core PROPERTIES LABELS "chipset;offline" TIMEOUT 30)
    if(TARGET pc-board-configuration-tests)
        add_test(NAME pc-board-configuration COMMAND pc-board-configuration-tests)
        set_tests_properties(pc-board-configuration PROPERTIES LABELS "chipset;offline" TIMEOUT 30)
    endif()
    add_test(NAME usb COMMAND usb-tests)
    set_tests_properties(usb PROPERTIES LABELS "xbox;offline" TIMEOUT 30)
endif()

add_executable(resident-disk-tests src/system-tests/resident_disk_tests.cpp
    ${CMAKE_SOURCE_DIR}/emusyne-lib/src/helpers/resident_disk.cpp)
target_include_directories(resident-disk-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set_property(TARGET resident-disk-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
if(BUILD_TESTING)
    add_test(NAME resident-disk COMMAND resident-disk-tests)
    set_tests_properties(resident-disk PROPERTIES LABELS "storage;offline" TIMEOUT 30)
endif()

# A game's folder as a disc.
add_executable(folder-disc-tests src/system-tests/folder_disc_tests.cpp ${CMAKE_SOURCE_DIR}/emusyne-frontend/src/folder_disc.cpp
    ${CMAKE_SOURCE_DIR}/emusyne-lib/src/helpers/simplebuf.cpp)
target_include_directories(folder-disc-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src ${CMAKE_SOURCE_DIR}/emusyne-frontend/src)
if(BUILD_TESTING)
    add_test(NAME folder-disc COMMAND folder-disc-tests)
endif()

# The qcow2 library (helpers/qcow2) with the front end's side of it: host files and miniz's inflater.
# The oracle suites run qemu-img and qemu-io from PATH and are skipped without them. The long suites
# run only when asked for: ctest -C long -L qcow2-long.
set(_qcow2_dir ${CMAKE_SOURCE_DIR}/emusyne-lib/src/helpers/qcow2)
add_executable(qcow2-tests
    src/system-tests/qcow2/qcow2_tests.cpp
    src/system-tests/qcow2/fault_file.cpp
    src/system-tests/qcow2/fault_file_tests.cpp
    src/system-tests/qcow2/hostile_tests.cpp
    src/system-tests/qcow2/oracle_tests.cpp
    src/system-tests/qcow2/support.cpp
    src/system-tests/qcow2/synth_image.cpp
    src/system-tests/qcow2/unit_tests.cpp
    src/system-tests/qcow2/write_tests.cpp
    src/system-tests/qcow2/write_oracle_tests.cpp
    src/system-tests/qcow2/bench.cpp
    src/system-tests/qcow2/frontend_tests.cpp
    src/system-tests/qcow2/chd_disc_tests.cpp
    ${_qcow2_dir}/qcow2_cache.cpp
    ${_qcow2_dir}/qcow2_check.cpp
    ${_qcow2_dir}/qcow2_create.cpp
    ${_qcow2_dir}/qcow2_format.cpp
    ${_qcow2_dir}/qcow2_image.cpp
    ${_qcow2_dir}/qcow2_snapshot.cpp
    ${_qcow2_dir}/qcow2_write.cpp
    ${CMAKE_SOURCE_DIR}/emusyne-lib/src/component/misc/ata/ata.cpp
    ${CMAKE_SOURCE_DIR}/emusyne-lib/src/component/scsi/scsi_device.cpp
    ${CMAKE_SOURCE_DIR}/emusyne-lib/src/component/scsi/scsi_audio_cd.cpp
    ${CMAKE_SOURCE_DIR}/emusyne-lib/src/helpers/cdrom_formats.cpp
    ${CMAKE_SOURCE_DIR}/emusyne-lib/src/helpers/resident_disk.cpp
    ${CMAKE_SOURCE_DIR}/emusyne-lib/src/helpers/buf.cpp
    ${CMAKE_SOURCE_DIR}/emusyne-lib/src/helpers/file_exists.cpp
    ${CMAKE_SOURCE_DIR}/emusyne-lib/src/helpers/machine_container.cpp
    ${CMAKE_SOURCE_DIR}/emusyne-lib/src/helpers/simplebuf.cpp
    ${CMAKE_SOURCE_DIR}/emusyne-frontend/src/qcow2_host.cpp
    ${CMAKE_SOURCE_DIR}/emusyne-frontend/src/raw_disc_source.cpp
    ${CMAKE_SOURCE_DIR}/emusyne-frontend/src/disc_image.cpp
    ${CMAKE_SOURCE_DIR}/emusyne-frontend/src/folder_disc.cpp
    ${CMAKE_SOURCE_DIR}/emusyne-frontend/src/xiso_loader.cpp
    ${CMAKE_SOURCE_DIR}/emusyne-frontend/src/host_memory.cpp)
target_include_directories(qcow2-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src
    ${CMAKE_SOURCE_DIR}/emusyne-frontend/src ${CMAKE_SOURCE_DIR}/emusyne-gui/vendor/miniz
    ${CMAKE_SOURCE_DIR}/emusyne-gui/vendor/libchdr/include)
# miniz (its inflater for the qcow2 library, its deflater for the CHDs the tests make) and libchdr (disc_image's CHDs).
target_link_libraries(qcow2-tests PRIVATE miniz chdr-static)
set_property(TARGET qcow2-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
if(BUILD_TESTING)
    add_test(NAME qcow2-fault-io COMMAND qcow2-tests fault-io)
    add_test(NAME qcow2-unit COMMAND qcow2-tests unit)
    add_test(NAME qcow2-oracle COMMAND qcow2-tests oracle ${CMAKE_CURRENT_BINARY_DIR}/qcow2-oracle)
    add_test(NAME qcow2-hostile COMMAND qcow2-tests hostile ${CMAKE_CURRENT_BINARY_DIR}/qcow2-hostile)
    add_test(NAME qcow2-write COMMAND qcow2-tests write)
    add_test(NAME qcow2-write-oracle COMMAND qcow2-tests write-oracle ${CMAKE_CURRENT_BINARY_DIR}/qcow2-write-oracle)
    add_test(NAME qcow2-frontend COMMAND qcow2-tests frontend ${CMAKE_CURRENT_BINARY_DIR}/qcow2-frontend)
    add_test(NAME qcow2-chd COMMAND qcow2-tests chd ${CMAKE_CURRENT_BINARY_DIR}/qcow2-chd)
    set_tests_properties(qcow2-fault-io qcow2-unit qcow2-oracle qcow2-hostile qcow2-write qcow2-write-oracle
        qcow2-frontend PROPERTIES
        LABELS "storage;offline;qcow2" TIMEOUT 120 SKIP_RETURN_CODE 77)
    # 20 s on an M4, 105 on a Ryzen 4650U under Windows.
    set_tests_properties(qcow2-frontend PROPERTIES TIMEOUT 300)
    # An address-sanitizer build stops at any allocation over 64 MB.
    set_tests_properties(qcow2-hostile PROPERTIES ENVIRONMENT "ASAN_OPTIONS=max_allocation_size_mb=64")
    add_test(NAME qcow2-oracle-long COMMAND qcow2-tests oracle-long ${CMAKE_CURRENT_BINARY_DIR}/qcow2-oracle-long
        CONFIGURATIONS long)
    add_test(NAME qcow2-hostile-long COMMAND qcow2-tests hostile-long ${CMAKE_CURRENT_BINARY_DIR}/qcow2-hostile-long
        CONFIGURATIONS long)
    add_test(NAME qcow2-write-long COMMAND qcow2-tests write-long CONFIGURATIONS long)
    add_test(NAME qcow2-write-oracle-long COMMAND qcow2-tests write-oracle-long
        ${CMAKE_CURRENT_BINARY_DIR}/qcow2-write-oracle-long CONFIGURATIONS long)
    add_test(NAME qcow2-frontend-long COMMAND qcow2-tests frontend-long ${CMAKE_CURRENT_BINARY_DIR}/qcow2-frontend-long
        CONFIGURATIONS long)
    set_tests_properties(qcow2-oracle-long qcow2-hostile-long qcow2-write-long qcow2-write-oracle-long qcow2-frontend-long PROPERTIES
        LABELS "qcow2-long" TIMEOUT 3600 SKIP_RETURN_CODE 77)
    set_tests_properties(qcow2-hostile-long PROPERTIES ENVIRONMENT "ASAN_OPTIONS=max_allocation_size_mb=64")
endif()

# The FATX library (helpers/fatx) and the Xbox save code on it (xbox_saves, its signatures, the frontend's
# xbox_save_files), on volumes in memory and, read only, on a qcow2 disk the Xbox kernel wrote:
# EMUSYNE_FATX_FIXTURE names one (skipped when unset or missing). The long suites run only when
# asked for: ctest -C long -L fatx-long.
set(EMUSYNE_FATX_FIXTURE "" CACHE FILEPATH "A qcow2 Xbox disk whose E: holds kernel-written saves (fatx-fixture)")
set(_fatx_dir ${CMAKE_SOURCE_DIR}/emusyne-lib/src/helpers/fatx)
add_executable(fatx-tests
    src/system-tests/fatx/content_tests.cpp
    src/system-tests/fatx/fatx_tests.cpp
    src/system-tests/fatx/fixture_tests.cpp
    src/system-tests/fatx/hostile_tests.cpp
    src/system-tests/fatx/model_tests.cpp
    src/system-tests/fatx/saves_tests.cpp
    src/system-tests/fatx/signing_tests.cpp
    src/system-tests/fatx/unit_tests.cpp
    src/system-tests/fatx/patch_tests.cpp
    ${CMAKE_SOURCE_DIR}/emusyne-lib/src/helpers/xbe_patch.cpp
    src/system-tests/fatx/soundtrack_tests.cpp
    ${_fatx_dir}/xbox_soundtracks.cpp
    ${_fatx_dir}/fatx_check.cpp
    ${_fatx_dir}/fatx_format.cpp
    ${_fatx_dir}/fatx_io.cpp
    ${_fatx_dir}/fatx_volume.cpp
    ${_fatx_dir}/xbox_saves.cpp
    ${_fatx_dir}/xbox_save_signing.cpp
    ${_fatx_dir}/xpr_icon.cpp
    ${_fatx_dir}/xbox360_content.cpp
    ${_fatx_dir}/xbox_content.cpp
    ${CMAKE_SOURCE_DIR}/emusyne-lib/src/helpers/sha1.cpp
    ${CMAKE_SOURCE_DIR}/emusyne-lib/src/component/gpu/nvxx/texture/format.cpp
    ${CMAKE_SOURCE_DIR}/emusyne-frontend/src/xbox_save_files.cpp
    ${CMAKE_SOURCE_DIR}/emusyne-frontend/src/game_content.cpp
    ${CMAKE_SOURCE_DIR}/emusyne-frontend/src/xbox_game_content.cpp
    ${_qcow2_dir}/qcow2_cache.cpp
    ${_qcow2_dir}/qcow2_check.cpp
    ${_qcow2_dir}/qcow2_create.cpp
    ${_qcow2_dir}/qcow2_format.cpp
    ${_qcow2_dir}/qcow2_image.cpp
    ${_qcow2_dir}/qcow2_snapshot.cpp
    ${_qcow2_dir}/qcow2_write.cpp
    ${CMAKE_SOURCE_DIR}/emusyne-frontend/src/qcow2_host.cpp)
target_include_directories(fatx-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src
    ${CMAKE_SOURCE_DIR}/emusyne-frontend/src ${CMAKE_SOURCE_DIR}/emusyne-lib/vendor/nanosha256
    ${EMUSYNE_GENERATED_DIR})
target_link_libraries(fatx-tests PRIVATE miniz)
set_property(TARGET fatx-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
if(BUILD_TESTING)
    add_test(NAME fatx-unit COMMAND fatx-tests unit)
    add_test(NAME fatx-patches COMMAND fatx-tests patches)
    add_test(NAME fatx-soundtracks COMMAND fatx-tests soundtracks)
    add_test(NAME fatx-model COMMAND fatx-tests model)
    add_test(NAME fatx-hostile COMMAND fatx-tests hostile)
    add_test(NAME fatx-fixture COMMAND fatx-tests fixture "${EMUSYNE_FATX_FIXTURE}")
    add_test(NAME fatx-saves COMMAND fatx-tests saves ${CMAKE_CURRENT_BINARY_DIR}/fatx-saves "${EMUSYNE_FATX_FIXTURE}")
    add_test(NAME fatx-signing COMMAND fatx-tests signing ${CMAKE_CURRENT_BINARY_DIR}/fatx-signing
        "${EMUSYNE_FATX_FIXTURE}")
    set_tests_properties(fatx-unit fatx-patches fatx-soundtracks fatx-model fatx-hostile fatx-fixture fatx-saves fatx-signing PROPERTIES
        LABELS "storage;offline;fatx" TIMEOUT 120 SKIP_RETURN_CODE 77)
    set_tests_properties(fatx-hostile PROPERTIES ENVIRONMENT "ASAN_OPTIONS=max_allocation_size_mb=64")
    add_test(NAME fatx-model-long COMMAND fatx-tests model-long CONFIGURATIONS long)
    add_test(NAME fatx-hostile-long COMMAND fatx-tests hostile-long CONFIGURATIONS long)
    set_tests_properties(fatx-model-long fatx-hostile-long PROPERTIES LABELS "fatx-long" TIMEOUT 3600)
    set_tests_properties(fatx-hostile-long PROPERTIES ENVIRONMENT "ASAN_OPTIONS=max_allocation_size_mb=64")
endif()

if("xbox" IN_LIST EMUSYNE_SELECTED_CORES)
    add_executable(fatx-manager-tests src/system-tests/fatx/manager_tests.cpp)
    target_include_directories(fatx-manager-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src ${EMUSYNE_GENERATED_DIR})
    target_link_libraries(fatx-manager-tests PRIVATE emusyne-frontend)
    set_property(TARGET fatx-manager-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    if(BUILD_TESTING)
        add_test(NAME fatx-manager COMMAND fatx-manager-tests ${CMAKE_CURRENT_BINARY_DIR}/fatx-manager)
        set_tests_properties(fatx-manager PROPERTIES LABELS "storage;offline;fatx" TIMEOUT 120)
    endif()
endif()

# Host GPU rendering only: this test does not execute a guest CPU/backend.
if(TARGET emusyne-vulkan)
    add_executable(emu-thread-boundary-tests src/system-tests/emu_thread_boundary_tests.cpp)
    target_include_directories(emu-thread-boundary-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-gui/src)
    target_link_libraries(emu-thread-boundary-tests PRIVATE emusyne-vulkan)
    if(BUILD_TESTING)
        add_test(NAME emu-thread-boundary COMMAND emu-thread-boundary-tests)
        set_tests_properties(emu-thread-boundary PROPERTIES TIMEOUT 10)
    endif()
    add_executable(dc-render-contract-tests src/system-tests/dc_render_contract_tests.cpp)
    target_link_libraries(dc-render-contract-tests PRIVATE emusyne-vulkan)
    emusyne_enable_el1(dc-render-contract-tests)
    target_include_directories(dc-render-contract-tests SYSTEM PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src/vendor/mir)
    set_property(TARGET dc-render-contract-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    if(BUILD_TESTING)
        add_test(NAME dc-render-contract COMMAND dc-render-contract-tests)
        set_tests_properties(dc-render-contract PROPERTIES LABELS "render;vulkan" TIMEOUT 60)
    endif()
    add_executable(nvxx-inspect-tests src/system-tests/nvxx_inspect_tests.cpp)
    target_link_libraries(nvxx-inspect-tests PRIVATE emusyne-vulkan)
    target_include_directories(nvxx-inspect-tests SYSTEM PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src/vendor/mir)
    set_property(TARGET nvxx-inspect-tests PROPERTY COMPILE_WARNING_AS_ERROR ON)
    if(BUILD_TESTING)
        add_test(NAME nvxx-inspect COMMAND nvxx-inspect-tests)
        set_tests_properties(nvxx-inspect PROPERTIES LABELS "render;vulkan" TIMEOUT 60 SKIP_RETURN_CODE 77)
    endif()
    add_executable(pc-glide-display-smoke src/system-tests/pc_glide_display_smoke.cpp)
    target_link_libraries(pc-glide-display-smoke PRIVATE emusyne-vulkan)
    set_property(TARGET pc-glide-display-smoke PROPERTY COMPILE_WARNING_AS_ERROR ON)
endif()
if(BUILD_TESTING AND TARGET pc-glide-display-smoke)
    add_test(NAME pc-glide-display COMMAND pc-glide-display-smoke)
    set_tests_properties(pc-glide-display PROPERTIES LABELS "render;vulkan" TIMEOUT 30)
endif()

# Standalone component contracts: no machine boot or guest BIOS is required.
emusyne_core_selected(_tests_genesis genesis)
if(_tests_genesis)
    add_executable(mars-components-tests src/system-tests/mars_components_tests.cpp)
    target_link_libraries(mars-components-tests PRIVATE emusyne-lib)
    target_include_directories(mars-components-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    if(MSVC)
        target_compile_options(mars-components-tests PRIVATE /UNDEBUG)
    else()
        target_compile_options(mars-components-tests PRIVATE -UNDEBUG)
    endif()
    if(BUILD_TESTING)
        add_test(NAME mars-components COMMAND mars-components-tests)
        set_tests_properties(mars-components PROPERTIES LABELS "genesis;32x;offline" TIMEOUT 60)
    endif()
endif()

add_executable(tg16-device-tests src/system-tests/tg16_device_tests.cpp)
target_link_libraries(tg16-device-tests PRIVATE emusyne-lib)
target_include_directories(tg16-device-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
if(BUILD_TESTING)
    add_test(NAME tg16-devices COMMAND tg16-device-tests)
    set_tests_properties(tg16-devices PROPERTIES LABELS "tg16;offline" TIMEOUT 60)
endif()

add_executable(scheduler-cancellation-tests src/system-tests/scheduler_cancellation_tests.cpp)
target_link_libraries(scheduler-cancellation-tests PRIVATE emusyne-lib)
target_include_directories(scheduler-cancellation-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
if(BUILD_TESTING)
    add_test(NAME scheduler-identity COMMAND scheduler-identity-smoke)
    set_tests_properties(scheduler-identity PROPERTIES LABELS "scheduler;offline" TIMEOUT 10)
    add_test(NAME scheduler-cancellation COMMAND scheduler-cancellation-tests)
    set_tests_properties(scheduler-cancellation PROPERTIES LABELS "scheduler;offline" TIMEOUT 60)
endif()

# The GUI's input bindings as the settings keep them (no window, no devices).
if(BUILD_TESTING AND TARGET emusyne-gui AND NOT ANDROID)
    set(_gui_dir ${CMAKE_SOURCE_DIR}/emusyne-gui)
    add_executable(keybinding-ini-tests src/gui-tests/keybinding_ini_tests.cpp
            ${_gui_dir}/src/key_combination.cpp ${_gui_dir}/src/keybinding.cpp ${_gui_dir}/src/gamepad_input.cpp
            ${_gui_dir}/vendor/myimgui/imgui.cpp ${_gui_dir}/vendor/myimgui/imgui_draw.cpp
            ${_gui_dir}/vendor/myimgui/imgui_tables.cpp ${_gui_dir}/vendor/myimgui/imgui_widgets.cpp)
    target_include_directories(keybinding-ini-tests PRIVATE ${_gui_dir}/src ${_gui_dir}/vendor/myimgui
            ${CMAKE_SOURCE_DIR}/emusyne-lib/src "${EMUSYNE_LOCAL_LIBS_DIR}/include")
    # SDL3 by its bare name, where the GUI and headless builds find it.
    target_link_directories(keybinding-ini-tests PRIVATE
            "${EMUSYNE_LOCAL_LIBS_DIR}/lib" "${EMUSYNE_LOCAL_LIBS_DIR}/bin" /opt/homebrew/lib)
    target_link_libraries(keybinding-ini-tests PRIVATE ${EMUSYNE_SDL3_LIBRARY})
    add_test(NAME keybinding-ini COMMAND keybinding-ini-tests)
    set_tests_properties(keybinding-ini PROPERTIES LABELS "gui;offline" TIMEOUT 10)

    # The settings, each test in a folder of its own: the command line's machine files against a choice made by hand, and
    # the values against the ini's text.
    foreach(settings_test launch-values app-settings hotkey-combinations)
        string(REPLACE "-" "_" _settings_test_file ${settings_test})
        add_executable(${settings_test}-tests src/gui-tests/${_settings_test_file}_tests.cpp
                ${_gui_dir}/src/app_settings.cpp ${_gui_dir}/src/bios_service.cpp ${_gui_dir}/src/host_profile.cpp
                ${_gui_dir}/src/legacy_text.cpp ${_gui_dir}/src/input_layers.cpp ${_gui_dir}/src/keymap_translate.cpp
                ${_gui_dir}/src/hotkey_input.cpp ${_gui_dir}/src/key_combination.cpp ${_gui_dir}/src/keybinding.cpp ${_gui_dir}/src/gamepad_input.cpp ${_gui_dir}/src/live_pads.cpp
                ${_gui_dir}/vendor/myimgui/imgui.cpp ${_gui_dir}/vendor/myimgui/imgui_draw.cpp
                ${_gui_dir}/vendor/myimgui/imgui_tables.cpp ${_gui_dir}/vendor/myimgui/imgui_widgets.cpp)
        target_include_directories(${settings_test}-tests PRIVATE ${_gui_dir}/src ${_gui_dir}/vendor/myimgui
                $<TARGET_PROPERTY:emusyne-gui,INCLUDE_DIRECTORIES>)
        target_link_directories(${settings_test}-tests PRIVATE
                "${EMUSYNE_LOCAL_LIBS_DIR}/lib" "${EMUSYNE_LOCAL_LIBS_DIR}/bin" /opt/homebrew/lib)
        target_link_libraries(${settings_test}-tests PRIVATE emusyne-lib miniz ${EMUSYNE_SDL3_LIBRARY})
        add_test(NAME ${settings_test} COMMAND ${settings_test}-tests)
        set_tests_properties(${settings_test} PROPERTIES LABELS "gui;offline" TIMEOUT 30)
    endforeach()
    # Xbox 360 titles in packages: the package, the drive, and the games lists' scan (library_scan.cpp, what it needs of
    # the rest of the GUI stood in for by the test).
    add_executable(xbox360-content-tests src/system-tests/xbox360_content_tests.cpp ${_gui_dir}/src/library_scan.cpp
            ${_gui_dir}/src/legacy_text.cpp)
    target_include_directories(xbox360-content-tests PRIVATE $<TARGET_PROPERTY:emusyne-gui,INCLUDE_DIRECTORIES>)
    target_compile_definitions(xbox360-content-tests PRIVATE $<TARGET_PROPERTY:emusyne-gui,COMPILE_DEFINITIONS>)
    target_link_libraries(xbox360-content-tests PRIVATE emusyne-frontend emusyne-lib)
    set_source_files_properties(src/system-tests/xbox360_content_tests.cpp PROPERTIES COMPILE_OPTIONS "-Werror")
    add_test(NAME xbox360-content COMMAND xbox360-content-tests ${CMAKE_CURRENT_BINARY_DIR}/xbox360-content)
    set_tests_properties(xbox360-content PROPERTIES LABELS "xbox360;gui;offline" TIMEOUT 60)
    # "Protect my saves": a 360 drive's saves copied before a run, and put back.
    add_executable(xbox360-save-backups-tests src/system-tests/xbox360_save_backups_tests.cpp)
    target_link_libraries(xbox360-save-backups-tests PRIVATE emusyne-frontend emusyne-lib)
    target_include_directories(xbox360-save-backups-tests PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    set_source_files_properties(src/system-tests/xbox360_save_backups_tests.cpp PROPERTIES COMPILE_OPTIONS "-Werror")
    add_test(NAME xbox360-save-backups COMMAND xbox360-save-backups-tests ${CMAKE_CURRENT_BINARY_DIR}/xbox360-save-backups)
    set_tests_properties(xbox360-save-backups PROPERTIES LABELS "xbox360;offline" TIMEOUT 60)
endif()

# The programs that need a core this build may leave out (EMUSYNE_CORES): not among unlisted-tests then, their tests disabled.
function(emusyne_test_needs program test)
    emusyne_core_selected(_there ${ARGN})
    if(_there OR NOT TARGET ${program})
        return()
    endif()
    set_target_properties(${program} PROPERTIES EMUSYNE_LACKS_CORE TRUE EXCLUDE_FROM_ALL TRUE)
    if(TEST ${test})
        set_tests_properties(${test} PROPERTIES DISABLED TRUE)
    endif()
endfunction()
emusyne_test_needs(emusyne-tests "" genesis)
emusyne_test_needs(ymf262-smoke ymf262-smoke pc)
emusyne_test_needs(ps1-pad-tests ps1-pad ps1)
emusyne_test_needs(nvxx-core-tests nvxx-core xbox pc)
emusyne_test_needs(nvxx-inspect-tests nvxx-inspect xbox pc)
emusyne_test_needs(pc-geforce3-tests pc-geforce3 pc)
emusyne_test_needs(pc-glide-display-smoke pc-glide-display pc)
emusyne_test_needs(usb-tests usb xbox)
emusyne_test_needs(dc-render-contract-tests dc-render-contract dreamcast)
emusyne_test_needs(tg16-device-tests tg16-devices tg16)
emusyne_test_needs(scheduler-cancellation-tests scheduler-cancellation genesis)
emusyne_test_needs(input-record-smoke input-record-smoke pc)
emusyne_test_needs(input-record-smoke input-record-smoke dreamcast)
emusyne_test_needs(launch-values-tests launch-values xbox)
emusyne_test_needs(app-settings-tests app-settings xbox)
emusyne_test_needs(xbox360-content-tests xbox360-content xbox360)
emusyne_test_needs(xbox360-save-backups-tests xbox360-save-backups xbox360)
