cmake_minimum_required(VERSION 3.20)

set(AURORE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/vendor/aurore")
set(AURORE_LIBRARY "${AURORE_DIR}/library")
if(NOT EXISTS "${AURORE_LIBRARY}/CMakeLists.txt")
    message(FATAL_ERROR "Run git submodule update --init to fetch Aurore")
endif()

include("${AURORE_LIBRARY}/cmake/commonOption.cmake")
include("${AURORE_LIBRARY}/cmake/toolchain.cmake")
set(JELLYFIN_NX_BUILD_VERSION "0.1.0" CACHE STRING "App version matching the GitHub release tag")
project(jellyfin_nx VERSION ${JELLYFIN_NX_BUILD_VERSION} LANGUAGES C CXX)

add_subdirectory("${AURORE_LIBRARY}" aurore)
find_package(PkgConfig REQUIRED)
pkg_check_modules(MIXER REQUIRED SDL2_mixer)
pkg_check_modules(MPV REQUIRED mpv)
add_executable(jellyfin_nx source/main.cpp source/jellyfin.cpp source/download.cpp source/music_player.cpp source/video_player.cpp source/update.cpp source/diagnostics.cpp
    "${AURORE_LIBRARY}/lib/platforms/switch/switch_wrapper.c")
target_compile_features(jellyfin_nx PRIVATE cxx_std_23)
target_compile_definitions(jellyfin_nx PRIVATE JELLYFIN_NX_VERSION="${PROJECT_VERSION}")
target_include_directories(jellyfin_nx PRIVATE ${MIXER_INCLUDE_DIRS} ${MPV_INCLUDE_DIRS})
target_link_directories(jellyfin_nx PRIVATE ${MIXER_STATIC_LIBRARY_DIRS} ${MPV_STATIC_LIBRARY_DIRS})
target_link_libraries(jellyfin_nx PRIVATE Aurore::aurore ${MIXER_STATIC_LIBRARIES} ${MPV_STATIC_LIBRARIES} curl mbedcrypto z nx)

set(ROMFS "${CMAKE_CURRENT_BINARY_DIR}/resources")
add_custom_target(jellyfin_nx_package ALL DEPENDS jellyfin_nx
    COMMAND "${CMAKE_COMMAND}" -E copy_directory "${AURORE_DIR}/resources" "${ROMFS}"
    COMMAND "${CMAKE_COMMAND}" -E copy_directory "${CMAKE_CURRENT_SOURCE_DIR}/resources/i18n" "${ROMFS}/i18n"
    COMMAND "${CMAKE_COMMAND}" -E rm -rf "${ROMFS}/xml" "${ROMFS}/themes"
        "${ROMFS}/img/covers" "${ROMFS}/img/demo_icon.jpg" "${ROMFS}/img/tiles.png"
    COMMAND "${CMAKE_COMMAND}" -E copy_if_different
        "${CMAKE_CURRENT_SOURCE_DIR}/resources/letsencrypt-roots.pem" "${ROMFS}/letsencrypt-roots.pem"
    COMMAND "${NX_NACPTOOL_EXE}" --create "Jellyfin NX" "Jellyfin NX contributors"
        "${PROJECT_VERSION}" jellyfin_nx.nacp
    COMMAND "${NX_ELF2NRO_EXE}" "$<TARGET_FILE:jellyfin_nx>" jellyfin_nx.nro
        "--icon=${CMAKE_CURRENT_SOURCE_DIR}/resources/jellyfin-nx-icon.jpg"
        --nacp=jellyfin_nx.nacp "--romfsdir=${ROMFS}"
    VERBATIM)
