# For FetchContent or add_subdirectory; the client is a single header.
cmake_minimum_required(VERSION 3.16)
project(aster_client LANGUAGES CXX)

option(ASTER_CLIENT_TLS "Support https:// URLs; needs OpenSSL" OFF)

find_package(Threads REQUIRED)
add_library(aster_client INTERFACE)
add_library(aster::client ALIAS aster_client)
target_include_directories(aster_client INTERFACE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_features(aster_client INTERFACE cxx_std_20)
target_link_libraries(aster_client INTERFACE Threads::Threads)
if(ASTER_CLIENT_TLS)
  find_package(OpenSSL REQUIRED)
  target_compile_definitions(aster_client INTERFACE ASTER_CLIENT_TLS)
  target_link_libraries(aster_client INTERFACE OpenSSL::SSL OpenSSL::Crypto)
endif()
