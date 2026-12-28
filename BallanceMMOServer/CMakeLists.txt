set(BMMO_CMAKE_MINIMUM_VERSION 3.12)
cmake_minimum_required(VERSION ${BMMO_CMAKE_MINIMUM_VERSION})

# set (CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
# set (CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
set(YAML_BUILD_SHARED_LIBS ON)

project(BallanceMMOServer)
set(CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD 20)

set(BMMO_LIB_DIR ${PROJECT_BINARY_DIR}/lib)
set(BMMO_RUNTIME_DIR ${PROJECT_BINARY_DIR})

# sets RPATH for *install*ed files
set(CMAKE_INSTALL_RPATH "${CMAKE_INSTALL_RPATH}:\$ORIGIN:lib:../lib") # Note CMake escaping around '$' sign.
# *built* files will also use RPATH which has been set before
set(CMAKE_BUILD_WITH_INSTALL_RPATH on)
# if (CMAKE_SYSTEM_NAME MATCHES "Windows")
#     # setting vcpkg toolchain file
# #    set(CMAKE_TOOLCHAIN_FILE ${CMAKE_CURRENT_SOURCE_DIR}/vcpkg/scripts/buildsystems/vcpkg.cmake
# #            CACHE STRING "Vcpkg toolchain file")

#     if (MINGW)  # if mingw
#         # setting vcpkg
#         if (DEFINED ENV{VCPKG_DEFAULT_TRIPLET} AND NOT DEFINED VCPKG_TARGET_TRIPLET)
#             set(VCPKG_TARGET_TRIPLET "$ENV{VCPKG_DEFAULT_TRIPLET}" CACHE STRING "")
#         endif ()
#     endif ()
#     find_package(Protobuf REQUIRED)
#     find_package(GameNetworkingSockets REQUIRED)
# endif ()

#add_compile_options("$<$<CONFIG:DEBUG>:-DDEBUG>")
# BMMO_BUILD_SIM_ONLY: only the headless simulation library and tool (no
# networking); used for physics determinism work on platforms where the
# server's dependencies are not set up.
option(BMMO_BUILD_SIM_ONLY "Build only the headless simulation library and tool" OFF)
if (BMMO_BUILD_SIM_ONLY AND NOT BMMO_BUILD_SIM)
    message(FATAL_ERROR "BMMO_BUILD_SIM_ONLY needs BMMO_BUILD_SIM=ON")
endif ()
# BMMO_WITHOUT_GNS (step T1e): the server and the headless client without
# GameNetworkingSockets - they run only coordinated (--coordinator), for a
# platform the library's dependencies are not set up on (Android).
option(BMMO_WITHOUT_GNS "Build without GameNetworkingSockets: coordinated runs only" OFF)
if (NOT BMMO_BUILD_SIM_ONLY)
if (BMMO_WITHOUT_GNS)
    set(BMMO_GNS_LIB "")
    add_compile_definitions(BMMO_WITHOUT_GNS=1)   # the hosts leave their GNS paths out (server.cpp, session_client.cpp)
    # (the message headers carry the library's typedefs: headers only)
    include_directories(${CMAKE_CURRENT_SOURCE_DIR}/../submodule/GameNetworkingSockets/include)
else ()
    set(BMMO_GNS_LIB GameNetworkingSockets::shared)
    if (NOT TARGET GameNetworkingSockets)
        add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../submodule/GameNetworkingSockets ${CMAKE_CURRENT_BINARY_DIR}/GameNetworkingSockets)
    endif ()
endif ()
if (NOT TARGET replxx)
    add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../submodule/replxx ${CMAKE_CURRENT_BINARY_DIR}/replxx)
endif ()

include_directories(../submodule/asio/asio/include)
include_directories(../submodule/ya_getopt)
include_directories(../submodule/picojson)
include_directories(../submodule/replxx/include)

include_directories("${CMAKE_CURRENT_LIST_DIR}/../BallanceMMOCommon/include"
                    "${CMAKE_CURRENT_LIST_DIR}/../BallanceMMOCommon/include/config")

include(FetchContent)
FetchContent_Declare(
    yaml-cpp
    GIT_REPOSITORY https://github.com/jbeder/yaml-cpp
    GIT_TAG 2f86d13775d119edbb69af52e5f566fd65c6953b
)
# temporary yaml-cpp cmake version workaround
set(CMAKE_POLICY_VERSION_MINIMUM 3.5)
FetchContent_MakeAvailable(yaml-cpp)
set(CMAKE_POLICY_VERSION_MINIMUM ${BMMO_CMAKE_MINIMUM_VERSION})

set(YA_GETOPT_SRC "../submodule/ya_getopt/ya_getopt.c")

# The shared session-client core: BMMO_SESSION_CORE_SRC (the headless client and the tests).
include("${CMAKE_CURRENT_LIST_DIR}/../cmake/SessionCore.cmake")

set(BMMO_COMMON_SRC_DIRECTORY ../BallanceMMOCommon/src)
file(GLOB BMMO_COMMON_SRC ${BMMO_COMMON_SRC_DIRECTORY}/entity/*.cpp ${BMMO_COMMON_SRC_DIRECTORY}/utility/*.cpp ${BMMO_COMMON_SRC_DIRECTORY}/net/*.cpp)
if (BMMO_WITHOUT_GNS)
    list(FILTER BMMO_COMMON_SRC EXCLUDE REGEX "gns_transport\\.cpp$")
endif ()

endif ()  # NOT BMMO_BUILD_SIM_ONLY
if (NOT BMMO_BUILD_SIM_ONLY)
add_executable(BallanceMMOServer server.cpp config_manager.cpp ${BMMO_COMMON_SRC} ${YA_GETOPT_SRC})
target_include_directories(BallanceMMOServer PRIVATE)
target_link_libraries(BallanceMMOServer ${BMMO_GNS_LIB} yaml-cpp replxx bmmo_zstd)
add_executable(BallanceMMOMockClient client.cpp ${BMMO_COMMON_SRC} ${YA_GETOPT_SRC})
target_include_directories(BallanceMMOMockClient PRIVATE)
target_link_libraries(BallanceMMOMockClient ${BMMO_GNS_LIB} replxx bmmo_zstd)   # message_all: the resync state codec
add_executable(BallanceMMORecordParser record_parser.cpp ${BMMO_COMMON_SRC} ${YA_GETOPT_SRC})
# Step T1c (docs/canned-tests-plan.md): a coordinated run's network and time.
add_executable(BallanceMMOCoordinator sim/coordinator_main.cpp)
target_include_directories(BallanceMMOCoordinator PRIVATE ../BallanceMMOCommon/include)
if(UNIX)
    find_package(Threads REQUIRED)
    target_link_libraries(BallanceMMOCoordinator PRIVATE Threads::Threads)
endif()
target_include_directories(BallanceMMORecordParser PRIVATE)
target_link_libraries(BallanceMMORecordParser ${BMMO_GNS_LIB} replxx bmmo_zstd)   # message_all: the resync state codec

endif ()  # NOT BMMO_BUILD_SIM_ONLY (executables)
if (BMMO_BUILD_SIM)
    include(${CMAKE_CURRENT_LIST_DIR}/../cmake/BallancedHeadless.cmake)
    bmmo_add_ballanced_headless(${CMAKE_CURRENT_LIST_DIR}/../submodule/Ballanced BMMO_HEADLESS_TARGET)
    # The Ballanced Player edits the retail boot script at load time
    # (Hotfix.cpp: language, driver/screen-mode enumeration, opening skip).
    # The headless engine applies the identical edits with the Player's own
    # unmodified sources so client and server run the same scripts.
    set(BMMO_PLAYER_SRC_DIR "${CMAKE_CURRENT_LIST_DIR}/../submodule/Ballanced/Source/Player/src")
    set(BMMO_PLAYER_GENERATED_DIR "${CMAKE_BINARY_DIR}/Ballanced/player-generated")
    set(PROJECT_VERSION_MAJOR 0)
    set(PROJECT_VERSION_MINOR 3)
    set(PROJECT_VERSION_PATCH 8)
    set(PROJECT_VERSION_TWEAK 0)
    set(PROJECT_VERSION "0.3.8")
    set(PROJECT_DESCRIPTION "BallanceMMO headless player")
    set(PLAYER_SCREEN_WIDTH 1024)
    set(PLAYER_SCREEN_HEIGHT 768)
    set(PLAYER_SCREEN_BPP 32)
    set(_player_default_rasterizer null)
    set(_player_choices null)
    configure_file("${BMMO_PLAYER_SRC_DIR}/config.h.in" "${BMMO_PLAYER_GENERATED_DIR}/PlayerBuildConfig.h" @ONLY)
    add_library(BallanceMMOSim STATIC
            sim/headless_engine.cpp sim/headless_engine.hpp
            sim/unwatched_blocks.cpp sim/unwatched_blocks.h
            sim/script_notify_stats.cpp sim/script_notify_stats.h
            sim/script_image.cpp sim/script_image.hpp sim/ck_script_image.cpp sim/ck_script_image.h
            sim/dump.cpp sim/dump.hpp sim/links_ck2.cpp
            sim/studio_snapshot.cpp sim/studio_snapshot.h sim/studio_ck_state.cpp sim/studio_ck_state.h
            sim/studio_rand.cpp sim/studio_rand.h
            sim/null_managers.cpp sim/null_managers.hpp
            "${CMAKE_CURRENT_LIST_DIR}/../BallanceMMOCommon/src/physics/ball_navigation.cpp"
            sim/physics_world.cpp sim/physics_world.hpp
            sim/session_runner.cpp sim/session_runner.hpp
            "${CMAKE_CURRENT_LIST_DIR}/../BallanceMMOCommon/src/physics/physics_state.cpp"
            "${CMAKE_CURRENT_LIST_DIR}/../BallanceMMOCommon/src/physics/physics_savestate_common.cpp"
            "${CMAKE_CURRENT_LIST_DIR}/../BallanceMMOCommon/src/physics/physics_savestate_capture.cpp"
            "${CMAKE_CURRENT_LIST_DIR}/../BallanceMMOCommon/src/physics/physics_savestate_restore.cpp"
            "${BMMO_PLAYER_SRC_DIR}/Hotfix.cpp"
            "${BMMO_PLAYER_SRC_DIR}/GameConfig.cpp"
            "${BMMO_PLAYER_SRC_DIR}/IniFile.cpp"
            "${BMMO_PLAYER_SRC_DIR}/Logger.cpp"
            "${BMMO_PLAYER_SRC_DIR}/Utils.cpp")
    target_include_directories(BallanceMMOSim PUBLIC ${CMAKE_CURRENT_LIST_DIR}
            "${CMAKE_CURRENT_LIST_DIR}/../BallanceMMOCommon/include"
            "${CMAKE_CURRENT_LIST_DIR}/../BallanceMMOCommon/include/config"
            "${BMMO_PLAYER_SRC_DIR}" "${BMMO_PLAYER_GENERATED_DIR}")
    target_link_libraries(BallanceMMOSim PUBLIC ${BMMO_HEADLESS_TARGET} bmmo_zstd)
    # The block kernels (--kernels): reCK2's src/blocks, exported into reck2/ by build_engine.py, over the building
    # blocks' sources of this tree.
    include(${CMAKE_CURRENT_LIST_DIR}/../reck2/src/blocks/CMakeLists.txt)
    reck2_add_block_kernels(${CMAKE_CURRENT_LIST_DIR}/../submodule/Ballanced/Source/BuildingBlocks
            ${CMAKE_CURRENT_LIST_DIR}/../reck2/src/blocks/sources.txt IN_TABLE)
    target_link_libraries(BallanceMMOSim PUBLIC reck2_block_kernels)
    # The bridge (physics_state.cpp, and the savestate's three translation
    # units physics_savestate_*.cpp) reads IVP classes whose layout the macro
    # changes - engine change #5 adds the per-unit movement-check countdown to
    # IVP_Simulation_Unit - so it is compiled under the same macro as the IVP
    # libraries it links (cmake/PortableMath.cmake); the client plugin's copy
    # is, by being part of the physics_RT target.
    if (BMMO_PHYSICS_PORTABLE_MATH)
        target_compile_definitions(BallanceMMOSim PRIVATE IVP_PORTABLE_BMMO)
    endif ()
    target_compile_features(BallanceMMOSim PUBLIC cxx_std_20)
    # What the Player's newer sources need besides: two files, and the interface manager by its folder.
    target_sources(BallanceMMOSim PRIVATE "${BMMO_PLAYER_SRC_DIR}/CmdlineParser.cpp" "${BMMO_PLAYER_SRC_DIR}/PlayerOptions.cpp")
    target_include_directories(BallanceMMOSim PRIVATE "${BMMO_PLAYER_SRC_DIR}/../../BuildingBlocks")
    # The world's resync state (step A3) uses the session core's rules and
    # host support, whose message headers carry GameNetworkingSockets'
    # typedefs: headers only, the library links no transport.
    target_include_directories(BallanceMMOSim PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../submodule/GameNetworkingSockets/include)
    # The same build id the client's physics_RT plugin reports, so the server
    # can tell a client running another engine revision from its own.
    include(${CMAKE_CURRENT_LIST_DIR}/../cmake/BuildId.cmake)
    bmmo_add_build_id(BallanceMMOSim)
    # Lean code for the scripts (--lean): reCK2's own compiler and executor, exported into reck2/ by build_engine.py.
    add_subdirectory(${CMAKE_CURRENT_LIST_DIR}/../reck2/hosts/lean reck2_lean)
    target_link_libraries(reck2_lean_ck PUBLIC CK2Static)
    target_link_libraries(BallanceMMOSim PUBLIC reck2_lean_ck)
    # Ballance TAS Studio savestates (common patch 0009): the CK half reads the render engine's entities and the
    # TT_Toolbox time manager. The game's rand() and srand() calls are renamed to the host's generator, whose state a
    # savestate carries (sim/studio_rand.h, forced into the engine and building-block libraries; the generator is the
    # UCRT's, so the stream is unchanged). The libraries are made in other directories, hence the TARGET checks.
    target_include_directories(BallanceMMOSim PRIVATE
            "${CMAKE_CURRENT_LIST_DIR}/sim"
            "${CMAKE_CURRENT_LIST_DIR}/../submodule/Ballanced/Source/RenderEngine/include"
            "${CMAKE_CURRENT_LIST_DIR}/../submodule/Ballanced/Source/BuildingBlocks/TT_Toolbox_RT"
            "${CMAKE_CURRENT_LIST_DIR}/../submodule/Ballanced/Source/BuildingBlocks/TT_ParticleSystems_RT"
            "${CMAKE_CURRENT_LIST_DIR}/../submodule/Ballanced/Source/BuildingBlocks")
    foreach (_bts_target IN ITEMS CK2Static ParameterOperationsStatic 3DTransStatic BuildingBlocksAddons1Static
            CamerasStatic CharactersStatic CollisionStatic ControllersStatic GridsStatic InterfaceStatic LightsStatic
            LogicsStatic MaterialsStatic MeshModifiersStatic NarrativesStatic SoundsStatic VisualsStatic
            WorldEnvironmentStatic physics_RTStatic TT_DatabaseManager_RTStatic TT_Gravity_RTStatic
            TT_InterfaceManager_RTStatic TT_ParticleSystems_RTStatic TT_Toolbox_RTStatic)
        if (NOT TARGET ${_bts_target})
            message(FATAL_ERROR "Ballance TAS Studio: no target ${_bts_target} for the rand redirect")
        endif ()
        if (MSVC)
            target_compile_options(${_bts_target} PRIVATE "/FI${CMAKE_CURRENT_LIST_DIR}/sim/studio_rand.h")
        else ()
            target_compile_options(${_bts_target} PRIVATE "SHELL:-include ${CMAKE_CURRENT_LIST_DIR}/sim/studio_rand.h")
        endif ()
    endforeach ()
    if (WIN32)
        target_compile_definitions(BallanceMMOSim PUBLIC WIN32_LEAN_AND_MEAN NOMINMAX)
    endif ()
    # The rasterizer stub answers a reference made by the static render
    # engine; it must be an object of the executable itself (an archive
    # member would be skipped by GNU ld, which scans libraries in order).
    add_executable(BallanceMMOSimTool sim/sim_tool.cpp sim/rasterizer_stub.cpp sim/crash_report.cpp)
    target_link_libraries(BallanceMMOSimTool PRIVATE BallanceMMOSim)
    # The savestate check drives the rollback engine (session/rollback.hpp),
    # whose message types carry GameNetworkingSockets' typedefs: headers only,
    # the tool links no transport.
    target_include_directories(BallanceMMOSimTool PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../submodule/GameNetworkingSockets/include)
    if (MSVC)
        # The one translation unit holds every mode of the tool: past MSVC's
        # default section limit since step RO1 (C1128).
        target_compile_options(BallanceMMOSimTool PRIVATE /bigobj)
    endif ()
    if (WIN32)
        target_link_libraries(BallanceMMOSimTool PRIVATE dbghelp)
    elseif (ANDROID)
        # SDL's Android file layer uses the asset manager and the log API.
        target_link_libraries(BallanceMMOSimTool PRIVATE android log)
    endif ()
    if (NOT BMMO_BUILD_SIM_ONLY)
        # Headless physics-session client (design 8.6 item 3): headless engine
        # + GNS client that plays a session from a recorded keyboard.
        add_executable(BallanceMMOSessionClient sim/session_client.cpp sim/rasterizer_stub.cpp sim/crash_report.cpp
                ${BMMO_COMMON_SRC} ${BMMO_SESSION_CORE_SRC} ${YA_GETOPT_SRC})
        target_link_libraries(BallanceMMOSessionClient PRIVATE BallanceMMOSim ${BMMO_GNS_LIB} replxx)
        target_compile_definitions(BallanceMMOSessionClient PRIVATE BMMO_INCLUDE_INTERNAL)
        if (MSVC)
            # Past MSVC's default section limit since step Q7 (C1128: the
            # proximity union's copy step in game/proximity_union.hpp).
            target_compile_options(BallanceMMOSessionClient PRIVATE /bigobj)
        endif ()
        if (ANDROID)
            target_link_libraries(BallanceMMOSessionClient PRIVATE android log)   # SDL, as the sim tool
        endif ()
        if (WIN32)
            target_link_libraries(BallanceMMOSessionClient PRIVATE dbghelp)
            target_compile_definitions(BallanceMMOSessionClient PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
        endif ()
    endif ()
    if (NOT BMMO_BUILD_SIM_ONLY)
        target_sources(BallanceMMOServer PRIVATE sim/rasterizer_stub.cpp sim/crash_report.cpp)
        target_link_libraries(BallanceMMOServer BallanceMMOSim)
        if (ANDROID)
            target_link_libraries(BallanceMMOServer android log)
        endif ()
        if (WIN32)
            target_link_libraries(BallanceMMOServer dbghelp)
        endif ()
        if (MSVC)
            # Symbols for the crash reporter's backtraces (Release builds).
            target_compile_options(BallanceMMOServer PRIVATE /Zi)
            target_compile_options(BallanceMMOSim PRIVATE /Zi)
            target_link_options(BallanceMMOServer PRIVATE /DEBUG)
            target_link_options(BallanceMMOSimTool PRIVATE /DEBUG)
        endif ()
        target_compile_definitions(BallanceMMOServer PRIVATE BMMO_BUILD_SIM=1)
    endif ()
endif ()

if (NOT BMMO_BUILD_SIM_ONLY)
target_compile_definitions(BallanceMMOServer PRIVATE BMMO_INCLUDE_INTERNAL)
# Test-only command-line flags of the server (step M0: --hold-member-ms, world-
# agreement design 7.3 J3).  Off in a release build; the agent and test builds
# turn it on.
option(BMMO_SERVER_TEST_FLAGS "Build the server's test-only command-line flags" OFF)
if (BMMO_SERVER_TEST_FLAGS)
    target_compile_definitions(BallanceMMOServer PRIVATE BMMO_SERVER_TEST_FLAGS=1)
endif()
target_compile_definitions(BallanceMMOMockClient PRIVATE BMMO_INCLUDE_INTERNAL)
target_compile_definitions(BallanceMMORecordParser PRIVATE BMMO_INCLUDE_INTERNAL)

get_target_property(_inc yaml-cpp INTERFACE_INCLUDE_DIRECTORIES)
target_include_directories(yaml-cpp SYSTEM INTERFACE ${_inc}) # suppress warnings
set_target_properties(yaml-cpp replxx PROPERTIES LIBRARY_OUTPUT_DIRECTORY ${BMMO_LIB_DIR})
if (NOT BMMO_WITHOUT_GNS)
    set_target_properties(GameNetworkingSockets PROPERTIES LIBRARY_OUTPUT_DIRECTORY ${BMMO_LIB_DIR})
endif ()
# set_target_properties(yaml-cpp PROPERTIES VERSION "" SOVERSION "")

if (MSVC)
    set(compile_options /Wall)
else()
    set(compile_options -Wall -Wextra -Wno-unknown-pragmas)
    if (CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 10)
        list(APPEND compile_options -fconcepts)
    endif()
endif()

target_compile_options(BallanceMMOServer PRIVATE ${compile_options})
target_compile_options(BallanceMMOMockClient PRIVATE ${compile_options})
target_compile_options(BallanceMMORecordParser PRIVATE ${compile_options})
if (WIN32)
    # Prevent Windows.h from adding unnecessary includes, and defining min/max as macros 
    target_compile_definitions(BallanceMMOServer PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_definitions(BallanceMMOMockClient PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    target_compile_definitions(BallanceMMORecordParser PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    set_target_properties(GameNetworkingSockets yaml-cpp replxx PROPERTIES
                            RUNTIME_OUTPUT_DIRECTORY ${BMMO_RUNTIME_DIR})
endif() 

# os specific scripts
if (CMAKE_SYSTEM_NAME MATCHES "Windows")
    configure_file(${CMAKE_CURRENT_SOURCE_DIR}/powershell_wrapper.bat ${CMAKE_CURRENT_BINARY_DIR}/${CMAKE_BUILD_TYPE}/start_ballancemmo_loop.bat COPYONLY)
    configure_file(${CMAKE_CURRENT_SOURCE_DIR}/start_ballancemmo_loop.ps1 ${CMAKE_CURRENT_BINARY_DIR}/${CMAKE_BUILD_TYPE}/bmmo_loop.ps1 COPYONLY)
    # configure_file(${CMAKE_CURRENT_SOURCE_DIR}/postbuild.bat ${CMAKE_CURRENT_BINARY_DIR}/postbuild.bat COPYONLY)
else()
    configure_file(${CMAKE_CURRENT_SOURCE_DIR}/start_ballancemmo_loop.sh ${BMMO_RUNTIME_DIR}/start_ballancemmo_loop.sh COPYONLY)
    install(TARGETS BallanceMMOServer BallanceMMOMockClient BallanceMMORecordParser DESTINATION bin)
    if (BMMO_BUILD_SIM)
        install(TARGETS BallanceMMOSimTool BallanceMMOSessionClient DESTINATION bin)
    endif ()
    install(TARGETS yaml-cpp DESTINATION lib)
    if (NOT BMMO_WITHOUT_GNS)
        install(TARGETS GameNetworkingSockets DESTINATION lib)
    endif ()
endif()

option(BUILD_SERVER_TESTS "Build BallanceMMO server unit tests" OFF)

if (BUILD_SERVER_TESTS)
    FetchContent_Declare(
        googletest
        GIT_REPOSITORY https://github.com/google/googletest
        GIT_TAG v1.14.0
    )
    # match the /MD runtime used by the rest of the build
    set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)
    enable_testing()
    add_executable(BallanceMMOMessageTests tests/message_layer_tests.cpp tests/room_manager_test.cpp tests/session_messages_test.cpp tests/session_logic_test.cpp tests/session_lifecycle_test.cpp tests/rollback_engine_test.cpp tests/rollback_binding_test.cpp tests/input_relay_test.cpp tests/spawn_impulse_test.cpp tests/session_journal_test.cpp tests/correction_thresholds_test.cpp tests/sector_pacer_test.cpp tests/sector_union_test.cpp tests/placement_plan_test.cpp tests/world_hash_test.cpp tests/written_cells_memo_test.cpp tests/script_record_reuse_test.cpp tests/lateness_test.cpp tests/patience_test.cpp tests/lead_test.cpp tests/session_client_core_test.cpp tests/trafo_input_test.cpp tests/proximity_rules_test.cpp tests/collectible_rules_test.cpp tests/net_transport_test.cpp
            ${BMMO_SESSION_CORE_SRC})
    target_sources(BallanceMMOMessageTests PRIVATE tests/script_slots_test.cpp tests/stall_policy_test.cpp)
    target_link_libraries(BallanceMMOMessageTests PRIVATE GTest::gtest_main ${BMMO_GNS_LIB} bmmo_zstd)
    if (WIN32)
        target_compile_definitions(BallanceMMOMessageTests PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
    endif()
    if (MSVC)
        # session_client_core_test.cpp is past MSVC's default section limit
        # since step M1's tests (C1128), as SimTool's unit was at RO1.
        target_compile_options(BallanceMMOMessageTests PRIVATE /bigobj)
    endif ()
    include(GoogleTest)
    gtest_discover_tests(BallanceMMOMessageTests DISCOVERY_MODE PRE_TEST)
endif()

option(BUILD_SERVER_APPIMAGE "Build BallanceMMO Server AppImage" OFF)

if (BUILD_SERVER_APPIMAGE)
    add_executable(BallanceMMOLaunchSelector appimage/launch_selector.cpp)
    install(TARGETS BallanceMMOLaunchSelector DESTINATION bin)
endif()

endif ()  # NOT BMMO_BUILD_SIM_ONLY (tail)
