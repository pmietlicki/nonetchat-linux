# Build and install the independent codec process, never its libraries in the
# Flutter/plugin link graph. The runtime resolves only its own lib/ via RPATH.
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR CMAKE_CROSSCOMPILING
    OR FLUTTER_TARGET_PLATFORM_SYSROOT)
  message(FATAL_ERROR "The recording helper currently requires a native Linux build")
endif()
find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)
get_filename_component(NONET_RECORDING_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(NONET_RECORDING_CACHE "${CMAKE_CURRENT_BINARY_DIR}/nonet_compat/recording")
set(NONET_RECORDING_SDK "" CACHE PATH "Optional verified header-bearing recording SDK v2")
set(NONET_RECORDING_NASM "" CACHE FILEPATH "Optional native NASM executable")
set(NONET_RECORDING_FFMPEG_ARCHIVE "" CACHE FILEPATH "Optional exact pinned FFmpeg source archive")
set(NONET_RECORDING_VPX_ARCHIVE "" CACHE FILEPATH "Optional exact pinned libvpx source archive")
mark_as_advanced(NONET_RECORDING_SDK NONET_RECORDING_NASM
  NONET_RECORDING_FFMPEG_ARCHIVE NONET_RECORDING_VPX_ARCHIVE)
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/nonet_compat")
set(NONET_RECORDING_ARGS --cache "${NONET_RECORDING_CACHE}")
if(NONET_RECORDING_SDK)
  list(APPEND NONET_RECORDING_ARGS --sdk "${NONET_RECORDING_SDK}")
else()
  if(NONET_RECORDING_NASM)
    list(APPEND NONET_RECORDING_ARGS --nasm "${NONET_RECORDING_NASM}")
  endif()
  if(NONET_RECORDING_FFMPEG_ARCHIVE)
    list(APPEND NONET_RECORDING_ARGS --ffmpeg-archive "${NONET_RECORDING_FFMPEG_ARCHIVE}")
  endif()
  if(NONET_RECORDING_VPX_ARCHIVE)
    list(APPEND NONET_RECORDING_ARGS --vpx-archive "${NONET_RECORDING_VPX_ARCHIVE}")
  endif()
endif()
execute_process(
  COMMAND "${Python3_EXECUTABLE}" "${NONET_RECORDING_ROOT}/tool/native/prepare_linux_recording.py"
    ${NONET_RECORDING_ARGS}
  WORKING_DIRECTORY "${NONET_RECORDING_ROOT}"
  RESULT_VARIABLE NONET_RECORDING_RESULT OUTPUT_VARIABLE NONET_RECORDING_CONFIG
  ERROR_VARIABLE NONET_RECORDING_ERROR OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT NONET_RECORDING_RESULT STREQUAL "0")
  message(FATAL_ERROR "Recording helper preparation failed: ${NONET_RECORDING_ERROR}")
endif()
get_filename_component(NONET_RECORDING_CONFIG_DIR "${NONET_RECORDING_CONFIG}" DIRECTORY)
if(NOT NONET_RECORDING_CONFIG_DIR STREQUAL "${NONET_RECORDING_CACHE}/results"
    OR NOT EXISTS "${NONET_RECORDING_CONFIG}")
  message(FATAL_ERROR "Recording helper returned an invalid build configuration")
endif()
include("${NONET_RECORDING_CONFIG}")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${NONET_RECORDING_BUILD_INPUTS})

add_custom_target(nonet_recording_runtime ALL
  COMMAND "${CMAKE_COMMAND}" -P "${NONET_RECORDING_VERIFY_SCRIPT}"
  COMMENT "Verifying the private Linux recording runtime" VERBATIM)
add_library(nonet_recording_configuration INTERFACE)
target_include_directories(nonet_recording_configuration INTERFACE "${NONET_RECORDING_PARENT_INCLUDE}")
add_dependencies(nonet_recording_configuration nonet_recording_runtime)
target_link_libraries(${BINARY_NAME} PRIVATE nonet_recording_configuration)
target_link_libraries(flutter_webrtc_plugin PRIVATE nonet_recording_configuration)

# This declaration intentionally precedes the parent project's bundle removal.
# A direct cmake --install must also refuse corrupt inputs without erasing the
# existing bundle. The actual copy is declared after that removal by the caller.
install(SCRIPT "${NONET_RECORDING_VERIFY_SCRIPT}" COMPONENT Runtime)
function(nonet_install_recording destination)
  install(DIRECTORY "${NONET_RECORDING_RUNTIME}/" DESTINATION "${destination}"
    USE_SOURCE_PERMISSIONS COMPONENT Runtime)
endfunction()
