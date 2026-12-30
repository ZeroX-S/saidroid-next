cmake_minimum_required(VERSION 3.18)
project(saildroid-native LANGUAGES C CXX)

# ---------------------------------------------------------------------------
# Architecture & paths (100% hardware/SoC/arch agnostic)
# ---------------------------------------------------------------------------
string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" _sd_proc_lower)
if(_sd_proc_lower MATCHES "^(aarch64|arm64)$")
  set(SD_TARGET_ARCH "aarch64")
elseif(_sd_proc_lower MATCHES "^(x86_64|amd64)$")
  set(SD_TARGET_ARCH "x86_64")
else()
  set(SD_TARGET_ARCH "${CMAKE_SYSTEM_PROCESSOR}")
endif()
message(STATUS "SailDroid native target architecture: ${SD_TARGET_ARCH} (CMAKE_SYSTEM_PROCESSOR=${CMAKE_SYSTEM_PROCESSOR})")

get_filename_component(SD_REPO_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/.." ABSOLUTE)

set(SD_OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}" CACHE PATH "Directory for built native binaries and shared libraries")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${SD_OUTPUT_DIR}")
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${SD_OUTPUT_DIR}")

set(SD_GENERATED_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(MAKE_DIRECTORY "${SD_GENERATED_DIR}")

option(SD_BUILD_QT_HELPERS "Build Qt5 WebView & permission helpers when Qt5 is present" ON)

# ---------------------------------------------------------------------------
# JNI & ART headers
# ---------------------------------------------------------------------------
set(SD_JNI_INCLUDE_DIR "" CACHE PATH "Path to JDK include directory containing jni.h")
if(NOT SD_JNI_INCLUDE_DIR)
  if(DEFINED ENV{JAVA_HOME} AND EXISTS "$ENV{JAVA_HOME}/include/jni.h")
    set(SD_JNI_INCLUDE_DIR "$ENV{JAVA_HOME}/include")
  else()
    find_package(JNI REQUIRED)
    if(JAVA_INCLUDE_PATH)
      set(SD_JNI_INCLUDE_DIR "${JAVA_INCLUDE_PATH}")
    endif()
  endif()
endif()
if(NOT EXISTS "${SD_JNI_INCLUDE_DIR}/jni.h")
  message(FATAL_ERROR "jni.h not found in SD_JNI_INCLUDE_DIR='${SD_JNI_INCLUDE_DIR}'. Set -DSD_JNI_INCLUDE_DIR or JAVA_HOME.")
endif()

set(SD_JNI_INCLUDE_DIRS "${SD_JNI_INCLUDE_DIR}")
if(EXISTS "${SD_JNI_INCLUDE_DIR}/linux")
  list(APPEND SD_JNI_INCLUDE_DIRS "${SD_JNI_INCLUDE_DIR}/linux")
endif()

set(SD_ART_INCLUDE_DIR "${SD_REPO_ROOT}/third_party/art-standalone/libnativehelper/include" CACHE PATH "Path to ART libnativehelper include directory")
if(NOT EXISTS "${SD_ART_INCLUDE_DIR}/nativehelper/JniInvocation.h")
  message(FATAL_ERROR "ART headers not found under '${SD_ART_INCLUDE_DIR}'. Initialize third_party/art-standalone or pass -DSD_ART_INCLUDE_DIR.")
endif()
set(SD_ART_INCLUDE_DIRS
  "${SD_ART_INCLUDE_DIR}/nativehelper"
  "${SD_ART_INCLUDE_DIR}"
)

# ---------------------------------------------------------------------------
# Dependencies (pkg-config, threads, wayland-scanner)
# ---------------------------------------------------------------------------
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)
find_package(ZLIB REQUIRED)
find_package(PkgConfig REQUIRED)

pkg_check_modules(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client)
pkg_check_modules(LIBPNG REQUIRED IMPORTED_TARGET libpng)
pkg_check_modules(GIO REQUIRED IMPORTED_TARGET gio-2.0)
pkg_check_modules(GIO_UNIX REQUIRED IMPORTED_TARGET gio-2.0 gio-unix-2.0)
pkg_check_modules(LIBPULSE REQUIRED IMPORTED_TARGET libpulse)
pkg_check_modules(GSTREAMER REQUIRED IMPORTED_TARGET gstreamer-1.0 gstreamer-app-1.0 gstreamer-video-1.0)
pkg_check_modules(LIBCRYPTO REQUIRED IMPORTED_TARGET libcrypto)
pkg_check_modules(ZLIB REQUIRED IMPORTED_TARGET zlib)

find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)
pkg_get_variable(WAYLAND_PROTOCOLS_DATADIR wayland-protocols pkgdatadir)
if(WAYLAND_PROTOCOLS_DATADIR AND EXISTS "${WAYLAND_PROTOCOLS_DATADIR}/stable/xdg-shell/xdg-shell.xml")
  set(SD_XDG_SHELL_XML "${WAYLAND_PROTOCOLS_DATADIR}/stable/xdg-shell/xdg-shell.xml")
else()
  set(SD_XDG_SHELL_XML "/usr/share/wayland-protocols/stable/xdg-shell/xdg-shell.xml")
endif()
if(NOT EXISTS "${SD_XDG_SHELL_XML}")
  message(FATAL_ERROR "xdg-shell.xml not found (checked '${SD_XDG_SHELL_XML}'). Install wayland-protocols.")
endif()
if(WAYLAND_PROTOCOLS_DATADIR AND EXISTS "${WAYLAND_PROTOCOLS_DATADIR}/stable/viewporter/viewporter.xml")
  set(SD_VIEWPORTER_XML "${WAYLAND_PROTOCOLS_DATADIR}/stable/viewporter/viewporter.xml")
else()
  set(SD_VIEWPORTER_XML "/usr/share/wayland-protocols/stable/viewporter/viewporter.xml")
endif()
if(NOT EXISTS "${SD_VIEWPORTER_XML}")
  message(FATAL_ERROR "viewporter.xml not found (checked '${SD_VIEWPORTER_XML}'). Install wayland-protocols.")
endif()

# Optional W4a/W4b Wayland protocols: linux-dmabuf-v1 and linux-drm-syncobj-v1
set(SD_DMABUF_XML "")
foreach(_cand
  "${WAYLAND_PROTOCOLS_DATADIR}/stable/linux-dmabuf/linux-dmabuf-v1.xml"
  "${WAYLAND_PROTOCOLS_DATADIR}/unstable/linux-dmabuf/linux-dmabuf-unstable-v1.xml"
  "/usr/share/wayland-protocols/stable/linux-dmabuf/linux-dmabuf-v1.xml"
  "/usr/share/wayland-protocols/unstable/linux-dmabuf/linux-dmabuf-unstable-v1.xml"
)
  if(EXISTS "${_cand}")
    set(SD_DMABUF_XML "${_cand}")
    break()
  endif()
endforeach()

set(SD_SYNCOBJ_XML "")
foreach(_cand
  "${WAYLAND_PROTOCOLS_DATADIR}/staging/linux-drm-syncobj/linux-drm-syncobj-v1.xml"
  "/usr/share/wayland-protocols/staging/linux-drm-syncobj/linux-drm-syncobj-v1.xml"
)
  if(EXISTS "${_cand}")
    set(SD_SYNCOBJ_XML "${_cand}")
    break()
  endif()
endforeach()

# ---------------------------------------------------------------------------
# 1. sdbridge (libsdbridge.so)
# ---------------------------------------------------------------------------
add_library(sdbridge_binder OBJECT
  "${CMAKE_CURRENT_SOURCE_DIR}/compat/runtime-binder.cpp"
)
set_target_properties(sdbridge_binder PROPERTIES
  POSITION_INDEPENDENT_CODE ON
)
target_include_directories(sdbridge_binder PRIVATE ${SD_JNI_INCLUDE_DIRS})
target_compile_options(sdbridge_binder PRIVATE -O2 -ftree-vectorize -Wall -fno-exceptions -fno-rtti)

add_library(sdbridge_runtime_control OBJECT
  "${CMAKE_CURRENT_SOURCE_DIR}/window/sdactivate.c"
)
set_target_properties(sdbridge_runtime_control PROPERTIES
  POSITION_INDEPENDENT_CODE ON
)
target_compile_definitions(sdbridge_runtime_control PRIVATE
  sd_activation_start=sd_runtime_control_start
  sd_activation_stop=sd_runtime_control_stop
  sd_activation_set_trim=sd_runtime_control_set_trim
  sd_activation_set_event=sd_runtime_control_set_event
  sd_activation_set_gpu_timing=sd_runtime_control_set_gpu_timing
)
target_compile_options(sdbridge_runtime_control PRIVATE -O2 -ftree-vectorize -Wall)

add_library(sdbridge SHARED
  "${SD_REPO_ROOT}/scripts/device/sdbridge.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/compat/runtime-memory.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/compat/runtime-eventlog.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/compat/runtime-hardware-properties.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/launcher/sdruntime-control.c"
  $<TARGET_OBJECTS:sdbridge_binder>
  $<TARGET_OBJECTS:sdbridge_runtime_control>
)
# Link with the C driver so libstdc++ is not pulled into DT_NEEDED.
set_target_properties(sdbridge PROPERTIES
  LINKER_LANGUAGE C
  OUTPUT_NAME "sdbridge"
)
target_include_directories(sdbridge PRIVATE ${SD_JNI_INCLUDE_DIRS})
target_compile_options(sdbridge PRIVATE -O2 -ftree-vectorize -Wall)
target_link_options(sdbridge PRIVATE -Wl,-z,defs)
target_link_libraries(sdbridge PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)

# ---------------------------------------------------------------------------
# 2. sdwindow (libsdwindow.so)
# ---------------------------------------------------------------------------
set(SD_XDG_HEADER "${SD_GENERATED_DIR}/xdg-shell-client-protocol.h")
set(SD_XDG_CODE "${SD_GENERATED_DIR}/xdg-shell-protocol.c")
set(SD_VP_HEADER "${SD_GENERATED_DIR}/viewporter-client-protocol.h")
set(SD_VP_CODE "${SD_GENERATED_DIR}/viewporter-protocol.c")
set(SD_SURF_XML "${CMAKE_CURRENT_SOURCE_DIR}/window/surface-extension.xml")
set(SD_SURF_HEADER "${SD_GENERATED_DIR}/surface-extension-client-protocol.h")
set(SD_SURF_CODE "${SD_GENERATED_DIR}/surface-extension-protocol.c")

add_custom_command(
  OUTPUT "${SD_XDG_HEADER}"
  COMMAND "${WAYLAND_SCANNER}" client-header "${SD_XDG_SHELL_XML}" "${SD_XDG_HEADER}"
  DEPENDS "${SD_XDG_SHELL_XML}"
  COMMENT "Generating xdg-shell-client-protocol.h"
  VERBATIM
)
add_custom_command(
  OUTPUT "${SD_XDG_CODE}"
  COMMAND "${WAYLAND_SCANNER}" private-code "${SD_XDG_SHELL_XML}" "${SD_XDG_CODE}"
  DEPENDS "${SD_XDG_SHELL_XML}"
  COMMENT "Generating xdg-shell-protocol.c"
  VERBATIM
)
add_custom_command(
  OUTPUT "${SD_VP_HEADER}"
  COMMAND "${WAYLAND_SCANNER}" client-header "${SD_VIEWPORTER_XML}" "${SD_VP_HEADER}"
  DEPENDS "${SD_VIEWPORTER_XML}"
  COMMENT "Generating viewporter-client-protocol.h"
  VERBATIM
)
add_custom_command(
  OUTPUT "${SD_VP_CODE}"
  COMMAND "${WAYLAND_SCANNER}" private-code "${SD_VIEWPORTER_XML}" "${SD_VP_CODE}"
  DEPENDS "${SD_VIEWPORTER_XML}"
  COMMENT "Generating viewporter-protocol.c"
  VERBATIM
)
add_custom_command(
  OUTPUT "${SD_SURF_HEADER}"
  COMMAND "${WAYLAND_SCANNER}" client-header "${SD_SURF_XML}" "${SD_SURF_HEADER}"
  DEPENDS "${SD_SURF_XML}"
  COMMENT "Generating surface-extension-client-protocol.h"
  VERBATIM
)
add_custom_command(
  OUTPUT "${SD_SURF_CODE}"
  COMMAND "${WAYLAND_SCANNER}" private-code "${SD_SURF_XML}" "${SD_SURF_CODE}"
  DEPENDS "${SD_SURF_XML}"
  COMMENT "Generating surface-extension-protocol.c"
  VERBATIM
)

set(SD_WINDOW_OPT_PROTO_SRCS "")
set(SD_WINDOW_OPT_DEFS "")
if(SD_DMABUF_XML)
  set(SD_DMABUF_HEADER "${SD_GENERATED_DIR}/linux-dmabuf-v1-client-protocol.h")
  set(SD_DMABUF_CODE "${SD_GENERATED_DIR}/linux-dmabuf-v1-protocol.c")
  add_custom_command(
    OUTPUT "${SD_DMABUF_HEADER}"
    COMMAND "${WAYLAND_SCANNER}" client-header "${SD_DMABUF_XML}" "${SD_DMABUF_HEADER}"
    DEPENDS "${SD_DMABUF_XML}"
    COMMENT "Generating linux-dmabuf-v1-client-protocol.h"
    VERBATIM
  )
  add_custom_command(
    OUTPUT "${SD_DMABUF_CODE}"
    COMMAND "${WAYLAND_SCANNER}" private-code "${SD_DMABUF_XML}" "${SD_DMABUF_CODE}"
    DEPENDS "${SD_DMABUF_XML}"
    COMMENT "Generating linux-dmabuf-v1-protocol.c"
    VERBATIM
  )
  list(APPEND SD_WINDOW_OPT_PROTO_SRCS "${SD_DMABUF_CODE}" "${SD_DMABUF_HEADER}")
  list(APPEND SD_WINDOW_OPT_DEFS SD_HAVE_LINUX_DMABUF=1)
endif()
if(SD_SYNCOBJ_XML)
  set(SD_SYNCOBJ_HEADER "${SD_GENERATED_DIR}/linux-drm-syncobj-v1-client-protocol.h")
  set(SD_SYNCOBJ_CODE "${SD_GENERATED_DIR}/linux-drm-syncobj-v1-protocol.c")
  add_custom_command(
    OUTPUT "${SD_SYNCOBJ_HEADER}"
    COMMAND "${WAYLAND_SCANNER}" client-header "${SD_SYNCOBJ_XML}" "${SD_SYNCOBJ_HEADER}"
    DEPENDS "${SD_SYNCOBJ_XML}"
    COMMENT "Generating linux-drm-syncobj-v1-client-protocol.h"
    VERBATIM
  )
  add_custom_command(
    OUTPUT "${SD_SYNCOBJ_CODE}"
    COMMAND "${WAYLAND_SCANNER}" private-code "${SD_SYNCOBJ_XML}" "${SD_SYNCOBJ_CODE}"
    DEPENDS "${SD_SYNCOBJ_XML}"
    COMMENT "Generating linux-drm-syncobj-v1-protocol.c"
    VERBATIM
  )
  list(APPEND SD_WINDOW_OPT_PROTO_SRCS "${SD_SYNCOBJ_CODE}" "${SD_SYNCOBJ_HEADER}")
  list(APPEND SD_WINDOW_OPT_DEFS SD_HAVE_DRM_SYNCOBJ=1)
endif()

add_library(sdwindow SHARED
  "${CMAKE_CURRENT_SOURCE_DIR}/window/sdwindow.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/window/sdframegrant.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/window/sdsyncobj.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/window/sdtiming.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/window/sdwebview-dmabuf.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/window/sdclipboard.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/window/sdgpu-graveyard.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/window/native-display-events.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/hwui/sd-hwui-host.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/hwui/sd-hwui-background.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/window/sdcontrol.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/window/sdactivate.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/window/sdwlproxy.c"
  "${SD_XDG_CODE}"
  "${SD_VP_CODE}"
  "${SD_SURF_CODE}"
  "${SD_XDG_HEADER}"
  "${SD_VP_HEADER}"
  "${SD_SURF_HEADER}"
  ${SD_WINDOW_OPT_PROTO_SRCS}
)
set_target_properties(sdwindow PROPERTIES OUTPUT_NAME "sdwindow")
target_include_directories(sdwindow PRIVATE
  "${SD_GENERATED_DIR}"
  ${SD_JNI_INCLUDE_DIRS}
)
if(SD_WINDOW_OPT_DEFS)
  target_compile_definitions(sdwindow PRIVATE ${SD_WINDOW_OPT_DEFS})
endif()
target_compile_options(sdwindow PRIVATE -O2 -ftree-vectorize -Wall)
target_link_options(sdwindow PRIVATE -Wl,-z,defs)
target_link_libraries(sdwindow PRIVATE
  PkgConfig::WAYLAND_CLIENT
  PkgConfig::LIBPNG
  Threads::Threads
  ${CMAKE_DL_LIBS}
)

# ---------------------------------------------------------------------------
# 3. sdcompat (libsdcompat.so)
# ---------------------------------------------------------------------------
add_library(sdcompat SHARED
  "${CMAKE_CURRENT_SOURCE_DIR}/compat/runtime-host.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/compat/runtime-fdsan.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/compat/runtime-signal.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/compat/runtime-diagnostics.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/compat/runtime-regex.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/compat/runtime-egl-host.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/compat/runtime-thread.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/compat/runtime-cfi.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/compat/runtime-renderscript.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/compat/runtime-native-loader.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/compat/runtime-hardware-loader.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/compat/runtime-redplayer.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/compat/runtime-shared-dex.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/compat/runtime-vulkan-host.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/compat/runtime-sandbox-path.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/compat/runtime-seccomp-trap.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/compat/runtime-opensles-host.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/compat/runtime-mediandk-host.c"
)
set_target_properties(sdcompat PROPERTIES OUTPUT_NAME "sdcompat")
target_include_directories(sdcompat PRIVATE ${SD_JNI_INCLUDE_DIRS})
target_compile_options(sdcompat PRIVATE -O2 -ftree-vectorize -Wall)
target_link_options(sdcompat PRIVATE -Wl,-z,defs -Wl,--hash-style=both)
target_link_libraries(sdcompat PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)

add_library(sdmediaresources SHARED "${CMAKE_CURRENT_SOURCE_DIR}/compat/runtime-media-resources.c")
target_link_options(sdmediaresources PRIVATE -Wl,-z,defs)

add_library(sdtexture-host SHARED
  "${CMAKE_CURRENT_SOURCE_DIR}/graphics/surface-texture-owned-release/gralloc-host.c"
  "${CMAKE_CURRENT_SOURCE_DIR}/graphics/surface-texture-owned-release/bootstrap-host.c"
)
set_target_properties(sdtexture-host PROPERTIES OUTPUT_NAME "sdtexture-host")
target_include_directories(sdtexture-host PRIVATE ${SD_JNI_INCLUDE_DIRS})
target_compile_options(sdtexture-host PRIVATE -O2 -Wall)
target_link_options(sdtexture-host PRIVATE -Wl,-z,defs -Wl,--hash-style=both)
target_link_libraries(sdtexture-host PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)

# ---------------------------------------------------------------------------
# 4. sdmaliit (libsdmaliit.so)
# ---------------------------------------------------------------------------
set(SD_MALIIT_XML "${CMAKE_CURRENT_SOURCE_DIR}/ime/minputmethodcontext1interface.xml")
set(SD_MALIIT_HEADER "${SD_GENERATED_DIR}/maliit-client-xml.h")

add_custom_command(
  OUTPUT "${SD_MALIIT_HEADER}"
  COMMAND "${CMAKE_COMMAND}"
    "-DINPUT=${SD_MALIIT_XML}"
    "-DOUTPUT=${SD_MALIIT_HEADER}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/gen-maliit-xml.cmake"
  DEPENDS "${SD_MALIIT_XML}" "${CMAKE_CURRENT_SOURCE_DIR}/cmake/gen-maliit-xml.cmake"
  COMMENT "Generating maliit-client-xml.h"
  VERBATIM
)

add_library(sdmaliit SHARED
  "${CMAKE_CURRENT_SOURCE_DIR}/ime/sdmaliit.c"
  "${SD_MALIIT_HEADER}"
)
set_target_properties(sdmaliit PROPERTIES OUTPUT_NAME "sdmaliit")
target_include_directories(sdmaliit PRIVATE
  "${SD_GENERATED_DIR}"
  ${SD_JNI_INCLUDE_DIRS}
)
target_compile_options(sdmaliit PRIVATE -O2 -Wall)
target_link_options(sdmaliit PRIVATE -Wl,-z,defs)
target_link_libraries(sdmaliit PRIVATE PkgConfig::GIO Threads::Threads)

# ---------------------------------------------------------------------------
# 5-8. Core host C executables & permissions client
# ---------------------------------------------------------------------------
add_executable(saildroid-app
  "${CMAKE_CURRENT_SOURCE_DIR}/host/host-bootstrap.c"
)
target_compile_options(saildroid-app PRIVATE -O2 -Wall -Wextra)

add_executable(saildroid-launch
  "${CMAKE_CURRENT_SOURCE_DIR}/launcher/saildroid-launch.c"
)
target_compile_options(saildroid-launch PRIVATE -O2 -Wall -Wextra -Werror)

add_executable(saildroid-binder-broker
  "${CMAKE_CURRENT_SOURCE_DIR}/binder/saildroid-binder-broker.c"
)
set_target_properties(saildroid-binder-broker PROPERTIES
  C_STANDARD 11
  C_STANDARD_REQUIRED ON
  C_EXTENSIONS OFF
)
target_compile_options(saildroid-binder-broker PRIVATE -O2 -Wall -Wextra -Werror)

add_library(sdpermissions SHARED
  "${CMAKE_CURRENT_SOURCE_DIR}/permissions/client.c"
)
set_target_properties(sdpermissions PROPERTIES OUTPUT_NAME "sdpermissions")
target_include_directories(sdpermissions PRIVATE ${SD_JNI_INCLUDE_DIRS})
target_compile_options(sdpermissions PRIVATE -O2 -Wall -Wextra -Werror)
target_link_options(sdpermissions PRIVATE -Wl,-z,defs)
target_link_libraries(sdpermissions PRIVATE PkgConfig::GIO_UNIX)

# ---------------------------------------------------------------------------
# 9-10. sdhostapi (libsdhostapi.so) & sdvoip (libsdvoip.so)
# ---------------------------------------------------------------------------
add_library(sdhostapi SHARED
  "${CMAKE_CURRENT_SOURCE_DIR}/host/host-api.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/host/host-audio.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/host/host-audio-record.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/host/host-audio-track.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/host/host-opensles.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/host/host-hardware-bridges.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/host/host-network.cpp"
)
set_target_properties(sdhostapi PROPERTIES
  CXX_STANDARD 17
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF
  OUTPUT_NAME "sdhostapi"
)
target_include_directories(sdhostapi PRIVATE ${SD_ART_INCLUDE_DIRS})
target_compile_options(sdhostapi PRIVATE -O2 -ftree-vectorize -Wall -Wextra)
target_link_options(sdhostapi PRIVATE -Wl,-z,defs)
target_link_libraries(sdhostapi PRIVATE
  PkgConfig::GIO_UNIX
  PkgConfig::LIBPULSE
  ${CMAKE_DL_LIBS}
  Threads::Threads
)

add_library(sdvoip SHARED
  "${CMAKE_CURRENT_SOURCE_DIR}/rtp/PulseAudioGroup.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/rtp/G711Codec.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/rtp/EchoSuppressor.cpp"
)
set_target_properties(sdvoip PROPERTIES
  CXX_STANDARD 17
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF
  OUTPUT_NAME "sdvoip"
)
target_include_directories(sdvoip PRIVATE ${SD_ART_INCLUDE_DIRS})
target_compile_options(sdvoip PRIVATE -O2 -ftree-vectorize -fwrapv -Wall -Wextra)
target_link_options(sdvoip PRIVATE -Wl,-z,defs)
target_link_libraries(sdvoip PRIVATE
  PkgConfig::LIBPULSE
  ${CMAKE_DL_LIBS}
  Threads::Threads
)

add_library(sdkeystore SHARED
  "${CMAKE_CURRENT_SOURCE_DIR}/keystore/prod/sdkeystore-jni.cpp"
)
set_target_properties(sdkeystore PROPERTIES
  CXX_STANDARD 17
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF
  OUTPUT_NAME "sdkeystore"
)
target_include_directories(sdkeystore PRIVATE ${SD_JNI_INCLUDE_DIRS})
target_compile_options(sdkeystore PRIVATE -O2 -Wall -Wextra)
target_link_options(sdkeystore PRIVATE -Wl,-z,defs)
target_link_libraries(sdkeystore PRIVATE
  PkgConfig::LIBCRYPTO
  ${CMAKE_DL_LIBS}
  Threads::Threads
)

# ---------------------------------------------------------------------------
# 11. saildroid-host (links real libnativehelper.so or build-time stub)
# ---------------------------------------------------------------------------
set(SD_ART_LIBDIR "$ENV{SAILDROID_ART_LIBDIR}" CACHE PATH "Directory containing runtime libnativehelper.so")
if(NOT SD_ART_LIBDIR)
  set(SD_ART_LIBDIR "/home/art/lib")
endif()

if(EXISTS "${SD_ART_LIBDIR}/libnativehelper.so")
  message(STATUS "Linking saildroid-host against runtime libnativehelper.so in ${SD_ART_LIBDIR}")
  set(SD_NATIVEHELPER_LINK_DIRS "${SD_ART_LIBDIR}")
  set(SD_NATIVEHELPER_LINK_TARGET nativehelper)
else()
  message(STATUS "Building link-time stub libnativehelper.so (no runtime library at ${SD_ART_LIBDIR}/libnativehelper.so)")
  file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/stubs")
  add_library(nativehelper_stub SHARED
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/libnativehelper-stub.cpp"
  )
  set_target_properties(nativehelper_stub PROPERTIES
    CXX_STANDARD 17
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
    OUTPUT_NAME "nativehelper"
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/stubs"
  )
  target_include_directories(nativehelper_stub PRIVATE ${SD_ART_INCLUDE_DIRS})
  target_compile_options(nativehelper_stub PRIVATE -O2 -Wall -Wextra)
  set(SD_NATIVEHELPER_LINK_DIRS "")
  set(SD_NATIVEHELPER_LINK_TARGET nativehelper_stub)
endif()

add_executable(saildroid-host
  "${CMAKE_CURRENT_SOURCE_DIR}/host/saildroid-app.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/host/host-entry.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/host/host-manager.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/cmake/host-extern-templates.cpp"
)
set_target_properties(saildroid-host PROPERTIES
  CXX_STANDARD 17
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF
  BUILD_WITH_INSTALL_RPATH TRUE
  INSTALL_RPATH "$ORIGIN/../lib:/home/art/lib"
  INSTALL_RPATH_USE_LINK_PATH FALSE
)
set_source_files_properties(
  "${CMAKE_CURRENT_SOURCE_DIR}/host/saildroid-app.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/cmake/host-extern-templates.cpp"
  PROPERTIES SKIP_PRECOMPILE_HEADERS ON
)
target_precompile_headers(saildroid-host PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/cmake/host-extern-templates.hpp"
  <chrono>
  <filesystem>
  <fstream>
  <gio/gio.h>
  <gio/gunixfdlist.h>
  <iostream>
  <sstream>
  <thread>
)
target_include_directories(saildroid-host PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/host"
  ${SD_ART_INCLUDE_DIRS}
)
target_compile_options(saildroid-host PRIVATE -O2 -ftree-vectorize -Wall -Wextra)
target_link_options(saildroid-host PRIVATE -rdynamic)
if(SD_NATIVEHELPER_LINK_DIRS)
  target_link_directories(saildroid-host PRIVATE "${SD_NATIVEHELPER_LINK_DIRS}")
endif()
target_link_libraries(saildroid-host PRIVATE
  PkgConfig::GIO_UNIX
  ${SD_NATIVEHELPER_LINK_TARGET}
  ${CMAKE_DL_LIBS}
  Threads::Threads
)

# ---------------------------------------------------------------------------
# 12-15. Camera, MediaPlayer, and WebView native host
# ---------------------------------------------------------------------------
add_executable(sdcamera-helper
  "${CMAKE_CURRENT_SOURCE_DIR}/media/droid-camera/camera-helper.cpp"
)
set_target_properties(sdcamera-helper PROPERTIES
  CXX_STANDARD 17
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF
)
target_compile_options(sdcamera-helper PRIVATE -O2 -Wall -Wextra -Werror=return-type)
target_link_libraries(sdcamera-helper PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)

add_library(sdcamera-host SHARED
  "${CMAKE_CURRENT_SOURCE_DIR}/media/droid-camera/camera-host.cpp"
)
set_target_properties(sdcamera-host PROPERTIES
  CXX_STANDARD 17
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF
  OUTPUT_NAME "sdcamera-host"
)
target_include_directories(sdcamera-host PRIVATE ${SD_JNI_INCLUDE_DIRS})
target_compile_options(sdcamera-host PRIVATE -O2 -ftree-vectorize -Wall -Wextra -Werror=return-type)
target_link_options(sdcamera-host PRIVATE -Wl,-z,defs)
target_link_libraries(sdcamera-host PRIVATE ${CMAKE_DL_LIBS} Threads::Threads)

add_library(sdmediaplayer-host SHARED
  "${CMAKE_CURRENT_SOURCE_DIR}/media/gstreamer-player/player-host.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/media/codec-host/codec-host.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/media/codec-host/ndk-extractor.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/media/codec-host/media-extras-jni.cpp"
  "${CMAKE_CURRENT_SOURCE_DIR}/media/codec-host/mediadrm-host.cpp"
)
set_target_properties(sdmediaplayer-host PROPERTIES
  CXX_STANDARD 17
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF
  OUTPUT_NAME "sdmediaplayer-host"
)
target_include_directories(sdmediaplayer-host PRIVATE ${SD_JNI_INCLUDE_DIRS})
target_compile_options(sdmediaplayer-host PRIVATE -O2 -ftree-vectorize -Wall -Wextra -Werror=return-type)
target_link_options(sdmediaplayer-host PRIVATE -Wl,-z,defs)
target_link_libraries(sdmediaplayer-host PRIVATE
  PkgConfig::GSTREAMER
  PkgConfig::LIBCRYPTO
  ${CMAKE_DL_LIBS}
  Threads::Threads
)

# RUNPATH applies to the calling object, including a late dlopen by SONAME.
# Give the host bridges their own search path rather than exporting it to ART.
set_target_properties(sdcompat sdtexture-host sdcamera-host sdmediaplayer-host sdbridge
  PROPERTIES BUILD_WITH_INSTALL_RPATH TRUE INSTALL_RPATH "$ORIGIN"
             INSTALL_RPATH_USE_LINK_PATH FALSE)

add_executable(sdwebview-host
  "${CMAKE_CURRENT_SOURCE_DIR}/webview/qt-helper/native-host.cpp"
)
set_target_properties(sdwebview-host PROPERTIES
  CXX_STANDARD 17
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF
)
target_compile_options(sdwebview-host PRIVATE -O2 -Wall -Wextra)
target_link_libraries(sdwebview-host PRIVATE ${CMAKE_DL_LIBS})

add_library(sdwebview-bundle-preload SHARED
  "${CMAKE_CURRENT_SOURCE_DIR}/webview/qt-helper/webview-bundle-preload.c"
)
set_target_properties(sdwebview-bundle-preload PROPERTIES
  OUTPUT_NAME "sdwebview-bundle-preload"
)
target_compile_options(sdwebview-bundle-preload PRIVATE -O2 -Wall -Wextra)
target_link_libraries(sdwebview-bundle-preload PRIVATE ${CMAKE_DL_LIBS})

# ---------------------------------------------------------------------------
# 16-17. Conditional Qt5 helpers (sdwebviewd & saildroid-permission-broker)
# ---------------------------------------------------------------------------
if(SD_BUILD_QT_HELPERS)
  find_program(QT5_MOC NAMES moc HINTS /usr/lib/qt5/bin /usr/lib64/qt5/bin)
  pkg_check_modules(QT5_WEBVIEW IMPORTED_TARGET Qt5Quick Qt5Qml Qt5Gui Qt5Core glesv2 gobject-2.0 glib-2.0)
  set(SD_PREBUILT_WEBVIEWD "$ENV{SAILDROID_PREBUILT_SDWEBVIEWD}" CACHE FILEPATH "Preserve an existing target Qt daemon")
  if(SD_PREBUILT_WEBVIEWD)
    file(SHA256 "${SD_PREBUILT_WEBVIEWD}" SD_DAEMON_SHA)
    message(STATUS "Using prebuilt sdwebviewd SHA256=${SD_DAEMON_SHA}")
    configure_file("${SD_PREBUILT_WEBVIEWD}" "${SD_OUTPUT_DIR}/sdwebviewd" COPYONLY)
  elseif(QT5_MOC AND QT5_WEBVIEW_FOUND)
    set(SD_WEBVIEWD_SRC "${CMAKE_CURRENT_SOURCE_DIR}/webview/qt-helper/sdwebviewd.cpp")
    set(SD_WEBVIEWD_MOC "${SD_GENERATED_DIR}/sdwebviewd.moc")
    add_custom_command(
      OUTPUT "${SD_WEBVIEWD_MOC}"
      COMMAND "${QT5_MOC}" "${SD_WEBVIEWD_SRC}" -o "${SD_WEBVIEWD_MOC}"
      COMMAND sed -i "s/^       8,       \\/\\/ revision/       7,       \\/\\/ revision/" "${SD_WEBVIEWD_MOC}"
      DEPENDS "${SD_WEBVIEWD_SRC}"
      COMMENT "Generating Qt 5.6-compatible sdwebviewd.moc"
      VERBATIM
    )
    add_executable(sdwebviewd
      "${SD_WEBVIEWD_SRC}"
      "${SD_WEBVIEWD_MOC}"
    )
    set_target_properties(sdwebviewd PROPERTIES
      CXX_STANDARD 17
      CXX_STANDARD_REQUIRED ON
      CXX_EXTENSIONS OFF
      POSITION_INDEPENDENT_CODE ON
    )
    target_include_directories(sdwebviewd PRIVATE "${SD_GENERATED_DIR}")
    target_compile_definitions(sdwebviewd PRIVATE QT_NO_VERSION_TAGGING)
    target_compile_options(sdwebviewd PRIVATE -O2 -ftree-vectorize -Wall -Wextra -Wno-deprecated-copy)
    target_link_options(sdwebviewd PRIVATE -Wl,--allow-shlib-undefined)
    target_link_libraries(sdwebviewd PRIVATE PkgConfig::QT5_WEBVIEW)
  else()
    message(STATUS "Skipping sdwebviewd (Qt5 Quick/Qml/GLESv2 or moc not found)")
  endif()

  pkg_check_modules(QT5_PERMS IMPORTED_TARGET Qt5Quick Qt5Qml Qt5Gui Qt5DBus Qt5Core)
  if(QT5_MOC AND QT5_PERMS_FOUND)
    set(SD_DECISION_HDR "${CMAKE_CURRENT_SOURCE_DIR}/permissions/decision.h")
    set(SD_DECISION_MOC "${SD_GENERATED_DIR}/moc-decision.cpp")
    add_custom_command(
      OUTPUT "${SD_DECISION_MOC}"
      COMMAND "${QT5_MOC}" "${SD_DECISION_HDR}" -o "${SD_DECISION_MOC}"
      COMMAND sed -i "s/^       8,       \\/\\/ revision/       7,       \\/\\/ revision/" "${SD_DECISION_MOC}"
      DEPENDS "${SD_DECISION_HDR}"
      COMMENT "Generating Qt 5.6-compatible moc-decision.cpp"
      VERBATIM
    )
    add_executable(saildroid-permission-broker
      "${CMAKE_CURRENT_SOURCE_DIR}/permissions/broker.cpp"
      "${SD_DECISION_MOC}"
    )
    set_target_properties(saildroid-permission-broker PROPERTIES
      CXX_STANDARD 14
      CXX_STANDARD_REQUIRED ON
      CXX_EXTENSIONS OFF
      POSITION_INDEPENDENT_CODE ON
    )
    target_include_directories(saildroid-permission-broker PRIVATE
      "${CMAKE_CURRENT_SOURCE_DIR}/permissions"
    )
    target_compile_definitions(saildroid-permission-broker PRIVATE QT_NO_KEYWORDS QT_NO_VERSION_TAGGING)
    target_compile_options(saildroid-permission-broker PRIVATE
      -O2 -Wall -Wextra -Werror
      -Wno-deprecated-copy -Wno-deprecated-declarations -Wno-stringop-overread
    )
    target_link_options(saildroid-permission-broker PRIVATE -Wl,--allow-shlib-undefined)
    target_link_libraries(saildroid-permission-broker PRIVATE PkgConfig::QT5_PERMS)
  else()
    message(STATUS "Skipping saildroid-permission-broker (Qt5DBus or moc not found)")
  endif()
endif()

# ---------------------------------------------------------------------------
# 18-22. Zero-script native CLI, setup, binder, permissions & compiler wrapper
# ---------------------------------------------------------------------------
add_executable(dex2oat-wrapper
  "${CMAKE_CURRENT_SOURCE_DIR}/commands/dex2oat-wrapper.c"
)
set_target_properties(dex2oat-wrapper PROPERTIES
  C_STANDARD 11
  C_STANDARD_REQUIRED ON
  C_EXTENSIONS OFF
)
target_compile_options(dex2oat-wrapper PRIVATE -O2 -Wall -Wextra -Werror=return-type)

add_executable(saildroid-binder-setup
  "${CMAKE_CURRENT_SOURCE_DIR}/commands/saildroid-binder-setup.cpp"
)
set_target_properties(saildroid-binder-setup PROPERTIES
  CXX_STANDARD 17
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF
)
target_compile_options(saildroid-binder-setup PRIVATE -O2 -Wall -Wextra -Werror=return-type)
target_link_libraries(saildroid-binder-setup PRIVATE PkgConfig::GIO_UNIX)

add_executable(saildroid-permissions
  "${CMAKE_CURRENT_SOURCE_DIR}/permissions/saildroid-permissions-cli.cpp"
)
set_target_properties(saildroid-permissions PROPERTIES
  CXX_STANDARD 17
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF
)
target_compile_options(saildroid-permissions PRIVATE -O2 -Wall -Wextra -Werror=return-type)
target_link_libraries(saildroid-permissions PRIVATE PkgConfig::GIO_UNIX PkgConfig::LIBCRYPTO)

add_executable(saildroid-setup
  "${CMAKE_CURRENT_SOURCE_DIR}/commands/saildroid-setup.cpp"
)
set_target_properties(saildroid-setup PROPERTIES
  CXX_STANDARD 17
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF
)
target_compile_options(saildroid-setup PRIVATE -O2 -Wall -Wextra -Werror=return-type)
target_link_libraries(saildroid-setup PRIVATE PkgConfig::GIO_UNIX PkgConfig::LIBCRYPTO)

add_executable(saildroidctl
  "${CMAKE_CURRENT_SOURCE_DIR}/commands/saildroidctl.cpp"
)
set_target_properties(saildroidctl PROPERTIES
  CXX_STANDARD 17
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF
)
target_compile_options(saildroidctl PRIVATE -O2 -Wall -Wextra -Werror=return-type)
target_link_libraries(saildroidctl PRIVATE PkgConfig::GIO_UNIX PkgConfig::ZLIB)

add_executable(saildroid-containerd
  "${CMAKE_CURRENT_SOURCE_DIR}/container/saildroid-containerd.cpp"
  "${SD_SURF_CODE}"
  "${SD_SURF_HEADER}"
  "${SD_VP_CODE}"
  "${SD_VP_HEADER}"
)
set_target_properties(saildroid-containerd PROPERTIES
  CXX_STANDARD 17
  CXX_STANDARD_REQUIRED ON
  CXX_EXTENSIONS OFF
)
target_include_directories(saildroid-containerd PRIVATE "${SD_GENERATED_DIR}")
target_compile_definitions(saildroid-containerd PRIVATE
  SAILDROID_ENABLE_MALIIT_GDBUS=1
  SAILDROID_ENABLE_CARD_WAYLAND=1
  SAILDROID_ENABLE_CUTOUT_APK_SIGN=1
)
target_compile_options(saildroid-containerd PRIVATE -O2 -Wall -Wextra -Werror=return-type)
target_link_libraries(saildroid-containerd PRIVATE
  PkgConfig::GIO_UNIX
  PkgConfig::WAYLAND_CLIENT
  PkgConfig::LIBCRYPTO
  ZLIB::ZLIB
  ${CMAKE_DL_LIBS}
  Threads::Threads
)

if(SD_TARGET_ARCH STREQUAL "aarch64")
  add_library(gralloc-dmaheap SHARED
    "${CMAKE_CURRENT_SOURCE_DIR}/container/gralloc-dmaheap.c"
  )
  set_target_properties(gralloc-dmaheap PROPERTIES
    C_STANDARD 11
    C_STANDARD_REQUIRED ON
    PREFIX ""
    OUTPUT_NAME "gralloc.dmaheap"
  )
  target_compile_options(gralloc-dmaheap PRIVATE
    -O2 -fPIC -fno-stack-protector -fno-builtin -Wall -Wextra -Werror=return-type -mno-outline-atomics
  )
  target_link_options(gralloc-dmaheap PRIVATE
    -nostdlib -Wl,-z,defs -Wl,-soname,gralloc.dmaheap.so -Wl,--hash-style=gnu
  )

  # Freestanding Android Bionic EGL/GLES hardware GPU string normalizer shims.
  # Zero glibc symbols; link via tiny build-time SONAME stubs so Bionic resolves
  # all GLES calls directly from DT_NEEDED lib*_angle.so + libdl.so.
  set(SD_EGL_STUB_DIR "${CMAKE_CURRENT_BINARY_DIR}/egl-stubs")
  file(MAKE_DIRECTORY "${SD_EGL_STUB_DIR}")
  file(WRITE "${SD_EGL_STUB_DIR}/stub_dl.c" "void *dlopen(const char *f, int fl){(void)f;(void)fl;return 0;}\nvoid *dlsym(void *h, const char *s){(void)h;(void)s;return 0;}\nint dladdr(const void *a, void *i){(void)a;(void)i;return 0;}\n")
  file(WRITE "${SD_EGL_STUB_DIR}/stub_empty.c" "void _sd_stub_anchor(void){}\n")

  set(SD_EGL_OUT_LIST
    "${SD_OUTPUT_DIR}/libEGL_gpu.so"
    "${SD_OUTPUT_DIR}/libGLESv2_gpu.so"
    "${SD_OUTPUT_DIR}/libGLESv1_CM_gpu.so"
  )
  add_custom_command(
    OUTPUT ${SD_EGL_OUT_LIST}
    COMMAND "${CMAKE_C_COMPILER}" -shared -fPIC -nostdlib -Wl,-soname,libdl.so -Wl,--hash-style=gnu
      "${SD_EGL_STUB_DIR}/stub_dl.c" -o "${SD_EGL_STUB_DIR}/libdl.so"
    COMMAND "${CMAKE_C_COMPILER}" -shared -fPIC -nostdlib -Wl,-soname,libEGL_angle.so -Wl,--hash-style=gnu
      "${SD_EGL_STUB_DIR}/stub_empty.c" -o "${SD_EGL_STUB_DIR}/libEGL_angle.so"
    COMMAND "${CMAKE_C_COMPILER}" -shared -fPIC -nostdlib -Wl,-soname,libGLESv2_angle.so -Wl,--hash-style=gnu
      "${SD_EGL_STUB_DIR}/stub_empty.c" -o "${SD_EGL_STUB_DIR}/libGLESv2_angle.so"
    COMMAND "${CMAKE_C_COMPILER}" -shared -fPIC -nostdlib -Wl,-soname,libGLESv1_CM_angle.so -Wl,--hash-style=gnu
      "${SD_EGL_STUB_DIR}/stub_empty.c" -o "${SD_EGL_STUB_DIR}/libGLESv1_CM_angle.so"
    COMMAND "${CMAKE_C_COMPILER}" -O2 -fPIC -fno-stack-protector -fno-builtin -fno-omit-frame-pointer -Wall -Wextra -Werror=return-type -mno-outline-atomics
      -DSD_EGL_ROLE_EGL -shared -nostdlib -Wl,-z,defs -Wl,-soname,libEGL_gpu.so -Wl,--hash-style=gnu
      -Wl,--no-as-needed "${CMAKE_CURRENT_SOURCE_DIR}/container/egl-gpu-norm.c"
      "-L${SD_EGL_STUB_DIR}" -lEGL_angle -ldl -o "${SD_OUTPUT_DIR}/libEGL_gpu.so"
    COMMAND "${CMAKE_C_COMPILER}" -O2 -fPIC -fno-stack-protector -fno-builtin -fno-omit-frame-pointer -Wall -Wextra -Werror=return-type -mno-outline-atomics
      -DSD_EGL_ROLE_GLES2 -shared -nostdlib -Wl,-z,defs -Wl,-soname,libGLESv2_gpu.so -Wl,--hash-style=gnu
      -Wl,--no-as-needed "${CMAKE_CURRENT_SOURCE_DIR}/container/egl-gpu-norm.c"
      "-L${SD_EGL_STUB_DIR}" -lGLESv2_angle -ldl -o "${SD_OUTPUT_DIR}/libGLESv2_gpu.so"
    COMMAND "${CMAKE_C_COMPILER}" -O2 -fPIC -fno-stack-protector -fno-builtin -fno-omit-frame-pointer -Wall -Wextra -Werror=return-type -mno-outline-atomics
      -DSD_EGL_ROLE_GLES1 -shared -nostdlib -Wl,-z,defs -Wl,-soname,libGLESv1_CM_gpu.so -Wl,--hash-style=gnu
      -Wl,--no-as-needed "${CMAKE_CURRENT_SOURCE_DIR}/container/egl-gpu-norm.c"
      "-L${SD_EGL_STUB_DIR}" -lGLESv1_CM_angle -ldl -o "${SD_OUTPUT_DIR}/libGLESv1_CM_gpu.so"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/container/egl-gpu-norm.c"
    COMMENT "Building freestanding ARM64 EGL/GLES hardware string normalizer shims"
    VERBATIM
  )
  add_custom_target(egl-gpu-norm ALL DEPENDS ${SD_EGL_OUT_LIST})

  # Static zero-dependency ARM64 guest privileged fusion daemon (runs inside
  # AOSP 13/15 containers via SDHB v2 without Bionic/glibc dynamic linker deps).
  set(SD_GUESTD_OUT "${SD_OUTPUT_DIR}/saildroid-guestd")
  add_custom_command(
    OUTPUT "${SD_GUESTD_OUT}"
    COMMAND "${CMAKE_C_COMPILER}" -std=c11 -static -Os -Wall -Wextra -Werror=return-type
      -Wl,-s "${CMAKE_CURRENT_SOURCE_DIR}/container/saildroid-guestd.c" -o "${SD_GUESTD_OUT}"
    DEPENDS
      "${CMAKE_CURRENT_SOURCE_DIR}/container/saildroid-guestd.c"
      "${CMAKE_CURRENT_SOURCE_DIR}/container/sdhb-state-abi.h"
    COMMENT "Building static ARM64 saildroid-guestd container fusion daemon"
    VERBATIM
  )
  add_custom_target(saildroid-guestd ALL DEPENDS "${SD_GUESTD_OUT}")

  # Static ARM64 Android HIDL HAL services (ISensors@1.0 & IGnss@1.0) over /dev/hwbinder
  set(SD_SENSORS_HAL_OUT "${SD_OUTPUT_DIR}/saildroid-sensors-hal")
  add_custom_command(
    OUTPUT "${SD_SENSORS_HAL_OUT}"
    COMMAND "${CMAKE_C_COMPILER}" -std=c11 -static -Os -pthread -Wall -Wextra -Werror=return-type
      -Wl,-s "${CMAKE_CURRENT_SOURCE_DIR}/container/saildroid-sensors-hal.c" -o "${SD_SENSORS_HAL_OUT}"
    DEPENDS
      "${CMAKE_CURRENT_SOURCE_DIR}/container/saildroid-sensors-hal.c"
      "${CMAKE_CURRENT_SOURCE_DIR}/container/sd-hwbinder.h"
    COMMENT "Building static ARM64 saildroid-sensors-hal (ISensors@1.0)"
    VERBATIM
  )
  add_custom_target(saildroid-sensors-hal ALL DEPENDS "${SD_SENSORS_HAL_OUT}")

  set(SD_GNSS_HAL_OUT "${SD_OUTPUT_DIR}/saildroid-gnss-hal")
  add_custom_command(
    OUTPUT "${SD_GNSS_HAL_OUT}"
    COMMAND "${CMAKE_C_COMPILER}" -std=c11 -static -Os -pthread -Wall -Wextra -Werror=return-type
      -Wl,-s "${CMAKE_CURRENT_SOURCE_DIR}/container/saildroid-gnss-hal.c" -o "${SD_GNSS_HAL_OUT}"
    DEPENDS
      "${CMAKE_CURRENT_SOURCE_DIR}/container/saildroid-gnss-hal.c"
      "${CMAKE_CURRENT_SOURCE_DIR}/container/sd-hwbinder.h"
    COMMENT "Building static ARM64 saildroid-gnss-hal (IGnss@1.0)"
    VERBATIM
  )
  add_custom_target(saildroid-gnss-hal ALL DEPENDS "${SD_GNSS_HAL_OUT}")

  set(SD_VIBRATOR_HAL_OUT "${SD_OUTPUT_DIR}/saildroid-vibrator-hal")
  add_custom_command(
    OUTPUT "${SD_VIBRATOR_HAL_OUT}"
    COMMAND "${CMAKE_C_COMPILER}" -std=c11 -static -Os -pthread -Wall -Wextra -Werror=return-type
      -Wl,-s "${CMAKE_CURRENT_SOURCE_DIR}/container/saildroid-vibrator-hal.c" -o "${SD_VIBRATOR_HAL_OUT}"
    DEPENDS
      "${CMAKE_CURRENT_SOURCE_DIR}/container/saildroid-vibrator-hal.c"
      "${CMAKE_CURRENT_SOURCE_DIR}/container/sd-hwbinder.h"
    COMMENT "Building static ARM64 saildroid-vibrator-hal (IVibrator@1.0)"
    VERBATIM
  )
  add_custom_target(saildroid-vibrator-hal ALL DEPENDS "${SD_VIBRATOR_HAL_OUT}")

  set(SD_FINGERPRINT_HAL_OUT "${SD_OUTPUT_DIR}/saildroid-fingerprint-hal")
  add_custom_command(
    OUTPUT "${SD_FINGERPRINT_HAL_OUT}"
    COMMAND "${CMAKE_C_COMPILER}" -std=c11 -static -Os -pthread -Wall -Wextra -Werror=return-type
      -Wl,-s "${CMAKE_CURRENT_SOURCE_DIR}/container/saildroid-fingerprint-hal.c" -o "${SD_FINGERPRINT_HAL_OUT}"
    DEPENDS
      "${CMAKE_CURRENT_SOURCE_DIR}/container/saildroid-fingerprint-hal.c"
      "${CMAKE_CURRENT_SOURCE_DIR}/container/sd-hwbinder.h"
    COMMENT "Building static ARM64 saildroid-fingerprint-hal (IBiometricsFingerprint@2.1)"
    VERBATIM
  )
  add_custom_target(saildroid-fingerprint-hal ALL DEPENDS "${SD_FINGERPRINT_HAL_OUT}")
endif()
