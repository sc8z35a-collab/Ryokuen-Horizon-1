cmake_minimum_required(VERSION 3.22)
project(ryokuen_host_tests LANGUAGES C CXX)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../app/src/main/cpp ${CMAKE_CURRENT_BINARY_DIR}/engine_core)

find_package(Threads REQUIRED)

add_executable(test_engine_core
    test_engine_core.cpp
)

target_link_libraries(test_engine_core PRIVATE ryokuen_core Threads::Threads)
target_compile_options(test_engine_core PRIVATE
    -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion
    -fno-rtti
    -g -O1
    -fsanitize=address,undefined
    -fno-omit-frame-pointer
)
target_link_options(test_engine_core PRIVATE
    -fsanitize=address,undefined
)

target_compile_options(ryokuen_core PRIVATE
    -g -O1
    -fsanitize=address,undefined
    -fno-omit-frame-pointer
)
target_compile_options(tinygltf_v3 PRIVATE
    -g -O1
    -fsanitize=address,undefined
    -fno-omit-frame-pointer
)
target_link_options(ryokuen_core INTERFACE
    -fsanitize=address,undefined
)
