find_package(PkgConfig REQUIRED)
pkg_check_modules(DERPBIRD_RUNE REQUIRED IMPORTED_TARGET GLOBAL
    vulkan fribidi libunibreak libutf8proc wayland-client wayland-cursor
    fontconfig freetype2 harfbuzz libpng)
add_library(derpbird_ui STATIC IMPORTED GLOBAL)
set_target_properties(derpbird_ui PROPERTIES
    IMPORTED_LOCATION "${CMAKE_CURRENT_SOURCE_DIR}/libderpbird_ui.a"
    INTERFACE_INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}"
    INTERFACE_LINK_LIBRARIES PkgConfig::DERPBIRD_RUNE)

# Standalone tests link the Rune C ABI only.
if (NOT TARGET hubipc)
    return()
endif()

if (NOT USE_VULKAN_DMABUF_IMAGES)
    message(FATAL_ERROR "Rune requires Vulkan DMA-BUF images")
endif()
find_program(WAYLAND_SCANNER_EXECUTABLE wayland-scanner REQUIRED)
add_library(derpbird_wayland STATIC
    ../Qt/WaylandGpu.cpp ../Qt/WaylandPageSurface.cpp ../Qt/WaylandRegistry.cpp)
target_include_directories(derpbird_wayland PUBLIC "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(derpbird_wayland PUBLIC PkgConfig::DERPBIRD_RUNE LibGfx)
foreach(protocol linux-dmabuf-v1 presentation-time viewporter pointer-constraints-unstable-v1 relative-pointer-unstable-v1)
    set(xml "${CMAKE_CURRENT_SOURCE_DIR}/../Qt/Protocols/${protocol}.xml")
    add_custom_command(
        OUTPUT ${protocol}-client-protocol.h ${protocol}-protocol.c
        COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" client-header "${xml}" ${protocol}-client-protocol.h
        COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" private-code "${xml}" ${protocol}-protocol.c
        DEPENDS "${xml}" VERBATIM)
    target_sources(derpbird_wayland PRIVATE ${protocol}-client-protocol.h ${protocol}-protocol.c)
endforeach()

pkg_check_modules(RUNE_INPUT REQUIRED IMPORTED_TARGET atk atk-bridge-2.0 xkbcommon libportal gio-2.0 gio-unix-2.0 libsecret-1>=0.19)
pkg_check_modules(WAYLAND_PROTOCOLS REQUIRED wayland-protocols)
pkg_get_variable(WAYLAND_PROTOCOLS_DATADIR wayland-protocols pkgdatadir)
set(protocol "${WAYLAND_PROTOCOLS_DATADIR}/stable/xdg-shell/xdg-shell.xml")
add_custom_command(
    OUTPUT xdg-shell-client-protocol.h xdg-shell-protocol.c
    COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" client-header "${protocol}" xdg-shell-client-protocol.h
    COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" private-code "${protocol}" xdg-shell-protocol.c
    DEPENDS "${protocol}" VERBATIM)
foreach(protocol xdg-activation xdg-toplevel-icon)
    set(xml "${WAYLAND_PROTOCOLS_DATADIR}/staging/${protocol}/${protocol}-v1.xml")
    add_custom_command(
        OUTPUT ${protocol}-v1-client-protocol.h ${protocol}-v1-protocol.c
        COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" client-header "${xml}" ${protocol}-v1-client-protocol.h
        COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" private-code "${xml}" ${protocol}-v1-protocol.c
        DEPENDS "${xml}" VERBATIM)
endforeach()
set(text_input_protocol "${WAYLAND_PROTOCOLS_DATADIR}/unstable/text-input/text-input-unstable-v3.xml")
add_custom_command(
    OUTPUT text-input-unstable-v3-client-protocol.h text-input-unstable-v3-protocol.c
    COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" client-header "${text_input_protocol}" text-input-unstable-v3-client-protocol.h
    COMMAND "${WAYLAND_SCANNER_EXECUTABLE}" private-code "${text_input_protocol}" text-input-unstable-v3-protocol.c
    DEPENDS "${text_input_protocol}" VERBATIM)
add_executable(ladybird
    RuneAccessibility.cpp RuneAtkTree.cpp RuneAtkText.cpp
    RuneSystemIntegration.cpp ../Qt/DefaultBrowserLinux.cpp
    RuneDesktop.cpp RuneLanguage.cpp RunePointerLock.cpp RunePreferences.cpp RunePageMenus.cpp RunePageCapture.cpp RunePip.cpp
    RuneSession.cpp ../Qt/SessionStore.cpp ../Qt/SessionHistorySnapshotStorage.cpp
    RuneBrowser.cpp RuneIME.cpp RuneFilePicker.cpp RuneBookmarks.cpp RuneServices.cpp RuneWindow.cpp RuneInput.cpp RuneDevTools.cpp RuneScreenshot.cpp
    text-input-unstable-v3-client-protocol.h text-input-unstable-v3-protocol.c
    xdg-shell-client-protocol.h xdg-shell-protocol.c
    xdg-activation-v1-client-protocol.h xdg-activation-v1-protocol.c
    xdg-toplevel-icon-v1-client-protocol.h xdg-toplevel-icon-v1-protocol.c)
add_dependencies(ladybird hubipc)
find_package(OpenSSL REQUIRED)
target_include_directories(ladybird PRIVATE "${CMAKE_CURRENT_BINARY_DIR}"
    "${LADYBIRD_SOURCE_DIR}" "${LADYBIRD_SOURCE_DIR}/Services")
target_link_libraries(ladybird PRIVATE derpbird_ui derpbird_wayland PkgConfig::RUNE_INPUT
    hubipc LibThreading LibUnicode OpenSSL::Crypto LibRegex LibCore LibDatabase LibGfx LibImageDecoders LibIPC LibHTTP LibMain LibURL LibWebView LibWakeLock LibFileSystem)
create_ladybird_bundle(ladybird)
