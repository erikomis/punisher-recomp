cmake_minimum_required(VERSION 3.20)

# ============================================================================
# The Punisher (Xbox, USA, TitleID 54510018) - static recompilation
#
# Hosts: macOS arm64 (Metal) and Android arm64 (Vulkan). The x86 code of
# default.xbe is lifted to C by xboxrecomp; this project boots it.
#
# No OpenGL anywhere: the toolkit's D3D8 HLE layer (d3d8_gl.c, OpenGL +
# libepoxy) is switched off. The Punisher links D3D8LTCG statically, so it
# never calls that layer anyway -- it writes NV2A pushbuffers, which the
# toolkit's executor decodes and hands to our render back end.
# ============================================================================

project(punisher_recomp C)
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
endif()

add_subdirectory(${XBOXRECOMP_DIR} ${CMAKE_BINARY_DIR}/xboxrecomp)

file(GLOB RECOMP_GEN_SOURCES CONFIGURE_DEPENDS "src/recomp/gen/*.c")

# On Android the game is libmain.so, which SDL's Java activity loads and
# enters through SDL_main (SDL_main.h renames main() to it).
if(ANDROID)
    add_library(${PROJECT_NAME} SHARED
        src/main.c
        src/recomp_manual.c
        ${RECOMP_GEN_SOURCES}
    )
    set_target_properties(${PROJECT_NAME} PROPERTIES OUTPUT_NAME main)
else()
    add_executable(${PROJECT_NAME}
        src/main.c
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
set_source_files_properties(${RECOMP_GEN_SOURCES} PROPERTIES
    COMPILE_OPTIONS "-w;-fno-omit-frame-pointer")
target_compile_options(${PROJECT_NAME} PRIVATE -fno-omit-frame-pointer)
if(NOT ANDROID)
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
    target_sources(${PROJECT_NAME} PRIVATE src/host_window_mac.m src/host_controllers.c
        src/nv2a_glue.c)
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
        find_package(glslang CONFIG REQUIRED
                     PATHS ${PUNISHER_ANDROID_DEPS}/glslang NO_DEFAULT_PATH)
        target_compile_definitions(punisher_nv2a PRIVATE NV2A_HAVE_VULKAN)
        # glslang is C++: the shared C++ runtime the APK carries for SDL2.
        target_link_libraries(punisher_nv2a PUBLIC vulkan
            glslang::glslang glslang::SPIRV glslang::glslang-default-resource-limits
            c++_shared)
    endif()
    target_link_libraries(${PROJECT_NAME} PRIVATE punisher_nv2a)

    target_sources(${PROJECT_NAME} PRIVATE src/host_android.c src/host_controllers.c
        src/nv2a_glue.c)
    target_include_directories(${PROJECT_NAME} PRIVATE ${XBOXRECOMP_DIR}/src/input)
    target_link_libraries(${PROJECT_NAME} PRIVATE SDL2::SDL2 android log m dl)
endif()
