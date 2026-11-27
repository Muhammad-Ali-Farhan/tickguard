cmake_minimum_required(VERSION 3.25)
project(tickguard VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_compile_options(-Wall -Wextra -Wpedantic -Werror=return-type)

# -std=c++20 defines __STRICT_ANSI__, which makes the QNX headers hide POSIX and QNX
# extensions (sigaction, nanosleep, ...). _QNX_SOURCE turns them back on.
if(CMAKE_SYSTEM_NAME STREQUAL "QNX")
  add_compile_definitions(_QNX_SOURCE)
endif()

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

add_executable(tg_features tools/tg_features/main.cpp)
target_link_libraries(tg_features PRIVATE tickguard_core)

add_executable(tg_replay apps/tg_replay/main.cpp)
target_link_libraries(tg_replay PRIVATE tickguard_core)

find_package(Threads REQUIRED)

add_executable(tg_feed apps/tg_feed/main.cpp)
target_link_libraries(tg_feed PRIVATE tickguard_core)

add_executable(tg_strategy apps/tg_strategy/main.cpp)
target_link_libraries(tg_strategy PRIVATE tickguard_core)

add_executable(tg_tests tests/test_main.cpp tests/replay_tests.cpp tests/risk_tests.cpp tests/model_tests.cpp
                        tests/pipeline_tests.cpp tests/rt_tests.cpp)
target_link_libraries(tg_tests PRIVATE tickguard_core Threads::Threads)
# Golden model vectors; on a target without the source tree, set TG_DATA_DIR instead.
target_compile_definitions(tg_tests PRIVATE TG_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")

# QNX-only programs: native message passing (name_attach, MsgSend, MsgSendPulse).
if(CMAKE_SYSTEM_NAME STREQUAL "QNX")
  add_executable(tg_gate apps/tg_gate/main.cpp)
  target_link_libraries(tg_gate PRIVATE tickguard_core)

  add_executable(tg_gate_bench apps/tg_gate_bench/main.cpp)
  target_link_libraries(tg_gate_bench PRIVATE tickguard_core)

  add_executable(tg_kill tools/tg_kill/main.cpp)
  target_link_libraries(tg_kill PRIVATE tickguard_core)

  add_executable(tg_inversion apps/tg_inversion/main.cpp)
  target_link_libraries(tg_inversion PRIVATE tickguard_core Threads::Threads)

  add_executable(tg_model apps/tg_model/main.cpp)
  target_link_libraries(tg_model PRIVATE tickguard_core)

  add_executable(tg_inject tools/tg_inject/main.cpp)
  target_link_libraries(tg_inject PRIVATE tickguard_core)
endif()

enable_testing()
add_test(NAME tg_tests COMMAND tg_tests)
