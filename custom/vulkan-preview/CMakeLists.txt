cmake_minimum_required(VERSION 3.24)
project(openmw_vulkan_preview LANGUAGES C CXX)

# This standalone project deliberately does not modify or configure the game target.
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR "The experimental preview is supported on x64 builds only")
endif()

get_filename_component(OPENMW_SOURCE_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(PREVIEW_PRECOMPILED_SHADER_DIR "" CACHE PATH "Use the two SPIR-V shaders built from this commit on another host")
if(PREVIEW_PRECOMPILED_SHADER_DIR)
    find_package(Vulkan 1.1 REQUIRED)
else()
    find_package(Vulkan 1.1 REQUIRED COMPONENTS glslangValidator)
endif()
find_package(OpenSceneGraph 3.6 REQUIRED COMPONENTS osg osgDB)
find_package(Bullet CONFIGS BulletConfig-float64.cmake QUIET COMPONENTS BulletCollision LinearMath)
if(BULLET_FOUND)
    if(NOT IS_ABSOLUTE "${BULLET_INCLUDE_DIRS}")
        set(BULLET_INCLUDE_DIRS "${BULLET_ROOT_DIR}/${BULLET_INCLUDE_DIRS}")
    endif()
else()
    find_package(Bullet REQUIRED COMPONENTS BulletCollision LinearMath)
endif()
string(REGEX MATCHALL "((optimized|debug);)?[^;]*(BulletCollision|LinearMath)[^;]*" BULLET_LIBRARIES "${BULLET_LIBRARIES}")
find_path(PREVIEW_BULLET_INCLUDE_DIR BulletCollision/CollisionShapes/btTriangleMesh.h
    HINTS ${BULLET_INCLUDE_DIRS} PATH_SUFFIXES bullet REQUIRED)

# Package filenames do not reliably identify Bullet's ABI (the Windows vcpkg
# package also uses doubles). Reuse the engine's link probe with the same
# resolved headers and libraries that this target will actually consume.
set(BULLET_INCLUDE_DIRS "${PREVIEW_BULLET_INCLUDE_DIR}")
include("${OPENMW_SOURCE_ROOT}/cmake/CheckBulletPrecision.cmake")
set(PREVIEW_BULLET_DOUBLE ${HAS_DOUBLE_PRECISION_BULLET})
message(STATUS "Vulkan preview Bullet double precision: ${PREVIEW_BULLET_DOUBLE}")

include(FetchContent)
set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build the experimental VSG dependency statically")
set(VSG_BUILD_TESTS OFF CACHE BOOL "Do not build VSG's own test suite")
set(VSG_SUPPORTS_ShaderCompiler OFF CACHE BOOL "Preview shaders are compiled at build time")
# VulkanSceneGraph v1.1.18: immutable source revision and verified archive digest.
FetchContent_Declare(vsg
    URL https://codeload.github.com/vsg-dev/VulkanSceneGraph/tar.gz/f0110c5fc83858d662101cdcb2018d38b43a1054
    URL_HASH SHA256=9f606ccaacb136109a9b2205fcc932afe4761a70237f978a0b2cb9680187f60b
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_MakeAvailable(vsg)

# Compile the current engine's parser and VFS, not the 0.49 vsgopenmw fork.
set(OPENMW_PREVIEW_SOURCES
    components/nif/base.cpp
    components/nif/controller.cpp
    components/nif/data.cpp
    components/nif/effect.cpp
    components/nif/extra.cpp
    components/nif/niffile.cpp
    components/nif/nifstream.cpp
    components/nif/node.cpp
    components/nif/particle.cpp
    components/nif/physics.cpp
    components/nif/property.cpp
    components/nif/texture.cpp
    components/vfs/manager.cpp
    components/vfs/filesystemarchive.cpp
    components/bsa/bsafile.cpp
    components/toutf8/toutf8.cpp
    components/debug/debuglog.cpp
    components/files/hash.cpp
    components/files/conversion.cpp
    components/files/constrainedfilestreambuf.cpp
    extern/smhasher/MurmurHash3.cpp
)
if(WIN32)
    list(APPEND OPENMW_PREVIEW_SOURCES components/platform/filewin32.cpp)
else()
    list(APPEND OPENMW_PREVIEW_SOURCES components/platform/fileposix.cpp)
endif()
list(TRANSFORM OPENMW_PREVIEW_SOURCES PREPEND "${OPENMW_SOURCE_ROOT}/")

add_library(openmw_preview_assets STATIC ${OPENMW_PREVIEW_SOURCES} model.cpp)
target_include_directories(openmw_preview_assets PUBLIC
    "${OPENMW_SOURCE_ROOT}" "${OPENMW_SOURCE_ROOT}/extern/smhasher/include"
    "${OPENMW_SOURCE_ROOT}/extern/smhasher/include/smhasher"
    ${OPENSCENEGRAPH_INCLUDE_DIRS} ${PREVIEW_BULLET_INCLUDE_DIR})
target_link_libraries(openmw_preview_assets PUBLIC ${OPENSCENEGRAPH_LIBRARIES} ${BULLET_LIBRARIES})
if(PREVIEW_BULLET_DOUBLE)
    target_compile_definitions(openmw_preview_assets PUBLIC BT_USE_DOUBLE_PRECISION)
endif()
if(WIN32)
    target_compile_definitions(openmw_preview_assets PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN)
endif()

add_executable(openmw-vulkan-preview main.cpp renderer.cpp)
target_link_libraries(openmw-vulkan-preview PRIVATE openmw_preview_assets vsg::vsg Vulkan::Vulkan)
if(MSVC)
    target_compile_options(openmw_preview_assets PRIVATE /bigobj /utf-8)
    target_compile_options(openmw-vulkan-preview PRIVATE /utf-8)
endif()

set(PREVIEW_SHADER_OUTPUTS)
foreach(stage vert frag)
    set(output "${CMAKE_CURRENT_BINARY_DIR}/compiled-shaders/preview.${stage}.spv")
    if(PREVIEW_PRECOMPILED_SHADER_DIR)
        set(input "${PREVIEW_PRECOMPILED_SHADER_DIR}/preview.${stage}.spv")
        if(NOT EXISTS "${input}")
            message(FATAL_ERROR "Missing precompiled shader: ${input}")
        endif()
        add_custom_command(OUTPUT "${output}"
            COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/compiled-shaders"
            COMMAND ${CMAKE_COMMAND} -E copy_if_different "${input}" "${output}"
            DEPENDS "${input}" VERBATIM)
    else()
        add_custom_command(OUTPUT "${output}"
            COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/compiled-shaders"
            COMMAND Vulkan::glslangValidator -V --target-env vulkan1.1
                "${CMAKE_CURRENT_SOURCE_DIR}/shaders/preview.${stage}" -o "${output}"
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/preview.${stage}"
            VERBATIM)
    endif()
    list(APPEND PREVIEW_SHADER_OUTPUTS "${output}")
endforeach()
add_custom_target(preview-shaders DEPENDS ${PREVIEW_SHADER_OUTPUTS})
add_dependencies(openmw-vulkan-preview preview-shaders)
add_custom_command(TARGET openmw-vulkan-preview POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E make_directory "$<TARGET_FILE_DIR:openmw-vulkan-preview>/shaders"
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${PREVIEW_SHADER_OUTPUTS}
        "$<TARGET_FILE_DIR:openmw-vulkan-preview>/shaders" VERBATIM)

install(TARGETS openmw-vulkan-preview RUNTIME DESTINATION . COMPONENT VulkanPreview)
install(FILES ${PREVIEW_SHADER_OUTPUTS} DESTINATION shaders COMPONENT VulkanPreview)
install(FILES README.md PROVENANCE.md "${OPENMW_SOURCE_ROOT}/LICENSE" DESTINATION . COMPONENT VulkanPreview)
install(FILES "${vsg_SOURCE_DIR}/LICENSE.md" DESTINATION licenses RENAME VulkanSceneGraph-LICENSE.md COMPONENT VulkanPreview)

include(CTest)
option(PREVIEW_ENABLE_GPU_TESTS "Run actual Vulkan pixel/validation tests (requires an ICD and validation layers)" OFF)
if(BUILD_TESTING)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    add_test(NAME VulkanPreview.AssetBridge
        COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/tests/smoke.py"
            --exe $<TARGET_FILE:openmw-vulkan-preview> --work "${CMAKE_CURRENT_BINARY_DIR}/cpu-fixtures" --cpu-only)
    if(PREVIEW_ENABLE_GPU_TESTS)
        add_test(NAME VulkanPreview.VulkanPixels
            COMMAND ${Python3_EXECUTABLE} "${CMAKE_CURRENT_SOURCE_DIR}/tests/smoke.py"
                --exe $<TARGET_FILE:openmw-vulkan-preview> --work "${CMAKE_CURRENT_BINARY_DIR}/gpu-fixtures")
    endif()
endif()
