include(FetchContent)

function(openmw_fetch_glslang)
    if (CMAKE_VERSION VERSION_LESS 3.22.1)
        message(FATAL_ERROR "Fetched glslang requires CMake 3.22.1")
    endif()

    set(BUILD_SHARED_LIBS OFF)
    set(SPIRV_SKIP_TESTS ON)
    set(SPIRV_SKIP_EXECUTABLES ON)
    set(SPIRV_WERROR OFF)
    set(SPIRV_TOOLS_BUILD_STATIC ON)
    set(SKIP_SPIRV_TOOLS_INSTALL ON)
    set(SPIRV_TOOLS_USE_MIMALLOC OFF)
    set(ENABLE_RTTI ON)
    FetchContent_Declare(openmw_spirv_headers
        URL https://github.com/KhronosGroup/SPIRV-Headers/archive/29981f65241605e08b0ede4cfeb999fe3b723c6a.tar.gz
        URL_HASH SHA512=3f64c33196ff72c0376311206a38100dbcedd4a414431a1429b5b5b6dcfc9d0e204629444b414b011b426d3f8263cdc2b03ed1d1eed427039b3c57bfd20aa514
        SOURCE_DIR ${CMAKE_BINARY_DIR}/extern/fetched/spirv-headers
        SOURCE_SUBDIR openmw-source-only
    )
    FetchContent_MakeAvailable(openmw_spirv_headers)
    set(SPIRV-Headers_SOURCE_DIR ${openmw_spirv_headers_SOURCE_DIR})

    FetchContent_Declare(openmw_spirv_tools
        URL https://github.com/KhronosGroup/SPIRV-Tools/archive/b707790a898e44038547df54580022fc1cf89c3d.tar.gz
        URL_HASH SHA512=a475860e854a1511c3d9bb80925ff4470fd575dcd6a1d263b258878450c41a50b54b8edb7984e552ffadddc8e4771783e9d6f5270d1538bc5651a47d61ce19e9
        SOURCE_DIR ${CMAKE_BINARY_DIR}/extern/fetched/spirv-tools
    )
    FetchContent_MakeAvailable(openmw_spirv_tools)

    set(BUILD_EXTERNAL OFF)
    set(BUILD_WERROR OFF)
    set(ENABLE_GLSLANG_BINARIES OFF)
    set(ENABLE_GLSLANG_JS OFF)
    set(ENABLE_HLSL OFF)
    set(ENABLE_OPT ON)
    set(GLSLANG_ENABLE_INSTALL OFF)
    set(GLSLANG_TESTS OFF)
    FetchContent_Declare(openmw_glslang
        URL https://github.com/KhronosGroup/glslang/archive/refs/tags/16.4.0.tar.gz
        URL_HASH SHA512=ef01dc652e5e6c4406cadf7de4b225c983fa9e3f0b74716844b8107b8ee87d1b80c1a039c47679302ce2244d4c44718e00b23429482bd1b51a3b29a6059358ca
        SOURCE_DIR ${CMAKE_BINARY_DIR}/extern/fetched/glslang
    )
    FetchContent_MakeAvailable(openmw_glslang)

    foreach (target glslang SPIRV glslang-default-resource-limits)
        get_target_property(includes ${target} INTERFACE_INCLUDE_DIRECTORIES)
        set_property(TARGET ${target} APPEND PROPERTY INTERFACE_SYSTEM_INCLUDE_DIRECTORIES ${includes})
    endforeach()

    if (NOT TARGET glslang::glslang OR NOT TARGET glslang::SPIRV)
        message(FATAL_ERROR "Fetched glslang targets are unavailable")
    endif()
    set(glslang_VERSION 16.4.0 PARENT_SCOPE)
endfunction()

function(openmw_fetch_headers)
    FetchContent_Declare(openmw_vulkan_headers
        URL https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/v1.4.357.tar.gz
        URL_HASH SHA512=d55c2c18da18e2adbcaa349d305f2c215842d34f020c356d0c1d87806ccb1897c38910a92f5a8b7b1be2b1e1a0dc87ad93bde6493911a9280284a5cdcbe2e776
        SOURCE_DIR ${CMAKE_BINARY_DIR}/extern/fetched/vulkan-headers
        SOURCE_SUBDIR openmw-source-only
    )
    FetchContent_MakeAvailable(openmw_vulkan_headers)
    set(Vulkan_INCLUDE_DIR ${openmw_vulkan_headers_SOURCE_DIR}/include PARENT_SCOPE)
endfunction()

function(openmw_configure_vulkan)
    if (OPENMW_USE_SYSTEM_GLSLANG)
        find_package(glslang CONFIG REQUIRED)
        if (NOT glslang_VERSION OR glslang_VERSION VERSION_LESS OPENMW_GLSLANG_MINIMUM)
            message(FATAL_ERROR "Vulkan needs glslang ${OPENMW_GLSLANG_MINIMUM} or newer")
        endif()
    else()
        openmw_fetch_glslang()
    endif()

    if (NOT OPENMW_USE_SYSTEM_VULKAN_HEADERS)
        openmw_fetch_headers()
    endif()
    find_package(Vulkan ${OPENMW_VULKAN_HEADERS_MINIMUM} REQUIRED)

    # Device tables read the registry shipped with these headers.
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
    set(registry ${Vulkan_INCLUDE_DIR}/../registry/vk.xml)
    if (OPENMW_USE_SYSTEM_VULKAN_HEADERS)
        set(registry ${Vulkan_INCLUDE_DIR}/../share/vulkan/registry/vk.xml)
    endif()
    if (NOT EXISTS ${registry})
        message(FATAL_ERROR "No Vulkan registry at ${registry}")
    endif()
    set(OPENMW_VULKAN_REGISTRY ${registry} PARENT_SCOPE)
    set(OPENMW_VULKAN_INCLUDE_DIR ${Vulkan_INCLUDE_DIR} PARENT_SCOPE)
    set(glslang_VERSION ${glslang_VERSION} PARENT_SCOPE)
    set(Vulkan_VERSION ${Vulkan_VERSION} PARENT_SCOPE)
endfunction()
