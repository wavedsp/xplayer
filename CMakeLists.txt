cmake_minimum_required(VERSION 3.16)
project(xplayer VERSION 1.0.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
find_package(PkgConfig REQUIRED)
find_package(nlohmann_json 3.10 REQUIRED)
pkg_check_modules(GTKMM REQUIRED IMPORTED_TARGET gtkmm-4.0>=4.10)
pkg_check_modules(GST REQUIRED IMPORTED_TARGET gstreamer-1.0 gstreamer-audio-1.0 gstreamer-pbutils-1.0)
include(GNUInstallDirs)

# TagLib reads/writes tags, artwork and embedded lyrics. Prefer the system library (libtag-dev); without it,
# build a pinned TagLib release statically so a non-root build still works.
pkg_check_modules(TAGLIB IMPORTED_TARGET taglib>=2.0)
option(XPLAYER_BUNDLED_TAGLIB "Build a pinned TagLib when the system taglib>=2.0 is unavailable" ON)
if(TAGLIB_FOUND)
    set(XPLAYER_TAGLIB PkgConfig::TAGLIB)
elseif(XPLAYER_BUNDLED_TAGLIB)
    message(STATUS "System taglib>=2.0 not found; building bundled TagLib 2.2.1")
    include(ExternalProject)
    set(TAGLIB_PREFIX "${CMAKE_CURRENT_BINARY_DIR}/taglib")
    ExternalProject_Add(taglib_build
        URL https://github.com/taglib/taglib/releases/download/v2.2.1/taglib-2.2.1.tar.gz
        URL_HASH SHA256=7e76b5299dcef427c486bffe455098470c8da91cf3ccb9ea804893df57389b5e
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        CMAKE_ARGS -DCMAKE_INSTALL_PREFIX=<INSTALL_DIR> -DCMAKE_INSTALL_LIBDIR=lib -DCMAKE_BUILD_TYPE=Release
            -DBUILD_SHARED_LIBS=OFF -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DBUILD_BINDINGS=OFF -DBUILD_TESTING=OFF
            -DBUILD_EXAMPLES=OFF -DWITH_ZLIB=OFF
        INSTALL_DIR "${TAGLIB_PREFIX}"
        BUILD_BYPRODUCTS "${TAGLIB_PREFIX}/lib/libtag.a")
    file(MAKE_DIRECTORY "${TAGLIB_PREFIX}/include/taglib")
    add_library(xplayer_taglib STATIC IMPORTED)
    set_target_properties(xplayer_taglib PROPERTIES
        IMPORTED_LOCATION "${TAGLIB_PREFIX}/lib/libtag.a"
        INTERFACE_INCLUDE_DIRECTORIES "${TAGLIB_PREFIX}/include/taglib"
        INTERFACE_COMPILE_DEFINITIONS TAGLIB_STATIC)
    set(XPLAYER_TAGLIB xplayer_taglib)
else()
    message(FATAL_ERROR "taglib>=2.0 is required: install libtag-dev or enable XPLAYER_BUNDLED_TAGLIB")
endif()

add_library(xplayer_core src/FormatProbe.cpp src/Library.cpp src/Lyrics.cpp src/PlaybackOrder.cpp src/Player.cpp src/Probe.cpp
    src/XsapLauncher.cpp src/Tags.cpp src/FileEditor.cpp src/Online.cpp)
target_include_directories(xplayer_core PUBLIC src)
target_link_libraries(xplayer_core PUBLIC nlohmann_json::nlohmann_json PkgConfig::GTKMM PkgConfig::GST
    PRIVATE ${XPLAYER_TAGLIB})
if(TARGET taglib_build)
    add_dependencies(xplayer_core taglib_build)
endif()
target_compile_options(xplayer_core PRIVATE -Wall -Wextra -Wpedantic)
find_program(GLIB_COMPILE_RESOURCES glib-compile-resources REQUIRED)
file(GLOB XPLAYER_ICONS CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/data/icons/*.svg")
add_custom_command(
    OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/xplayer-resources.c"
    COMMAND "${GLIB_COMPILE_RESOURCES}" "${CMAKE_CURRENT_SOURCE_DIR}/data/xplayer.gresource.xml"
        --sourcedir "${CMAKE_CURRENT_SOURCE_DIR}/data" --generate-source
        --target "${CMAKE_CURRENT_BINARY_DIR}/xplayer-resources.c"
    DEPENDS data/xplayer.gresource.xml data/org.tianwang.xplayer.svg ${XPLAYER_ICONS}
    VERBATIM)
add_executable(xplayer src/main.cpp src/Window.cpp src/HelpWindow.cpp "${CMAKE_CURRENT_BINARY_DIR}/xplayer-resources.c")
target_link_libraries(xplayer PRIVATE xplayer_core)
target_compile_definitions(xplayer PRIVATE XPLAYER_VERSION="${PROJECT_VERSION}")
target_compile_options(xplayer PRIVATE -Wall -Wextra "$<$<COMPILE_LANGUAGE:CXX>:-Wpedantic>")

install(TARGETS xplayer RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES data/org.tianwang.xplayer.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
install(FILES data/org.tianwang.xplayer.svg DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)
install(FILES LICENSE DESTINATION ${CMAKE_INSTALL_DATADIR}/licenses/xplayer)
# GNOME Shell only rescans an icon theme when its top directory changes, so a new icon in an existing
# hicolor/scalable/apps stays invisible until the next login. Refresh the theme and desktop database
# (skipped for staged DESTDIR/package builds, whose package manager triggers do this).
install(CODE "
if(\"\$ENV{DESTDIR}\" STREQUAL \"\")
    set(_hicolor \"\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_DATADIR}/icons/hicolor\")
    find_program(_icon_cache gtk-update-icon-cache)
    if(EXISTS \"\${_hicolor}/icon-theme.cache\" AND _icon_cache)
        execute_process(COMMAND \"\${_icon_cache}\" -q -f -t \"\${_hicolor}\")
    else()
        file(TOUCH_NOCREATE \"\${_hicolor}\")
    endif()
    find_program(_desktop_database update-desktop-database)
    if(_desktop_database)
        execute_process(COMMAND \"\${_desktop_database}\" -q \"\${CMAKE_INSTALL_PREFIX}/${CMAKE_INSTALL_DATADIR}/applications\")
    endif()
endif()")

include(CTest)
if(BUILD_TESTING)
    add_executable(xplayer_tests tests/Tests.cpp)
    target_link_libraries(xplayer_tests PRIVATE xplayer_core ${XPLAYER_TAGLIB})
    target_compile_options(xplayer_tests PRIVATE -Wall -Wextra -Wpedantic)
    add_test(NAME xplayer_tests COMMAND xplayer_tests)
    set_tests_properties(xplayer_tests PROPERTIES TIMEOUT 40)
endif()
