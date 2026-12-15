cmake_minimum_required(VERSION 3.16)
project(intellistar_gl LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)

pkg_check_modules(SDL2 REQUIRED sdl2)
pkg_check_modules(EPOXY REQUIRED epoxy)
pkg_check_modules(GL REQUIRED gl)
pkg_check_modules(FREETYPE REQUIRED freetype2)
pkg_check_modules(PNG REQUIRED libpng16)
pkg_check_modules(TURBOJPEG REQUIRED libturbojpeg)
pkg_check_modules(WEBP REQUIRED libwebp)
pkg_check_modules(WEBPDEMUX REQUIRED libwebpdemux)
pkg_check_modules(RSVG REQUIRED librsvg-2.0)
pkg_check_modules(CAIRO REQUIRED cairo)
pkg_check_modules(CURL REQUIRED libcurl)
pkg_check_modules(MPG123 REQUIRED libmpg123)
pkg_check_modules(VORBISFILE REQUIRED vorbisfile)
pkg_check_modules(ZLIB REQUIRED zlib)

add_executable(intellistar-gl
    src/main.cpp
    src/config.cpp
    src/http_client.cpp
    src/gl_renderer.cpp
    src/text_renderer.cpp
    src/assets.cpp
    src/audio_engine.cpp
    src/weather_service.cpp
    src/radar_engine.cpp
    src/slide_engine.cpp
)

target_include_directories(intellistar-gl PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${SDL2_INCLUDE_DIRS}
    ${EPOXY_INCLUDE_DIRS}
    ${GL_INCLUDE_DIRS}
    ${FREETYPE_INCLUDE_DIRS}
    ${PNG_INCLUDE_DIRS}
    ${TURBOJPEG_INCLUDE_DIRS}
    ${WEBP_INCLUDE_DIRS}
    ${WEBPDEMUX_INCLUDE_DIRS}
    ${RSVG_INCLUDE_DIRS}
    ${CAIRO_INCLUDE_DIRS}
    ${CURL_INCLUDE_DIRS}
    ${MPG123_INCLUDE_DIRS}
    ${VORBISFILE_INCLUDE_DIRS}
    ${ZLIB_INCLUDE_DIRS}
)

target_link_libraries(intellistar-gl PRIVATE
    ${SDL2_LIBRARIES}
    ${EPOXY_LIBRARIES}
    ${GL_LIBRARIES}
    ${FREETYPE_LIBRARIES}
    ${PNG_LIBRARIES}
    ${TURBOJPEG_LIBRARIES}
    ${WEBP_LIBRARIES}
    ${WEBPDEMUX_LIBRARIES}
    ${RSVG_LIBRARIES}
    ${CAIRO_LIBRARIES}
    ${CURL_LIBRARIES}
    ${MPG123_LIBRARIES}
    ${VORBISFILE_LIBRARIES}
    ${ZLIB_LIBRARIES}
    Threads::Threads
)

target_compile_options(intellistar-gl PRIVATE
    -O2
    -Wall
    -Wextra
    -Wno-unused-parameter
    -Wno-missing-field-initializers
)
