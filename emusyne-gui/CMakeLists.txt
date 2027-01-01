set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(CMAKE_MODULE_PATH ${CMAKE_SOURCE_DIR}/cmake/modules)

# The Vulkan renderer module (emusyne-vulkan) owns the shared vk_context and the per-system
# renderer classes; this executable constructs the one it needs directly. Vulkan/SDL3/JSM_VULKAN
# and the renderer include dirs arrive via the link to emusyne-vulkan.

if(ANDROID)
    # Android runs an app's code from a shared library: SDL's activity loads libmain.so and calls its
    # SDL_main (the APK's project is emusyne-android/).
    add_library(emusyne-gui SHARED
            src/my_texture_vulkan.cpp
            src/my_texture_vulkan.h)
    set_target_properties(emusyne-gui PROPERTIES OUTPUT_NAME main)
    target_link_options(emusyne-gui PRIVATE "-Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/android_exports.map")
    set_property(TARGET emusyne-gui APPEND PROPERTY LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/android_exports.map)
    # The APK's project packages it from the build's android-libs folder.
    add_custom_command(TARGET emusyne-gui POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:emusyne-gui>
                    ${CMAKE_BINARY_DIR}/android-libs/${ANDROID_ABI}/libmain.so)
else()
    add_executable(emusyne-gui
            src/my_texture_vulkan.cpp
            src/my_texture_vulkan.h)
    emusyne_linux_dist_check(emusyne-gui)
endif()
# A product other than the default one names its executable by its id (cmake/EmusyneProduct.cmake).
if(NOT EMUSYNE_PRODUCT_DEFAULT AND NOT ANDROID)
    set_target_properties(emusyne-gui PROPERTIES OUTPUT_NAME ${EMUSYNE_PRODUCT_ID})
endif()

# Add application src
target_sources(
        emusyne-gui
        PRIVATE
        src/ccd_loader.cpp
        src/full_sys.cpp
        src/full_sys.h
        src/host_profile.cpp
        src/host_profile.h
        src/host_sleep.cpp
        src/application.h
        src/application.cpp
        src/cpu_profile_controls.cpp
        src/console_ui.cpp
        src/console_ui.h
        src/legacy_text.cpp
        src/legacy_text.h
        src/library_scan.cpp
        src/library_scan.h
        src/whp_setup.cpp
        src/whp_setup.h
        src/ui_script.cpp
        src/ui_script.h
        src/app_settings.cpp
        src/app_settings.h
        src/settings_table.h
        src/bios_service.cpp
        src/bios_service.h
        src/emu_thread.h
        src/benchmark.cpp
        src/perf_log.cpp
        src/perf_log.h
        src/console_log.cpp
        src/console_log.h
        src/bug_report.cpp
        src/bug_report.h
        src/exit_signals.cpp
        src/exit_signals.h
        src/benchmark_bundle.cpp
        src/benchmark.h
        src/key_combination.cpp
        src/hotkey_input.cpp
        src/keybinding.cpp
        src/keybinding.h
        src/keymap_translate.cpp
        src/keymap_translate.h
        src/input_layers.cpp
        src/input_layers.h
        src/gamepad_input.cpp
        src/gamepad_input.h
        src/live_pads.cpp
        src/live_pads.h
        src/fps_camera_controls.cpp
        src/fps_camera_controls.h
        src/audiowrap.cpp
        src/audio_cd_songs.cpp
        src/audio_dump.cpp
        src/audio_dump.h
        src/spatial_audio_mac.cpp
        src/folder_dialog.cpp
        src/folder_dialog.h
        src/spatial_sound_win.cpp
        src/spatial_sound_win.h
        src/head_tracking.cpp
        src/head_tracking.h
        src/audiowrap.h
        src/voice_audio.cpp
        src/voice_audio.h
        src/microphone_notice.cpp
        src/update_check.cpp
        src/update_check.h
        src/update_notice.cpp
        src/xbox360_ask.cpp
        src/xbox360_update_ask.cpp
        src/xbox360_disc_scan_ask.cpp
        src/disk_space_notice.cpp
        src/virtual_input.cpp
        src/steel_battalion_panel.cpp
        src/steel_battalion_panel.h
        src/steel_battalion_notice.cpp
        src/xbox_identity_notice.cpp
        src/xbox_render_inspector.cpp
        src/xbox360_render_inspector.cpp
        src/xbox_saves_page.cpp
        src/xbox_content_page.cpp
        src/xbox_content_page.h
        src/xbox360_drive_page.cpp
        src/xbox360_drive_page.h
        src/xbox360_title_install.cpp
        src/xbox360_saves_page.cpp
        src/xbox360_saves_page.h
        src/xbox360_title_updates_page.cpp
        src/xbox360_title_updates_page.h
        src/xbox_patches_page.cpp
        src/xbox_saves_page.h
        src/virtual_input.h
        src/build.h
        src/my_texture.h
)
# Android has no zenity or kdialog for tinyfiledialogs: its dialogs are the system's picker.
if(ANDROID)
    target_sources(emusyne-gui PRIVATE src/android_dialogs.cpp src/android_trace.cpp)
else()
    target_sources(emusyne-gui PRIVATE vendor/tinyfiledialogs/tinyfiledialogs.c)
endif()

# Add a subset of ImGui source files directly to the executable to fit our use case
target_sources(
        emusyne-gui
        PRIVATE

        # ImGui platform (SDL3) + renderer (Vulkan) backends.
        vendor/myimgui/backends/imgui_impl_sdl3.h
        vendor/myimgui/backends/imgui_impl_sdl3.cpp
        vendor/myimgui/backends/imgui_impl_vulkan.h
        vendor/myimgui/backends/imgui_impl_vulkan.cpp


        # Bonus to add some C++ specific features (the core ImGUi is a C library)
        vendor/myimgui/misc/cpp/imgui_stdlib.h
        vendor/myimgui/misc/cpp/imgui_stdlib.cpp

        # The core ImGui files
        vendor/myimgui/imconfig.h
        vendor/myimgui/imgui.h
        vendor/myimgui/imgui.cpp
        vendor/myimgui/imgui_draw.cpp
        vendor/myimgui/imgui_internal.h
        vendor/myimgui/imgui_tables.cpp
        vendor/myimgui/imgui_widgets.cpp
        vendor/myimgui/imstb_rectpack.h
        vendor/myimgui/imstb_textedit.h
        vendor/myimgui/imstb_truetype.h
)

# libchdr (chdr-static), for emusyne-frontend's .chd loaders.
set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
add_subdirectory(vendor/libchdr EXCLUDE_FROM_ALL)

target_include_directories(
    emusyne-gui
    PRIVATE
    src
    ${CMAKE_SOURCE_DIR}/emusyne-lib/src
    vendor
    vendor/myimgui
    vendor/tinyfiledialogs
    vendor/mINI/src
    vendor/nanosha256
)

target_compile_definitions(emusyne-gui PRIVATE JSM_VULKAN)
# MIR headers leak into dc_aica.h consumers via the ARM7 JIT (arm32_mir.h); SYSTEM so MIR's warnings don't trip -Werror.
target_include_directories(emusyne-gui SYSTEM PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src/vendor/mir)
target_link_libraries(emusyne-gui PRIVATE emusyne-vulkan emusyne-frontend emusyne-lib ${EMUSYNE_SDL3_LIBRARY} emusyne-pc-el1 emusyne-net)
# A real Steel Battalion controller on the host's USB (emusyne-frontend's emusyne-host-usb, libusb when found).
target_link_libraries(emusyne-gui PRIVATE emusyne-host-usb)
# A headset's view on Android (src/xr_quest.cpp, the GUI's --xr): the Khronos OpenXR loader's AAR, unpacked
# (prefab/modules/headers/include and jni/<abi>/libopenxr_loader.so), packaged beside libmain.so.
set(EMUSYNE_OPENXR_ANDROID_DIR "" CACHE PATH "The Khronos OpenXR loader for Android, unpacked (the GUI's --xr)")
if(ANDROID AND EMUSYNE_OPENXR_ANDROID_DIR)
    set(_openxr_loader "${EMUSYNE_OPENXR_ANDROID_DIR}/jni/${ANDROID_ABI}/libopenxr_loader.so")
    if(NOT EXISTS "${_openxr_loader}")
        message(FATAL_ERROR "EMUSYNE_OPENXR_ANDROID_DIR has no ${_openxr_loader}")
    endif()
    target_sources(emusyne-gui PRIVATE src/xr_quest.cpp src/xr_quest.h)
    target_include_directories(emusyne-gui PRIVATE "${EMUSYNE_OPENXR_ANDROID_DIR}/prefab/modules/headers/include")
    target_compile_definitions(emusyne-gui PRIVATE EMUSYNE_XR=1)
    target_link_libraries(emusyne-gui PRIVATE "${_openxr_loader}")
    add_custom_command(TARGET emusyne-gui POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy "${_openxr_loader}"
                    ${CMAKE_BINARY_DIR}/android-libs/${ANDROID_ABI}/libopenxr_loader.so)
endif()
# Mesa's Turnip (freedreno's Vulkan driver, MIT) built for Android, packaged beside libmain.so: the GUI draws with it
# on Adreno GPUs whose Qualcomm compiler builds only the generic pipelines (render/vk_driver_info.h). It needs
# libhardware.so, which apps cannot load, under the name libdmhwshim.so.
set(EMUSYNE_ANDROID_TURNIP "" CACHE FILEPATH "Mesa's Turnip built for Android (libvulkan_freedreno_app.so)")
if(ANDROID AND EMUSYNE_ANDROID_TURNIP)
    if(NOT EXISTS "${EMUSYNE_ANDROID_TURNIP}")
        message(FATAL_ERROR "EMUSYNE_ANDROID_TURNIP: no ${EMUSYNE_ANDROID_TURNIP}")
    endif()
    add_library(dmhwshim SHARED src/android_hwshim.c)
    add_dependencies(emusyne-gui dmhwshim)
    target_compile_definitions(emusyne-gui PRIVATE EMUSYNE_TURNIP=1)
    add_custom_command(TARGET emusyne-gui POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:dmhwshim>
                    ${CMAKE_BINARY_DIR}/android-libs/${ANDROID_ABI}/libdmhwshim.so
            COMMAND ${CMAKE_COMMAND} -E copy "${EMUSYNE_ANDROID_TURNIP}"
                    ${CMAKE_BINARY_DIR}/android-libs/${ANDROID_ABI}/libvulkan_freedreno_app.so)
endif()
emusyne_enable_el1(emusyne-gui)
if(APPLE)
    # EL1's hypervisor and the voice devices' microphone (voice_audio).
    set_target_properties(emusyne-gui PROPERTIES
            EMUSYNE_ENTITLEMENTS ${CMAKE_CURRENT_SOURCE_DIR}/res/macos/emusyne-gui.entitlements)
    # The host display's refresh (a display link), for machines whose vblanks follow it.
    target_link_libraries(emusyne-gui PRIVATE "-framework CoreVideo" "-framework CoreGraphics")
    # The spatial renderer (spatial_audio_mac): Apple's spatial mixer and the default output's kind.
    target_link_libraries(emusyne-gui PRIVATE "-framework AudioToolbox" "-framework CoreAudio")
    # The listener's head from their headphones (head_tracking_mac.mm, Objective-C++ with ARC).
    target_sources(emusyne-gui PRIVATE src/head_tracking_mac.mm)
    set_source_files_properties(src/head_tracking_mac.mm PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    target_link_libraries(emusyne-gui PRIVATE "-framework CoreMotion" "-framework Foundation")
    # The host's sleep and wake (host_sleep.cpp).
    target_link_libraries(emusyne-gui PRIVATE "-framework IOKit")
endif()
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # The host's sleep and wake (host_sleep.cpp): libsystemd, loaded at run time.
    target_link_libraries(emusyne-gui PRIVATE ${CMAKE_DL_LIBS})
    set_target_properties(emusyne-gui PROPERTIES
            BUILD_RPATH "\$ORIGIN"
            INSTALL_RPATH "\$ORIGIN")
endif()

# The app's icon (res/icon, made by tools/icon/make_icons.py). Windows takes the executable's; macOS a
# bundle's (tools/package-macos-app.zsh), and the window's for a bare executable in the Dock; Linux the
# window's.
set(EMUSYNE_ICON_DIR ${CMAKE_CURRENT_SOURCE_DIR}/res/icon)
if(WIN32)
    # The default output's form factor and spatial sound (spatial_sound_win), Windows' Sound settings.
    target_link_libraries(emusyne-gui PRIVATE ole32 shell32)
    # The update notice's question to GitHub (update_check.cpp).
    target_link_libraries(emusyne-gui PRIVATE winhttp)
    # The Windows features' states for the log (whp_setup.cpp, WMI).
    target_link_libraries(emusyne-gui PRIVATE wbemuuid oleaut32)
    # The manifest makes the process's ANSI code page UTF-8 (Windows 10 1903 and later): its arguments, environment
    # and narrow file names carry every letter, as the file dialogs' answers do.
    file(WRITE ${EMUSYNE_GENERATED_DIR}/emusyne_icon.rc "1 ICON \"${EMUSYNE_ICON_DIR}/emusyne.ico\"\n1 24 \"${CMAKE_CURRENT_SOURCE_DIR}/res/windows/emusyne.manifest\"\n")
    target_sources(emusyne-gui PRIVATE ${EMUSYNE_GENERATED_DIR}/emusyne_icon.rc)
    # The name and version in the file's Properties, and the name Task Manager shows. Windows keeps a version as four
    # numbers (0.1.12 is 0,1,12,0); the text beside them is the version as written.
    string(REGEX MATCHALL "[0-9]+" _version_numbers "${EMUSYNE_PRODUCT_VERSION}")
    list(APPEND _version_numbers 0 0 0 0)
    list(SUBLIST _version_numbers 0 4 _version_numbers)
    list(JOIN _version_numbers "," EMUSYNE_VERSION_NUMBERS)
    get_target_property(EMUSYNE_GUI_EXE_NAME emusyne-gui OUTPUT_NAME)
    if(NOT EMUSYNE_GUI_EXE_NAME)
        set(EMUSYNE_GUI_EXE_NAME emusyne-gui)
    endif()
    configure_file(res/windows/version.rc.in ${EMUSYNE_GENERATED_DIR}/emusyne_version.rc @ONLY)
    target_sources(emusyne-gui PRIVATE ${EMUSYNE_GENERATED_DIR}/emusyne_version.rc)
elseif(NOT ANDROID)
    if(APPLE)
        set(_window_icon ${EMUSYNE_ICON_DIR}/window-macos.png)
    else()
        set(_window_icon ${EMUSYNE_ICON_DIR}/window.png)
    endif()
    add_custom_command(OUTPUT ${EMUSYNE_GENERATED_DIR}/emusyne_window_icon.cpp
            COMMAND ${CMAKE_COMMAND} -DINPUT=${_window_icon}
                    -DOUTPUT=${EMUSYNE_GENERATED_DIR}/emusyne_window_icon.cpp -DNAMESPACE=gui_icon -DNAME=window_png
                    -P ${CMAKE_SOURCE_DIR}/cmake/EmusyneEmbed.cmake
            DEPENDS ${_window_icon} ${CMAKE_SOURCE_DIR}/cmake/EmusyneEmbed.cmake
            COMMENT "Embedding the window's icon"
            VERBATIM)
    target_sources(emusyne-gui PRIVATE ${EMUSYNE_GENERATED_DIR}/emusyne_window_icon.cpp)
    target_compile_definitions(emusyne-gui PRIVATE EMUSYNE_WINDOW_ICON=1)
endif()

install(TARGETS emusyne-gui RUNTIME DESTINATION bin LIBRARY DESTINATION lib)

# Linux desktop integration (a Flatpak, a distribution's package): the desktop entry, the icon and the
# AppStream entry software centers show, each named by the app ID (res/linux).
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND NOT ANDROID)
    include(GNUInstallDirs)
    set(EMUSYNE_APP_ID "io.github.raddad772.Emusyne" CACHE STRING
        "Linux app ID: the desktop entry's, the icon's and the AppStream entry's name")
    string(TIMESTAMP _emusyne_today "%Y-%m-%d" UTC)
    set(EMUSYNE_RELEASE_DATE "${_emusyne_today}" CACHE STRING "The AppStream entry's release date (YYYY-MM-DD)")
    if(EMUSYNE_PRODUCT_ID STREQUAL "emusyne-xbox")
        set(EMUSYNE_APP_SUMMARY "Original Xbox emulator")
        set(EMUSYNE_APP_KEYWORDS "emulator;Xbox;")
    else()
        set(EMUSYNE_APP_SUMMARY "Emulator of game consoles and computers")
        set(EMUSYNE_APP_KEYWORDS "emulator;")
    endif()
    get_target_property(EMUSYNE_GUI_EXE_NAME emusyne-gui OUTPUT_NAME)
    if(NOT EMUSYNE_GUI_EXE_NAME)
        set(EMUSYNE_GUI_EXE_NAME emusyne-gui)
    endif()
    configure_file(res/linux/app.desktop.in ${CMAKE_CURRENT_BINARY_DIR}/${EMUSYNE_APP_ID}.desktop @ONLY)
    configure_file(res/linux/app.metainfo.xml.in ${CMAKE_CURRENT_BINARY_DIR}/${EMUSYNE_APP_ID}.metainfo.xml @ONLY)
    install(FILES ${CMAKE_CURRENT_BINARY_DIR}/${EMUSYNE_APP_ID}.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
    install(FILES ${CMAKE_CURRENT_BINARY_DIR}/${EMUSYNE_APP_ID}.metainfo.xml DESTINATION ${CMAKE_INSTALL_DATADIR}/metainfo)
    install(FILES ${EMUSYNE_ICON_DIR}/emusyne.svg DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps
            RENAME ${EMUSYNE_APP_ID}.svg)
endif()

if(APPLE)
    # The spatial renderer offline (5.1 WAV to binaural, or --test): no device, no window.
    add_executable(spatial-render EXCLUDE_FROM_ALL src/spatial_render_tool.cpp src/spatial_audio_mac.cpp)
    target_include_directories(spatial-render PRIVATE ${CMAKE_SOURCE_DIR}/emusyne-lib/src)
    target_link_libraries(spatial-render PRIVATE "-framework AudioToolbox" "-framework CoreAudio" "-framework CoreFoundation")
endif()
