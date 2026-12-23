cmake_minimum_required(VERSION 3.24)
project(flint LANGUAGES CXX)

if(NOT MSVC)
  message(FATAL_ERROR "flint currently targets MSVC")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
string(REPLACE "/EHsc" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
string(REGEX REPLACE "/O2|/Ob2" "" CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE}")
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")

# --- Shaders are compiled at build time, so apps never load d3dcompiler ------
file(GLOB FXC_DIRS "$ENV{ProgramFiles\(x86\)}/Windows Kits/10/bin/10.*/x64")
list(SORT FXC_DIRS COMPARE NATURAL ORDER DESCENDING)
find_program(FXC fxc HINTS ${FXC_DIRS} REQUIRED)

set(GEN ${CMAKE_CURRENT_BINARY_DIR}/gen)
file(MAKE_DIRECTORY ${GEN})
foreach(stage vs ps)
  add_custom_command(
    OUTPUT ${GEN}/ui_${stage}.h
    COMMAND ${FXC} /nologo /O3 /Qstrip_reflect /Qstrip_debug /T ${stage}_4_0 /E ${stage}_main
            /Vn g_${stage} /Fh ${GEN}/ui_${stage}.h ${CMAKE_CURRENT_SOURCE_DIR}/src/ui.hlsl
    DEPENDS src/ui.hlsl VERBATIM)
endforeach()

add_library(flint STATIC
  include/flint.h src/internal.h
  src/gfx.cpp src/text.cpp src/ui.cpp src/widgets.cpp src/app.cpp
  src/entry.cpp src/drag.cpp src/images.cpp src/popup.cpp src/tabs.cpp
  ${GEN}/ui_vs.h ${GEN}/ui_ps.h)
target_compile_features(flint PUBLIC cxx_std_20)
target_include_directories(flint PUBLIC include PRIVATE src ${GEN})
target_compile_definitions(flint PUBLIC UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _HAS_EXCEPTIONS=0 _USE_STD_VECTOR_ALGORITHMS=0)
target_compile_options(flint PUBLIC /W4 /utf-8 /GR- /EHs-c- /fp:fast
  $<$<CONFIG:Release>:/O1 /Ob1 /GL /Gy /Gw /GS- /Zc:inline /Zc:threadSafeInit->)
target_link_libraries(flint PUBLIC d3d11 dxgi dcomp dwrite dwmapi user32 gdi32 imm32 advapi32 ole32 shell32)
# Hybrid CRT: static vcruntime, OS-provided ucrtbase.dll. No redistributable needed.
target_link_options(flint PUBLIC
  $<$<CONFIG:Release>:/LTCG /OPT:REF /OPT:ICF /INCREMENTAL:NO /ENTRY:flint_entry /MERGE:.pdata=.rdata /MERGE:_RDATA=.rdata /MERGE:.CRT=.rdata /NODEFAULTLIB:libucrt.lib /DEFAULTLIB:ucrt.lib /DEFAULTLIB:libvcruntime.lib /DEFAULTLIB:libcmt.lib>)

add_executable(flint_demo WIN32 demo/main.cpp demo/files.cpp demo/search.cpp demo/ignore.cpp demo/shell.cpp demo/copy.cpp demo/drives.cpp demo/tools.cpp demo/tree.cpp demo/git.cpp demo/files.h demo/copy.h demo/app.manifest)
target_link_libraries(flint_demo PRIVATE flint shell32 ole32 psapi version cfgmgr32 bcrypt)
