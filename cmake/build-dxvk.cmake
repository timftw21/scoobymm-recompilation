cmake_minimum_required(VERSION 3.24)
function(scoobymm_run directory)
    execute_process(COMMAND ${ARGN} WORKING_DIRECTORY "${directory}" COMMAND_ERROR_IS_FATAL ANY)
endfunction()
set(ENV{CC} "${SCOOBYMM_CC}")
set(ENV{CXX} "${SCOOBYMM_CXX}")
set(ENV{GIT_CEILING_DIRECTORIES} "${SCOOBYMM_DXVK_SOURCE}:${SCOOBYMM_MUON_SOURCE}")
set(ENV{PATH} "${SCOOBYMM_WORK}/muon:$ENV{PATH}")
set(muon "${SCOOBYMM_WORK}/muon/muon")
if(NOT SCOOBYMM_JOBS MATCHES "^[123]$")
    set(SCOOBYMM_JOBS 1)
endif()
if(NOT EXISTS "${muon}")
    scoobymm_run("${SCOOBYMM_MUON_SOURCE}" "${CMAKE_COMMAND}" -E env CFLAGS=-O2
        sh bootstrap.sh "${SCOOBYMM_WORK}/muon")
    scoobymm_run("${SCOOBYMM_MUON_SOURCE}" "${SCOOBYMM_WORK}/muon/muon-bootstrap" setup
        -Dbuildtype=release -Dlibcurl=disabled -Dlibarchive=disabled -Dlibpkgconf=disabled
        -Dnative_backtrace=disabled -Ddocs=disabled -Dmeson-docs=disabled -Dmeson-tests=disabled
        "${SCOOBYMM_WORK}/muon")
    scoobymm_run("${SCOOBYMM_MUON_SOURCE}" "${SCOOBYMM_NINJA}" -C "${SCOOBYMM_WORK}/muon" -j${SCOOBYMM_JOBS} muon)
endif()
file(MAKE_DIRECTORY "${SCOOBYMM_WORK}/pkgconfig" "${SCOOBYMM_WORK}/lib")
# DXVK finds SDL3 through pkg-config. Use the exact SDL the game links, so
# both see the same window objects.
file(WRITE "${SCOOBYMM_WORK}/pkgconfig/sdl3.pc"
    "Name: SDL3\nDescription: Shared SDL3 built for the Scooby-Doo! Mystery Mayhem recompilation\nVersion: 3.4.22\nLibs: -L\"${SCOOBYMM_SDL_LIB}\" -lSDL3\nCflags: -I\"${SCOOBYMM_SDL_INCLUDE}\"\n")
set(ENV{PKG_CONFIG_PATH} "${SCOOBYMM_WORK}/pkgconfig:$ENV{PKG_CONFIG_PATH}")
scoobymm_run("${SCOOBYMM_DXVK_SOURCE}" "${muon}" setup -W -Dbuildtype=release -Ddebug=false -Db_ndebug=if-release -Dwarning_level=0
    "-Dcpp_link_args=['-Wl,-rpath,$ORIGIN']"
    -Denable_d3d8=false -Denable_d3d9=false -Denable_d3d10=false
    -Dnative_sdl3=enabled -Dnative_sdl2=disabled -Dnative_glfw=disabled "${SCOOBYMM_WORK}/dxvk")
scoobymm_run("${SCOOBYMM_DXVK_SOURCE}" "${SCOOBYMM_NINJA}" -C "${SCOOBYMM_WORK}/dxvk" -j${SCOOBYMM_JOBS}
    src/d3d11/libdxvk_d3d11.so.${SCOOBYMM_SO_VERSION} src/dxgi/libdxvk_dxgi.so.${SCOOBYMM_SO_VERSION})
foreach(component IN ITEMS d3d11 dxgi)
    set(name "libdxvk_${component}.so.${SCOOBYMM_SO_VERSION}")
    file(COPY_FILE "${SCOOBYMM_WORK}/dxvk/src/${component}/${name}" "${SCOOBYMM_WORK}/lib/${name}")
    if(SCOOBYMM_STRIP)
        scoobymm_run("${SCOOBYMM_WORK}/lib" "${SCOOBYMM_STRIP}" --strip-unneeded "${name}")
    endif()
    if(NOT EXISTS "${SCOOBYMM_WORK}/lib/libdxvk_${component}.so.0")
        file(CREATE_LINK "${name}" "${SCOOBYMM_WORK}/lib/libdxvk_${component}.so.0" SYMBOLIC)
    endif()
endforeach()
