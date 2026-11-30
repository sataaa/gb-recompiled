# runtime/CMakeLists.txt
# GameBoy Runtime Library

# Poke Vault spoke build (sataaa/gb-recompiled, branch poke-vault). The game
# runs windowless under a Poke Vault host: frames to shared memory, control /
# link / heartbeat over a named pipe (runtime/src/pv_spoke.cpp, pvproto.h).
# The TCP link, LAN discovery, internet relay, curl and the ImGui menus are
# compiled out, so a spoke process opens no sockets.
option(GBRT_PV_SPOKE "Build the Poke Vault spoke adapter (windowless, no sockets)" OFF)

add_library(gbrt STATIC
    src/gbrt.c
    src/differential.c
    src/interpreter.c
    src/ppu.c
    src/audio.c
    src/audio_stats.c
    src/platform_sdl.cpp
    src/serial_link.cpp
    src/sgb.c
    src/ir.c
    src/pokemon/mock_ir.c
    src/pokemon/mock_gen1.c
    src/pokemon/mock_gen2.c
    src/pokemon/mock_inject_file.c
    src/pokemon/mock_evolve_patch.c
    src/pokemon/mock_wild_5050.c
    src/cheats.c
    src/shader_pipeline.cpp
    src/gb_printer.c
    src/gb_filesystem.cpp
    src/gb_asset_loader.c
    src/gb_sha1.c
    src/gb_sha256.c
)

# C++ host threads for the link and discovery workers
find_package(Threads REQUIRED)
target_link_libraries(gbrt PUBLIC Threads::Threads)

if(GBRT_PV_SPOKE)
    target_sources(gbrt PRIVATE src/pv_spoke.cpp)
    target_compile_definitions(gbrt PUBLIC GBRT_PV_SPOKE=1)
    if(MSVC)
        # UTF-8 active code page, so argv paths (--rom/--save) and fopen()
        # handle non-ASCII user folders. Merged into the consuming exe.
        target_sources(gbrt INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/src/pv_spoke_utf8.manifest)
    endif()
    message(STATUS "gbrt: Poke Vault spoke build (no sockets, no curl, no ImGui)")
else()
    target_sources(gbrt PRIVATE
        src/network_discovery.cpp
        src/relay_client.c
    )
    if(WIN32)
        target_link_libraries(gbrt PUBLIC ws2_32)
    endif()

    # libcurl for the rendezvous-server HTTP client
    find_package(CURL REQUIRED)
    target_link_libraries(gbrt PUBLIC CURL::libcurl)
endif()

# Game Boy Camera (MBC 0xFC) — webcam capture. Off by default because the
# only cart that needs it is GB-Recomp/gbcamera. Each consumer that needs
# it does `set(GBRT_ENABLE_GBCAM ON CACHE BOOL "" FORCE)` before adding
# gbrt. When off, gbrt.c's MBC 0xFC handler falls through to the built-in
# gradient test pattern.
#
# Per-platform native backends (zero runtime deps — each API ships with
# the OS):
#   - Linux:   v4l2          (src/gbcam.c)
#   - Windows: Media Found.  (src/gbcam.c)
#   - macOS:   AVFoundation  (src/gbcam_macos.m)
#   - Android: TODO — NDK Camera2 API (<camera/NdkCameraDevice.h>, API 24+)
#   - iOS:     TODO — AVFoundation (src/gbcam_macos.m is mostly portable,
#                                   the AVFoundation API is identical)
#
# OpenCV is an alternative single-codepath backend (src/gbcam.cpp). Not
# wired here because it adds a ~30 MB runtime dependency for end users
# and gave us garbled frames on the v4l2 path. Enable manually if needed.
option(GBRT_ENABLE_GBCAM "Build Game Boy Camera webcam capture (native backends)" OFF)
if(GBRT_ENABLE_GBCAM)
    target_sources(gbrt PRIVATE src/gbcam.c)
    target_compile_definitions(gbrt PUBLIC GBRT_HAVE_GBCAM=1)
    if(APPLE)
        target_sources(gbrt PRIVATE src/gbcam_macos.m)
        target_link_libraries(gbrt PRIVATE "-framework AVFoundation" "-framework CoreMedia" "-framework CoreVideo")
    endif()
endif()

# Dear ImGui sources (if using SDL2)
find_package(SDL2 QUIET)
if(GBRT_PV_SPOKE AND NOT SDL2_FOUND)
    # Without SDL2 the platform layer (and with it the spoke pump) is stubbed
    # out, so the game would never contact the host.
    message(FATAL_ERROR "GBRT_PV_SPOKE=ON needs SDL2 (set SDL2_DIR or use the vcpkg toolchain)")
endif()
if(SDL2_FOUND AND NOT GBRT_PV_SPOKE)
    target_sources(gbrt PRIVATE
        vendor/imgui/imgui.cpp
        vendor/imgui/imgui_draw.cpp
        vendor/imgui/imgui_tables.cpp
        vendor/imgui/imgui_widgets.cpp
        vendor/imgui/backends/imgui_impl_sdl2.cpp
        vendor/imgui/backends/imgui_impl_opengl3.cpp
    )
    # imgui_impl_opengl3 is dialect-selected at compile time. Force the
    # GLES 2.0 path so one binary covers desktop Mesa, Mali, Adreno,
    # everything we care about.
    set_source_files_properties(
        vendor/imgui/backends/imgui_impl_opengl3.cpp
        PROPERTIES COMPILE_DEFINITIONS "IMGUI_IMPL_OPENGL_ES2"
    )
    target_include_directories(gbrt PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/vendor/imgui
    )
endif()

target_include_directories(gbrt PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/vendor
)

target_compile_features(gbrt PUBLIC c_std_11 cxx_std_17)

# Debug mode option
option(GB_DEBUG "Enable debug logging" OFF)
option(GB_DEBUG_VRAM "Enable VRAM debug logging" OFF)
option(GB_DEBUG_FRAME "Enable frame debug logging" OFF)
option(GB_DEBUG_REGS "Enable register debug logging" OFF)
option(GB_DEBUG_PPU "Enable PPU debug logging" OFF)

if(GB_DEBUG)
    target_compile_definitions(gbrt PUBLIC GB_DEBUG)
    message(STATUS "GameBoy debug logging enabled")
endif()

if(GB_DEBUG_VRAM)
    target_compile_definitions(gbrt PUBLIC GB_DEBUG_VRAM)
endif()
if(GB_DEBUG_FRAME)
    target_compile_definitions(gbrt PUBLIC GB_DEBUG_FRAME)
endif()
if(GB_DEBUG_REGS)
    target_compile_definitions(gbrt PUBLIC GB_DEBUG_REGS)
endif()
if(GB_DEBUG_PPU)
    target_compile_definitions(gbrt PUBLIC GB_DEBUG_PPU)
endif()

# Platform-specific settings
if(APPLE)
    target_compile_definitions(gbrt PRIVATE GB_PLATFORM_MACOS)
elseif(WIN32)
    target_compile_definitions(gbrt PRIVATE GB_PLATFORM_WINDOWS)
else()
    target_compile_definitions(gbrt PRIVATE GB_PLATFORM_LINUX)
endif()

# SDL2 for platform layer (optional)
if(SDL2_FOUND)
    target_link_libraries(gbrt PUBLIC SDL2::SDL2)
    target_compile_definitions(gbrt PUBLIC GB_HAS_SDL2)

    # GL stack for the post-process shader pipeline + ImGui's opengl3
    # backend. We compile against the GLES 2.0 subset so the same code
    # runs on desktop Mesa and embedded GLES (Mali on Orange Pi).
    if(APPLE)
        target_link_libraries(gbrt PUBLIC "-framework OpenGL")
    elseif(WIN32 AND GBRT_PV_SPOKE)
        # Spokes never open a window or a GL context (frames go to the host
        # through shared memory), so link no-op GL stubs instead of ANGLE.
        target_sources(gbrt PRIVATE src/pv_gl_stubs.c)
        target_compile_definitions(gbrt PRIVATE KHRONOS_STATIC=1)
    elseif(WIN32)
        # Direct GLES2 calls must use the same implementation SDL loads.
        # ANGLE supplies both libGLESv2 and libEGL (e.g. through vcpkg).
        find_package(unofficial-angle CONFIG REQUIRED)
        target_link_libraries(gbrt PUBLIC
            unofficial::angle::libGLESv2 unofficial::angle::libEGL)
    else()
        find_package(OpenGL QUIET)
        if(TARGET OpenGL::GL)
            target_link_libraries(gbrt PUBLIC OpenGL::GL)
        elseif(TARGET OpenGL::OpenGL)
            target_link_libraries(gbrt PUBLIC OpenGL::OpenGL)
        else()
            target_link_libraries(gbrt PUBLIC GL)
        endif()
    endif()
endif()

if(GBRT_PRESENTATION_TESTS AND SDL2_FOUND)
    add_executable(gb_presentation_test tests/presentation_test.cpp)
    target_link_libraries(gb_presentation_test PRIVATE gbrt)
    target_compile_definitions(gb_presentation_test PRIVATE SDL_MAIN_HANDLED)
    set_target_properties(gb_presentation_test PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/qa/presentation-tests")
    file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/qa/presentation-tests")
    add_test(NAME presentation_api COMMAND gb_presentation_test)
    if(WIN32)
        set(presentation_test_env "SDL_VIDEODRIVER=windows;SDL_AUDIODRIVER=dummy")
    else()
        set(presentation_test_env "SDL_VIDEODRIVER=offscreen;SDL_AUDIODRIVER=dummy;LIBGL_ALWAYS_SOFTWARE=1")
    endif()
    set_tests_properties(presentation_api PROPERTIES
        TIMEOUT 60
        WORKING_DIRECTORY "${CMAKE_BINARY_DIR}/qa/presentation-tests"
        ENVIRONMENT "${presentation_test_env}")
endif()
