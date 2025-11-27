cmake_minimum_required(VERSION 3.0)
project (rtc_server)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  message("Setting build type to 'Debug' as none was specified.")
  set(CMAKE_BUILD_TYPE Debug CACHE STRING "Choose the type of build." FORCE)
  # Set the possible values of build type for cmake-gui
  set_property(CACHE CMAKE_BUILD_TYPE PROPERTY STRINGS "Debug" "Release"
    "MinSizeRel" "RelWithDebInfo")
endif()
set (CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS} -fsanitize=address -fno-omit-frame-pointer -no-pie" CACHE STRING "Set C++ Compiler Flags" FORCE)
set (CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} -no-pie" CACHE STRING "Set Executable Linker Flags" FORCE)

# ============================================================================
# Include Directories
# ============================================================================
include_directories(
  # 项目源码目录
  ${CMAKE_CURRENT_SOURCE_DIR}
  ${CMAKE_CURRENT_SOURCE_DIR}/src
  ${CMAKE_CURRENT_SOURCE_DIR}/src/core
  ${CMAKE_CURRENT_SOURCE_DIR}/src/dtls
  ${CMAKE_CURRENT_SOURCE_DIR}/src/ice
  ${CMAKE_CURRENT_SOURCE_DIR}/src/rtp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/srtp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/media
  ${CMAKE_CURRENT_SOURCE_DIR}/src/rtmp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/transcoder
  ${CMAKE_CURRENT_SOURCE_DIR}/src/recorder
  ${CMAKE_CURRENT_SOURCE_DIR}/src/transport
  ${CMAKE_CURRENT_SOURCE_DIR}/src/signaling
  ${CMAKE_CURRENT_SOURCE_DIR}/src/config
  # 本地第三方库（3rdparty）
  ${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/include
)

# ============================================================================
# Link Directories
# ============================================================================
# 本地第三方库目录（3rdparty）
link_directories(${CMAKE_CURRENT_SOURCE_DIR}/3rdparty/lib)

# ============================================================================
# Source Files
# ============================================================================
file(GLOB SRC_LIST 
  ${CMAKE_CURRENT_SOURCE_DIR}/src/core/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/dtls/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/ice/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/rtp/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/srtp/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/media/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/rtmp/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/transcoder/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/recorder/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/transport/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/signaling/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/src/config/*.cpp
  ${CMAKE_CURRENT_SOURCE_DIR}/main.cpp
)

# ============================================================================
# External Libraries
# ============================================================================

# 本地第三方库（3rdparty）- 位于 3rdparty/lib 目录
# FFmpeg 库（用于 RTMP 流处理和音视频编解码，版本: 4.4）
# - avformat: 容器格式处理
# - avcodec: 音视频编解码
# - avfilter: 音视频滤镜
# - swresample: 音频重采样
# - avutil: 工具库
set(THIRDPARTY_LIBS
  avformat
  avcodec
  avfilter
  swresample
  avutil
)

# 其他本地第三方库
# - sdptransform: SDP 解析和生成库（版本: 1.2.9）
# - srtp2: 安全实时传输协议库（版本: 2.3.0）
# - spdlog: 快速 C++ 日志库（版本: 1.8.5）
set(OTHER_THIRDPARTY_LIBS
  sdptransform
  srtp2
  spdlog
)

# 系统库（通过系统包管理器安装，或使用本地编译版本）
# - ssl: OpenSSL 库（版本: 1.1.1j，本地编译）
# - rtmp: librtmp 库（用于 RTMP 协议处理）
# - crypto: OpenSSL 加密库（版本: 1.1.1j，本地编译）
# - opus: Opus 音频编解码库（版本: 1.3.1，本地编译）
# - bz2: bzip2 压缩库（系统库）
# - lzma: LZMA 压缩库（系统库）
# - z: zlib 压缩库（系统库）
# - dl: 动态链接库（POSIX，系统库）
# - pthread: POSIX 线程库（系统库）
set(SYSTEM_LIBS
  ssl
  crypto
  opus
  rtmp
  bz2
  lzma
  z
  dl
  pthread
)

# 合并所有库
set(LINK_LIBRARYS
  ${THIRDPARTY_LIBS}
  ${OTHER_THIRDPARTY_LIBS}
  ${SYSTEM_LIBS}
)

add_executable(${PROJECT_NAME} ${SRC_LIST})

target_link_libraries(${PROJECT_NAME}  ${LINK_LIBRARYS})
