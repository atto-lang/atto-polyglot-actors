cmake_minimum_required(VERSION 3.20)
project(atto_polyglot_actors LANGUAGES C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# Static library: linked by the N-API / JNI / NIF / Rust bindings.
add_library(atto_abi STATIC
  src/atto_value.c
  src/atto_host_console.c
)
target_include_directories(atto_abi PUBLIC src/include)

# Shared library: dlopen'd by the ctypes / FFI-style bindings.
add_library(atto_abi_shared SHARED
  src/atto_value.c
  src/atto_host_console.c
)
set_target_properties(atto_abi_shared PROPERTIES OUTPUT_NAME atto_abi)
target_include_directories(atto_abi_shared PUBLIC src/include)

enable_testing()
add_executable(test_core tests/test_core.c)
target_link_libraries(test_core PRIVATE atto_abi)
add_test(NAME core COMMAND test_core)