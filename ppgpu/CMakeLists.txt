cmake_minimum_required(VERSION 3.20)
project(ppgpu CXX C)
if(NOT PROJECT_IS_TOP_LEVEL)
    set(PPGPU_SMOKE OFF)
endif()

# PPSSPP source tree and a PPSSPP build tree (configured with HEADLESS_CROSS=ON,
# targets Common and GPU built) for the same architecture.
set(PPSSPP_SRC "${CMAKE_CURRENT_SOURCE_DIR}/../ppsspp" CACHE PATH "PPSSPP source tree")
set(PPSSPP_BUILD "" CACHE PATH "PPSSPP build tree with Common and GPU built")
option(PPGPU_GLES "Target OpenGL ES (device) instead of desktop GL" OFF)
option(PPGPU_SMOKE "Build the standalone smoke test" ON)

find_package(PkgConfig REQUIRED)
pkg_check_modules(SDL2 REQUIRED IMPORTED_TARGET sdl2)
find_package(Threads REQUIRED)

# PPGPU_HLE: link PPSSPP's whole Core (kernel, HLE modules, timing, GPU) and
# use it as the system layer; PPSSPP_BUILD must then be a tree with the
# 'Core' target built (pphle.h). Without it, only the GPU is used (ppgpu.h).
option(PPGPU_HLE "Use PPSSPP's Core as the system layer (pphle)" OFF)
if(PPGPU_HLE)
    if(NOT EXISTS "${PPSSPP_BUILD}/lib/libCore.a")
        message(FATAL_ERROR "No libCore.a under ${PPSSPP_BUILD}; build the PPSSPP 'Core' target first")
    endif()
    add_library(pphle STATIC pphle.cpp ppgpu_vulkan.cpp)
    set_target_properties(pphle PROPERTIES CXX_STANDARD 20 POSITION_INDEPENDENT_CODE ON)
    target_include_directories(pphle PRIVATE
        ${PPSSPP_SRC} ${PPSSPP_SRC}/Common ${PPSSPP_SRC}/ext ${PPSSPP_SRC}/ext/glslang)
    target_include_directories(pphle PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(pphle PRIVATE __STDC_CONSTANT_MACROS _FILE_OFFSET_BITS=64 _DEFAULT_SOURCE)
    if(PPGPU_GLES)
        target_compile_definitions(pphle PRIVATE USING_GLES2 USING_EGL)
    endif()
    target_compile_options(pphle PRIVATE -fno-strict-aliasing -Wno-deprecated-declarations)
    target_link_libraries(pphle PRIVATE PkgConfig::SDL2)
    if(TARGET psprecomp_core)
        target_link_libraries(pphle PRIVATE psprecomp_core)
    endif()
    file(GLOB PPHLE_EXT_LIBS "${PPSSPP_BUILD}/lib/*.a")
    list(REMOVE_ITEM PPHLE_EXT_LIBS "${PPSSPP_BUILD}/lib/libCore.a" "${PPSSPP_BUILD}/lib/libCommon.a")
    set(PPHLE_LINK_LIBS
        -Wl,--start-group pphle ${PPSSPP_BUILD}/lib/libCore.a ${PPSSPP_BUILD}/lib/libCommon.a
        ${PPHLE_EXT_LIBS} -Wl,--end-group
        PkgConfig::SDL2 Threads::Threads ${CMAKE_DL_LIBS} png z rt)
    pkg_check_modules(PPHLE_FFMPEG IMPORTED_TARGET libavcodec libavformat libavutil libswresample libswscale)
    if(PPHLE_FFMPEG_FOUND)
        list(APPEND PPHLE_LINK_LIBS ${PPHLE_FFMPEG_LINK_LIBRARIES})
    endif()
    if(PPGPU_GLES)
        list(APPEND PPHLE_LINK_LIBS GLESv2 EGL)
    else()
        list(APPEND PPHLE_LINK_LIBS GLEW OpenGL GL X11)
    endif()
    get_directory_property(PPHLE_HAS_PARENT PARENT_DIRECTORY)
    if(PPHLE_HAS_PARENT)
        set(PPHLE_LINK_LIBS ${PPHLE_LINK_LIBS} PARENT_SCOPE)
    endif()
    return()
endif()

file(GLOB_RECURSE PPGPU_GPU_OBJECTS "${PPSSPP_BUILD}/GPU/CMakeFiles/GPU.dir/*.o")
if(NOT PPGPU_GPU_OBJECTS)
    message(FATAL_ERROR "No GPU objects under ${PPSSPP_BUILD}; build the PPSSPP 'GPU' target first")
endif()

set(PPGPU_SOURCES
    ppgpu_bridge.cpp
    ppgpu_vulkan.cpp
    ppsspp_stubs.cpp
    ${PPSSPP_SRC}/ext/xxhash.c
    ${PPSSPP_SRC}/ext/xbrz/xbrz.cpp)
if(NOT PPGPU_GLES)
    list(APPEND PPGPU_SOURCES ${PPSSPP_SRC}/ext/glew/glew.c)
endif()

add_library(ppgpu STATIC ${PPGPU_SOURCES} ${PPGPU_GPU_OBJECTS})
set_source_files_properties(${PPGPU_GPU_OBJECTS} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
set_target_properties(ppgpu PROPERTIES CXX_STANDARD 17 POSITION_INDEPENDENT_CODE ON)
target_include_directories(ppgpu PRIVATE
    ${PPSSPP_SRC} ${PPSSPP_SRC}/Common ${PPSSPP_SRC}/ext ${PPSSPP_SRC}/ext/glew ${PPSSPP_SRC}/ext/glslang)
target_include_directories(ppgpu PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(ppgpu PRIVATE PkgConfig::SDL2)
target_compile_definitions(ppgpu PRIVATE
    __STDC_CONSTANT_MACROS _FILE_OFFSET_BITS=64 _DEFAULT_SOURCE)
if(PPGPU_GLES)
    target_compile_definitions(ppgpu PRIVATE USING_GLES2 USING_EGL)
else()
    target_compile_definitions(ppgpu PRIVATE GLEW_STATIC GLEW_NO_GLU)
endif()
target_compile_options(ppgpu PRIVATE -fno-strict-aliasing -Wno-deprecated-declarations)

# Everything a final executable needs alongside libppgpu.a.
file(GLOB PPGPU_EXT_LIBS "${PPSSPP_BUILD}/lib/*.a")
list(REMOVE_ITEM PPGPU_EXT_LIBS "${PPSSPP_BUILD}/lib/libCommon.a")
set(PPGPU_LINK_LIBS
    -Wl,--start-group ppgpu ${PPSSPP_BUILD}/lib/libCommon.a ${PPGPU_EXT_LIBS} -Wl,--end-group
    PkgConfig::SDL2 Threads::Threads ${CMAKE_DL_LIBS} png z)
if(PPGPU_GLES)
    list(APPEND PPGPU_LINK_LIBS GLESv2 EGL)
else()
    list(APPEND PPGPU_LINK_LIBS GL)
endif()

get_directory_property(PPGPU_HAS_PARENT PARENT_DIRECTORY)
if(PPGPU_HAS_PARENT)
    set(PPGPU_LINK_LIBS ${PPGPU_LINK_LIBS} PARENT_SCOPE)
endif()

if(PPGPU_SMOKE)
    add_executable(ppgpu_smoke smoke.cpp)
    set_target_properties(ppgpu_smoke PROPERTIES CXX_STANDARD 17)
    target_link_libraries(ppgpu_smoke PRIVATE ${PPGPU_LINK_LIBS})
endif()
