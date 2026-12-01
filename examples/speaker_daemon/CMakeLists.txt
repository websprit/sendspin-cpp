add_executable(sendspin_speaker
    main.cpp
)
if(NOT SENDSPIN_BUILD_EMBED_C_API)
    target_sources(sendspin_speaker PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../common/mdns_discover.cpp)
endif()
target_include_directories(sendspin_speaker PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../common)
target_link_libraries(sendspin_speaker PRIVATE sendspin)
target_compile_features(sendspin_speaker PRIVATE cxx_std_20)
target_compile_options(sendspin_speaker PRIVATE -Wall -Wextra)
if(ENABLE_WERROR)
    target_compile_options(sendspin_speaker PRIVATE -Werror)
endif()

# Optional PortAudio support for live audible monitoring on macOS/Linux.
# Virtual paced DAC sink is always compiled in for deterministic headless E2E sync verification.
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(PORTAUDIO portaudio-2.0)
endif()

if(PORTAUDIO_FOUND)
    target_sources(sendspin_speaker PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../common/portaudio_sink.cpp)
    target_include_directories(sendspin_speaker PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../common
        ${PORTAUDIO_INCLUDE_DIRS})
    target_link_directories(sendspin_speaker PRIVATE ${PORTAUDIO_LIBRARY_DIRS})
    target_link_libraries(sendspin_speaker PRIVATE ${PORTAUDIO_LINK_LIBRARIES})
    target_compile_definitions(sendspin_speaker PRIVATE SENDSPIN_HAS_PORTAUDIO=1)
endif()

# Optional Linux ALSA backend (production target for RK3308 / embedded Linux speakers).
if(UNIX AND NOT APPLE)
    find_package(ALSA QUIET)
    if(ALSA_FOUND)
        if(NOT SENDSPIN_BUILD_EMBED_C_API)
            target_sources(sendspin_speaker PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../common/alsa_playout_adapter.cpp)
            target_link_libraries(sendspin_speaker PRIVATE ${ALSA_LIBRARIES})
            target_compile_definitions(sendspin_speaker PRIVATE SENDSPIN_HAS_ALSA=1)
        endif()
        target_include_directories(sendspin_speaker PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/../common
            ${ALSA_INCLUDE_DIRS})
        message(STATUS "sendspin_speaker: Linux ALSA backend enabled (${ALSA_LIBRARIES})")
    else()
        message(STATUS "sendspin_speaker: ALSA not found; building without --sink alsa")
    endif()
endif()
