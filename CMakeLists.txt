cmake_minimum_required(VERSION 3.20)
project(adaptive_roi_streamer VERSION 0.2.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

find_package(PkgConfig REQUIRED)
pkg_check_modules(AVCODEC REQUIRED IMPORTED_TARGET libavcodec)
pkg_check_modules(AVUTIL REQUIRED IMPORTED_TARGET libavutil)
pkg_check_modules(SWSCALE REQUIRED IMPORTED_TARGET libswscale)
pkg_check_modules(AVFORMAT REQUIRED IMPORTED_TARGET libavformat)
pkg_check_modules(AVDEVICE REQUIRED IMPORTED_TARGET libavdevice)
pkg_check_modules(X264 REQUIRED IMPORTED_TARGET x264)

set(ONNXRUNTIME_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/third_party/onnxruntime")
set(ONNXRUNTIME_INCLUDE_DIR "${ONNXRUNTIME_ROOT}/include")
set(ONNXRUNTIME_LIB_DIR "${ONNXRUNTIME_ROOT}/lib")

find_library(ONNXRUNTIME_LIBRARY
    NAMES onnxruntime
    PATHS "${ONNXRUNTIME_LIB_DIR}"
    NO_DEFAULT_PATH
    REQUIRED
)

add_library(streamer_core STATIC
    src/frame_generator.cpp
    src/udp_socket.cpp
    src/x264_encoder.cpp
    src/h264_decoder.cpp
    src/telemetry_protocol.cpp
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

target_link_options(streamer_core PUBLIC
    -Wl,-z,relro,-z,now
    -Wl,-z,noexecstack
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

add_executable(sender
    src/sender_main.cpp
    src/object_detector.cpp
    src/roi_processor.cpp
    src/video_input.cpp
    src/congestion_controller.cpp
    src/metrics_logger.cpp
)

target_include_directories(sender SYSTEM PRIVATE
    "${ONNXRUNTIME_INCLUDE_DIR}"
)

target_link_libraries(sender PRIVATE
    streamer_core
    PkgConfig::AVFORMAT
    PkgConfig::AVDEVICE
    "${ONNXRUNTIME_LIBRARY}"
)

set_target_properties(sender PROPERTIES
    BUILD_RPATH_USE_ORIGIN TRUE
    BUILD_RPATH "\$ORIGIN/../third_party/onnxruntime/lib"
    INSTALL_RPATH "\$ORIGIN/../lib"
)

add_executable(receiver src/receiver_main.cpp)
target_link_libraries(receiver PRIVATE streamer_core)
