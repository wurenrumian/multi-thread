cmake_minimum_required(VERSION 3.20)
project(cpp_concurrency_field_guide LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

option(GUIDE_WITH_THIRD_PARTY "Build examples that need oneTBB / Taskflow / etc." OFF)

add_library(guide_common INTERFACE)
target_include_directories(guide_common INTERFACE "${CMAKE_CURRENT_SOURCE_DIR}/common")
target_compile_features(guide_common INTERFACE cxx_std_23)
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
  target_compile_options(guide_common INTERFACE -Wall -Wextra -Wpedantic)
  target_compile_definitions(guide_common INTERFACE NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

enable_testing()

function(guide_add_example name)
  cmake_parse_arguments(ARG "" "" "SOURCES;LIBS" ${ARGN})
  if(NOT ARG_SOURCES)
    set(ARG_SOURCES "${name}.cpp")
  endif()
  add_executable(${name} ${ARG_SOURCES})
  target_link_libraries(${name} PRIVATE guide_common ${ARG_LIBS})
  add_test(NAME ${name} COMMAND ${name})
endfunction()

foreach(chapter
    01-foundations
    02-std-thread
    03-memory-model
    04-runtimes
    05-infra-libs
    06-numa
    07-affinity
    08-systems
    09-practice)
  if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${chapter}/CMakeLists.txt")
    add_subdirectory(${chapter})
  endif()
endforeach()
