# FindOpenSSL shim (iOS Maps Core, 2026-12-10): curl's find_package(OpenSSL) resolves to the BoringSSL targets built in this
# CMake tree (CMakeLists.txt adds BoringSSL first). Only used for curl; nothing is searched on the build machine.
if(NOT TARGET crypto OR NOT TARGET ssl)
  message(FATAL_ERROR "FindOpenSSL shim: BoringSSL targets 'crypto'/'ssl' must be added before curl")
endif()
if(NOT TARGET OpenSSL::Crypto)
  add_library(OpenSSL::Crypto ALIAS crypto)
endif()
if(NOT TARGET OpenSSL::SSL)
  add_library(OpenSSL::SSL ALIAS ssl)
endif()
set(OPENSSL_FOUND TRUE)
set(OpenSSL_FOUND TRUE)
set(OPENSSL_INCLUDE_DIR "${IOSMAPS_BORINGSSL_INCLUDE}")
set(OPENSSL_CRYPTO_LIBRARY crypto)
set(OPENSSL_SSL_LIBRARY ssl)
set(OPENSSL_LIBRARIES OpenSSL::SSL OpenSSL::Crypto)
# BoringSSL's base.h: OPENSSL_VERSION_NUMBER 0x1010107f. curl only reads OPENSSL_VERSION on its plain-OpenSSL branch.
set(OPENSSL_VERSION "1.1.1")
