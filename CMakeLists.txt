cmake_minimum_required(VERSION 3.14)

# Extract version from environment or use default
if(DEFINED ENV{RELEASE_VERSION} AND NOT "$ENV{RELEASE_VERSION}" STREQUAL "")
  set(PROJECT_VERSION_STRING $ENV{RELEASE_VERSION})
else()
  set(PROJECT_VERSION_STRING "1.0.0-snapshot")
endif()

project(rtp2httpd
  LANGUAGES C
  DESCRIPTION "RTP to HTTP streaming daemon"
)

# ── Compile commands (for clangd) ─────────────────────────────────
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# ── C standard ──────────────────────────────────────────────────────
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)

# ── Platform detection ──────────────────────────────────────────────
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  set(PLATFORM_LINUX TRUE)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Darwin")
  set(PLATFORM_MACOS TRUE)
elseif(CMAKE_SYSTEM_NAME STREQUAL "FreeBSD")
  set(PLATFORM_FREEBSD TRUE)
endif()

# ── Source files ────────────────────────────────────────────────────
set(COMMON_SOURCES
  src/rtp2httpd.c
  src/supervisor.c
  src/pid_file.c
  src/configuration.c
  src/access_log.c
  src/http.c
  src/http_headers.c
  src/http_fetch.c
  src/service.c
  src/url_template.c
  src/rtp.c
  src/rtp_reorder.c
  src/rtp_fec.c
  src/rs_fec.c
  src/multicast.c
  src/fcc.c
  src/fcc_telecom.c
  src/fcc_huawei.c
  src/stream.c
  src/rtsp.c
  src/http_chunked_decoder.c
  src/http_proxy.c
  src/http_proxy_rewrite.c
  src/stun.c
  src/snapshot.c
  src/download.c
  src/download_mp4.c
  src/download_av.c
  src/timezone.c
  src/status.c
  src/connection.c
  src/worker.c
  src/unix_socket.c
  src/buffer_pool.c
  src/send_queue.c
  src/m3u.c
  src/epg.c
  src/embedded_web.c
  src/utils.c
  src/vendor/hashmap/hashmap.c
  src/vendor/md5/md5.c
  src/vendor/picohttpparser/picohttpparser.c
)

# Platform-specific poller backend
if(PLATFORM_LINUX)
  list(APPEND COMMON_SOURCES src/poller_epoll.c)
elseif(PLATFORM_MACOS OR PLATFORM_FREEBSD)
  list(APPEND COMMON_SOURCES src/poller_kqueue.c)
endif()

# ── Build target ────────────────────────────────────────────────────
add_executable(rtp2httpd ${COMMON_SOURCES})

target_include_directories(rtp2httpd PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)

# ── Install directories (needed before compile definitions) ────────
include(GNUInstallDirs)

# ── Compile definitions ────────────────────────────────────────────
target_compile_definitions(rtp2httpd PRIVATE
  SYSCONFDIR="${CMAKE_INSTALL_FULL_SYSCONFDIR}"
  PACKAGE="${PROJECT_NAME}"
  VERSION="${PROJECT_VERSION_STRING}"
)

if(PLATFORM_LINUX)
  # _GNU_SOURCE implies _DEFAULT_SOURCE on glibc
  target_compile_definitions(rtp2httpd PRIVATE _GNU_SOURCE)
endif()

# ── Compiler warnings ──────────────────────────────────────────────
set(WARN_FLAGS
  -Wall -Wextra -Wunused
  -Wformat=2 -Wformat-security
  -Wstrict-prototypes -Wmissing-prototypes
  -Wold-style-definition -Wpointer-arith
  -Wcast-align -Wcast-qual -Wshadow
  -Wwrite-strings -Wredundant-decls
  -Wnull-dereference
  -Wundef -Wvla
)

# GCC-specific warnings
if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
  if(CMAKE_C_COMPILER_VERSION VERSION_GREATER_EQUAL "6.0")
    list(APPEND WARN_FLAGS -Wduplicated-cond -Wlogical-op -Wjump-misses-init)
  endif()
  if(CMAKE_C_COMPILER_VERSION VERSION_GREATER_EQUAL "7.0")
    list(APPEND WARN_FLAGS -Wduplicated-branches)
  endif()
endif()

target_compile_options(rtp2httpd PRIVATE ${WARN_FLAGS})

# ── Build type default ──────────────────────────────────────────────
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE "Release" CACHE STRING "Build type" FORCE)
endif()

# ── Aggressive optimizations (opt-in) ──────────────────────────────
option(ENABLE_AGGRESSIVE_OPT "Enable aggressive optimizations (LTO, fast-math)" OFF)

if(ENABLE_AGGRESSIVE_OPT)
  target_compile_options(rtp2httpd PRIVATE
    -finline-functions -funroll-loops -ftree-vectorize
    -ffast-math -fomit-frame-pointer
  )
  if(CMAKE_C_COMPILER_ID STREQUAL "GNU")
    target_compile_options(rtp2httpd PRIVATE -flto=auto -finline-limit=600)
    target_link_options(rtp2httpd PRIVATE -flto)
  endif()
endif()

# ── Security hardening ──────────────────────────────────────────────
if(PLATFORM_LINUX OR PLATFORM_FREEBSD)
  target_compile_options(rtp2httpd PRIVATE -fstack-protector-strong)
  # _FORTIFY_SOURCE requires optimization >= -O1
  if(NOT CMAKE_BUILD_TYPE STREQUAL "Debug")
    target_compile_definitions(rtp2httpd PRIVATE _FORTIFY_SOURCE=2)
  endif()
endif()

# ── Libraries ───────────────────────────────────────────────────────
find_package(Threads REQUIRED)
# Math functions require libm on some Unix platforms; macOS maps it to libSystem.
target_link_libraries(rtp2httpd PRIVATE Threads::Threads m)

# ── Built-in FFmpeg downloader ──────────────────────────────────────
option(ENABLE_FFMPEG "Link FFmpeg libraries for replay MP4 downloads" OFF)
set(FFMPEG_ROOT "" CACHE PATH "Prefix containing FFmpeg headers and static libraries")

if(ENABLE_FFMPEG)
  find_path(FFMPEG_INCLUDE_DIR libavformat/avformat.h HINTS ${FFMPEG_ROOT}/include)
  find_library(FFMPEG_AVFORMAT_LIB NAMES avformat HINTS ${FFMPEG_ROOT}/lib)
  find_library(FFMPEG_AVCODEC_LIB NAMES avcodec HINTS ${FFMPEG_ROOT}/lib)
  find_library(FFMPEG_SWRESAMPLE_LIB NAMES swresample HINTS ${FFMPEG_ROOT}/lib)
  find_library(FFMPEG_AVUTIL_LIB NAMES avutil HINTS ${FFMPEG_ROOT}/lib)
  if(NOT FFMPEG_INCLUDE_DIR OR NOT FFMPEG_AVFORMAT_LIB OR NOT FFMPEG_AVCODEC_LIB
      OR NOT FFMPEG_SWRESAMPLE_LIB OR NOT FFMPEG_AVUTIL_LIB)
    message(FATAL_ERROR "ENABLE_FFMPEG requested but FFmpeg libraries were not found")
  endif()
  target_include_directories(rtp2httpd PRIVATE ${FFMPEG_INCLUDE_DIR})
  target_compile_definitions(rtp2httpd PRIVATE ENABLE_FFMPEG=1)
  target_link_libraries(rtp2httpd PRIVATE
    -Wl,--start-group
    ${FFMPEG_AVFORMAT_LIB} ${FFMPEG_AVCODEC_LIB} ${FFMPEG_SWRESAMPLE_LIB} ${FFMPEG_AVUTIL_LIB}
    -Wl,--end-group
  )
  target_link_libraries(rtp2httpd PRIVATE m)
endif()

if(PLATFORM_LINUX)
  # rt library for clock_gettime (not needed on macOS)
  target_link_libraries(rtp2httpd PRIVATE rt)
endif()

# ── Installation ────────────────────────────────────────────────────
install(TARGETS rtp2httpd
  RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)

install(FILES rtp2httpd.conf
  DESTINATION ${CMAKE_INSTALL_SYSCONFDIR}
)

# ── Summary ─────────────────────────────────────────────────────────
message(STATUS "")
message(STATUS "rtp2httpd build configuration:")
message(STATUS "  Platform:       ${CMAKE_SYSTEM_NAME}")
message(STATUS "  Compiler:       ${CMAKE_C_COMPILER_ID} ${CMAKE_C_COMPILER_VERSION}")
message(STATUS "  Build type:     ${CMAKE_BUILD_TYPE}")
message(STATUS "  Aggressive opt: ${ENABLE_AGGRESSIVE_OPT}")
message(STATUS "  Install prefix: ${CMAKE_INSTALL_PREFIX}")
message(STATUS "")
