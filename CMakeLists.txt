cmake_minimum_required(VERSION 3.24)
project(MiniDB LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_library(minidb_common STATIC
  src/common/status.cpp
  src/common/crc32c.cpp
  src/common/clock.cpp
  src/common/config.cpp
  src/common/log.cpp
  src/common/crash_point.cpp
  src/common/check.cpp
)

target_include_directories(minidb_common
  PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_features(minidb_common PUBLIC cxx_std_20)

target_compile_options(minidb_common
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Wconversion
    -Wshadow
)

add_library(minidb_storage STATIC
  src/storage/disk/disk_manager.cpp
  src/storage/disk/io_backend.cpp
  src/storage/disk/file_table.cpp
  src/storage/disk/page_allocator.cpp
  src/storage/disk/meta_format.cpp
  src/storage/disk/meta_store.cpp
  src/storage/disk/posix_disk_manager.cpp
  src/storage/page/page.cpp
  src/storage/page/slotted_page.cpp
  src/storage/record/record.cpp
  src/storage/record/table_heap.cpp
  src/storage/buffer/clock_replacer.cpp
  src/storage/buffer/page_guard.cpp
  src/storage/buffer/buffer_pool_manager.cpp
)

target_include_directories(minidb_storage
  PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

target_compile_features(minidb_storage PUBLIC cxx_std_20)

target_link_libraries(minidb_storage PUBLIC minidb_common)

target_compile_options(minidb_storage
  PRIVATE
    -Wall
    -Wextra
    -Wpedantic
    -Wconversion
    -Wshadow
)

include(CTest)

if(BUILD_TESTING)
  find_package(GTest QUIET)
  if(GTest_FOUND)
    add_executable(minidb_common_tests
      tests/unit/common/status_test.cpp
      tests/unit/common/result_test.cpp
      tests/unit/common/types_test.cpp
      tests/unit/common/endian_test.cpp
      tests/unit/common/crc32c_test.cpp
      tests/unit/common/clock_test.cpp
      tests/unit/common/config_test.cpp
      tests/unit/common/log_test.cpp
      tests/unit/common/crash_point_test.cpp
      tests/unit/common/check_test.cpp
    )
    target_link_libraries(minidb_common_tests PRIVATE minidb_common GTest::gtest_main)
    add_test(NAME minidb_common_tests COMMAND minidb_common_tests)

    add_executable(minidb_storage_tests
      tests/unit/storage/disk_manager_open_test.cpp
      tests/unit/storage/disk_manager_io_test.cpp
      tests/unit/storage/page_test.cpp
      tests/unit/storage/slotted_page_test.cpp
      tests/unit/storage/buffer_pool_manager_test.cpp
      tests/unit/storage/record_test.cpp
      tests/unit/storage/table_heap_test.cpp
    )
    target_include_directories(minidb_storage_tests PRIVATE
      ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(minidb_storage_tests PRIVATE minidb_storage GTest::gtest_main)
    add_test(NAME minidb_storage_tests COMMAND minidb_storage_tests)
  else()
    message(STATUS "GoogleTest not found; skipping common unit test target")
  endif()
endif()
