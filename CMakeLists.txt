cmake_minimum_required(VERSION 3.15)
project(speedshim LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

find_package(Python REQUIRED COMPONENTS Interpreter Development.Module)
find_package(pybind11 CONFIG REQUIRED)

pybind11_add_module(_pdf cpp/engine.cpp cpp/lexer.cpp cpp/text.cpp)
target_include_directories(_pdf PRIVATE cpp)
if(NOT MSVC)
  # Results must equal Python's to the last bit. Compilers may otherwise fuse a
  # multiply and an add into one instruction (the default on Apple Silicon with
  # GCC and Clang), which rounds once instead of twice.
  target_compile_options(_pdf PRIVATE -ffp-contract=off)
endif()
install(TARGETS _pdf DESTINATION speedshim)
