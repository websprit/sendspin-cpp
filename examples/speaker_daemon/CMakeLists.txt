add_executable(sendspin_speaker main.cpp)
target_link_libraries(sendspin_speaker PRIVATE sendspin)
target_compile_features(sendspin_speaker PRIVATE cxx_std_20)
target_compile_options(sendspin_speaker PRIVATE -Wall -Wextra)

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
