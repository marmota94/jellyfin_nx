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
if(AURORE_PLATFORM STREQUAL "SWITCH" AND AURORE_GRAPHICS STREQUAL "DEKO3D")
    find_program(JF_PYTHON python3 REQUIRED)
    set(JF_VIDEO_GENERATED "${CMAKE_CURRENT_BINARY_DIR}/video-generated")
    execute_process(COMMAND "${JF_PYTHON}" tools/mpv-deko3d/aurore_header.py "${JF_VIDEO_GENERATED}"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}" COMMAND_ERROR_IS_FATAL ANY)
    target_include_directories(aurore BEFORE PUBLIC "${JF_VIDEO_GENERATED}")
    set(JF_MPV_ARCHIVE "${CMAKE_CURRENT_BINARY_DIR}/mpv-deko3d/libmpv_deko.a")
    add_custom_command(OUTPUT "${JF_MPV_ARCHIVE}"
        COMMAND bash tools/mpv-deko3d/build.sh "${CMAKE_CURRENT_BINARY_DIR}/mpv-deko3d"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        DEPENDS tools/mpv-deko3d/build.sh tools/mpv-deko3d/prepare.py tools/mpv-deko3d/backend.inc source/mpv_deko_bridge.h
        VERBATIM)
    add_custom_target(jellyfin_mpv_deko DEPENDS "${JF_MPV_ARCHIVE}")
    add_custom_command(OUTPUT "${JF_VIDEO_GENERATED}/video_shaders.h"
        COMMAND "${JF_PYTHON}" tools/mpv-deko3d/shaders.py "${JF_VIDEO_GENERATED}"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        DEPENDS tools/mpv-deko3d/shaders.py source/shaders/video.vert source/shaders/video.frag
        VERBATIM)
    add_custom_target(jellyfin_video_shaders DEPENDS "${JF_VIDEO_GENERATED}/video_shaders.h")
    list(REMOVE_ITEM MPV_STATIC_LIBRARIES mpv)
    list(PREPEND MPV_STATIC_LIBRARIES "${JF_MPV_ARCHIVE}")
    set(JF_DEKO_SOURCE source/video_deko.cpp)
    # Define the audio bootstrap before SDL2.a is scanned, so the archive's
    # leaking driver object is not pulled. Other SDL2 objects remain unchanged.
    set(JF_SDL_AUDIO_OBJECT "${CMAKE_CURRENT_BINARY_DIR}/sdl-audio-fix/SDL_switchaudio.o")
    add_custom_command(OUTPUT "${JF_SDL_AUDIO_OBJECT}"
        COMMAND bash tools/mpv-deko3d/sdl_audio_build.sh "${CMAKE_CURRENT_BINARY_DIR}/sdl-audio-fix"
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        DEPENDS tools/mpv-deko3d/sdl_audio_build.sh tools/mpv-deko3d/sdl_audio_prepare.py
        VERBATIM)
    set_source_files_properties("${JF_SDL_AUDIO_OBJECT}" PROPERTIES GENERATED TRUE EXTERNAL_OBJECT TRUE)
    add_custom_target(jellyfin_sdl_audio DEPENDS "${JF_SDL_AUDIO_OBJECT}")
endif()
add_executable(jellyfin_nx source/main.cpp source/remote_control.cpp source/jellyfin.cpp source/download.cpp source/music_player.cpp source/video_player.cpp source/update.cpp source/diagnostics.cpp
    ${JF_DEKO_SOURCE} ${JF_SDL_AUDIO_OBJECT}
    "${AURORE_LIBRARY}/lib/platforms/switch/switch_wrapper.c")
target_compile_features(jellyfin_nx PRIVATE cxx_std_23)
if(JF_DEKO_SOURCE)
    add_dependencies(jellyfin_nx jellyfin_mpv_deko jellyfin_video_shaders jellyfin_sdl_audio)
    target_compile_definitions(jellyfin_nx PRIVATE JELLYFIN_NX_DEKO_VIDEO=1)
    target_include_directories(jellyfin_nx PRIVATE "${JF_VIDEO_GENERATED}")
endif()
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

option(JELLYFIN_NX_BUILD_DEKO_PROBE "Build the standalone GPU correctness/playback probe" OFF)
if(JELLYFIN_NX_BUILD_DEKO_PROBE)
    if(NOT JF_DEKO_SOURCE)
        message(FATAL_ERROR "The GPU probe requires SWITCH/DEKO3D")
    endif()
    add_executable(jellyfin_deko_probe tools/mpv-deko3d/probe.cpp source/video_player.cpp source/video_deko.cpp source/diagnostics.cpp ${JF_SDL_AUDIO_OBJECT}
        "${AURORE_LIBRARY}/lib/platforms/switch/switch_wrapper.c")
    target_compile_features(jellyfin_deko_probe PRIVATE cxx_std_23)
    target_compile_definitions(jellyfin_deko_probe PRIVATE JELLYFIN_NX_DEKO_VIDEO=1)
    target_include_directories(jellyfin_deko_probe PRIVATE source "${JF_VIDEO_GENERATED}" ${MPV_INCLUDE_DIRS})
    target_link_directories(jellyfin_deko_probe PRIVATE ${MPV_STATIC_LIBRARY_DIRS})
    target_link_libraries(jellyfin_deko_probe PRIVATE Aurore::aurore ${MPV_STATIC_LIBRARIES} curl nx)
    add_dependencies(jellyfin_deko_probe jellyfin_mpv_deko jellyfin_video_shaders jellyfin_sdl_audio)
    add_executable(jellyfin_memory_probe tools/mpv-deko3d/memory_probe.cpp tools/mpv-deko3d/memory_trace.cpp source/video_deko.cpp ${JF_SDL_AUDIO_OBJECT}
        source/video_player.cpp source/jellyfin.cpp source/diagnostics.cpp
        "${AURORE_LIBRARY}/lib/platforms/switch/switch_wrapper.c")
    target_compile_features(jellyfin_memory_probe PRIVATE cxx_std_23)
    target_compile_definitions(jellyfin_memory_probe PRIVATE JELLYFIN_NX_DEKO_VIDEO=1 JELLYFIN_NX_MEMORY_PROBE=1)
    target_include_directories(jellyfin_memory_probe PRIVATE source "${JF_VIDEO_GENERATED}" ${MPV_INCLUDE_DIRS})
    target_link_directories(jellyfin_memory_probe PRIVATE ${MPV_STATIC_LIBRARY_DIRS})
    target_link_libraries(jellyfin_memory_probe PRIVATE Aurore::aurore ${MPV_STATIC_LIBRARIES} curl mbedcrypto z nx)
    target_link_options(jellyfin_memory_probe PRIVATE -Wl,--wrap=malloc,--wrap=calloc,--wrap=realloc,--wrap=free,--wrap=memalign,--wrap=posix_memalign)
    add_dependencies(jellyfin_memory_probe jellyfin_mpv_deko jellyfin_video_shaders jellyfin_sdl_audio)
    add_executable(jellyfin_audio_switch_probe tools/mpv-deko3d/audio_switch_probe.cpp
        tools/mpv-deko3d/audio_switch_pcm_trace.cpp
        source/video_player.cpp source/jellyfin.cpp source/video_deko.cpp source/diagnostics.cpp ${JF_SDL_AUDIO_OBJECT}
        "${AURORE_LIBRARY}/lib/platforms/switch/switch_wrapper.c")
    target_compile_features(jellyfin_audio_switch_probe PRIVATE cxx_std_23)
    target_link_options(jellyfin_audio_switch_probe PRIVATE -Wl,--wrap=SDL_OpenAudio)
    target_compile_definitions(jellyfin_audio_switch_probe PRIVATE JELLYFIN_NX_DEKO_VIDEO=1 JELLYFIN_NX_AUDIO_SWITCH_PROBE=1)
    target_include_directories(jellyfin_audio_switch_probe PRIVATE source "${JF_VIDEO_GENERATED}" ${MPV_INCLUDE_DIRS})
    target_link_directories(jellyfin_audio_switch_probe PRIVATE ${MPV_STATIC_LIBRARY_DIRS})
    target_link_libraries(jellyfin_audio_switch_probe PRIVATE Aurore::aurore ${MPV_STATIC_LIBRARIES} curl mbedcrypto z nx)
    add_dependencies(jellyfin_audio_switch_probe jellyfin_mpv_deko jellyfin_video_shaders jellyfin_sdl_audio)
    add_custom_target(jellyfin_audio_switch_probe_package DEPENDS jellyfin_audio_switch_probe jellyfin_nx_package
        COMMAND "${NX_NACPTOOL_EXE}" --create "Jellyfin NX Audio Switch Probe" "Jellyfin NX contributors" "0.1.0" jellyfin_audio_switch_probe.nacp
        COMMAND "${NX_ELF2NRO_EXE}" "$<TARGET_FILE:jellyfin_audio_switch_probe>" jellyfin_audio_switch_probe.nro
            --nacp=jellyfin_audio_switch_probe.nacp "--romfsdir=${ROMFS}"
        VERBATIM)
    add_custom_target(jellyfin_memory_probe_package ALL DEPENDS jellyfin_memory_probe jellyfin_nx_package
        COMMAND "${NX_NACPTOOL_EXE}" --create "Jellyfin NX Memory Probe" "Jellyfin NX contributors" "0.1.0" jellyfin_memory_probe.nacp
        COMMAND "${NX_ELF2NRO_EXE}" "$<TARGET_FILE:jellyfin_memory_probe>" jellyfin_memory_probe.nro
            --nacp=jellyfin_memory_probe.nacp "--romfsdir=${ROMFS}"
        VERBATIM)
    set(JF_PROBE_ROMFS "${CMAKE_CURRENT_BINARY_DIR}/deko-probe-resources")
    add_custom_target(jellyfin_deko_probe_package ALL DEPENDS jellyfin_deko_probe jellyfin_nx_package
        COMMAND "${CMAKE_COMMAND}" -E copy_directory "${ROMFS}" "${JF_PROBE_ROMFS}"
        COMMAND "${CMAKE_COMMAND}" -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/build/switch-playback-bench/romfs" "${JF_PROBE_ROMFS}"
        COMMAND "${NX_NACPTOOL_EXE}" --create "Jellyfin NX GPU Probe" "Jellyfin NX contributors" "0.1.0" jellyfin_deko_probe.nacp
        COMMAND "${NX_ELF2NRO_EXE}" "$<TARGET_FILE:jellyfin_deko_probe>" jellyfin_deko_probe.nro
            --nacp=jellyfin_deko_probe.nacp "--romfsdir=${JF_PROBE_ROMFS}"
        VERBATIM)
endif()
