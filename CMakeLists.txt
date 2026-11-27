cmake_minimum_required(VERSION 3.20)
project(adaptive_roi_streamer VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

find_package(PkgConfig REQUIRED)
pkg_check_modules(AVCODEC REQUIRED IMPORTED_TARGET libavcodec)
pkg_check_modules(AVUTIL REQUIRED IMPORTED_TARGET libavutil)
pkg_check_modules(SWSCALE REQUIRED IMPORTED_TARGET libswscale)
pkg_check_modules(X264 REQUIRED IMPORTED_TARGET x264)

add_library(streamer_core STATIC
    src/frame_generator.cpp
    src/udp_socket.cpp
    src/x264_encoder.cpp
    src/h264_decoder.cpp
)

target_include_directories(streamer_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_options(streamer_core PUBLIC
    -Wall
    -Wextra
    -Wpedantic
    -Wconversion
    -Wsign-conversion
    -fstack-protector-strong
)

if(ENABLE_SANITIZERS)
    target_compile_options(streamer_core PUBLIC
        -fsanitize=address,undefined
        -fno-omit-frame-pointer
    )
    target_link_options(streamer_core PUBLIC
        -fsanitize=address,undefined
    )
endif()

target_link_libraries(streamer_core PUBLIC
    PkgConfig::AVCODEC
    PkgConfig::AVUTIL
    PkgConfig::SWSCALE
    PkgConfig::X264
)

add_executable(sender src/sender_main.cpp)
target_link_libraries(sender PRIVATE streamer_core)

add_executable(receiver src/receiver_main.cpp)
target_link_libraries(receiver PRIVATE streamer_core)
