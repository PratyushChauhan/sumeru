# C++ engine and CLI (`sumeru`). See AGENTS.md for the safety rules every target builds under.
cmake_minimum_required(VERSION 3.25)
project(sumeru VERSION 0.4.6 LANGUAGES CXX)
include(cmake/SumeruWarnings.cmake)
include(cmake/Deps.cmake)
enable_testing()
add_subdirectory(engine)
