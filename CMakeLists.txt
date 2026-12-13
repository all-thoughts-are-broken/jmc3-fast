cmake_minimum_required(VERSION 3.20)
project(jmc3_fast CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(POLICY CMP0091)
  cmake_policy(SET CMP0091 NEW)
endif()
# jmc3 的 Windows 构建是 /MT
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# 还原：只依赖 libjpeg + libwebp（不用 OpenCV / libvips）
find_package(JPEG REQUIRED)
find_package(WebP CONFIG QUIET)
if(NOT WebP_FOUND)
  find_path(WEBP_INCLUDE_DIR webp/decode.h REQUIRED)
  find_library(WEBP_LIBRARY NAMES webp REQUIRED)
  add_library(WebP::webp UNKNOWN IMPORTED)
  set_target_properties(WebP::webp PROPERTIES
    IMPORTED_LOCATION "${WEBP_LIBRARY}" INTERFACE_INCLUDE_DIRECTORIES "${WEBP_INCLUDE_DIR}")
endif()

add_executable(fast_restore src/fast_restore.cpp)
target_link_libraries(fast_restore PRIVATE JPEG::JPEG WebP::webp)

# 下载：cpr（keep-alive 复用）
find_package(cpr CONFIG QUIET)
if(cpr_FOUND)
  add_executable(fast_download src/fast_download.cpp)
  target_link_libraries(fast_download PRIVATE cpr::cpr)
else()
  message(STATUS "没找到 cpr，跳过 fast_download")
endif()
