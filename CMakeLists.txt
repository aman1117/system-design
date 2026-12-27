# Every <folder>/<name>.cpp with a main() is one program; it is built as build/<folder>/<name>.
# common/ is the small library they share. There are no other dependencies.
#
#   cmake -B build            once
#   cmake --build build -j    everything, or: --target estimation.queue_sim  /  --target checks
cmake_minimum_required(VERSION 3.20)
project(system_design LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Release or Debug" FORCE)
endif()

option(LAB_SAFE "Stop with a message at the first memory error or undefined operation (slower)" OFF)
if(LAB_SAFE AND NOT MSVC)
  add_compile_options(-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer -g)
  add_link_options(-fsanitize=address,undefined)
endif()

find_package(Threads REQUIRED)
file(GLOB common_sources CONFIGURE_DEPENDS common/*.cpp)
add_library(common STATIC ${common_sources})
target_include_directories(common PUBLIC ${CMAKE_SOURCE_DIR})
target_compile_definitions(common PUBLIC LAB_ROOT="${CMAKE_SOURCE_DIR}")
target_link_libraries(common PUBLIC Threads::Threads)
if(WIN32)
  target_link_libraries(common PUBLIC ws2_32)
endif()
if(MSVC)
  target_compile_options(common PUBLIC /utf-8 /EHsc /bigobj /W3)
else()
  target_compile_options(common PUBLIC -Wall -Wextra)
  include(CheckCXXCompilerFlag)
  check_cxx_compiler_flag(-march=native has_march_native)
  if(has_march_native AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    target_compile_options(common PUBLIC -march=native)  # use the CPU's wide registers
  endif()
endif()

add_custom_target(checks)  # every *_check program: what CI builds and runs
file(GLOB programs RELATIVE ${CMAKE_SOURCE_DIR} CONFIGURE_DEPENDS */*.cpp projects/*/*.cpp)
foreach(source ${programs})
  if(source MATCHES "^(common|build[^/]*|mine)/")
    continue()
  endif()
  string(REGEX REPLACE "\\.cpp$" "" name ${source})
  string(REPLACE "/" "." target ${name})
  get_filename_component(folder ${source} DIRECTORY)
  get_filename_component(program ${source} NAME_WE)
  add_executable(${target} ${source})
  target_link_libraries(${target} PRIVATE common)
  set_target_properties(${target} PROPERTIES OUTPUT_NAME ${program}
    RUNTIME_OUTPUT_DIRECTORY "$<1:${CMAKE_BINARY_DIR}/${folder}>")
  if(program MATCHES "_check$" OR folder STREQUAL "tools")
    if(NOT TARGET checks.${folder})
      add_custom_target(checks.${folder})  # the checks of one module
      add_dependencies(checks checks.${folder})
    endif()
    add_dependencies(checks.${folder} ${target})
  endif()
endforeach()

# How to compile one program by hand: tools/build_mode grades your own version of a module this way.
if(MSVC)
  set(flags "\"/nologo\", \"/std:c++20\", \"/O2\", \"/EHsc\", \"/utf-8\", \"/bigobj\", \"/DLAB_ROOT=\\\"${CMAKE_SOURCE_DIR}\\\"\"")
  set(link "\"ws2_32.lib\"")
  set(msvc true)
else()
  set(flags "\"-std=c++20\", \"-O2\", \"-DLAB_ROOT=\\\"${CMAKE_SOURCE_DIR}\\\"\"")
  set(link "\"-pthread\"")
  if(WIN32)
    set(link "\"-pthread\", \"-lws2_32\"")
  endif()
  set(msvc false)
endif()
set(wanted 1)
if(CMAKE_CONFIGURATION_TYPES)
  set(wanted $<CONFIG:Release>)  # Visual Studio prepares several kinds of build; describe only this one
endif()
file(GENERATE OUTPUT ${CMAKE_BINARY_DIR}/compile.json CONTENT
  "{\"compiler\": \"${CMAKE_CXX_COMPILER}\", \"flags\": [${flags}], \"library\": \"$<TARGET_FILE:common>\", \"link\": [${link}], \"msvc\": ${msvc}}\n"
  CONDITION ${wanted})
