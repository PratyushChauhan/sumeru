configure_file(src/core/version.hpp.in generated/core/version.hpp @ONLY)

file(GLOB_RECURSE engine_sources CONFIGURE_DEPENDS src/*.cpp)
list(REMOVE_ITEM engine_sources ${CMAKE_CURRENT_SOURCE_DIR}/src/main.cpp)
add_library(sumeru_engine STATIC ${engine_sources})
target_include_directories(sumeru_engine PUBLIC src ${CMAKE_CURRENT_BINARY_DIR}/generated)
target_link_libraries(sumeru_engine PUBLIC
  Boost::asio Boost::beast Boost::process Boost::url glaze::glaze OpenSSL::SSL OpenSSL::Crypto)
if(APPLE)
  target_link_libraries(sumeru_engine PUBLIC "-framework Security" "-framework CoreFoundation")
endif()
if(NOT APPLE)
  # Secret Service client for the keychain (config/keychain_linux.cpp).
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(LIBSECRET REQUIRED IMPORTED_TARGET libsecret-1)
  target_link_libraries(sumeru_engine PUBLIC PkgConfig::LIBSECRET)
endif()
sumeru_strict(sumeru_engine)

add_executable(sumeru src/main.cpp)
target_link_libraries(sumeru PRIVATE sumeru_engine)
sumeru_strict(sumeru)

# One doctest executable per tests/<module>_test.cpp, so modules build and fail independently.
add_library(sumeru_test_main OBJECT tests/test_main.cpp)
target_link_libraries(sumeru_test_main PUBLIC doctest::doctest)
# REQUIRE without exceptions: a failed REQUIRE ends the test run.
target_compile_definitions(sumeru_test_main PUBLIC DOCTEST_CONFIG_NO_EXCEPTIONS_BUT_WITH_ALL_ASSERTS)
sumeru_strict(sumeru_test_main)
file(GLOB test_sources CONFIGURE_DEPENDS tests/*_test.cpp)
foreach(source IN LISTS test_sources)
  get_filename_component(name ${source} NAME_WE)
  add_executable(${name} ${source})
  target_link_libraries(${name} PRIVATE sumeru_engine sumeru_test_main)
  target_compile_definitions(${name} PRIVATE SUMERU_TEST_BINARY="$<TARGET_FILE:sumeru>")
  add_dependencies(${name} sumeru)
  sumeru_strict(${name})
  add_test(NAME ${name} COMMAND ${name})
endforeach()
