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
        src/disc_image.h
        src/raw_disc_source.cpp  # Xbox game discs: loaded or streamed
        src/raw_disc_source.h
        src/xiso_loader.cpp  # Xbox game discs (XISO, XGD1)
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
        src/xbox_game_content.cpp  # the Xbox's: content and update folders, signed for a console on its E:
        src/xbox_game_content.h
        src/xbox_game_content_disk.cpp  # a disk file brought in line, with its console's key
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
