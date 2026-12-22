# OpenSSL 3 for the engine. Default: the system/Homebrew copy (find_package). With
# -DSUMERU_BUNDLED_OPENSSL=ON (release builds): OpenSSL 3.5 LTS built from pinned source and
# linked statically for this build's one architecture, so the binary needs no libssl at run time
# (macOS universal builds compile each arch separately and lipo the results).
include_guard(GLOBAL)

option(SUMERU_BUNDLED_OPENSSL "Build OpenSSL from source and link it statically (release builds)" OFF)
if(NOT SUMERU_BUNDLED_OPENSSL)
  find_package(OpenSSL 3 REQUIRED)
  return()
endif()

list(LENGTH CMAKE_OSX_ARCHITECTURES arch_count)
if(arch_count GREATER 1)
  message(FATAL_ERROR "SUMERU_BUNDLED_OPENSSL builds one architecture; build each and lipo them")
endif()
set(arch "${CMAKE_OSX_ARCHITECTURES}")
if(NOT arch)
  set(arch "${CMAKE_SYSTEM_PROCESSOR}")
endif()
if(APPLE AND arch MATCHES "^(arm64|aarch64)$")
  set(openssl_target darwin64-arm64-cc)
elseif(APPLE)
  set(openssl_target darwin64-x86_64-cc)
elseif(arch MATCHES "^(arm64|aarch64)$")
  set(openssl_target linux-aarch64)
else()
  set(openssl_target linux-x86_64)
endif()

include(ExternalProject)
set(openssl_root "${CMAKE_BINARY_DIR}/openssl")
set(openssl_flags "")
if(APPLE)
  set(openssl_flags "-mmacosx-version-min=${CMAKE_OSX_DEPLOYMENT_TARGET}")
endif()
ExternalProject_Add(openssl_source
  URL https://github.com/openssl/openssl/releases/download/openssl-3.5.10/openssl-3.5.10.tar.gz
  URL_HASH SHA256=809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03
  CONFIGURE_COMMAND <SOURCE_DIR>/Configure ${openssl_target} no-shared no-tests no-docs no-apps
    --prefix=${openssl_root} --libdir=lib --openssldir=/etc/ssl ${openssl_flags}
  BUILD_COMMAND make -j8 build_libs
  INSTALL_COMMAND make install_dev
  BUILD_BYPRODUCTS ${openssl_root}/lib/libssl.a ${openssl_root}/lib/libcrypto.a)

file(MAKE_DIRECTORY "${openssl_root}/include")
add_library(OpenSSL::Crypto STATIC IMPORTED GLOBAL)
set_target_properties(OpenSSL::Crypto PROPERTIES
  IMPORTED_LOCATION "${openssl_root}/lib/libcrypto.a" INTERFACE_INCLUDE_DIRECTORIES "${openssl_root}/include")
add_library(OpenSSL::SSL STATIC IMPORTED GLOBAL)
set_target_properties(OpenSSL::SSL PROPERTIES
  IMPORTED_LOCATION "${openssl_root}/lib/libssl.a" INTERFACE_INCLUDE_DIRECTORIES "${openssl_root}/include"
  INTERFACE_LINK_LIBRARIES OpenSSL::Crypto)
add_dependencies(OpenSSL::Crypto openssl_source)
add_dependencies(OpenSSL::SSL openssl_source)
