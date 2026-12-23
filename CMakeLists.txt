cmake_minimum_required(VERSION 3.24)
project(dirk LANGUAGES CXX)

# Haft, the UI library, is a submodule. To work on both at once, point this at another copy: -DHAFT_DIR=../haft
set(HAFT_DIR haft CACHE PATH "Where the Haft UI library is")
get_filename_component(HAFT "${HAFT_DIR}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_SOURCE_DIR}")
if(NOT EXISTS "${HAFT}/CMakeLists.txt")
  message(FATAL_ERROR "Haft is missing in ${HAFT}. Run: git submodule update --init")
endif()
include("${HAFT}/cmake/settings.cmake")
add_subdirectory("${HAFT}" haft)

add_executable(dirk WIN32
  src/main.cpp src/files.cpp src/search.cpp src/ignore.cpp src/shell.cpp src/copy.cpp src/drives.cpp src/tools.cpp src/archive.cpp src/seven.cpp src/inflate.cpp src/deflate.cpp
  src/tree.cpp src/git.cpp src/files.h src/archive.h src/inflate.h src/deflate.h src/pack.inl src/copy.h src/tree.h src/tools.inl src/app.manifest)
target_link_libraries(dirk PRIVATE haft shell32 ole32 psapi version cfgmgr32 bcrypt)
