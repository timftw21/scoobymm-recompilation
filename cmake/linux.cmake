# Linux x86-64: Direct3D 11 runs on DXVK Native over Vulkan and the shared SDL3
# window. HLSL is compiled ahead of time by the static vkd3d-shader library
# that cmake/posix-dependencies.sh builds (found through PKG_CONFIG_PATH).
find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(SCOOBYMM_VKD3D REQUIRED IMPORTED_TARGET scoobymm-vkd3d-shader=2.2)
include(cmake/dxvk-native.cmake)
