cmake_minimum_required(VERSION 3.25)
project(tickguard VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_compile_options(-Wall -Wextra -Wpedantic -Werror=return-type)

option(TG_SANITIZE "Build with ASan + UBSan (Linux only)" OFF)
if(TG_SANITIZE)
  if(CMAKE_SYSTEM_NAME STREQUAL "QNX")
    message(FATAL_ERROR "TG_SANITIZE is only supported for Linux builds")
  endif()
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer -fno-sanitize-recover=all)
  add_link_options(-fsanitize=address,undefined)
endif()

# Header-only core: book, recording format, replay, synthetic market.
add_library(tickguard_core INTERFACE)
target_include_directories(tickguard_core INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)

add_executable(tg_hello apps/tg_hello/main.cpp)

add_executable(tg_gen tools/tg_gen/main.cpp)
target_link_libraries(tg_gen PRIVATE tickguard_core)

add_executable(tg_replay apps/tg_replay/main.cpp)
target_link_libraries(tg_replay PRIVATE tickguard_core)

add_executable(tg_tests tests/tg_tests.cpp)
target_link_libraries(tg_tests PRIVATE tickguard_core)

enable_testing()
add_test(NAME tg_tests COMMAND tg_tests)
