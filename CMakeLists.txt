# SPDX-License-Identifier: MIT
cmake_minimum_required(VERSION 3.16)

if(DEFINED ENV{VITASDK} AND NOT DEFINED CMAKE_TOOLCHAIN_FILE)
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "VitaSDK toolchain file")
endif()

project(VitaMedia VERSION 1.0.0 LANGUAGES C)

if(NOT VITA)
    message(FATAL_ERROR "VitaMedia requires the PS Vita (VitaSDK) toolchain")
endif()

add_library(VitaMedia STATIC
    src/vmed_thp.c
    src/vmed_vita.c
)
add_library(VitaMedia::VitaMedia ALIAS VitaMedia)

set_target_properties(VitaMedia PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    C_EXTENSIONS OFF
)

target_include_directories(VitaMedia
    PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
        $<INSTALL_INTERFACE:include>
)

target_compile_options(VitaMedia PRIVATE
    -Wall -Wextra -Wno-unused-parameter
    -ffunction-sections -fdata-sections
    -mcpu=cortex-a9 -mfpu=neon
)

target_link_libraries(VitaMedia PUBLIC
    SceAvPlayer_stub
    SceGxm_stub
    SceJpeg_stub
    SceSysmodule_stub
    SceSysmem_stub
    SceLibKernel_stub
)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

install(TARGETS VitaMedia
    EXPORT VitaMediaTargets
    ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
)
install(DIRECTORY include/vitamedia DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
install(EXPORT VitaMediaTargets
    FILE VitaMediaTargets.cmake
    NAMESPACE VitaMedia::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/VitaMedia
)
configure_package_config_file(
    cmake/VitaMediaConfig.cmake.in
    "${CMAKE_CURRENT_BINARY_DIR}/VitaMediaConfig.cmake"
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/VitaMedia
)
write_basic_package_version_file(
    "${CMAKE_CURRENT_BINARY_DIR}/VitaMediaConfigVersion.cmake"
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion
)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/VitaMediaConfig.cmake"
    "${CMAKE_CURRENT_BINARY_DIR}/VitaMediaConfigVersion.cmake"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/VitaMedia
)
configure_file(
    cmake/vitamedia.pc.in
    "${CMAKE_CURRENT_BINARY_DIR}/vitamedia.pc"
    @ONLY
)
install(FILES
    "${CMAKE_CURRENT_BINARY_DIR}/vitamedia.pc"
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
)
