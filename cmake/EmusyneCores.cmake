# Which emulator cores a build includes (like ares's ARES_CORES): EMUSYNE_CORES is a ;-separated list
# of the core ids below, or "all". A product built from a few cores compiles and links only those cores
# and the components they use, so a one-core emulator carries no other machine.
#
# A core whose modes run different hardware also takes its mode ids (pc.lle, pc.early): one selects the
# core with that mode alone, and the core's own id selects all of its modes. A mode brings only its own
# x86 CPUs, so a PC (Pentium+) build carries no 8086-486.
#
# Each core lists the emusyne-lib sources it needs, as path prefixes under emusyne-lib/src: its own
# system directory, the components it uses, and any other system's files it borrows. A source that no
# core lists is common and always builds; one that only unselected cores list is left out.
#
# CMake code asks emusyne_core_selected() before adding a core's targets or sources, and
# emusyne_x86_built() before adding a test that runs x86 CPUs. C++ code includes emusyne_build_config.h
# and tests EMUSYNE_HAS_CORE(id), EMUSYNE_HAS_MODE(core, mode) and EMUSYNE_HAS_X86(variant). All are
# function-like macros, so a file that forgets the include fails to compile instead of reading 0.

set(EMUSYNE_KNOWN_CORES
    apple2 atari2600 commodore64 cosmac_vip dreamcast galaksija gb gba genesis mac nds neogeo nes ngp
    pc ps1 pv1000 sms_gg snes tg16 xbox xbox360 zxspectrum)

# Cores left out of releases: "all" leaves them out, so a release never carries one. Name one to build it,
# alone or after all (all;pc;xbox360).
set(EMUSYNE_UNRELEASED_CORES pc xbox360)

set(EMUSYNE_CORES "all" CACHE STRING
    "Cores to build: a ;-separated list of core ids, or all (every released core; add pc or xbox360 to it by name). Ids: apple2 atari2600 commodore64 cosmac_vip dreamcast galaksija gb gba genesis mac nds neogeo nes ngp pc ps1 pv1000 sms_gg snes tg16 xbox xbox360 zxspectrum; the pc's modes alone: pc.lle (Pentium+), pc.early (8086-486)")

# The cores a build may take one mode at a time, and their mode ids (the catalog's).
set(EMUSYNE_CORES_WITH_MODES pc)
set(EMUSYNE_CORE_MODES_pc pc.lle pc.early)
set(EMUSYNE_KNOWN_MODES)
foreach(core IN LISTS EMUSYNE_CORES_WITH_MODES)
    list(APPEND EMUSYNE_KNOWN_MODES ${EMUSYNE_CORE_MODES_${core}})
endforeach()

set(EMUSYNE_CORE_SOURCES_apple2 system/apple2/ component/cpu/m6502/ component/floppy/apple2_floppy
    component/floppy/generic_floppy component/misc/apple_iwm/)
set(EMUSYNE_CORE_SOURCES_atari2600 system/atari2600/ component/controller/atari2600/ component/cpu/m6502/
    component/misc/m6532/)
set(EMUSYNE_CORE_SOURCES_commodore64 system/commodore64/ component/audio/m6581/ component/cpu/m6502/
    component/misc/m6526/)
set(EMUSYNE_CORE_SOURCES_cosmac_vip system/cosmac_vip/ component/cpu/cdp1802/ component/gpu/cdp1861/)
set(EMUSYNE_CORE_SOURCES_dreamcast system/dreamcast/ component/cpu/arm32/ component/cpu/sh4/)
set(EMUSYNE_CORE_SOURCES_galaksija system/galaksija/ component/cpu/z80/)
set(EMUSYNE_CORE_SOURCES_gb system/gb/ component/audio/gb_apu/ component/cpu/m6502/ component/cpu/sm83/)
set(EMUSYNE_CORE_SOURCES_gba system/gba/ system/dcgba/ component/cpu/arm32/)
set(EMUSYNE_CORE_SOURCES_genesis system/genesis/ component/audio/opn/ component/audio/sn76489/
    component/audio/ym2612/ component/controller/genesis3/ component/controller/genesis6/
    component/controller/sega_de9 component/cpu/m680x0-fast/ component/cpu/z80/ component/mcu/sh7604/)
set(EMUSYNE_CORE_SOURCES_mac system/mac/ component/cpu/m680x0-fast/ component/floppy/generic_floppy
    component/floppy/mac_floppy component/misc/apple_adb/ component/misc/apple_iwm/ component/misc/via6522/
    component/misc/z8530/ component/scsi/)
set(EMUSYNE_CORE_SOURCES_nds system/nds/ component/cpu/arm32/)
set(EMUSYNE_CORE_SOURCES_neogeo system/neogeo/ component/audio/ay_3_8910/ component/audio/opn/
    component/audio/ym2610/ component/controller/neogeo4/ component/cpu/m680x0-fast/ component/cpu/z80/)
set(EMUSYNE_CORE_SOURCES_nes system/nes/ component/audio/nes_apu/ component/controller/nes/
    component/cpu/m6502/)
set(EMUSYNE_CORE_SOURCES_ngp system/ngp/ component/audio/sn76489/ component/cpu/tlcs900h/ component/cpu/z80/)
set(EMUSYNE_CORE_SOURCES_pc system/pc/ component/audio/opn/ component/audio/ymf262/ component/cpu/x86/
    component/floppy/pc_floppy component/gpu/nvxx/ component/misc/ata/ component/misc/dma8237/
    component/misc/fdc82077/ component/misc/kbc8042/ component/misc/mc146818/ component/misc/pic8259/
    component/misc/piix4/ component/misc/pit8254/ component/misc/sst29ee010/ component/misc/uart8250/
    component/scsi/)
set(EMUSYNE_CORE_SOURCES_ps1 system/ps1/ component/audio/opn/ component/audio/ym2612/ component/cpu/r3000/)
set(EMUSYNE_CORE_SOURCES_pv1000 system/pv1000/ system/genesis/ system/sms_gg/ component/audio/opn/
    component/audio/sn76489/ component/audio/ym2612/ component/controller/genesis3/
    component/controller/genesis6/ component/controller/pv1000/ component/controller/sega_de9
    component/controller/sms/ component/cpu/m680x0-fast/ component/cpu/z80/ component/gpu/nec_d65010g031/
    component/mcu/sh7604/)
set(EMUSYNE_CORE_SOURCES_sms_gg system/sms_gg/ component/audio/sn76489/ component/controller/sega_de9
    component/controller/sms/ component/cpu/z80/)
set(EMUSYNE_CORE_SOURCES_snes system/snes/ component/controller/snes/ component/cpu/spc700/
    component/cpu/wdc65816/)
set(EMUSYNE_CORE_SOURCES_tg16 system/tg16/ component/audio/huc6280_psg/ component/controller/tg16
    component/cpu/huc6280/ component/gpu/huc6202/ component/gpu/huc6260/ component/gpu/huc6270/)
set(EMUSYNE_CORE_SOURCES_xbox system/xbox/ component/audio/ac97/ component/cpu/dsp56300/ component/cpu/x86/
    component/gpu/nvxx/ component/misc/ata/ component/scsi/ component/usb/)
set(EMUSYNE_CORE_SOURCES_xbox360 system/xbox360/ component/cpu/ppc/ component/misc/ata/ component/scsi/
    component/usb/)
set(EMUSYNE_CORE_SOURCES_zxspectrum system/zxspectrum/ component/cpu/z80/)

# The x86 CPUs each core runs, or each mode of a core with modes: the supported CPUs. Tests don't widen
# the set (an x86 test builds only where its CPUs are, emusyne_x86_built), so what a build compiles is
# what its machines run.
set(EMUSYNE_X86_KNOWN_VARIANTS v8086 v80286 v80386 v80486 v80586 v80686_p2 v80686_p3)
set(EMUSYNE_MODE_X86_pc.lle v80586 v80686_p2 v80686_p3)
set(EMUSYNE_MODE_X86_pc.early v8086 v80286 v80386 v80486)
set(EMUSYNE_CORE_X86_xbox v80686_p3)

set(EMUSYNE_SELECTED_CORES)
set(EMUSYNE_SELECTED_MODES)
set(EMUSYNE_RELEASED_CORES ${EMUSYNE_KNOWN_CORES})
list(REMOVE_ITEM EMUSYNE_RELEASED_CORES ${EMUSYNE_UNRELEASED_CORES})
set(EMUSYNE_RELEASED_MODES)
foreach(core IN LISTS EMUSYNE_RELEASED_CORES)
    list(APPEND EMUSYNE_RELEASED_MODES ${EMUSYNE_CORE_MODES_${core}})
endforeach()
if(EMUSYNE_CORES STREQUAL "all")
    set(EMUSYNE_SELECTED_CORES ${EMUSYNE_RELEASED_CORES})
    set(EMUSYNE_SELECTED_MODES ${EMUSYNE_RELEASED_MODES})
else()
    foreach(id IN LISTS EMUSYNE_CORES)
        if(id STREQUAL "all")
            list(APPEND EMUSYNE_SELECTED_CORES ${EMUSYNE_RELEASED_CORES})
            list(APPEND EMUSYNE_SELECTED_MODES ${EMUSYNE_RELEASED_MODES})
        elseif(id IN_LIST EMUSYNE_KNOWN_CORES)
            list(APPEND EMUSYNE_SELECTED_CORES ${id})
            list(APPEND EMUSYNE_SELECTED_MODES ${EMUSYNE_CORE_MODES_${id}})
        elseif(id IN_LIST EMUSYNE_KNOWN_MODES)
            string(REGEX REPLACE "\\..*$" "" core "${id}")
            list(APPEND EMUSYNE_SELECTED_CORES ${core})
            list(APPEND EMUSYNE_SELECTED_MODES ${id})
        else()
            list(JOIN EMUSYNE_KNOWN_CORES " " known)
            list(JOIN EMUSYNE_KNOWN_MODES " " known_modes)
            message(FATAL_ERROR
                "EMUSYNE_CORES: unknown core '${id}'. Known cores: ${known}; known modes: ${known_modes}")
        endif()
    endforeach()
    if(NOT EMUSYNE_SELECTED_CORES)
        message(FATAL_ERROR "EMUSYNE_CORES names no core")
    endif()
    list(REMOVE_DUPLICATES EMUSYNE_SELECTED_CORES)
    if(EMUSYNE_SELECTED_MODES)
        list(REMOVE_DUPLICATES EMUSYNE_SELECTED_MODES)
    endif()
endif()

set(_emusyne_x86_wanted)
foreach(core IN LISTS EMUSYNE_SELECTED_CORES)
    list(APPEND _emusyne_x86_wanted ${EMUSYNE_CORE_X86_${core}})
endforeach()
foreach(mode IN LISTS EMUSYNE_SELECTED_MODES)
    list(APPEND _emusyne_x86_wanted ${EMUSYNE_MODE_X86_${mode}})
endforeach()
set(EMUSYNE_X86_VARIANTS)
foreach(variant IN LISTS EMUSYNE_X86_KNOWN_VARIANTS)
    if(variant IN_LIST _emusyne_x86_wanted)
        list(APPEND EMUSYNE_X86_VARIANTS ${variant})
    endif()
endforeach()

list(JOIN EMUSYNE_SELECTED_CORES " " _emusyne_cores_text)
list(JOIN EMUSYNE_SELECTED_MODES " " _emusyne_modes_text)
list(JOIN EMUSYNE_X86_VARIANTS " " _emusyne_x86_text)
message(STATUS "emusyne: cores: ${_emusyne_cores_text}")
if(_emusyne_modes_text)
    message(STATUS "emusyne: modes: ${_emusyne_modes_text}")
endif()
if(_emusyne_x86_text)
    message(STATUS "emusyne: x86 variants: ${_emusyne_x86_text}")
endif()

# True in out_var when any of the named cores is selected.
function(emusyne_core_selected out_var)
    foreach(core IN LISTS ARGN)
        if(NOT core IN_LIST EMUSYNE_KNOWN_CORES)
            message(FATAL_ERROR "emusyne_core_selected: unknown core '${core}'")
        endif()
        if(core IN_LIST EMUSYNE_SELECTED_CORES)
            set(${out_var} TRUE PARENT_SCOPE)
            return()
        endif()
    endforeach()
    set(${out_var} FALSE PARENT_SCOPE)
endfunction()

# True in out_var when the build has every named x86 CPU, or, naming none, every known one: a test that
# runs those CPUs builds only where they are.
function(emusyne_x86_built out_var)
    set(variants ${ARGN})
    if(NOT variants)
        set(variants ${EMUSYNE_X86_KNOWN_VARIANTS})
    endif()
    foreach(variant IN LISTS variants)
        if(NOT variant IN_LIST EMUSYNE_X86_KNOWN_VARIANTS)
            message(FATAL_ERROR "emusyne_x86_built: unknown x86 variant '${variant}'")
        endif()
        if(NOT variant IN_LIST EMUSYNE_X86_VARIANTS)
            set(${out_var} FALSE PARENT_SCOPE)
            return()
        endif()
    endforeach()
    set(${out_var} TRUE PARENT_SCOPE)
endfunction()

# Removes from list_var the sources (paths beginning with `base`, e.g. "src/") that only unselected
# cores need.
function(emusyne_filter_core_sources list_var base)
    set(owned)
    set(kept)
    foreach(core IN LISTS EMUSYNE_KNOWN_CORES)
        list(APPEND owned ${EMUSYNE_CORE_SOURCES_${core}})
        if(core IN_LIST EMUSYNE_SELECTED_CORES)
            list(APPEND kept ${EMUSYNE_CORE_SOURCES_${core}})
        endif()
    endforeach()
    list(REMOVE_DUPLICATES owned)
    list(REMOVE_DUPLICATES kept)
    list(JOIN owned "|" owned_re)
    set(result)
    foreach(source IN LISTS ${list_var})
        if(source MATCHES "^${base}(${owned_re})")
            set(needed FALSE)
            foreach(prefix IN LISTS kept)
                string(LENGTH "${base}${prefix}" length)
                string(SUBSTRING "${source}" 0 ${length} head)
                if(head STREQUAL "${base}${prefix}")
                    set(needed TRUE)
                    break()
                endif()
            endforeach()
            if(NOT needed)
                continue()
            endif()
        endif()
        list(APPEND result "${source}")
    endforeach()
    set(${list_var} ${result} PARENT_SCOPE)
endfunction()

# emusyne_build_config.h: the selection, for C++.
set(_emusyne_config "#pragma once\n// Generated by cmake/EmusyneCores.cmake and EmusyneProduct.cmake: what this build includes.\n\n")
foreach(core IN LISTS EMUSYNE_KNOWN_CORES)
    if(core IN_LIST EMUSYNE_SELECTED_CORES)
        string(APPEND _emusyne_config "#define EMUSYNE_CORE_${core} 1\n")
    else()
        string(APPEND _emusyne_config "#define EMUSYNE_CORE_${core} 0\n")
    endif()
endforeach()
string(APPEND _emusyne_config "#define EMUSYNE_HAS_CORE(id) (EMUSYNE_CORE_##id)\n")
# A build that names its cores (not "all") includes each on purpose: an in-development one among them
# needs no opt-in (core_mode_offered).
if(EMUSYNE_CORES STREQUAL "all")
    string(APPEND _emusyne_config "#define EMUSYNE_CORES_NAMED 0\n\n")
else()
    string(APPEND _emusyne_config "#define EMUSYNE_CORES_NAMED 1\n\n")
endif()
foreach(mode IN LISTS EMUSYNE_KNOWN_MODES)
    string(REPLACE "." "_" _emusyne_mode_name "${mode}")
    if(mode IN_LIST EMUSYNE_SELECTED_MODES)
        string(APPEND _emusyne_config "#define EMUSYNE_MODE_${_emusyne_mode_name} 1\n")
    else()
        string(APPEND _emusyne_config "#define EMUSYNE_MODE_${_emusyne_mode_name} 0\n")
    endif()
endforeach()
string(APPEND _emusyne_config "#define EMUSYNE_HAS_MODE(core, mode) (EMUSYNE_MODE_##core##_##mode)\n\n")
foreach(variant IN LISTS EMUSYNE_X86_KNOWN_VARIANTS)
    if(variant IN_LIST EMUSYNE_X86_VARIANTS)
        string(APPEND _emusyne_config "#define EMUSYNE_X86_${variant} 1\n")
    else()
        string(APPEND _emusyne_config "#define EMUSYNE_X86_${variant} 0\n")
    endif()
endforeach()
string(APPEND _emusyne_config "#define EMUSYNE_HAS_X86(variant) (EMUSYNE_X86_##variant)\n")

option(EMUSYNE_TEST_ENV "Let test-only environment switches change behavior; off in published releases" ON)
if(EMUSYNE_TEST_ENV)
    string(APPEND _emusyne_config "#define EMUSYNE_TEST_ENV 1\n")
else()
    string(APPEND _emusyne_config "#define EMUSYNE_TEST_ENV 0\n")
endif()
