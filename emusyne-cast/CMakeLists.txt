cmake_minimum_required(VERSION 3.21)

project(emusyne-cast C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT EMUSYNE_DREAMCAST AND NOT CMAKE_SYSTEM_NAME STREQUAL "Dreamcast")
    message(FATAL_ERROR "emusyne-cast must be built with the Dreamcast toolchain/profile")
endif()

add_executable(emusyne-cast
        src/dc_app.cpp
        src/dc_app.h
)

target_include_directories(emusyne-cast
        PRIVATE
        ${CMAKE_SOURCE_DIR}/emusyne-lib/src
        ${KOS_BASE}/include
        ${KOS_BASE}/kernel/arch/dreamcast/include
        ${KOS_PORTS}/include
        ~/dev/libs/include
)

target_link_directories(emusyne-cast
        PRIVATE
        ${KOS_BASE}/lib/dreamcast
        ${KOS_PORTS}/lib
        ~/dev/libs/bin
)

target_link_libraries(emusyne-cast
        PRIVATE
        emusyne-lib
        m
        kallisti
        c
        gcc)

install(TARGETS emusyne-cast RUNTIME DESTINATION bin)
target_compile_definitions(emusyne-cast PRIVATE FOR_DREAMCAST)

add_custom_target(build_cdi
        COMMAND ${CMAKE_SOURCE_DIR}/scripts/build-dreamcast-cdi.sh
        DEPENDS emusyne-cast
)

add_custom_target(run_flycast
        COMMAND ${CMAKE_SOURCE_DIR}/scripts/run-flycast.sh
        DEPENDS emusyne-cast
        DEPENDS build_cdi
)
