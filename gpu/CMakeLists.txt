# Native graphics: Direct3D 8 as the Xbox had it, on Vulkan.
find_package(SDL3 REQUIRED CONFIG GLOBAL)
find_program(DUKE_GLSLANG NAMES glslangValidator glslang REQUIRED)
set(VMA_BUILD_DOCUMENTATION OFF CACHE BOOL "" FORCE)
FetchContent_Declare(vulkan_headers GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git GIT_TAG v1.4.309 GIT_SHALLOW ON EXCLUDE_FROM_ALL)
FetchContent_Declare(volk GIT_REPOSITORY https://github.com/zeux/volk.git GIT_TAG 1.4.304 GIT_SHALLOW ON SOURCE_SUBDIR none EXCLUDE_FROM_ALL)
FetchContent_Declare(vma GIT_REPOSITORY https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator.git GIT_TAG v3.2.1 GIT_SHALLOW ON SOURCE_SUBDIR none EXCLUDE_FROM_ALL)
FetchContent_Declare(xxhash GIT_REPOSITORY https://github.com/Cyan4973/xxHash.git GIT_TAG v0.8.3 GIT_SHALLOW ON SOURCE_SUBDIR none EXCLUDE_FROM_ALL)
FetchContent_MakeAvailable(vulkan_headers volk vma xxhash)

set(_dir ${CMAKE_CURRENT_BINARY_DIR}/shaders)
file(MAKE_DIRECTORY ${_dir})
foreach(s fixed.vert pixel.frag screen.vert screen.frag general:fixed.vert general:pixel.frag)
  string(REGEX REPLACE "[:.]" "_" n ${s})
  set(_define)
  if(s MATCHES "^general:(.*)")  # the same source, reading the material while drawing
    set(s ${CMAKE_MATCH_1})
    set(_define -DGENERAL)
  endif()
  add_custom_command(OUTPUT ${_dir}/${n}.h
    COMMAND ${DUKE_GLSLANG} -V --target-env vulkan1.3 ${_define} -x -o ${_dir}/${n}.inc ${CMAKE_CURRENT_SOURCE_DIR}/shaders/${s}
    COMMAND ${CMAKE_COMMAND} -DIN=${_dir}/${n}.inc -DOUT=${_dir}/${n}.h -DNAME=${n} -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/spirv.cmake
    DEPENDS shaders/${s} shaders/common.glsl cmake/spirv.cmake VERBATIM)
  list(APPEND _headers ${_dir}/${n}.h)
endforeach()

add_library(duke_gpu STATIC src/d3d8.cpp src/texture.cpp src/texture_pack.cpp src/renderer.cpp src/flip_d3d12.cpp ${volk_SOURCE_DIR}/volk.c ${_headers})
target_include_directories(duke_gpu PUBLIC include PRIVATE ${_dir})
target_include_directories(duke_gpu SYSTEM PRIVATE ${volk_SOURCE_DIR} ${vma_SOURCE_DIR}/include ${xxhash_SOURCE_DIR})
target_compile_definitions(duke_gpu PRIVATE VK_NO_PROTOTYPES)
target_link_libraries(duke_gpu PUBLIC duke_runtime SDL3::SDL3 PRIVATE Vulkan::Headers)
set_source_files_properties(${volk_SOURCE_DIR}/volk.c PROPERTIES COMPILE_OPTIONS -w)
if(NOT WIN32)
  target_link_libraries(duke_gpu PRIVATE ${CMAKE_DL_LIBS})
endif()
