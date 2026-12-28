cmake_minimum_required(VERSION 3.20)

# ============================================================================
# The Punisher (Xbox, USA, TitleID 54510018) - static recompilation
#
# Hosts: macOS arm64 (Metal), Android arm64 (Vulkan) and Windows x64 (Vulkan).
# The x86 code of default.xbe is lifted to C by xboxrecomp; this project boots it.
#
# No OpenGL anywhere: the toolkit's D3D8 HLE layer (d3d8_gl.c, OpenGL +
# libepoxy) is switched off. The Punisher links D3D8LTCG statically, so it
# never calls that layer anyway -- it writes NV2A pushbuffers, which the
# toolkit's executor decodes and hands to our render back end.
# ============================================================================

project(punisher_recomp C)
if(WIN32)
    enable_language(RC)     # assets/punisher.rc: the .exe's icon
endif()
if(APPLE)
    enable_language(OBJC)   # the Metal backend and the Mac window
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

add_compile_definitions(WIN32_LEAN_AND_MEAN NOMINMAX)

set(XBOXRECOMP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/xboxrecomp" CACHE PATH
    "Path to the xboxrecomp toolkit root directory")

# OpenGL-backed D3D8 layer off (see the banner).
set(XBOXRECOMP_BUILD_D3D8 OFF CACHE BOOL "D3D8 HLE layer (OpenGL on POSIX)" FORCE)
if(WIN32)
    # The toolkit refuses D3D8=OFF on Windows unless the consumer supplies an
    # xbox_d3d8 target. The Punisher links D3D8LTCG statically and renders
    # through NV2A/Vulkan, so nothing here calls the D3D8 HLE: an empty
    # interface target keeps the toolkit's other libraries building.
    add_library(xbox_d3d8 INTERFACE)
endif()

# xbox_kernel links OpenSSL::Crypto PUBLIC from inside its own directory;
# find it here so the imported target is visible to this executable too.
if(NOT WIN32 AND NOT ANDROID)
    if(APPLE AND NOT OPENSSL_ROOT_DIR)
        set(OPENSSL_ROOT_DIR /opt/homebrew/opt/openssl@3)
    endif()
    find_package(OpenSSL REQUIRED)
endif()

# Android: SDL2 (and glslang, below) come prebuilt from
# scripts/android/fetch-deps.sh; point the toolkit's find_package(SDL2) there.
if(ANDROID)
    set(PUNISHER_ANDROID_DEPS "$ENV{HOME}/.cache/punisher-android-deps" CACHE PATH
        "Where scripts/android/fetch-deps.sh installed SDL2 and glslang")
    set(SDL2_DIR "${PUNISHER_ANDROID_DEPS}/SDL2/lib/cmake/SDL2" CACHE PATH "" FORCE)
    # The guest registers in one thread-local block (src/kernel/recomp_regs.h
    # in the toolkit): in a shared library each thread-local variable is a
    # call into the dynamic linker, and libmain.so made ~99,000 of them.
    # For the toolkit and the game alike, so set before add_subdirectory.
    add_compile_definitions(RECOMP_REGS_BLOCK=1)
endif()

add_subdirectory(${XBOXRECOMP_DIR} ${CMAKE_BINARY_DIR}/xboxrecomp)

file(GLOB RECOMP_GEN_SOURCES CONFIGURE_DEPENDS "src/recomp/gen/*.c")

# On Android the game is libmain.so, which SDL's Java activity loads and
# enters through SDL_main (SDL_main.h renames main() to it).
if(ANDROID)
    add_library(${PROJECT_NAME} SHARED
        src/main.c
        src/host_quit.c
        src/recomp_manual.c
        ${RECOMP_GEN_SOURCES}
    )
    set_target_properties(${PROJECT_NAME} PROPERTIES OUTPUT_NAME main)
else()
    add_executable(${PROJECT_NAME}
        src/main.c
        src/host_quit.c
        src/recomp_manual.c
        ${RECOMP_GEN_SOURCES}
    )
endif()

target_link_libraries(${PROJECT_NAME} PRIVATE xboxrecomp)

target_include_directories(${PROJECT_NAME} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/src/recomp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/recomp/gen
    ${XBOXRECOMP_DIR}/include
    ${XBOXRECOMP_DIR}/src
    ${XBOXRECOMP_DIR}/src/kernel
    ${XBOXRECOMP_DIR}/src/video
)

# The generated chunks are huge and machine-written: keep their warnings out
# of the way, and keep frame pointers so a crash report can walk the stack.
set(RECOMP_GEN_OPTIONS "-w;-fno-omit-frame-pointer")
if(ANDROID)
    # RECOMP_REGS_BLOCK: the generated recomp_types.h declares a variable for
    # each register. A copy without those lines, including recomp_regs.h
    # instead, is force-included first; the generated header the files then
    # include themselves is skipped by its own include guard. (After
    # JetSetRadioFuture-Unleashed's port/CMakeLists.txt, MIT.)
    set(_gen_dir "${CMAKE_CURRENT_SOURCE_DIR}/src/recomp/gen")
    file(READ "${_gen_dir}/recomp_types.h" _types)
    string(REGEX REPLACE "\nextern RECOMP_TLS [A-Za-z0-9_]+ g_[a-z0-9_]+(\\[8\\])?(, g_[a-z0-9_]+)*;[^\n]*"
           "\n/* (recomp_regs.h) */" _types "${_types}")
    string(REPLACE "#define RECOMP_TYPES_H\n"
           "#define RECOMP_TYPES_H\n#include \"${XBOXRECOMP_DIR}/src/kernel/recomp_regs.h\"\n"
           _types "${_types}")
    string(FIND "${_types}" "\nextern RECOMP_TLS" _left)
    string(FIND "${_types}" "src/kernel/recomp_regs.h" _there)
    if(NOT _left EQUAL -1 OR _there EQUAL -1)
        message(FATAL_ERROR "recomp_types.h is not laid out as RECOMP_REGS_BLOCK expects "
                            "(a register it does not know, or no RECOMP_TYPES_H guard)")
    endif()
    set(_regs_types "${CMAKE_CURRENT_BINARY_DIR}/gen_regs/recomp_types.h")
    file(WRITE "${_regs_types}.new" "${_types}")
    execute_process(COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    "${_regs_types}.new" "${_regs_types}")
    file(REMOVE "${_regs_types}.new")
    unset(_types)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${_gen_dir}/recomp_types.h")
    list(APPEND RECOMP_GEN_OPTIONS "-DRECOMP_GENERATED_CODE=" "-include" "${_regs_types}")
    # The NDK turns on -fstack-protector-strong for everything: a canary
    # stored and checked in every lifted function with a local array (about
    # 2,200 of them). The lifted code keeps the guest's stack in guest
    # memory, not in host locals, so there is nothing for it to guard; it
    # is only work on every call, and on a tablet work is heat. (As
    # RE4Wii-Android does for its lifted code.)
    list(APPEND RECOMP_GEN_OPTIONS "-fno-stack-protector")
    # The hand-written overrides include recomp_types.h too.
    set_source_files_properties(src/recomp_manual.c PROPERTIES
        COMPILE_OPTIONS "-include;${_regs_types}")
endif()
set_source_files_properties(${RECOMP_GEN_SOURCES} PROPERTIES
    COMPILE_OPTIONS "${RECOMP_GEN_OPTIONS}")
target_compile_options(${PROJECT_NAME} PRIVATE -fno-omit-frame-pointer)
if(NOT ANDROID AND NOT WIN32)
    target_link_options(${PROJECT_NAME} PRIVATE -rdynamic)
endif()

# ── Renderer: NV2A front-end + Metal (macOS) ────────────────────
#
# src/nv2a_gl is the NV2A front-end from JuMatt/JetSetRadioFuture-Unleashed
# (MIT, see src/nv2a_gl/LICENSE.jsrf): pushbuffer methods, surfaces, texture
# decode, vertex programs and register combiners translated to shaders, the
# program/texture caches. It is built with no OpenGL device at all
# (NV2A_GL_USE_NONE); the device below it is Metal on macOS and (later)
# Vulkan on Android.
if(APPLE)
    add_library(punisher_nv2a STATIC
        src/nv2a_gl/nv2a_vsh.c
        src/nv2a_gl/nv2a_vsh_interp.c
        src/nv2a_gl/nv2a_psh.c
        src/nv2a_gl/nv2a_uniforms.c
        src/nv2a_gl/nv2a_gl.c
        src/nv2a_gl/nv2a_shader_cache.c
        src/nv2a_gl/nv2a_smaa.c
        src/nv2a_metal/nv2a_metal.m
    )
    set_source_files_properties(src/nv2a_metal/nv2a_metal.m
                                PROPERTIES COMPILE_FLAGS "-fobjc-arc")
    target_include_directories(punisher_nv2a PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src/nv2a_gl
        ${XBOXRECOMP_DIR}/src/d3d
        ${XBOXRECOMP_DIR}/src/kernel
        ${XBOXRECOMP_DIR}/src)
    target_compile_definitions(punisher_nv2a PRIVATE NV2A_HAVE_METAL)
    target_compile_definitions(punisher_nv2a PUBLIC NV2A_GL_USE_NONE=1)
    target_link_libraries(punisher_nv2a PUBLIC xbox_kernel
        "-framework Metal" "-framework Foundation" "-framework QuartzCore")
    target_compile_options(punisher_nv2a PRIVATE -O2 -g -Wno-unused-parameter)
    target_link_libraries(${PROJECT_NAME} PRIVATE punisher_nv2a)
    # The window: SDL + a CAMetalLayer (no SDL renderer, no OpenGL).
    target_sources(${PROJECT_NAME} PRIVATE src/host_window_mac.m src/host_controllers.c src/host_mouse.c
        src/host_icon.c src/nv2a_glue.c)
    set_source_files_properties(src/host_window_mac.m PROPERTIES COMPILE_FLAGS "-fobjc-arc")
    target_include_directories(${PROJECT_NAME} PRIVATE ${XBOXRECOMP_DIR}/src/input)
    find_package(SDL2 REQUIRED)
    target_link_libraries(${PROJECT_NAME} PRIVATE SDL2::SDL2 "-framework AppKit")
endif()

# ── Android: Vulkan, SDL2 (window, input, audio) ────────────────
#
# The same front-end as on the Mac, over the Vulkan backend
# (src/nv2a_vulkan) when it is present. SDL2 and glslang come from
# scripts/android/fetch-deps.sh (PUNISHER_ANDROID_DEPS).
if(ANDROID)
    find_package(SDL2 REQUIRED)
    set(NV2A_SOURCES
        src/nv2a_gl/nv2a_vsh.c
        src/nv2a_gl/nv2a_vsh_interp.c
        src/nv2a_gl/nv2a_psh.c
        src/nv2a_gl/nv2a_uniforms.c
        src/nv2a_gl/nv2a_gl.c
        src/nv2a_gl/nv2a_shader_cache.c
        src/nv2a_gl/nv2a_smaa.c)
    file(GLOB NV2A_VULKAN_SOURCES CONFIGURE_DEPENDS
        "src/nv2a_vulkan/*.c" "src/nv2a_vulkan/*.cpp")
    add_library(punisher_nv2a STATIC ${NV2A_SOURCES} ${NV2A_VULKAN_SOURCES})
    target_include_directories(punisher_nv2a PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src/nv2a_gl
        ${XBOXRECOMP_DIR}/src/d3d
        ${XBOXRECOMP_DIR}/src/kernel
        ${XBOXRECOMP_DIR}/src)
    target_compile_definitions(punisher_nv2a PUBLIC NV2A_GL_USE_NONE=1)
    target_compile_options(punisher_nv2a PRIVATE -O2 -g -Wno-unused-parameter)
    target_link_libraries(punisher_nv2a PUBLIC xbox_kernel SDL2::SDL2)
    if(NV2A_VULKAN_SOURCES)
        # The backend compiles the front-end's GLSL to SPIR-V at run time.
        # glslang_DIR, not PATHS: the NDK toolchain re-roots PATHS into its
        # sysroot.
        set(glslang_DIR "${PUNISHER_ANDROID_DEPS}/glslang/lib/cmake/glslang"
            CACHE PATH "" FORCE)
        find_package(glslang CONFIG REQUIRED)
        target_compile_definitions(punisher_nv2a PRIVATE NV2A_HAVE_VULKAN)
        # glslang is C++: the shared C++ runtime the APK carries for SDL2.
        target_link_libraries(punisher_nv2a PUBLIC vulkan
            glslang::glslang glslang::SPIRV glslang::glslang-default-resource-limits
            c++_shared)
    endif()
    # Whole archive: the toolkit reaches the front-end only through weak
    # references (nv2a_gl_enabled, nv2a_gl_method, nv2a_gl_indices), which
    # do not pull members out of a static library -- without this the CPU
    # rasteriser ran and nothing reached the screen. (On the Mac, ld64
    # happens to load them through the Metal window's strong references.)
    target_link_libraries(${PROJECT_NAME} PRIVATE
        "$<LINK_LIBRARY:WHOLE_ARCHIVE,punisher_nv2a>")

    target_sources(${PROJECT_NAME} PRIVATE src/host_android.c src/host_android_perf.c src/host_touch.c src/host_controllers.c
        src/nv2a_glue.c)
    target_include_directories(${PROJECT_NAME} PRIVATE ${XBOXRECOMP_DIR}/src/input)
    target_link_libraries(${PROJECT_NAME} PRIVATE SDL2::SDL2 android log m dl)
    # Bind libmain.so's own symbols inside it: every call from one lifted
    # function to another went through the PLT (~125,000 call sites) and
    # every global through the GOT, as if another library could replace
    # them. Nothing does.
    target_link_options(${PROJECT_NAME} PRIVATE -Wl,-Bsymbolic)
endif()

# ── Windows (MinGW-w64): Vulkan, SDL2 (window, input, audio) ────────────
#
# The same front-end as on Android, over the same Vulkan back end. Unlike
# Android this is a desktop executable, so no TLS register block, no shared
# library and no JNI. SDL2, glslang and the Vulkan 1.3 SDK come from MSYS2:
# see docs/WINDOWS_NOTES.md. The toolkit's xiso_vfs is POSIX-only, so the
# disc's files are read from an extracted game_files\ folder on Windows.
if(WIN32)
    find_package(SDL2 REQUIRED)
    find_package(Threads REQUIRED)
    # MSYS2 installs the loader as libvulkan.dll.a without a Vulkan SDK layout,
    # which FindVulkan does not always recognise; fall back to the library.
    find_package(Vulkan QUIET)
    if(NOT TARGET Vulkan::Vulkan)
        find_library(PUNISHER_VULKAN_LIBRARY NAMES vulkan-1 vulkan REQUIRED)
        add_library(punisher_vulkan INTERFACE)
        target_include_directories(punisher_vulkan INTERFACE ${Vulkan_INCLUDE_DIRS})
        target_link_libraries(punisher_vulkan INTERFACE ${PUNISHER_VULKAN_LIBRARY})
        add_library(Vulkan::Vulkan ALIAS punisher_vulkan)
    endif()

    set(NV2A_SOURCES
        src/nv2a_gl/nv2a_vsh.c
        src/nv2a_gl/nv2a_vsh_interp.c
        src/nv2a_gl/nv2a_psh.c
        src/nv2a_gl/nv2a_uniforms.c
        src/nv2a_gl/nv2a_gl.c
        src/nv2a_gl/nv2a_shader_cache.c
        src/nv2a_gl/nv2a_smaa.c)
    file(GLOB NV2A_VULKAN_SOURCES CONFIGURE_DEPENDS
        "src/nv2a_vulkan/*.c" "src/nv2a_vulkan/*.cpp")
    add_library(punisher_nv2a STATIC ${NV2A_SOURCES} ${NV2A_VULKAN_SOURCES})
    target_include_directories(punisher_nv2a PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src/nv2a_gl
        ${XBOXRECOMP_DIR}/src/d3d
        ${XBOXRECOMP_DIR}/src/kernel
        ${XBOXRECOMP_DIR}/src)
    target_compile_definitions(punisher_nv2a PUBLIC NV2A_GL_USE_NONE=1)
    target_compile_definitions(punisher_nv2a PRIVATE NV2A_HAVE_VULKAN)
    target_compile_options(punisher_nv2a PRIVATE -O2 -g -Wno-unused-parameter)
    # glslang compiles the front-end's GLSL to SPIR-V at run time; Vulkan::Vulkan
    # is the loader (Vulkan 1.3 for dynamic rendering and extended dynamic state).
    find_package(glslang CONFIG REQUIRED)
    # glslang is C++ and winpthreads supplies pthread_*; this executable is
    # otherwise pure C, so name both runtimes explicitly as on Android.
    # xbox_kernel is reached through the toolkit's xboxrecomp target (inside
    # its --start-group/--end-group on MinGW), not directly here: listing it
    # twice lets CMake hoist it out of that group and breaks the link order.
    target_link_libraries(punisher_nv2a PUBLIC SDL2::SDL2 Vulkan::Vulkan
        Threads::Threads glslang::glslang glslang::SPIRV
        glslang::glslang-default-resource-limits stdc++)

    # Whole archive, for the same reason as on Android: the toolkit reaches
    # the front-end through weak references only.
    target_link_libraries(${PROJECT_NAME} PRIVATE
        "$<LINK_LIBRARY:WHOLE_ARCHIVE,punisher_nv2a>")

    # Plain main(), not SDL's WinMain shim: this is a console-style program
    # with its own pthread event loop, built with MinGW-w64 + Ninja.
    target_compile_definitions(${PROJECT_NAME} PRIVATE SDL_MAIN_HANDLED)
    target_sources(${PROJECT_NAME} PRIVATE src/host_window_win.c src/host_controllers.c src/host_mouse.c
        src/host_icon.c src/nv2a_glue.c src/win32_d3d8_stubs.c
        assets/punisher.rc
        ${XBOXRECOMP_DIR}/src/input/keyboard_sdl.c)
    target_include_directories(${PROJECT_NAME} PRIVATE ${XBOXRECOMP_DIR}/src/input)
    target_link_libraries(${PROJECT_NAME} PRIVATE SDL2::SDL2 Vulkan::Vulkan Threads::Threads winmm)

    # SDL2.dll and the glslang/Vulkan DLLs must sit beside the executable.
    # MSYS2's import libraries point into /mingw64/bin, which is on PATH when
    # run from the MSYS2 shell; copy them for a standalone launch.
    get_target_property(_punisher_sdl2_type SDL2::SDL2 TYPE)
    if(_punisher_sdl2_type STREQUAL "SHARED_LIBRARY")
        add_custom_command(TARGET ${PROJECT_NAME} POST_BUILD
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    "$<TARGET_FILE:SDL2::SDL2>" "$<TARGET_FILE_DIR:${PROJECT_NAME}>"
            VERBATIM)
    endif()
endif()
