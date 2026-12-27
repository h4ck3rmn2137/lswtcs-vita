cmake_minimum_required(VERSION 3.14)

if (NOT DEFINED ENV{VITASDK} AND NOT DEFINED CMAKE_TOOLCHAIN_FILE)
  message(FATAL_ERROR "Please define VITASDK env var to point to your SDK path or set CMAKE_TOOLCHAIN_FILE.")
endif ()

set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "Toolchain file")

project(so_loader C CXX)

include("${VITASDK}/share/vita.cmake" REQUIRED)

# Vita application configuration
set(VITA_APP_NAME "LEGO® Star Wars™: TCS")
set(VITA_TITLEID "LSWCS0000")
set(VITA_VPKNAME "lswtcs")
set(VITA_VERSION "00.20")
set(VITA_MKSFOEX_FLAGS "-d ATTRIBUTE2=12")
set(VITA_MAKE_FSELF_FLAGS "${VITA_MAKE_FSELF_FLAGS} -a 0x2800000000000000")
add_compile_definitions(TITLE_ID="${VITA_TITLEID}")

# Optional: used for "send" and "dump" targets
set(PSVITAIP "192.168.0.198" CACHE STRING "PSVita IP (for FTP access)")
set(PARSECOREPATH "$ENV{PARSECOREPATH}" CACHE STRING "vita-parse-core main.py")

# Game-specific definitions
set(DATA_PATH "ux0:data/lswtcs/" CACHE STRING "Path to data (with trailing /)")
set(SO_PATH "${DATA_PATH}libTTapp.so" CACHE STRING "Path to .so")
add_compile_definitions(DATA_PATH="${DATA_PATH}" SO_PATH="${SO_PATH}")

option(USE_SCELIBC_IO "Use SceLibcBridge for IO and some other std functions" ON)
if (USE_SCELIBC_IO)
  add_compile_definitions(USE_SCELIBC_IO)
endif()

option(USE_MATH_NEON "Route single-precision math functions to ARM NEON via libmathneon" ON)
if (USE_MATH_NEON)
  add_compile_definitions(USE_MATH_NEON)
endif()

option(ENABLE_GPU_SELFTEST "Run minimal RGB triangle + 2D checkerboard sceGxm pipeline self-test at startup" OFF)
if (ENABLE_GPU_SELFTEST)
  add_compile_definitions(ENABLE_GPU_SELFTEST)
endif()

set(SHADER_FORMAT "GXP" CACHE STRING "Preferred shader format (one of 'GLSL', 'CG', 'GXP')")
if (${SHADER_FORMAT} STREQUAL "GLSL")
  add_compile_definitions(USE_GLSL_SHADERS)
elseif (${SHADER_FORMAT} STREQUAL "CG")
  add_compile_definitions(USE_CG_SHADERS)
elseif (${SHADER_FORMAT} STREQUAL "GXP")
  add_compile_definitions(USE_GXP_SHADERS)
else()
  message(FATAL_ERROR "SHADER_FORMAT option can only be one of: 'GLSL', 'CG', 'GXP'")
endif()

set(valid_dump_formats GLSL CG)
option(DUMP_COMPILED_SHADERS "When using GLSL or CG shader format, cache compiled shaders on disk" ON)
if (DUMP_COMPILED_SHADERS)
  if (SHADER_FORMAT IN_LIST valid_dump_formats)
    add_compile_definitions(DUMP_COMPILED_SHADERS)
  endif()
endif()

# Unique debug definition for loader's logging to not interfere with anything
if (CMAKE_BUILD_TYPE STREQUAL "Debug")
    add_compile_definitions(DEBUG_SOLOADER)
    add_compile_definitions(FALSOJNI_DEBUGLEVEL=1)
    set(OPT_FLAGS "-O2 -g")
else()
    set(OPT_FLAGS "-O3 -DNDEBUG")
endif()

# makes sincos, sincosf, etc. visible
add_compile_definitions(_GNU_SOURCE __POSIX_VISIBLE=999999)

set(CMAKE_C_FLAGS "${CMAKE_C_FLAGS} -Wl,-q ${OPT_FLAGS} -march=armv7-a -mtune=cortex-a9 -mfpu=neon -ffast-math -mfloat-abi=softfp -Wno-deprecated")
set(CMAKE_CXX_FLAGS "${CMAKE_C_FLAGS} -std=gnu++20 -Wno-write-strings -Wno-psabi")

if (EXISTS "${CMAKE_SOURCE_DIR}/lib/falso_jni/converter.c")
    set(FALSOJNI_UTF_SRC lib/falso_jni/converter.c)
else()
    set(FALSOJNI_UTF_SRC lib/falso_jni/ConvertUTF.c)
endif()

add_executable(${CMAKE_PROJECT_NAME}
               source/main.c
               source/dynlib.c
               source/java.c
               source/patch.c
               source/reimpl/bits/_ctype.c
               source/reimpl/opensl_vita.c
               source/reimpl/egl.c
               source/reimpl/errno.c
               source/reimpl/gl.c
               source/reimpl/io.c
               source/reimpl/log.c
               source/reimpl/pthr.c
               source/reimpl/sys.c
               source/reimpl/asset_manager.cpp
               source/reimpl/native_window.cpp
               source/utils/dialog.c
               source/utils/gl_selftest.c
               source/utils/glutil.c
               source/utils/init.c
               source/utils/logger.c
               source/utils/overlay.c
               source/utils/settings.c
               source/utils/tex_cache.c
               source/utils/tt_activity.c
               source/utils/utils.c
               source/utils/vita_buttons.c
               ${FALSOJNI_UTF_SRC}
               lib/falso_jni/FalsoJNI.c
               lib/falso_jni/FalsoJNI_ImplBridge.c
               lib/falso_jni/FalsoJNI_Logger.c
               lib/fios/fios.c
               lib/sha1/sha1.c
               lib/so_util/so_util.c
               lib/xxhash/xxhash.c)

add_subdirectory(lib/libc_bridge)
add_dependencies(${CMAKE_PROJECT_NAME} SceLibcBridge)

target_include_directories(${CMAKE_PROJECT_NAME} SYSTEM
                           PUBLIC ${CMAKE_SOURCE_DIR}/lib
                           )

target_include_directories(${CMAKE_PROJECT_NAME}
                           PUBLIC ${CMAKE_SOURCE_DIR}/source
                           )

target_link_libraries(${CMAKE_PROJECT_NAME}
                      -Wl,--whole-archive pthread -Wl,--no-whole-archive
                      stdc++
                      vitaGL
                      vitashark
                      SceShaccCgExt
                      taihen_stub
                      SceShaccCg_stub
                      z
                      m
                      ScePgf_stub
                      mathneon
                      kubridge_stub
                      ${CMAKE_BINARY_DIR}/lib/libc_bridge/stubs/libSceLibcBridge_stub.a
                      SceHid_stub
                      SceTouch_stub
                      SceMotion_stub
                      SceAppMgr_stub
                      SceAppUtil_stub
                      SceAudio_stub
                      SceAudioIn_stub
                      SceCommonDialog_stub
                      SceDisplay_stub
                      SceKernelDmacMgr_stub
                      SceFios2_stub
                      SceCtrl_stub
                      SceGxm_stub
                      ScePower_stub
                      SceVshBridge_stub
)

vita_create_self(eboot.bin ${CMAKE_PROJECT_NAME} UNSAFE NOASLR)

# Optional offline shader compilation target (requires Sony psp2cgc in PATH)
find_program(PSP2CGC_EXECUTABLE NAMES psp2cgc psp2cgc.exe)
if (PSP2CGC_EXECUTABLE)
    message(STATUS "Found psp2cgc: ${PSP2CGC_EXECUTABLE} (enable 'compile_shaders_gxp' target for offline .cg -> .gxp)")
    add_custom_target(compile_shaders_gxp
                      COMMAND bash "${CMAKE_SOURCE_DIR}/shaders/compile_all.sh"
                      COMMAND python3 "${CMAKE_SOURCE_DIR}/shaders/pack_gxp.py" "${CMAKE_SOURCE_DIR}/shaders/gxp" "${CMAKE_SOURCE_DIR}/shaders/shaders.pack"
                      WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}/shaders"
                      COMMENT "Compiling .cg shaders to .gxp via psp2cgc and packing shaders.pack")
endif()

# Package precompiled shaders.pack (fastest), loose gxp/, or cg/ (runtime compiled via SceShaccCg + cached)
set(VPK_EXTRA_FILES
    ${CMAKE_SOURCE_DIR}/extras/livearea/icon0.png sce_sys/icon0.png
    ${CMAKE_SOURCE_DIR}/extras/livearea/pic0.png sce_sys/pic0.png
    ${CMAKE_SOURCE_DIR}/extras/livearea/startup.png sce_sys/livearea/contents/startup.png
    ${CMAKE_SOURCE_DIR}/extras/livearea/bg0.png sce_sys/livearea/contents/bg0.png
    ${CMAKE_SOURCE_DIR}/extras/livearea/template.xml sce_sys/livearea/contents/template.xml
)

if (EXISTS "${CMAKE_SOURCE_DIR}/shaders/shaders.pack")
    message(STATUS "Bundling RAM-resident precompiled shader archive: shaders/shaders.pack")
    list(APPEND VPK_EXTRA_FILES ${CMAKE_SOURCE_DIR}/shaders/shaders.pack shaders.pack)
elseif (EXISTS "${CMAKE_SOURCE_DIR}/shaders/gxp")
    file(GLOB_RECURSE GXP_FILES "${CMAKE_SOURCE_DIR}/shaders/gxp/*.gxp")
    if (GXP_FILES)
        message(STATUS "Bundling loose precompiled GXP shaders from shaders/gxp")
        list(APPEND VPK_EXTRA_FILES ${CMAKE_SOURCE_DIR}/shaders/gxp gxp)
    else()
        message(STATUS "No precompiled .gxp found; bundling CG shaders (app0:/cg) for SceShaccCg runtime compile + disk cache")
        list(APPEND VPK_EXTRA_FILES ${CMAKE_SOURCE_DIR}/shaders/cg cg)
    endif()
else()
    message(STATUS "Bundling CG shaders (app0:/cg) for SceShaccCg runtime compile + disk cache")
    list(APPEND VPK_EXTRA_FILES ${CMAKE_SOURCE_DIR}/shaders/cg cg)
endif()

vita_create_vpk(${VITA_VPKNAME}.vpk ${VITA_TITLEID} eboot.bin
                VERSION ${VITA_VERSION}
                NAME ${VITA_APP_NAME}
                FILE ${VPK_EXTRA_FILES}
                )

add_custom_target(send
                  COMMAND echo destroy | nc ${PSVITAIP} 1338
                  COMMAND echo destroy | nc ${PSVITAIP} 1338
                  COMMAND curl -T eboot.bin ftp://${PSVITAIP}:1337/ux0:/app/${VITA_TITLEID}/
                  COMMAND echo launch ${VITA_TITLEID} | nc ${PSVITAIP} 1338
                  DEPENDS ${VITA_VPKNAME}.vpk-vpk
                  )

add_custom_target(send_kvdb
                  COMMAND echo destroy | nc ${PSVITAIP} 1338
                  COMMAND curl -T eboot.bin ftp://${PSVITAIP}:1337/ux0:/app/${VITA_TITLEID}/
                  COMMAND echo launch ux0:/app/${VITA_TITLEID}/eboot.bin | nc ${PSVITAIP} 1338
                  DEPENDS ${VITA_VPKNAME}.vpk-vpk
                  )

add_custom_target(dump
                  COMMAND ${CMAKE_SOURCE_DIR}/extras/scripts/get_dump.sh ${PSVITAIP}
                  COMMAND python3 ${PARSECOREPATH} coredump ${CMAKE_PROJECT_NAME}
                  )

add_custom_target(reboot
                  COMMAND echo reboot | nc ${PSVITAIP} 1338
                  )
