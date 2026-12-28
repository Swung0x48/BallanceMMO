# Static, headless build of the Ballanced engine for the BallanceMMO server.
#
# The engine sources stay byte-for-byte the pinned submodule; this file only
# selects static targets and generates the static plugin registry the same way
# BallancePlayer does (Source/Player/cmake/PlayerStaticModules.cmake).  Input,
# sound and rasterizer modules are replaced by BallanceMMO null managers and
# the engine's built-in NULL rasterizer, so no window, audio device or GPU is
# ever touched.

option(BMMO_X87_KERNELS "The building blocks' x87 arithmetic in double and float, proved call by call; OFF: the software model only" ON)

function(bmmo_add_ballanced_headless BALLANCED_ROOT OUT_TARGET)
    if (TARGET BallanceMMO::BallancedHeadless)
        set(${OUT_TARGET} BallanceMMO::BallancedHeadless PARENT_SCOPE)
        return()
    endif ()

    cmake_path(ABSOLUTE_PATH BALLANCED_ROOT NORMALIZE)
    set(_src "${BALLANCED_ROOT}/Source")
    foreach (_required IN ITEMS
            "${_src}/CK2/CMakeLists.txt"
            "${_src}/BuildingBlocks/physics_RT/CMakeLists.txt"
            "${_src}/Player/cmake/PlayerStaticModules.cmake")
        if (NOT EXISTS "${_required}")
            message(FATAL_ERROR "Ballanced submodule is incomplete: missing ${_required}")
        endif ()
    endforeach ()

    # VxMath uses SDL3 for portable primitives.  Build it statically with every
    # device subsystem disabled; the server never opens a window or audio device.
    if (NOT TARGET SDL3::SDL3)
        include(FetchContent)
        set(SDL_SHARED OFF CACHE BOOL "" FORCE)
        set(SDL_STATIC ON CACHE BOOL "" FORCE)
        set(SDL_TESTS OFF CACHE BOOL "" FORCE)
        set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
        set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
        # Headless: no window system needed (SDL otherwise refuses to
        # configure on a Unix box without X11/Wayland development files).
        set(SDL_UNIX_CONSOLE_BUILD ON CACHE BOOL "" FORCE)
        set(SDL_VIDEO OFF CACHE BOOL "" FORCE)
        set(SDL_AUDIO OFF CACHE BOOL "" FORCE)
        set(SDL_RENDER OFF CACHE BOOL "" FORCE)
        set(SDL_GPU OFF CACHE BOOL "" FORCE)
        foreach (_subsystem IN ITEMS AUDIO VIDEO GPU RENDER CAMERA JOYSTICK HAPTIC SENSOR DIALOG)
            set("SDL_${_subsystem}" OFF CACHE BOOL "" FORCE)
        endforeach ()
        FetchContent_Declare(
            bmmo_sdl3
            GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
            GIT_TAG 96292a5b464258a2b926e0a3d72f8b98c2a81aa6)
        FetchContent_MakeAvailable(bmmo_sdl3)
    endif ()

    # VxMath links the literal library name "pthread"; bionic has no such
    # library (threads live in libc).  An empty target of that name makes the
    # reference resolve to nothing on Android without touching the engine.
    if (ANDROID AND NOT TARGET pthread)
        add_library(pthread INTERFACE)
    endif ()

    set(VXMATH_BUILD_SHARED OFF CACHE BOOL "" FORCE)
    set(VXMATH_BUILD_STATIC ON CACHE BOOL "" FORCE)
    set(VXMATH_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(VXMATH_BUILD_PERF OFF CACHE BOOL "" FORCE)
    set(VXMATH_INSTALL OFF CACHE BOOL "" FORCE)
    # An x87 build of the physics (PhysicsX87.cmake, SOFT unless set) keeps the x87 control, for VxMath too: x87/x87_context.cpp.
    if (NOT BMMO_PHYSICS_X87 STREQUAL "OFF")
        set(VXMATH_HOST_FPU_CONTROL_WORD ON CACHE BOOL "" FORCE)
    endif ()
    add_subdirectory("${_src}/VxMath" "${CMAKE_BINARY_DIR}/Ballanced/VxMath")

    set(CK2_BUILD_SHARED OFF CACHE BOOL "" FORCE)
    set(CK2_BUILD_STATIC ON CACHE BOOL "" FORCE)
    set(CK2_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(CK2_INSTALL OFF CACHE BOOL "" FORCE)
    add_subdirectory("${_src}/CK2" "${CMAKE_BINARY_DIR}/Ballanced/CK2")

    # CK2_3D registers the render classes needed to deserialize CMO/NMO files
    # and falls back to its NULL rasterizer when no rasterizer plugin exists.
    set(CKRE_BUILD_SHARED OFF CACHE BOOL "" FORCE)
    set(CKRE_BUILD_STATIC ON CACHE BOOL "" FORCE)
    set(CKRE_BUILD_GL_RASTERIZER OFF CACHE BOOL "" FORCE)
    set(CKRE_BUILD_SDL_GPU_RASTERIZER OFF CACHE BOOL "" FORCE)
    set(CKRE_BUILD_WEBGPU_RASTERIZER OFF CACHE BOOL "" FORCE)
    set(CKRE_GENERATE_SHADERS OFF CACHE BOOL "" FORCE)
    set(CKRE_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(CKRE_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(CKRE_INSTALL OFF CACHE BOOL "" FORCE)
    # RenderEngine's deps/CMakeLists.txt adds bgfx unconditionally ("if (NOT
    # TARGET bgfx)"), even with the rasterizer off and the shader headers
    # checked in.  Nothing in this configuration links bgfx, bimg or bx
    # (CKRasterizerLib pulls in CK2 and VxMath only), so claiming the name up
    # front skips a large third-party compile and, on Linux, the X11 and
    # OpenGL development packages bgfx's CMake insists on.  Same trick as the
    # pthread placeholder above.  Only valid while the rasterizer, the shader
    # compiler, the examples and the tests are all off: those do link bgfx.
    if (NOT TARGET bgfx)
        add_library(bgfx INTERFACE)
    endif ()
    add_subdirectory("${_src}/RenderEngine" "${CMAKE_BINARY_DIR}/Ballanced/RenderEngine")

    set(CKPARAMOP_BUILD_SHARED OFF CACHE BOOL "" FORCE)
    set(CKPARAMOP_BUILD_STATIC ON CACHE BOOL "" FORCE)
    set(CKPARAMOP_INSTALL OFF CACHE BOOL "" FORCE)
    add_subdirectory("${_src}/Managers/ParameterOperations"
                     "${CMAKE_BINARY_DIR}/Ballanced/ParameterOperations")

    set(CKPLUGINS_BUILD_SHARED OFF CACHE BOOL "" FORCE)
    set(CKPLUGINS_BUILD_STATIC ON CACHE BOOL "" FORCE)
    set(CKPLUGINS_BUILD_AVIREADER OFF CACHE BOOL "" FORCE)
    set(CKPLUGINS_BUILD_IMAGEREADER OFF CACHE BOOL "" FORCE)
    set(CKPLUGINS_BUILD_WAVREADER ON CACHE BOOL "" FORCE)
    set(CKPLUGINS_BUILD_VIRTOOLSLOADER ON CACHE BOOL "" FORCE)
    set(CKPLUGINS_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(CKPLUGINS_INSTALL OFF CACHE BOOL "" FORCE)
    add_subdirectory("${_src}/Plugins" "${CMAKE_BINARY_DIR}/Ballanced/Plugins")

    set(CKBB_BUILD_ALL_MODULES OFF CACHE BOOL "" FORCE)
    set(CKBB_BUILD_SHARED OFF CACHE BOOL "" FORCE)
    set(CKBB_BUILD_STATIC ON CACHE BOOL "" FORCE)
    set(CKBB_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(CKBB_INSTALL OFF CACHE BOOL "" FORCE)
    set(_bb_modules
            3DTrans BuildingBlocksAddons1 Cameras Characters Collision Controllers
            Grids Interface Lights Logics Materials-Textures MeshModifiers Narratives
            Sounds Visuals WorldEnvironment physics_RT TT_DatabaseManager_RT
            TT_Gravity_RT TT_InterfaceManager_RT TT_ParticleSystems_RT TT_Toolbox_RT)
    foreach (_module IN LISTS _bb_modules)
        set("CKBB_BUILD_${_module}" ON CACHE BOOL "" FORCE)
    endforeach ()
    set(CKBB_BUILD_MidiManager OFF CACHE BOOL "" FORCE)
    include("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/PhysicsX87.cmake")
    # One libx87 for the physics engine and VxMath.
    if (NOT TARGET libx87::x87)
        add_subdirectory("${_src}/VxMath/deps/libx87" "${CMAKE_CURRENT_BINARY_DIR}/libx87" EXCLUDE_FROM_ALL)
    endif ()
    add_subdirectory("${_src}/BuildingBlocks" "${CMAKE_BINARY_DIR}/Ballanced/BuildingBlocks")

    # physics_RT constructs IVP objects whose layouts depend on the platform
    # macros IVP compiles with privately; mirror them at this boundary.
    include("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/PhysicsFloatingPoint.cmake")
    bmmo_apply_physics_fp_flags_to_all(physics_RTStatic)
    bmmo_apply_deterministic_sort(ivp_compact_builder "${_src}/VxMath/include")
    include("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/PortableMath.cmake")
    bmmo_apply_portable_math_to_all(physics_RTStatic)
    bmmo_link_portable_math(physics_RTStatic PUBLIC)
    # x87 builds (BMMO_PHYSICS_X87 SOFT or HARD): the game-side routines the 2002 VxMath.dll, CK2_3D.dll,
    # TT_Toolbox_RT.dll and TT_Gravity_RT.dll compute in x87 code run on the x87 model too (VX_X87_GAME, headless engine only; the
    # Player.exe client keeps the 2002 DLLs).  The libraries are built in other directories, hence CMP0079.
    cmake_policy(SET CMP0079 NEW)
    if (TARGET ivp_x87_arithmetic AND TARGET VxMathStatic)
        add_library(vx_x87_context STATIC "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/x87/x87_context.cpp")
        target_include_directories(vx_x87_context PRIVATE "${_src}/VxMath/include")
        target_compile_definitions(vx_x87_context PRIVATE VX_LIB)
        target_link_libraries(vx_x87_context PRIVATE ivp_x87_arithmetic libx87::x87)
        target_link_libraries(VxMathStatic PRIVATE libx87::x87 vx_x87_context)
        target_compile_definitions(VxMathStatic PUBLIC VX_X87_GAME=1)
        target_link_libraries(CK2_3DStatic PRIVATE ivp_x87_arithmetic)
        target_link_libraries(TT_Toolbox_RTStatic PRIVATE ivp_x87_arithmetic)
        target_link_libraries(TT_Gravity_RTStatic PRIVATE ivp_x87_arithmetic)
        # The x87 arithmetic of TT Set Dynamic Position and TT Extra. A library of its own: its proofs hold only for plain
        # IEEE arithmetic, so its options stand behind, and override, whatever the rest of the build uses.
        add_library(bmmo_x87_kernels STATIC "${_src}/BuildingBlocks/X87Kernels/x87_kernels.cpp")
        target_compile_features(bmmo_x87_kernels PRIVATE cxx_std_17)
        if (MSVC)
            target_compile_options(bmmo_x87_kernels PRIVATE /fp:precise)
        else ()
            target_compile_options(bmmo_x87_kernels PRIVATE "SHELL:-fno-fast-math -ffp-contract=off")   # SHELL: last, even if given before
        endif ()
        target_link_libraries(bmmo_x87_kernels PRIVATE VxMathStatic ivp_x87_arithmetic)
        if (BMMO_X87_KERNELS)
            target_compile_definitions(bmmo_x87_kernels PRIVATE X87_KERNELS=1)
        endif ()
        target_link_libraries(TT_Toolbox_RTStatic PRIVATE bmmo_x87_kernels)
        target_link_libraries(TT_Gravity_RTStatic PRIVATE bmmo_x87_kernels)
        message(STATUS "Building blocks' x87 kernels: ${BMMO_X87_KERNELS}")
    endif ()
    if (WIN32 AND TARGET physics_RTStatic)
        target_compile_definitions(physics_RTStatic PRIVATE WIN32 _WINDOWS)
    endif ()

    # Generate the static plugin registry from the Player's declarative list,
    # excluding the device-bound modules BallanceMMO replaces.
    include("${_src}/Player/cmake/PlayerStaticModules.cmake")
    set(_skip_modules SdlInputManager SdlSoundManager AVIReader ImageReader
                      MidiManager CKBgfxRasterizer)
    set(_declarations "")
    set(_entries "")
    set(_link_targets)
    foreach (_module IN LISTS PLAYER_STATIC_MODULES)
        if (_module IN_LIST _skip_modules)
            continue()
        endif ()
        set(_prefix "PLAYER_STATIC_MODULE_${_module}")
        if (${_prefix}_LINK_ONLY)
            continue()
        endif ()
        set(_static_target "${${_prefix}_STATIC_TARGET}")
        if (NOT TARGET "${_static_target}")
            message(FATAL_ERROR "Ballanced static target is missing: ${_static_target} (${_module})")
        endif ()
        list(APPEND _link_targets "${_static_target}")
        set(_info_count "${${_prefix}_GET_INFO_COUNT}")
        set(_info "${${_prefix}_GET_INFO}")
        set(_reader "${${_prefix}_GET_READER}")
        set(_register "${${_prefix}_REGISTER_DECLARATIONS}")
        if (_info_count)
            string(APPEND _declarations "extern int ${_info_count}();\n")
        endif ()
        string(APPEND _declarations "extern CKPluginInfo *${_info}(int);\n")
        if (_reader)
            string(APPEND _declarations "extern CKDataReader *${_reader}(int);\n")
        endif ()
        if (_register)
            string(APPEND _declarations "extern void ${_register}(XObjectDeclarationArray *);\n")
        endif ()
        foreach (_field IN ITEMS _info_count _info _reader _register)
            if (NOT ${_field})
                set(${_field}_value "nullptr")
            else ()
                set(${_field}_value "${${_field}}")
            endif ()
        endforeach ()
        string(APPEND _entries
            "    {\"${${_prefix}_DISPLAY_NAME}\", ${_info_count_value}, ${_info_value}, ${_reader_value}, ${_register_value}},\n")
    endforeach ()
    set(BMMO_HEADLESS_PLUGIN_DECLARATIONS "${_declarations}")
    set(BMMO_HEADLESS_PLUGIN_ENTRIES "${_entries}")
    set(_generated_dir "${CMAKE_BINARY_DIR}/Ballanced/generated")
    configure_file("${CMAKE_CURRENT_FUNCTION_LIST_DIR}/headless_plugin_registry.h.in"
                   "${_generated_dir}/bmmo_headless_plugin_registry.h" @ONLY)

    file(GLOB _ivp_include_dirs LIST_DIRECTORIES true
         "${_src}/BuildingBlocks/physics_RT/ivp/*")
    list(FILTER _ivp_include_dirs EXCLUDE REGEX "\.(cxx|hxx|txt|md)$")

    add_library(BallanceMMO_BallancedHeadless INTERFACE)
    add_library(BallanceMMO::BallancedHeadless ALIAS BallanceMMO_BallancedHeadless)
    target_include_directories(BallanceMMO_BallancedHeadless INTERFACE
        "${_generated_dir}"
        "${_src}/BuildingBlocks/physics_RT"
        "${_src}/BuildingBlocks/TT_InterfaceManager_RT"
        ${_ivp_include_dirs})
    target_link_libraries(BallanceMMO_BallancedHeadless INTERFACE
        ${_link_targets}
        CK2_3DStatic
        CK2Static
        VxMathStatic
        libx87::x87 # ivu_x87.hxx includes its header
        SDL3::SDL3-static)
    set(${OUT_TARGET} BallanceMMO::BallancedHeadless PARENT_SCOPE)
endfunction()
