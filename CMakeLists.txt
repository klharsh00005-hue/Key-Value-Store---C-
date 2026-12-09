cmake_minimum_required(VERSION 3.14)
project(minikv LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

option(MINIKV_SANITIZE "Build with AddressSanitizer + UBSan" OFF)

find_package(Threads REQUIRED)

add_library(minikv_core STATIC src/aof.cpp src/store.cpp src/commands.cpp)
target_include_directories(minikv_core PUBLIC include)
target_link_libraries(minikv_core PUBLIC Threads::Threads)
if(MSVC)
  target_compile_options(minikv_core PRIVATE /W4)
else()
  target_compile_options(minikv_core PRIVATE -Wall -Wextra -Wpedantic)
endif()
if(MINIKV_SANITIZE AND NOT MSVC)
  target_compile_options(minikv_core PUBLIC -fsanitize=address,undefined -fno-omit-frame-pointer)
  target_link_options(minikv_core PUBLIC -fsanitize=address,undefined)
endif()

add_executable(minikv src/main.cpp)
target_link_libraries(minikv PRIVATE minikv_core)

enable_testing()
add_executable(minikv_tests tests/test_minikv.cpp)
target_link_libraries(minikv_tests PRIVATE minikv_core)
add_test(NAME minikv_tests COMMAND minikv_tests)
