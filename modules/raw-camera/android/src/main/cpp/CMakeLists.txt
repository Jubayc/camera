cmake_minimum_required(VERSION 3.22.1)

project(rawfusion LANGUAGES CXX)

add_library(rawfusion SHARED
  raw_fusion.cpp
  super_res_alignment.cpp
  super_res_merge.cpp
  super_res_noise.cpp
  develop.cpp
  demosaic_rcd.cpp
)

target_include_directories(rawfusion PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})

target_compile_features(rawfusion PRIVATE cxx_std_17)
target_compile_options(rawfusion PRIVATE -O3 -Wall -Wextra)

if(ANDROID_ABI STREQUAL "arm64-v8a")
  target_compile_options(rawfusion PRIVATE -march=armv8-a+simd)
endif()
target_link_libraries(rawfusion PRIVATE log)

