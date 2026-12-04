# ds2-nx (2026-11-18, from operation-darkness-nx's cmake/rendu_renut.cmake): the game's shaders translated for deko3d by
# the console itself, without DXC (src/shader_install, docs/linux-build.md "Roadmap"): Renut's XenosRecomp in the game
# (shut in a namespace of its own: the native renderer links sa2-nx's), the SDK's glslang with HLSL and SPIRV-Tools
# (REXGLUE_GLSLANG_HLSL), SPIRV-Cross (sources, tag vulkan-sdk-1.4.304.0), uam (plume's on the Switch).
# A test at start: ds2_test_deko3d; the PC tool: ds2_shader_chain (target, not built by default).

set(DS2_TOOLS_DIR "$ENV{HOME}/workspace/_tools" CACHE PATH "Third-party sources outside the repository")
set(DS2_SPIRV_CROSS_DIR "${DS2_TOOLS_DIR}/SPIRV-Cross" CACHE PATH "SPIRV-Cross sources (vulkan-sdk-1.4.304.0)")
set(DS2_RPMALLOC_DIR "${DS2_TOOLS_DIR}/rpmalloc-1.4.5/rpmalloc" CACHE PATH "rpmalloc 1.4.5 sources")
set(_ds2_si "${CMAKE_CURRENT_SOURCE_DIR}/src/shader_install")
set(_ds2_xr "${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/reblue-XenosRecomp/XenosRecomp")
set(_ds2_preludes "${CMAKE_BINARY_DIR}/ds2_shader_install")

add_library(ds2_spirv_cross STATIC
    "${DS2_SPIRV_CROSS_DIR}/spirv_cross.cpp"
    "${DS2_SPIRV_CROSS_DIR}/spirv_parser.cpp"
    "${DS2_SPIRV_CROSS_DIR}/spirv_cross_parsed_ir.cpp"
    "${DS2_SPIRV_CROSS_DIR}/spirv_cfg.cpp"
    "${DS2_SPIRV_CROSS_DIR}/spirv_glsl.cpp")
target_include_directories(ds2_spirv_cross PUBLIC "${DS2_SPIRV_CROSS_DIR}")
target_compile_options(ds2_spirv_cross PRIVATE -w)

# Renut's shader_common.h, the HLSL prelude XenosRecomp puts before each shader, as a string in the NRO.
file(READ "${_ds2_xr}/shader_common.h" _ds2_text)
file(WRITE "${_ds2_preludes}/ds2_renut_shader_common.inc" "R\"DS2_PRELUDE(${_ds2_text})DS2_PRELUDE\"\n")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_ds2_xr}/shader_common.h")
add_library(ds2_xenosrecomp_renut STATIC "${_ds2_si}/ds2_xenosrecomp_renut.cpp")
target_include_directories(ds2_xenosrecomp_renut PRIVATE "${_ds2_xr}" "${_ds2_preludes}" "${_ds2_si}"
    "${REXSDK_DIR}/thirdparty/xxHash")
target_compile_definitions(ds2_xenosrecomp_renut PRIVATE RENUT_RECOMP=1)
target_compile_options(ds2_xenosrecomp_renut PRIVATE -fms-extensions -w)
target_link_libraries(ds2_xenosrecomp_renut PRIVATE fmt::fmt)

set(_ds2_chain_sources "${_ds2_si}/ds2_shader_chain.cpp" "${_ds2_si}/ds2_deko3d_glsl.cpp" "${_ds2_si}/ds2_switch_cpu.cpp"
    "${_ds2_si}/ds2_thread_alloc.cpp" "${_ds2_si}/ds2_glsl_passes.cpp" "${_ds2_si}/ds2_prep_glslang.cpp"
    "${_ds2_si}/ds2_containers.cpp"
    # glslang's default limits (this glslang has them in StandAlone/, not as a library).
    "${REXSDK_DIR}/thirdparty/glslang/StandAlone/ResourceLimits.cpp")
set(_ds2_glslang_includes "${REXSDK_DIR}/thirdparty/glslang" "${REXSDK_DIR}/thirdparty/glslang/StandAlone"
    "${REXSDK_DIR}/thirdparty/spirv-tools/include" "${REXSDK_DIR}/thirdparty/xxHash")

target_sources(ds2 PRIVATE ${_ds2_chain_sources})
# ds2_install.cpp uses Renut's and plume's headers (the shader table, the GLSL package, the overlay): built with
# Renut's renderer (ds2_renut_gpu, linked into ds2), with the chain's headers and zstd (the package's frames).
target_sources(ds2_renut_gpu PRIVATE "${_ds2_si}/ds2_install.cpp")
if(DS2_RENUT_NO_GAME_DATA)
    set_property(SOURCE "${_ds2_si}/ds2_install.cpp" APPEND PROPERTY COMPILE_DEFINITIONS DS2_RENUT_NO_GAME_DATA=1)
endif()
target_include_directories(ds2_renut_gpu PRIVATE "${_ds2_si}" ${_ds2_glslang_includes})
target_include_directories(ds2 PRIVATE "${_ds2_si}" ${_ds2_glslang_includes})
target_link_libraries(ds2 PRIVATE ds2_xenosrecomp_renut ds2_spirv_cross glslang SPIRV SPIRV-Tools-opt)
# zlib for the BND4 archives' entries (ds2_containers.cpp): devkitPro's portlibs on the Switch, the system's on the PC.
if(REXGLUE_PLATFORM_SWITCH)
    set(DS2_ZLIB_INCLUDE "${DEVKITPRO}/portlibs/switch/include")
    set(DS2_ZLIB_LIB "${DEVKITPRO}/portlibs/switch/lib/libz.a")
else()
    find_package(ZLIB REQUIRED)
    set(DS2_ZLIB_INCLUDE "${ZLIB_INCLUDE_DIRS}")
    set(DS2_ZLIB_LIB ZLIB::ZLIB)
endif()
target_include_directories(ds2 PRIVATE "${DS2_ZLIB_INCLUDE}")
target_link_libraries(ds2 PRIVATE "${DS2_ZLIB_LIB}")
if(REXGLUE_PLATFORM_SWITCH)
    set_source_files_properties("${_ds2_si}/ds2_shader_chain.cpp" PROPERTIES COMPILE_DEFINITIONS DS2_CHAIN_UAM=1)
    target_include_directories(ds2 PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/uam")
    # The translation threads' per-thread cached allocator (ds2_thread_alloc.cpp): rpmalloc 1.4.5 (public domain), with
    # its mapping functions ours (newlib has no mmap: compat_switch/sys/mman.h).
    add_library(ds2_rpmalloc STATIC "${DS2_RPMALLOC_DIR}/rpmalloc.c")
    target_include_directories(ds2_rpmalloc PRIVATE "${_ds2_si}/compat_switch")
    target_include_directories(ds2_rpmalloc PUBLIC "${DS2_RPMALLOC_DIR}")
    # sysconf is missing too: rpmalloc only asks it the page size (ds2_rpmalloc_sysconf, ds2_thread_alloc.cpp).
    target_compile_definitions(ds2_rpmalloc PRIVATE RPMALLOC_CONFIGURABLE=1 ENABLE_OVERRIDE=0 ENABLE_PRELOAD=0
        sysconf=ds2_rpmalloc_sysconf)
    target_compile_options(ds2_rpmalloc PRIVATE -w)
    target_link_libraries(ds2 PRIVATE ds2_rpmalloc)
else()
    if(NOT TARGET uamlib)
        add_subdirectory("${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/uam" "${CMAKE_BINARY_DIR}/uam-pc" EXCLUDE_FROM_ALL)
    endif()
    add_library(ds2_rpmalloc_pc STATIC EXCLUDE_FROM_ALL "${DS2_RPMALLOC_DIR}/rpmalloc.c")
    target_include_directories(ds2_rpmalloc_pc PUBLIC "${DS2_RPMALLOC_DIR}")
    target_compile_definitions(ds2_rpmalloc_pc PRIVATE RPMALLOC_CONFIGURABLE=1 ENABLE_OVERRIDE=0 ENABLE_PRELOAD=0)
    target_compile_options(ds2_rpmalloc_pc PRIVATE -w)
    add_executable(ds2_shader_chain EXCLUDE_FROM_ALL "${_ds2_si}/tools/ds2_shader_chain_tool.cpp" ${_ds2_chain_sources})
    target_include_directories(ds2_shader_chain PRIVATE "${_ds2_si}" ${_ds2_glslang_includes}
        "${CMAKE_CURRENT_SOURCE_DIR}/thirdparty/uam")
    target_compile_definitions(ds2_shader_chain PRIVATE DS2_CHAIN_TOOL=1 DS2_CHAIN_UAM=1 DS2_THREAD_ALLOC_FORCE=1)
    target_link_libraries(ds2_shader_chain PRIVATE ds2_xenosrecomp_renut ds2_spirv_cross glslang SPIRV SPIRV-Tools-opt
        fmt::fmt uamlib ds2_rpmalloc_pc pthread "${DS2_ZLIB_LIB}")
    target_include_directories(ds2_shader_chain PRIVATE "${DS2_ZLIB_INCLUDE}")
endif()

# The install compresses the GLSL package: zstd's compressor too, next to Renut's decoders (gpu.cmake).
file(GLOB _ds2_zstd_compress "${RENUT_ZSTD_LIB_DIR}/compress/*.c")
target_sources(renut_zstd PRIVATE ${_ds2_zstd_compress})

# ds2-nx (2026-12-04): the build's date and commit, shown on the preparation screen (ds2_install.cpp). Read from .git (the
# container has no git); without it, the date alone. Every build_switch.sh configures again, so it follows.
string(TIMESTAMP _ds2_build_id "%Y-%m-%d")
set(_ds2_git "${CMAKE_CURRENT_SOURCE_DIR}/../.git")
if(EXISTS "${_ds2_git}/HEAD")
    file(STRINGS "${_ds2_git}/HEAD" _ds2_head LIMIT_COUNT 1)
    if(_ds2_head MATCHES "^ref: (.+)$")
        set(_ds2_ref "${CMAKE_MATCH_1}")
        set(_ds2_head "")
        if(EXISTS "${_ds2_git}/${_ds2_ref}")
            file(STRINGS "${_ds2_git}/${_ds2_ref}" _ds2_head LIMIT_COUNT 1)
        endif()
    endif()
    if(DS2_BUILD_COMMIT)  # a release: the public repository's commit
        set(_ds2_head "${DS2_BUILD_COMMIT}")
    endif()
    if(_ds2_head MATCHES "^[0-9a-f]+$")
        string(SUBSTRING "${_ds2_head}" 0 7 _ds2_head)
        string(APPEND _ds2_build_id " (${_ds2_head})")
    endif()
endif()
set_property(SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/src/shader_install/ds2_install.cpp" DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
    APPEND PROPERTY COMPILE_DEFINITIONS "DS2_BUILD_ID=\"${_ds2_build_id}\"")
