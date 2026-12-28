cmake_minimum_required(VERSION 3.15)
project(minilsm LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)

add_library(minilsm_core
  src/crc32.cc
  src/bloom_filter.cc
  src/memtable.cc
  src/wal.cc
  src/sstable.cc
  src/db.cc
)
target_include_directories(minilsm_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(minilsm_core PUBLIC Threads::Threads)
target_compile_options(minilsm_core PRIVATE
  $<$<CXX_COMPILER_ID:MSVC>:/W4 /utf-8>
  $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall -Wextra>
)

add_executable(minilsm src/main.cc)
target_link_libraries(minilsm PRIVATE minilsm_core)

enable_testing()
add_executable(minilsm_tests tests/minilsm_test.cc)
target_link_libraries(minilsm_tests PRIVATE minilsm_core)
add_test(NAME minilsm_tests COMMAND minilsm_tests)