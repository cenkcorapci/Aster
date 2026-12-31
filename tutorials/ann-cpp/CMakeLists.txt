cmake_minimum_required(VERSION 3.20)
project(ann_cpp CXX)
set(CMAKE_CXX_STANDARD 20)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

include(FetchContent)
FetchContent_Declare(aster GIT_REPOSITORY https://github.com/cenkcorapci/Aster
                     GIT_TAG v1.10.3 GIT_SHALLOW TRUE SOURCE_SUBDIR clients/cpp)
FetchContent_MakeAvailable(aster)

add_executable(ann ann.cc)
target_link_libraries(ann PRIVATE aster::client)
