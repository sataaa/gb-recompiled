cmake_minimum_required(VERSION 3.20)
project(gbrt_link_tests LANGUAGES C CXX)
# Link cable transfers between two game processes; Linux only (fork, socketpair).
# Needs no SDL and no cartridge.
enable_testing()
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()
set(RT ${CMAKE_CURRENT_SOURCE_DIR}/../..)
find_package(Threads REQUIRED)
add_executable(link_transfer_test link_transfer_test.cpp
    ${RT}/src/serial_link.cpp
    ${RT}/src/gbrt.c ${RT}/src/differential.c ${RT}/src/interpreter.c ${RT}/src/ppu.c
    ${RT}/src/audio.c ${RT}/src/audio_stats.c ${RT}/src/sgb.c ${RT}/src/ir.c
    ${RT}/src/pokemon/mock_ir.c ${RT}/src/pokemon/mock_gen1.c ${RT}/src/pokemon/mock_gen2.c
    ${RT}/src/pokemon/mock_inject_file.c ${RT}/src/pokemon/mock_evolve_patch.c
    ${RT}/src/pokemon/mock_wild_5050.c
    ${RT}/src/gb_filesystem.cpp ${RT}/src/gb_asset_loader.c ${RT}/src/gb_sha1.c ${RT}/src/gb_sha256.c)
target_include_directories(link_transfer_test PRIVATE ${RT}/include ${RT}/src)
target_compile_definitions(link_transfer_test PRIVATE GBRT_PV_SPOKE=1)
target_compile_features(link_transfer_test PRIVATE c_std_11 cxx_std_17)
target_link_libraries(link_transfer_test PRIVATE Threads::Threads)
if(UNIX)
    target_link_libraries(link_transfer_test PRIVATE m)
endif()
add_test(NAME link_blocks COMMAND link_transfer_test blocks 50000 1)
add_test(NAME link_unplug COMMAND link_transfer_test unplug 40 2)
add_test(NAME link_stall COMMAND link_transfer_test stall 3 3)
add_test(NAME link_clocks COMMAND link_transfer_test clocks 5000 4)
set_tests_properties(link_blocks link_unplug link_stall link_clocks PROPERTIES TIMEOUT 600)
