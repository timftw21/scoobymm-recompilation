# DXVK Native 3.2 (D3D11 and DXGI over Vulkan), built from its release source
# with muon so that no Python or Meson is needed. The release already contains
# the swapchain-resize fix (doitsujin/dxvk 3dbf33cb2205dd0d573cbc7a65e3855d97a4800b).
# Its submodules are pinned to the commits DXVK 3.2 records. libdisplay-info's
# name table generator is Python upstream; a Perl port replaces it.
set(SCOOBYMM_DXVK_VERSION 3.2)
set(SCOOBYMM_DXVK_SO_VERSION 0.30200)
FetchContent_Declare(scoobymm_dxvk_source
    URL https://codeload.github.com/doitsujin/dxvk/tar.gz/refs/tags/v${SCOOBYMM_DXVK_VERSION}
    URL_HASH SHA256=01015A228EC73EC4F27CDC614A840656AA2D09E59FCEC1CDB2B624BCE9E41565
    SOURCE_DIR "${CMAKE_BINARY_DIR}/_deps/dxvk-${SCOOBYMM_DXVK_VERSION}-src"
    SOURCE_SUBDIR scoobymm-no-cmake DOWNLOAD_EXTRACT_TIMESTAMP FALSE)
FetchContent_Declare(scoobymm_muon
    URL https://codeload.github.com/muon-build/muon/tar.gz/refs/tags/0.7.1
    URL_HASH SHA256=967A99ADE648A850807D5637C80D55043DED34556E9DCBFEC8736D6DE52F96C5
    SOURCE_SUBDIR scoobymm-no-cmake DOWNLOAD_EXTRACT_TIMESTAMP FALSE)
FetchContent_MakeAvailable(scoobymm_dxvk_source scoobymm_muon)

function(scoobymm_dxvk_submodule name destination repository revision checksum)
    FetchContent_Declare(${name}
        URL "https://codeload.github.com/${repository}/tar.gz/${revision}"
        URL_HASH "SHA256=${checksum}"
        SOURCE_DIR "${scoobymm_dxvk_source_SOURCE_DIR}/${destination}"
        SOURCE_SUBDIR scoobymm-no-cmake DOWNLOAD_EXTRACT_TIMESTAMP FALSE)
    FetchContent_MakeAvailable(${name})
endfunction()
scoobymm_dxvk_submodule(scoobymm_dxvk_vulkan include/vulkan KhronosGroup/Vulkan-Headers
    6802bb4733b63ed5efd3adb308a6c885ef180ea1 9044FBB356160E43201DC2094ACB44C8A906722A63A35F48FC0F051579DB9BB6)
scoobymm_dxvk_submodule(scoobymm_dxvk_spirv include/spirv KhronosGroup/SPIRV-Headers
    04f10f650d514df88b76d25e83db360142c7b174 1B220E3EEC1714F0451B0E3652979BD280EDF10893F617837B88E6359A804DED)
scoobymm_dxvk_submodule(scoobymm_dxvk_spv subprojects/dxbc-spirv doitsujin/dxbc-spirv
    43d274a81abd3196725b2e6f9d0e9145f7e6d4d3 DEFF47AB3CD504D41B4833B55C6882B8714F5DC9AECA93EE0CFCDCE4CCEE74BE)
scoobymm_dxvk_submodule(scoobymm_dxvk_spv_headers subprojects/dxbc-spirv/submodules/spirv_headers KhronosGroup/SPIRV-Headers
    c8ad050fcb29e42a2f57d9f59e97488f465c436d 5B6F38B430F1C68C7395C570053403DA14EB4CECC7FCB4040E7A5248C2F63874)
scoobymm_dxvk_submodule(scoobymm_dxvk_directx include/native/directx Joshua-Ashton/mingw-directx-headers
    9df86f2341616ef1888ae59919feaa6d4fad693d 9C1B8BBFD2D6C758FAC4D93C2808A46BC1EEE429FE656B4F21B29E02615AA8AA)
scoobymm_dxvk_submodule(scoobymm_dxvk_display subprojects/libdisplay-info doitsujin/libdisplay-info
    e31831929007a7b46c4150a43597a2ba73d0db76 B5CE21249C1EFE5AE16FA8500DC8F62E46C36F8B4B2AC971EEB8DDB0153CE141)

find_program(scoobymm_dxvk_ninja ninja REQUIRED)
find_program(scoobymm_dxvk_glslang NAMES glslang glslangValidator REQUIRED)
find_program(scoobymm_dxvk_perl perl REQUIRED)
# The swapchain resize fix (3dbf33cb) makes ChangeProperties resize the surface to
# the new description, not the old one; without it a window presents at its
# previous dimensions after a Wayland resize. DXVK 3.2 contains it
# (src/d3d11/d3d11_swapchain.cpp, setSurfaceExtent in ChangeProperties); stop if a
# different release is pinned that does not.
file(READ "${scoobymm_dxvk_source_SOURCE_DIR}/src/d3d11/d3d11_swapchain.cpp" scoobymm_dxvk_swapchain)
string(FIND "${scoobymm_dxvk_swapchain}" "setSurfaceExtent({ pDesc->Width, pDesc->Height })" scoobymm_dxvk_fixed)
if(scoobymm_dxvk_fixed EQUAL -1)
    message(FATAL_ERROR "The pinned DXVK lacks upstream swapchain resize fix 3dbf33cb2205dd0d573cbc7a65e3855d97a4800b")
endif()
# The table generator is the only Python in DXVK's build. Point libdisplay-info
# at a Perl port with the same command line.
set(scoobymm_display_meson "${scoobymm_dxvk_source_SOURCE_DIR}/subprojects/libdisplay-info/meson.build")
file(READ "${scoobymm_display_meson}" scoobymm_display_build)
if(scoobymm_display_build MATCHES "gen-search-table.py")
    string(REPLACE "find_program('tool/gen-search-table.py')" "find_program('perl')" scoobymm_display_build "${scoobymm_display_build}")
    string(REPLACE "command: [ gen_search_table, pnp_ids," "command: [ gen_search_table, files('tool/gen-search-table.pl'), pnp_ids," scoobymm_display_build "${scoobymm_display_build}")
    if(scoobymm_display_build MATCHES "gen-search-table.py" OR NOT scoobymm_display_build MATCHES "gen-search-table.pl")
        message(FATAL_ERROR "libdisplay-info's table generator invocation changed; update cmake/dxvk-native.cmake")
    endif()
    file(WRITE "${scoobymm_display_meson}" "${scoobymm_display_build}")
endif()
configure_file("${CMAKE_CURRENT_LIST_DIR}/dxvk-pnp.pl"
    "${scoobymm_dxvk_source_SOURCE_DIR}/subprojects/libdisplay-info/tool/gen-search-table.pl" COPYONLY)

set(scoobymm_dxvk_work "${CMAKE_BINARY_DIR}/_deps/dxvk-${SCOOBYMM_DXVK_VERSION}-build")
set(scoobymm_dxvk_library_dir "${scoobymm_dxvk_work}/lib")
set(scoobymm_dxvk_libraries "${scoobymm_dxvk_library_dir}/libdxvk_d3d11.so.${SCOOBYMM_DXVK_SO_VERSION}"
    "${scoobymm_dxvk_library_dir}/libdxvk_dxgi.so.${SCOOBYMM_DXVK_SO_VERSION}")
add_custom_command(OUTPUT ${scoobymm_dxvk_libraries}
    COMMAND "${CMAKE_COMMAND}"
        "-DSCOOBYMM_DXVK_SOURCE=${scoobymm_dxvk_source_SOURCE_DIR}"
        "-DSCOOBYMM_MUON_SOURCE=${scoobymm_muon_SOURCE_DIR}"
        "-DSCOOBYMM_WORK=${scoobymm_dxvk_work}"
        "-DSCOOBYMM_SO_VERSION=${SCOOBYMM_DXVK_SO_VERSION}"
        "-DSCOOBYMM_CC=${CMAKE_C_COMPILER}" "-DSCOOBYMM_CXX=${CMAKE_CXX_COMPILER}"
        "-DSCOOBYMM_NINJA=${scoobymm_dxvk_ninja}" "-DSCOOBYMM_STRIP=${CMAKE_STRIP}" "-DSCOOBYMM_JOBS=${SCOOBYMM_BUILD_WORKERS}"
        "-DSCOOBYMM_SDL_INCLUDE=${sdl3_SOURCE_DIR}/include"
        "-DSCOOBYMM_SDL_LIB=$<TARGET_FILE_DIR:SDL3-shared>"
        -P "${CMAKE_CURRENT_LIST_DIR}/build-dxvk.cmake"
    DEPENDS SDL3-shared "${CMAKE_CURRENT_LIST_FILE}" "${CMAKE_CURRENT_LIST_DIR}/build-dxvk.cmake"
        "${CMAKE_CURRENT_LIST_DIR}/dxvk-pnp.pl" "${scoobymm_display_meson}"
    USES_TERMINAL VERBATIM)
add_custom_target(scoobymm-dxvk-native DEPENDS ${scoobymm_dxvk_libraries})
foreach(component IN ITEMS d3d11 dxgi)
    add_library(scoobymm-dxvk-${component} SHARED IMPORTED GLOBAL)
    set_target_properties(scoobymm-dxvk-${component} PROPERTIES
        IMPORTED_SONAME "libdxvk_${component}.so.0"
        IMPORTED_LOCATION "${scoobymm_dxvk_library_dir}/libdxvk_${component}.so.${SCOOBYMM_DXVK_SO_VERSION}")
    add_dependencies(scoobymm-dxvk-${component} scoobymm-dxvk-native)
endforeach()
# DXVK's Windows API shims and Direct3D headers, from the source tree.
add_library(scoobymm-dxvk-headers INTERFACE)
target_include_directories(scoobymm-dxvk-headers SYSTEM INTERFACE
    "${scoobymm_dxvk_source_SOURCE_DIR}/include/native/windows"
    "${scoobymm_dxvk_source_SOURCE_DIR}/include/native/directx")
target_compile_definitions(scoobymm-dxvk-headers INTERFACE DXVK_WSI_SDL3)
target_compile_options(scoobymm-dxvk-headers INTERFACE "$<$<COMPILE_LANGUAGE:CXX>:-fms-extensions;-Wno-ignored-attributes>")
