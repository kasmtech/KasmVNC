# Windows (MSVC + vcpkg) build configuration.
#
# Included from the top-level CMakeLists.txt only when WIN32. Dependencies come
# from vcpkg in manifest mode (win/vcpkg.json); see win/BUILDING-windows.md.
# This file sets up the same variables the Linux path produces (JPEG_LIBRARIES,
# FFMPEG_INCLUDE_DIRS, ...) so the shared common/ CMake needs few WIN32 checks.

if(NOT MSVC)
  message(FATAL_ERROR "The Windows build of KasmVNC requires MSVC (Visual Studio 2022 or newer).")
endif()

if(NOT VCPKG_TOOLCHAIN)
  message(FATAL_ERROR "The Windows build requires the vcpkg toolchain: "
    "-DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake -DVCPKG_MANIFEST_DIR=<src>/win")
endif()

# Windows 10 1803 is the oldest release with AF_UNIX sockets, which the
# websocket proxy uses for its internal connection to the RFB server.
add_compile_definitions(_WIN32_WINNT=0x0A00 WINVER=0x0A00 NTDDI_VERSION=0x0A000005)
add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX
  _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_DEPRECATE _WINSOCK_DEPRECATED_NO_WARNINGS)

# POSIX shims (sys/time.h, unistd.h, wordexp.h, ...) and the force-included
# compatibility prelude. Neither is ever seen by the Linux build.
set(KASM_WIN32_COMPAT_DIR ${CMAKE_SOURCE_DIR}/win/compat)
include_directories(BEFORE SYSTEM ${KASM_WIN32_COMPAT_DIR}/include)
# The prelude includes pthread.h (PThreads4W) in every translation unit.
include_directories(SYSTEM ${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/include)

# /FI applies the prelude to C and C++; /utf-8 because sources are UTF-8;
# /Zc:__cplusplus and /permissive- for standard conformance; /bigobj for the
# large template-heavy encoder translation units; /MP for parallel builds
# under the VS generator.
add_compile_options(
  "/FI${KASM_WIN32_COMPAT_DIR}/kasm_win32_compat.h"
  /utf-8 /bigobj /MP
  $<$<COMPILE_LANGUAGE:CXX>:/Zc:__cplusplus>
  $<$<COMPILE_LANGUAGE:CXX>:/permissive->
  $<$<COMPILE_LANGUAGE:CXX>:/EHsc>
  $<$<COMPILE_LANGUAGE:C>:/std:c17>
  /W3
)
# Keep asserts in release builds, like the Linux build does with -UNDEBUG.
foreach(cfg RELEASE RELWITHDEBINFO MINSIZEREL)
  foreach(lang C CXX)
    string(REPLACE "/DNDEBUG" "" CMAKE_${lang}_FLAGS_${cfg} "${CMAKE_${lang}_FLAGS_${cfg}}")
  endforeach()
endforeach()

# -- Dependencies ------------------------------------------------------------

find_package(ZLIB REQUIRED)
find_package(PNG REQUIRED)
find_package(Freetype REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(WebP CONFIG REQUIRED)
find_package(TBB CONFIG REQUIRED)
find_package(fmt CONFIG REQUIRED)
find_package(PThreads4W REQUIRED)
find_package(libjpeg-turbo CONFIG REQUIRED)
find_package(libyuv CONFIG REQUIRED)
find_package(yaml CONFIG REQUIRED)
find_package(LibDataChannel CONFIG REQUIRED)
find_package(FFMPEG REQUIRED)

include_directories(${FREETYPE_INCLUDE_DIRS})

# POSIX helpers (gettimeofday, realpath, SHA-256 crypt_r, ...) for every target
add_library(kasm_win32_compat STATIC
  ${KASM_WIN32_COMPAT_DIR}/compat.c
  ${KASM_WIN32_COMPAT_DIR}/crypt_sha256.c)
target_link_libraries(kasm_win32_compat PUBLIC OpenSSL::Crypto ws2_32)
link_libraries(kasm_win32_compat ws2_32)

# pthreads4w is used by the shared C code (websocket server, rfb threads).
link_libraries(PThreads4W::PThreads4W)

set(JPEG_LIBRARIES libjpeg-turbo::jpeg)
set(PNG_LIBRARIES PNG::PNG)
set(WEBP_LIBRARIES WebP::webp WebP::libwebpmux)
set(LIBYUV_LIBRARY yuv)
get_target_property(LIBYUV_INCLUDE_DIR yuv INTERFACE_INCLUDE_DIRECTORIES)
set(TBB_LIBRARIES TBB::tbb)
set(FMT_LIBRARIES fmt::fmt)
set(OPENSSL_LIBS OpenSSL::SSL OpenSSL::Crypto)

# FFmpeg is linked directly on Windows (DLLs shipped alongside the server)
# rather than loaded with dlopen as on Linux. The backend compiles with
# KASMVNC_STATIC_FFMPEG, which makes symbol lookup direct.
set(KASMVNC_WIN32_FFMPEG_DIRECT ON)
message(STATUS "FFmpeg: ${FFMPEG_LIBRARIES}")

# libdatachannel exports a CMake target; the network library links it in place
# of the hand-built static archives used on Linux.
if(TARGET LibDataChannel::LibDataChannel)
  set(KASM_LIBDATACHANNEL_TARGET LibDataChannel::LibDataChannel)
else()
  set(KASM_LIBDATACHANNEL_TARGET LibDataChannel::LibDataChannelStatic)
endif()

set(FOUND_LIBJPEG_TURBO TRUE)
set(COMPILER_SUPPORTS_SSE2 TRUE)
set(HAVE_PAM 0)
set(ENABLE_PAM OFF)
set(ENABLE_GNUTLS OFF)
