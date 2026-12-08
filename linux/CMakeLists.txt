cmake_minimum_required(VERSION 3.20)
project(AnyWheel LANGUAGES CXX)
# AnyWheel for Linux. Needs: GTK 4, libevdev, libcurl, a C++17 compiler.
#   cmake -S linux -B linux/build -DCMAKE_BUILD_TYPE=Release && cmake --build linux/build

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(GTK4 REQUIRED IMPORTED_TARGET gtk4)
pkg_check_modules(EVDEV REQUIRED IMPORTED_TARGET libevdev)
pkg_check_modules(CURL REQUIRED IMPORTED_TARGET libcurl)

set(REPO ${CMAKE_CURRENT_SOURCE_DIR}/..)
file(READ ${REPO}/VERSION AW_VERSION)
string(STRIP "${AW_VERSION}" AW_VERSION)
set(GEN ${CMAKE_CURRENT_BINARY_DIR}/gen)
file(WRITE ${GEN}/version.h "#pragma once\n#define AW_VERSION \"${AW_VERSION}\"\n")

# Embed a file as a byte array (the phone web UI and the logo), like the Windows .rc resources.
function(embed_file input symbol output)
  add_custom_command(OUTPUT ${output}
    COMMAND ${CMAKE_COMMAND} -DIN=${input} -DSYM=${symbol} -DOUT=${output} -P ${CMAKE_CURRENT_SOURCE_DIR}/embed.cmake
    DEPENDS ${input} ${CMAKE_CURRENT_SOURCE_DIR}/embed.cmake VERBATIM)
endfunction()
embed_file(${REPO}/web/index.html aw_index_html ${GEN}/index_html.cpp)
embed_file(${REPO}/windows/res/AnyWheel.png aw_logo_png ${GEN}/logo_png.cpp)

add_executable(AnyWheel src/main.cpp ${GEN}/index_html.cpp ${GEN}/logo_png.cpp)
target_include_directories(AnyWheel PRIVATE ${GEN} ${REPO}/windows/src)   # synth.h and qr.h are shared with Windows
target_link_libraries(AnyWheel PRIVATE PkgConfig::GTK4 PkgConfig::EVDEV PkgConfig::CURL pthread)
target_compile_options(AnyWheel PRIVATE -Wall -Wno-unused-function -Wno-missing-field-initializers)

# Hardware-free tests: telemetry parser / synthesizer (shared) + the Linux force-feedback translation.
add_executable(anywheel_tests tests/tests.cpp)
target_include_directories(anywheel_tests PRIVATE ${REPO}/windows/src)
enable_testing()
add_test(NAME synth COMMAND anywheel_tests)

# End-to-end test with a simulated PXN V99 (needs /dev/uinput and a desktop session):  build/sim_wheel build/AnyWheel
add_executable(sim_wheel tests/sim_wheel.cpp)
target_link_libraries(sim_wheel PRIVATE pthread)

install(TARGETS AnyWheel RUNTIME DESTINATION bin)
