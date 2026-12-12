# C++ unit tests for the native driver.
#
# Started again in December 2026: everything that no longer built was removed. The aim is to
# test the native code against a fake ODBC driver (an IOdbcApi), with no SQL Server. See
# docs/odbc-api-audit.md and the "C++ tests" entry in docs/work-tracker.md.
#
#   npm run test:cpp
#
# or by hand:
#   cmake -B test/cpp/build -S test/cpp
#   cmake --build test/cpp/build --config Debug
#   ctest --test-dir test/cpp/build -C Debug --output-on-failure
#
# Every test file in unit/ is built into one executable, cpp_tests. Add production sources
# to CPP_TEST_PRODUCTION_SOURCES only as tests need them.

cmake_minimum_required(VERSION 3.20)
project(msnodesqlv8_tests CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# googletest from a pinned release archive: needs no git, and the hash pins the content
include(FetchContent)
FetchContent_Declare(
  googletest
  URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.tar.gz
  URL_HASH SHA256=7b42b4d6ed48810c5362c265a17faebe90dc2373c885e5216439d37927f02926
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
# use the same (dynamic) C runtime as the tests on Windows
set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(googletest)

set(CPP_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../cpp")

file(GLOB CPP_TEST_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/unit/*.cpp")
set(CPP_TEST_PRODUCTION_SOURCES
  "${CPP_ROOT}/src/utils/Logger.cpp"
  "${CPP_ROOT}/src/odbc/recording_odbc_api.cpp"
)

add_executable(cpp_tests ${CPP_TEST_SOURCES} ${CPP_TEST_PRODUCTION_SOURCES})

target_compile_definitions(cpp_tests PRIVATE UNIT_TEST=1 NAPI_DISABLE_CPP_EXCEPTIONS)

target_include_directories(cpp_tests PRIVATE
  "${CPP_ROOT}"
  "${CPP_ROOT}/include"
  "${CPP_ROOT}/include/common"
  "${CPP_ROOT}/include/odbc"
  "${CPP_ROOT}/include/utils"
  "${CMAKE_CURRENT_SOURCE_DIR}/mocks/include"
)

if(WIN32)
  target_compile_definitions(cpp_tests PRIVATE WINDOWS_BUILD UNICODE=1 NOMINMAX)
  if(MSVC)
    target_compile_options(cpp_tests PRIVATE /EHsc /utf-8)
  endif()
else()
  target_compile_definitions(cpp_tests PRIVATE LINUX_BUILD UNICODE)
  # the driver's own header, for the SQL Server specific ODBC definitions
  find_path(MSODBC_INCLUDE_DIR NAMES msodbcsql.h
    PATHS /opt/microsoft/msodbcsql18/include /opt/microsoft/msodbcsql17/include)
  if(MSODBC_INCLUDE_DIR)
    target_include_directories(cpp_tests PRIVATE "${MSODBC_INCLUDE_DIR}")
  endif()
endif()

target_link_libraries(cpp_tests PRIVATE GTest::gtest GTest::gtest_main GTest::gmock)

enable_testing()
include(GoogleTest)
gtest_discover_tests(cpp_tests DISCOVERY_MODE PRE_TEST PROPERTIES TIMEOUT 120)
