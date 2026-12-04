# Builds libpomme-web (the C API pomme loads) and its smoke test against an
# installed WPE WebKit. scripts/build-webkit.sh installs one; point
# PKG_CONFIG_PATH at it.
cmake_minimum_required(VERSION 3.20)
project(pomme-web C)

find_package(PkgConfig REQUIRED)
pkg_check_modules(WPE REQUIRED IMPORTED_TARGET wpe-webkit-2.0 wpe-platform-headless-2.0)
find_package(ZLIB REQUIRED)
find_package(Threads REQUIRED)

set(POMME_WEB_WEBKIT_VERSION "${WPE_wpe-webkit-2.0_VERSION}" CACHE STRING "WebKit version reported by the library")

add_library(pomme-web SHARED api/pomme_web.c)
target_include_directories(pomme-web PUBLIC api)
target_compile_definitions(pomme-web PRIVATE POMME_WEB_WEBKIT_VERSION="${POMME_WEB_WEBKIT_VERSION}")
target_compile_options(pomme-web PRIVATE -Wall -Wextra -fvisibility=hidden)
target_link_libraries(pomme-web PRIVATE PkgConfig::WPE ${CMAKE_DL_LIBS})
set_target_properties(pomme-web PROPERTIES
    C_STANDARD 11
    INSTALL_RPATH "$ORIGIN"
    BUILD_WITH_INSTALL_RPATH OFF)

add_executable(pomme-web-smoke tests/smoke.c)
target_link_libraries(pomme-web-smoke PRIVATE pomme-web ZLIB::ZLIB Threads::Threads)
set_target_properties(pomme-web-smoke PROPERTIES INSTALL_RPATH "$ORIGIN/../lib")

install(TARGETS pomme-web LIBRARY DESTINATION lib)
install(TARGETS pomme-web-smoke RUNTIME DESTINATION bin)
install(FILES api/pomme_web.h DESTINATION include)
