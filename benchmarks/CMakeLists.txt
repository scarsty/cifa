if(NOT LUA_SOURCE_DIR)
  include(FetchContent)
  FetchContent_Declare(stock_lua
    URL https://www.lua.org/ftp/lua-5.5.1.tar.gz
    URL_HASH SHA256=1c4b4068d67061f2a2231ad2b5422e77acea1487ea9890f6320af614f4373dce
    TLS_VERIFY TRUE)
  FetchContent_MakeAvailable(stock_lua)
  set(LUA_SOURCE_DIR "${stock_lua_SOURCE_DIR}/src")
endif()

if(NOT EXISTS "${LUA_SOURCE_DIR}/lua.h" OR NOT EXISTS "${LUA_SOURCE_DIR}/lvm.c")
  message(FATAL_ERROR "LUA_SOURCE_DIR must contain lua.h and the Lua C sources")
endif()

file(GLOB lua_sources CONFIGURE_DEPENDS "${LUA_SOURCE_DIR}/*.c")
list(FILTER lua_sources EXCLUDE REGEX "/lua(c)?\\.c$")
add_library(comparison_lua STATIC ${lua_sources})
target_include_directories(comparison_lua PUBLIC "${LUA_SOURCE_DIR}")
if(MSVC)
  target_compile_definitions(comparison_lua PRIVATE _CRT_SECURE_NO_WARNINGS)
  target_compile_options(comparison_lua PRIVATE /Zi)
else()
  target_compile_options(comparison_lua PRIVATE -g -fno-omit-frame-pointer)
endif()

add_executable(cifa_benchmark benchmark.cpp)
target_link_libraries(cifa_benchmark PRIVATE cifa_runtime comparison_lua)
if(CIFA_ENABLE_LTO)
  set_property(TARGET cifa_benchmark comparison_lua PROPERTY INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
endif()
add_test(NAME benchmark_results COMMAND cifa_benchmark 1 all)
set_tests_properties(benchmark_results PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/..)

# Keep timing-sensitive gates separate from correctness tests.
add_custom_target(check_lua_performance
  COMMAND cifa_benchmark 51 all --require-target
  DEPENDS cifa_benchmark
  WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/..
  USES_TERMINAL)
