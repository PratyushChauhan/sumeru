# Strict build settings for every Sumeru C++ target: the safety rules in AGENTS.md.
# Usage: include(cmake/SumeruWarnings.cmake), then sumeru_strict(<target>) (SANITIZE for tests).
include_guard(GLOBAL)

option(SUMERU_LINT "Run clang-tidy and cppcheck on every compile (AGENTS.md rule 10)" ON)
if(SUMERU_LINT)
  find_program(SUMERU_CLANG_TIDY clang-tidy REQUIRED)
  find_program(SUMERU_CPPCHECK cppcheck REQUIRED)
  set(SUMERU_TIDY_COMMAND "${SUMERU_CLANG_TIDY}")
  if(APPLE AND NOT CMAKE_OSX_SYSROOT)
    # Upstream clang-tidy doesn't find the macOS SDK on its own the way Apple clang does.
    execute_process(COMMAND xcrun --show-sdk-path OUTPUT_VARIABLE SUMERU_SDK
      OUTPUT_STRIP_TRAILING_WHITESPACE COMMAND_ERROR_IS_FATAL ANY)
    list(APPEND SUMERU_TIDY_COMMAND "--extra-arg=-isysroot${SUMERU_SDK}")
  endif()
endif()

# Inputs: target, an existing C++ target; SANITIZE (optional flag) adds ASan + UBSan, for tests.
# Outputs: none; sets C++23 without exceptions, warnings as errors, and the analyzers on the target.
function(sumeru_strict target)
  cmake_parse_arguments(PARSE_ARGV 1 ARG "SANITIZE" "" "")
  if(NOT TARGET ${target})
    message(FATAL_ERROR "sumeru_strict: '${target}' is not a target")
  endif()
  if(ARG_UNPARSED_ARGUMENTS)
    message(FATAL_ERROR "sumeru_strict: unknown arguments ${ARG_UNPARSED_ARGUMENTS}")
  endif()
  target_compile_features(${target} PRIVATE cxx_std_23)
  set_target_properties(${target} PROPERTIES CXX_EXTENSIONS OFF)
  target_compile_options(${target} PRIVATE
    -fno-exceptions -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow
    -Wold-style-cast -Werror)
  if(ARG_SANITIZE)
    target_compile_options(${target} PRIVATE
      -fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer)
    target_link_options(${target} PRIVATE -fsanitize=address,undefined)
  endif()
  if(SUMERU_LINT)
    set_target_properties(${target} PROPERTIES
      CXX_CLANG_TIDY "${SUMERU_TIDY_COMMAND}"
      CXX_CPPCHECK "${SUMERU_CPPCHECK};--enable=warning,style,performance,portability;--error-exitcode=1;--inline-suppr;--quiet")
  endif()
endfunction()
