set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Front-end support that emusyne-gui and emusyne-headless share: the disc image loaders, the host
# side of shared folders, and miniz (the root's one copy, which libchdr links too).
add_library(emusyne-frontend STATIC
        src/chd_loader.cpp
        src/chd_loader.h
        src/chd_source.cpp   # .chd disc loading (libchdr)
        src/chd_source.h
        src/disc_image.cpp  # disc images as plain bytes: .iso, and compressed (CCI, CSO, ZSO)
        src/folder_disc.cpp  # a game's folder as the disc it came from
        src/disc_image.h
        src/raw_disc_source.cpp  # Xbox game discs: loaded or streamed
        src/raw_disc_source.h
        src/xiso_loader.cpp  # Xbox game discs (XISO, XGD1)
        src/audio_cd_folder.cpp  # a folder of songs as an audio CD
        src/xiso_loader.h
        src/host_fs_dir.cpp   # shared folders: host side of host_fs
        src/host_fs_dir.h
        src/sparse_container.cpp  # machine containers stay sparse (NTFS)
        src/sparse_container.h
        src/host_memory.cpp  # the computer's physical memory: how large a load into memory may be
        src/host_memory.h
        src/qcow2_host.cpp  # the qcow2 library's files and inflater
        src/qcow2_host.h
        src/xbox_save_files.cpp  # Xbox game saves: export, import and the archive
        src/game_content.cpp  # games' title updates and downloadable content: the library, a folder a game
        src/game_content.h
        src/xbox360_game_content.cpp  # the Xbox 360's: its drive, its packages, XboxUnity
        src/xbox360_game_content.h
        src/xbox360_save_backups.cpp  # the 360's saves, copied before a game runs ("Protect my saves")
        src/xbox360_save_backups.h
        src/zip_entry.cpp  # a file in a zip, read at any offset where it lies
        src/zip_entry.h
        src/launch_extension.cpp  # the extension a file goes by: an Xbox 360 title's package has none of its own
        src/launch_extension.h
        src/xbox360_console_setup.cpp  # an Xbox 360 of this install's own, from J-Runner with Extras' package
        src/xbox360_console_setup.h
        src/xbox_game_content.cpp  # the Xbox's: content and update folders, signed for a console on its E:
        src/xbox_game_content.h
        src/xbox_game_content_disk.cpp  # a disk file brought in line, with its console's key
        src/xbox_patches.cpp  # Xbox games' IPS/BPS patches, kept per title and default.xbe beside the saves
        src/xbox_save_files.h
        src/xbox_save_console.cpp  # the console a disk's saves are signed on and the titles' keys (the Xbox core's EEPROM and certificate code)
        src/xbox_auto_scale.h
        src/miniz_export.h)

target_include_directories(emusyne-frontend PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_include_directories(emusyne-frontend PRIVATE
        ${CMAKE_SOURCE_DIR}/emusyne-lib/src
        ${CMAKE_SOURCE_DIR}/emusyne-gui/vendor/libchdr/include)

# The GUI adds libchdr (chdr-static) when it is built; without it, add libchdr here.
if(NOT TARGET chdr-static)
    add_subdirectory(${CMAKE_SOURCE_DIR}/emusyne-gui/vendor/libchdr
                     ${CMAKE_BINARY_DIR}/libchdr-frontend EXCLUDE_FROM_ALL)
endif()

target_link_libraries(emusyne-frontend PUBLIC emusyne-lib miniz PRIVATE chdr-static)

# A real Steel Battalion controller on the host's USB (host_usb_steel_battalion), the GUI's alone: libusb-1.0,
# linked dynamically (LGPL-2.1; NOTICES.md). Found by pkg-config, else by its header and library
# (EMUSYNE_LOCAL_LIBS_DIR, Homebrew); without it the GUI builds and runs, with no real controller.
add_library(emusyne-host-usb STATIC
        src/host_usb_steel_battalion.cpp
        src/host_usb_steel_battalion.h)
target_include_directories(emusyne-host-usb PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_include_directories(emusyne-host-usb PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
set(_emusyne_libusb_found OFF)
if(NOT ANDROID AND NOT EMSCRIPTEN)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(EMUSYNE_LIBUSB_PC QUIET IMPORTED_TARGET libusb-1.0)
    endif()
    if(EMUSYNE_LIBUSB_PC_FOUND)
        set(_emusyne_libusb_found ON)
    else()
        find_path(EMUSYNE_LIBUSB_INCLUDE_DIR libusb.h
                PATH_SUFFIXES libusb-1.0
                HINTS "${EMUSYNE_LOCAL_LIBS_DIR}/include" /opt/homebrew/include /usr/local/include)
        find_library(EMUSYNE_LIBUSB_LIBRARY NAMES usb-1.0 libusb-1.0
                HINTS "${EMUSYNE_LOCAL_LIBS_DIR}/lib" "${EMUSYNE_LOCAL_LIBS_DIR}/bin" /opt/homebrew/lib /usr/local/lib)
        if(EMUSYNE_LIBUSB_INCLUDE_DIR AND EMUSYNE_LIBUSB_LIBRARY)
            set(_emusyne_libusb_found ON)
        endif()
    endif()
endif()
option(EMUSYNE_LIBUSB "A real Steel Battalion controller on the host's USB (libusb-1.0)" ${_emusyne_libusb_found})
if(EMUSYNE_LIBUSB AND NOT _emusyne_libusb_found)
    message(WARNING "EMUSYNE_LIBUSB: libusb-1.0 not found; building without a real Steel Battalion controller")
    set(EMUSYNE_LIBUSB OFF)
endif()
if(EMUSYNE_LIBUSB)
    target_compile_definitions(emusyne-host-usb PRIVATE EMUSYNE_LIBUSB=1)
    if(EMUSYNE_LIBUSB_PC_FOUND)
        target_link_libraries(emusyne-host-usb PRIVATE PkgConfig::EMUSYNE_LIBUSB_PC)
        message(STATUS "libusb-1.0 ${EMUSYNE_LIBUSB_PC_VERSION}: a real Steel Battalion controller")
    else()
        target_include_directories(emusyne-host-usb PRIVATE ${EMUSYNE_LIBUSB_INCLUDE_DIR})
        target_link_libraries(emusyne-host-usb PRIVATE ${EMUSYNE_LIBUSB_LIBRARY})
        message(STATUS "libusb-1.0 (${EMUSYNE_LIBUSB_LIBRARY}): a real Steel Battalion controller")
    endif()
else()
    message(STATUS "No libusb-1.0: no real Steel Battalion controller")
endif()
