# Third-party C++ dependencies, pinned by URL and SHA-256. Each is SYSTEM, so clang-tidy and
# -Werror skip their headers. To build offline, point FETCHCONTENT_SOURCE_DIR_<NAME> at an
# extracted copy (e.g. -DFETCHCONTENT_SOURCE_DIR_BOOST=~/src/boost-1.93.0).
include_guard(GLOBAL)
include(FetchContent)

set(BOOST_INCLUDE_LIBRARIES asio beast process url)
if(CMAKE_OSX_ARCHITECTURES MATCHES "^(arm64|x86_64)$")
  # Cross builds (one arch per build, see OpenSSL.cmake): Boost.Context must assemble for the target.
  set(BOOST_CONTEXT_ARCHITECTURE "${CMAKE_OSX_ARCHITECTURES}" CACHE STRING "" FORCE)
  if(CMAKE_OSX_ARCHITECTURES STREQUAL "x86_64")
    set(BOOST_CONTEXT_ABI sysv CACHE STRING "" FORCE)
  else()
    set(BOOST_CONTEXT_ABI aapcs CACHE STRING "" FORCE)
  endif()
endif()
set(BUILD_TESTING OFF CACHE BOOL "" FORCE)
FetchContent_Declare(boost SYSTEM EXCLUDE_FROM_ALL
  URL https://github.com/boostorg/boost/releases/download/boost-1.93.0/boost-1.93.0-cmake.tar.xz
  URL_HASH SHA256=86e28244650fe9204838a7e74fd08e3a31ba4913cafe9cd9e4da30fa192646e5)
FetchContent_Declare(glaze SYSTEM EXCLUDE_FROM_ALL
  URL https://github.com/stephenberry/glaze/archive/refs/tags/v9.1.0.tar.gz
  URL_HASH SHA256=55f8a675397c505f9bee6c160e1c26b0085868f185d04d7a7727531fdbff4bd4)
FetchContent_Declare(doctest SYSTEM EXCLUDE_FROM_ALL
  URL https://github.com/doctest/doctest/archive/refs/tags/v2.5.3.tar.gz
  URL_HASH SHA256=174ebc4e769928959614789c5b4e9c3d0a0f81a62bb608756b127bfebfb21331)
FetchContent_MakeAvailable(boost glaze doctest)
include(${CMAKE_CURRENT_LIST_DIR}/OpenSSL.cmake)
