find_package(PkgConfig REQUIRED)
pkg_check_modules(NITLINK_LINUX REQUIRED IMPORTED_TARGET
    gtk+-3.0 gstreamer-app-1.0 gstreamer-video-1.0 gstreamer-wayland-1.0 wayland-client
    webkit2gtk-4.1 json-glib-1.0)

enable_language(C)
pkg_get_variable(wayland_protocols wayland-protocols pkgdatadir)
find_program(wayland_scanner wayland-scanner REQUIRED)
set(content_type_xml "${wayland_protocols}/staging/content-type/content-type-v1.xml")
if(NOT EXISTS "${content_type_xml}")
    message(FATAL_ERROR "NitLink requires the Wayland content-type protocol definitions.")
endif()
set(content_type_header "${CMAKE_CURRENT_BINARY_DIR}/content-type-client.h")
set(content_type_code "${CMAKE_CURRENT_BINARY_DIR}/content-type.c")
add_custom_command(OUTPUT "${content_type_header}" "${content_type_code}"
    COMMAND "${wayland_scanner}" client-header "${content_type_xml}" "${content_type_header}"
    COMMAND "${wayland_scanner}" private-code "${content_type_xml}" "${content_type_code}"
    DEPENDS "${content_type_xml}"
    VERBATIM)
add_executable(nitlink main.cpp "${content_type_header}" "${content_type_code}")
set(tearing_xml "${wayland_protocols}/staging/tearing-control/tearing-control-v1.xml")
if(EXISTS "${tearing_xml}")
    set(tearing_header "${CMAKE_CURRENT_BINARY_DIR}/tearing-control-client.h")
    set(tearing_code "${CMAKE_CURRENT_BINARY_DIR}/tearing-control.c")
    add_custom_command(OUTPUT "${tearing_header}" "${tearing_code}"
        COMMAND "${wayland_scanner}" client-header "${tearing_xml}" "${tearing_header}"
        COMMAND "${wayland_scanner}" private-code "${tearing_xml}" "${tearing_code}"
        DEPENDS "${tearing_xml}"
        VERBATIM)
    target_sources(nitlink PRIVATE "${tearing_header}" "${tearing_code}")
    target_compile_definitions(nitlink PRIVATE NITLINK_WAYLAND_TEARING=1)
endif()
target_include_directories(nitlink PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(nitlink PRIVATE PkgConfig::NITLINK_LINUX)
target_compile_options(nitlink PRIVATE -Wall -Wextra -Wpedantic)

include(GNUInstallDirs)
set(menu_install_dir "${CMAKE_INSTALL_DATADIR}/nitlink")
set(menu_build_dir "${CMAKE_CURRENT_BINARY_DIR}/share/nitlink")
file(MAKE_DIRECTORY "${menu_build_dir}/assets")
configure_file("${PROJECT_SOURCE_DIR}/nitlink-menu.html" "${menu_build_dir}/nitlink-menu.html" COPYONLY)
configure_file(menu.js "${menu_build_dir}/linux-menu.js" COPYONLY)
file(COPY "${PROJECT_SOURCE_DIR}/assets/menu" DESTINATION "${menu_build_dir}/assets")
file(COPY "${PROJECT_SOURCE_DIR}/locales" DESTINATION "${menu_build_dir}")
target_compile_definitions(nitlink PRIVATE
    NITLINK_MENU_DIR="${CMAKE_INSTALL_FULL_DATADIR}/nitlink"
    NITLINK_BUILD_MENU_DIR="${menu_build_dir}")
install(DIRECTORY "${menu_build_dir}/" DESTINATION "${menu_install_dir}")
set(app_id io.github.nitlink_dev.NitLink)
set(metadata_dir "${PROJECT_SOURCE_DIR}/packaging/flatpak")
install(TARGETS nitlink RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
install(FILES "${metadata_dir}/${app_id}.desktop"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/applications")
install(FILES "${metadata_dir}/${app_id}.metainfo.xml"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/metainfo")
install(FILES "${PROJECT_SOURCE_DIR}/assets/nitlink.svg"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps"
    RENAME "${app_id}.svg")
install(FILES "${PROJECT_SOURCE_DIR}/LICENSE"
    DESTINATION "${CMAKE_INSTALL_DATADIR}/licenses/nitlink")
