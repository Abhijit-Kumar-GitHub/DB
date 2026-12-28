cmake_minimum_required(VERSION 3.31)
project(ArborDB)

set(CMAKE_CXX_STANDARD 20)

add_executable(ArborDB main.cpp
        db.hpp)

# Same code with small internal nodes and cache, used by test_random_ops.py
add_executable(ArborDB_tiny main.cpp
        db.hpp)
target_compile_definitions(ArborDB_tiny PRIVATE INTERNAL_NODE_MAX_KEYS=4 PAGER_CACHE_SIZE=4)
