# CMakeLists.txt for sendspin-cpp
# Supports both ESP-IDF component builds and standalone host builds
#
# Structure:
#   cmake/sources.cmake   - Source file definitions
#   cmake/esp-idf.cmake   - ESP-IDF specific configuration
#   cmake/host.cmake      - Host platform configuration

cmake_minimum_required(VERSION 3.16)

# ==============================================================================
# Build type detection
# ==============================================================================

if(DEFINED IDF_TARGET)
    set(ESP_IDF_BUILD TRUE)
else()
    set(ESP_IDF_BUILD FALSE)
endif()

# Set source directory variable for consistent use
if(ESP_IDF_BUILD)
    set(SENDSPIN_COMPONENT_DIR ${COMPONENT_DIR})
else()
    set(SENDSPIN_COMPONENT_DIR ${CMAKE_CURRENT_SOURCE_DIR})
endif()

# ==============================================================================
# Include CMake modules
# ==============================================================================

include(${SENDSPIN_COMPONENT_DIR}/cmake/sources.cmake)

# ==============================================================================
# ESP-IDF Build
# ==============================================================================

if(ESP_IDF_BUILD)
    include(${SENDSPIN_COMPONENT_DIR}/cmake/esp-idf.cmake)

    # Collect sources
    sendspin_get_sources(${SENDSPIN_COMPONENT_DIR})

    # Assemble source list from core + enabled roles (driven by Kconfig)
    set(SENDSPIN_ALL_SOURCES ${SENDSPIN_CORE_SOURCES} ${SENDSPIN_ESP_SOURCES})

    set(SENDSPIN_REQUIRES esp_http_server esp_netif esp_timer esp_ringbuf pthread mbedtls mdns bblanchon__arduinojson)
    set(SENDSPIN_COMPILE_DEFS "")

    if(CONFIG_SENDSPIN_ENABLE_PLAYER)
        list(APPEND SENDSPIN_ALL_SOURCES ${SENDSPIN_PLAYER_SOURCES})
        list(APPEND SENDSPIN_REQUIRES esphome__micro-flac esphome__micro-opus)
        list(APPEND SENDSPIN_COMPILE_DEFS SENDSPIN_ENABLE_PLAYER)
    endif()

    if(CONFIG_SENDSPIN_ENABLE_CONTROLLER)
        list(APPEND SENDSPIN_ALL_SOURCES ${SENDSPIN_CONTROLLER_SOURCES})
        list(APPEND SENDSPIN_COMPILE_DEFS SENDSPIN_ENABLE_CONTROLLER)
    endif()

    if(CONFIG_SENDSPIN_ENABLE_METADATA)
        list(APPEND SENDSPIN_ALL_SOURCES ${SENDSPIN_METADATA_SOURCES})
        list(APPEND SENDSPIN_COMPILE_DEFS SENDSPIN_ENABLE_METADATA)
    endif()

    if(CONFIG_SENDSPIN_ENABLE_COLOR)
        list(APPEND SENDSPIN_ALL_SOURCES ${SENDSPIN_COLOR_SOURCES})
        list(APPEND SENDSPIN_COMPILE_DEFS SENDSPIN_ENABLE_COLOR)
    endif()

    if(CONFIG_SENDSPIN_ENABLE_ARTWORK)
        list(APPEND SENDSPIN_ALL_SOURCES ${SENDSPIN_ARTWORK_SOURCES})
        list(APPEND SENDSPIN_COMPILE_DEFS SENDSPIN_ENABLE_ARTWORK)
    endif()

    if(CONFIG_SENDSPIN_ENABLE_VISUALIZER)
        list(APPEND SENDSPIN_ALL_SOURCES ${SENDSPIN_VISUALIZER_SOURCES})
        list(APPEND SENDSPIN_COMPILE_DEFS SENDSPIN_ENABLE_VISUALIZER)
    endif()

    # Register the component — uses assembled source list
    idf_component_register(
        SRCS ${SENDSPIN_ALL_SOURCES}
        INCLUDE_DIRS "include"
        PRIV_INCLUDE_DIRS "src" "src/esp"
        REQUIRES ${SENDSPIN_REQUIRES}
        PRIV_REQUIRES espressif__esp_websocket_client
    )

    # Apply compile definitions for enabled roles
    foreach(DEF ${SENDSPIN_COMPILE_DEFS})
        target_compile_definitions(${COMPONENT_LIB} PUBLIC ${DEF})
    endforeach()

    # Apply ESP-IDF configuration
    sendspin_configure_esp_idf(${COMPONENT_LIB} ${COMPONENT_DIR})

# ==============================================================================
# Host Build
# ==============================================================================

else()
    project(sendspin VERSION 0.1.0 LANGUAGES C CXX)

    # Role selection options
    option(SENDSPIN_MINIMAL_PLAYER_PROFILE
           "Build minimal embedded speaker profile (player role only; disables controller/metadata/color/artwork/visualizer)"
           OFF)
    option(SENDSPIN_ENABLE_PLAYER "Enable player role (audio decoding)" ON)
    option(SENDSPIN_ENABLE_CONTROLLER "Enable controller role" ON)
    option(SENDSPIN_ENABLE_METADATA "Enable metadata role" ON)
    option(SENDSPIN_ENABLE_COLOR "Enable color role" ON)
    option(SENDSPIN_ENABLE_ARTWORK "Enable artwork role" ON)
    option(SENDSPIN_ENABLE_VISUALIZER "Enable visualizer role" ON)

    if(SENDSPIN_MINIMAL_PLAYER_PROFILE)
        set(SENDSPIN_ENABLE_PLAYER ON CACHE BOOL "" FORCE)
        set(SENDSPIN_ENABLE_CONTROLLER OFF CACHE BOOL "" FORCE)
        set(SENDSPIN_ENABLE_METADATA OFF CACHE BOOL "" FORCE)
        set(SENDSPIN_ENABLE_COLOR OFF CACHE BOOL "" FORCE)
        set(SENDSPIN_ENABLE_ARTWORK OFF CACHE BOOL "" FORCE)
        set(SENDSPIN_ENABLE_VISUALIZER OFF CACHE BOOL "" FORCE)
        message(STATUS "SENDSPIN_MINIMAL_PLAYER_PROFILE=ON: building player-only speaker library")
    endif()

    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/host.cmake)

    # Get sources
    sendspin_get_sources(${CMAKE_CURRENT_SOURCE_DIR})

    # Assemble source list from core + enabled roles
    set(SENDSPIN_ALL_SOURCES ${SENDSPIN_CORE_SOURCES})

    if(SENDSPIN_ENABLE_PLAYER)
        list(APPEND SENDSPIN_ALL_SOURCES ${SENDSPIN_PLAYER_SOURCES})
    endif()
    if(SENDSPIN_ENABLE_CONTROLLER)
        list(APPEND SENDSPIN_ALL_SOURCES ${SENDSPIN_CONTROLLER_SOURCES})
    endif()
    if(SENDSPIN_ENABLE_METADATA)
        list(APPEND SENDSPIN_ALL_SOURCES ${SENDSPIN_METADATA_SOURCES})
    endif()
    if(SENDSPIN_ENABLE_COLOR)
        list(APPEND SENDSPIN_ALL_SOURCES ${SENDSPIN_COLOR_SOURCES})
    endif()
    if(SENDSPIN_ENABLE_ARTWORK)
        list(APPEND SENDSPIN_ALL_SOURCES ${SENDSPIN_ARTWORK_SOURCES})
    endif()
    if(SENDSPIN_ENABLE_VISUALIZER)
        list(APPEND SENDSPIN_ALL_SOURCES ${SENDSPIN_VISUALIZER_SOURCES})
    endif()

    # Create the library — core sources + enabled role sources + host networking (added via host.cmake)
    add_library(sendspin STATIC ${SENDSPIN_ALL_SOURCES})

    # Add compile definitions for enabled roles
    if(SENDSPIN_ENABLE_PLAYER)
        target_compile_definitions(sendspin PUBLIC SENDSPIN_ENABLE_PLAYER)
    endif()
    if(SENDSPIN_ENABLE_CONTROLLER)
        target_compile_definitions(sendspin PUBLIC SENDSPIN_ENABLE_CONTROLLER)
    endif()
    if(SENDSPIN_ENABLE_METADATA)
        target_compile_definitions(sendspin PUBLIC SENDSPIN_ENABLE_METADATA)
    endif()
    if(SENDSPIN_ENABLE_COLOR)
        target_compile_definitions(sendspin PUBLIC SENDSPIN_ENABLE_COLOR)
    endif()
    if(SENDSPIN_ENABLE_ARTWORK)
        target_compile_definitions(sendspin PUBLIC SENDSPIN_ENABLE_ARTWORK)
    endif()
    if(SENDSPIN_ENABLE_VISUALIZER)
        target_compile_definitions(sendspin PUBLIC SENDSPIN_ENABLE_VISUALIZER)
    endif()

    # Host build options
    option(ENABLE_WERROR "Treat warnings as errors" OFF)
    option(ENABLE_SANITIZERS "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
    option(SENDSPIN_BUILD_ALSA_ADAPTER
           "Build the optional Linux/RK3308 ALSA playout adapter" OFF)

    if(SENDSPIN_BUILD_ALSA_ADAPTER)
        find_package(PkgConfig REQUIRED)
        pkg_check_modules(ALSA REQUIRED IMPORTED_TARGET alsa)
        add_library(sendspin_alsa_playout_adapter STATIC
            examples/common/alsa_playout_adapter.cpp)
        target_include_directories(sendspin_alsa_playout_adapter PUBLIC examples/common)
        target_link_libraries(sendspin_alsa_playout_adapter PUBLIC sendspin PkgConfig::ALSA)
        target_compile_features(sendspin_alsa_playout_adapter PUBLIC cxx_std_20)
        target_compile_options(sendspin_alsa_playout_adapter PRIVATE -Wall -Wextra)
    endif()

    # Examples build by default for standalone development, but not when sendspin is pulled into
    # a larger project via add_subdirectory (where the consumer doesn't want the example deps,
    # e.g. FTXUI). Override either way with -DBUILD_EXAMPLES=ON/OFF.
    set(_sendspin_is_top_level OFF)
    if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
        set(_sendspin_is_top_level ON)
    endif()
    option(BUILD_EXAMPLES "Build host examples" ${_sendspin_is_top_level})

    option(SENDSPIN_BUILD_EMBED_C_API
           "Build the pure-C embedded speaker SDK (sendspin_embed.h) with built-in mDNS/UDP/ALSA"
           ON)
    if(SENDSPIN_BUILD_EMBED_C_API AND SENDSPIN_ENABLE_PLAYER)
        target_sources(sendspin PRIVATE
            examples/common/mdns_discover.cpp
            src/host/embed_c_api.cpp
        )
        target_include_directories(sendspin PRIVATE examples/common)
        if(UNIX AND NOT APPLE)
            find_package(ALSA QUIET)
            if(ALSA_FOUND)
                target_sources(sendspin PRIVATE examples/common/alsa_playout_adapter.cpp)
                target_include_directories(sendspin PRIVATE ${ALSA_INCLUDE_DIRS})
                target_link_libraries(sendspin PUBLIC ${ALSA_LIBRARIES})
                target_compile_definitions(sendspin PUBLIC SENDSPIN_HAS_ALSA=1)
                message(STATUS "sendspin: embedded C API ALSA backend enabled (${ALSA_LIBRARIES})")
            else()
                message(STATUS "sendspin: ALSA not found; embedded C API built without ALSA sink")
            endif()
        endif()
    endif()

    # Apply host configuration
    sendspin_configure_host(sendspin ${CMAKE_CURRENT_SOURCE_DIR})

    # Optimize audio DSP hot paths (32-tap polyphase ASRC & fixed-point Opus codec) with -O3 even
    # under MinSizeRel (-Os) so Cortex-A35 NEON auto-vectorization stays enabled for playback
    # headroom while keeping the rest of the binary compact for embedded Flash.
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        if(SENDSPIN_ENABLE_PLAYER)
            set_source_files_properties(src/windowed_sinc_resampler.cpp
                PROPERTIES COMPILE_OPTIONS "$<$<NOT:$<CONFIG:Debug>>:-O3>")
        endif()
        if(TARGET micro_opus)
            target_compile_options(micro_opus PRIVATE "$<$<NOT:$<CONFIG:Debug>>:-O3>")
        endif()
    endif()

    # Examples
    option(SENDSPIN_BUILD_SPEAKER_DAEMON
           "Build lightweight speaker daemon/E2E runner (player-only compatible, no TUI deps)"
           ${_sendspin_is_top_level})
    if(SENDSPIN_BUILD_SPEAKER_DAEMON AND SENDSPIN_ENABLE_PLAYER)
        add_subdirectory(examples/speaker_daemon)
    endif()

    option(SENDSPIN_BUILD_EMBED_DEMO
           "Build pure-C11 reference host example using sendspin_embed.h"
           ${_sendspin_is_top_level})
    if(SENDSPIN_BUILD_EMBED_DEMO AND SENDSPIN_BUILD_EMBED_C_API AND SENDSPIN_ENABLE_PLAYER)
        add_subdirectory(examples/embed_c_demo)
    endif()

    option(SENDSPIN_BUILD_MASTER_RELAY
           "Build experimental standalone speaker master relay (no-NAS peer pairing)"
           OFF)
    if(SENDSPIN_BUILD_MASTER_RELAY AND SENDSPIN_ENABLE_PLAYER)
        add_subdirectory(examples/master_relay)
    endif()

    if(BUILD_EXAMPLES)
        add_subdirectory(examples/basic_client)
        add_subdirectory(examples/tui_client)
    else()
        message(STATUS "Skipping sendspin-cpp examples (BUILD_EXAMPLES=OFF)")
    endif()

    # Unit tests (host only, opt-in via -DSENDSPIN_BUILD_TESTS=ON)
    option(SENDSPIN_BUILD_TESTS "Build host unit tests" OFF)
    if(SENDSPIN_BUILD_TESTS)
        enable_testing()
        add_subdirectory(tests)
    endif()

endif()
