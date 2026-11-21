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
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

add_executable(tg_hello apps/tg_hello/main.cpp)
