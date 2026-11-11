# The old prebuilt SDK aborts when its default audio module cannot initialize.
# Build the pinned source correction; never fall back to that prebuilt library.
if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR CMAKE_CROSSCOMPILING
    OR FLUTTER_TARGET_PLATFORM_SYSROOT)
  message(FATAL_ERROR "The source-built WebRTC SDK requires native Linux")
endif()
find_package(Python3 3.10 REQUIRED COMPONENTS Interpreter)
get_filename_component(NONET_LINUX_SDK_PROJECT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(NONET_LINUX_SDK_CACHE "${CMAKE_BINARY_DIR}/nonet_compat/webrtc-sdk")
set(NONET_WEBRTC_LINUX_SDK "$ENV{NONET_WEBRTC_LINUX_SDK}" CACHE PATH "Optional verified source-built Linux WebRTC SDK")
mark_as_advanced(NONET_WEBRTC_LINUX_SDK)
if("$ENV{NONET_WEBRTC_LINUX_REQUIRE_SDK}" STREQUAL "1" AND NOT NONET_WEBRTC_LINUX_SDK)
  message(FATAL_ERROR "This CI build requires the verified WebRTC artifact; source rebuilding is forbidden in the application job")
endif()
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/nonet_compat")
set(NONET_LINUX_SDK_ARGS --cache "${NONET_LINUX_SDK_CACHE}")
if(NONET_WEBRTC_LINUX_SDK)
  list(APPEND NONET_LINUX_SDK_ARGS --sdk "${NONET_WEBRTC_LINUX_SDK}")
endif()
execute_process(
  COMMAND "${Python3_EXECUTABLE}" "${NONET_LINUX_SDK_PROJECT}/tool/native/prepare_linux_webrtc.py"
    ${NONET_LINUX_SDK_ARGS}
  WORKING_DIRECTORY "${NONET_LINUX_SDK_PROJECT}"
  RESULT_VARIABLE NONET_LINUX_SDK_RESULT OUTPUT_VARIABLE NONET_LINUX_SDK_CONFIG
  ERROR_VARIABLE NONET_LINUX_SDK_ERROR OUTPUT_STRIP_TRAILING_WHITESPACE)
if(NOT NONET_LINUX_SDK_RESULT STREQUAL "0")
  message(FATAL_ERROR "Linux WebRTC preparation failed: ${NONET_LINUX_SDK_ERROR}")
endif()
get_filename_component(NONET_LINUX_SDK_CONFIG_DIR "${NONET_LINUX_SDK_CONFIG}" DIRECTORY)
if(NOT NONET_LINUX_SDK_CONFIG_DIR STREQUAL "${NONET_LINUX_SDK_CACHE}/results"
    OR NOT EXISTS "${NONET_LINUX_SDK_CONFIG}")
  message(FATAL_ERROR "WebRTC preparation returned an invalid build configuration")
endif()
include("${NONET_LINUX_SDK_CONFIG}")
if(NOT NONET_LINUX_SDK_CPU STREQUAL NONET_SDK_ARCH)
  message(FATAL_ERROR "The prepared WebRTC SDK does not match the requested native CPU")
endif()
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${NONET_LINUX_SDK_INPUTS})
add_custom_target(nonet_linux_webrtc_sdk ALL
  COMMAND "${CMAKE_COMMAND}" -P "${NONET_LINUX_SDK_VERIFY}"
  COMMENT "Verifying the source-built Linux WebRTC SDK" VERBATIM)
set_property(TARGET nonet_linux_webrtc_sdk PROPERTY NONET_SDK_ROOT "${NONET_LINUX_SDK_ROOT}")
install(SCRIPT "${NONET_LINUX_SDK_VERIFY}" COMPONENT Runtime)

# The caller installs these after Flutter has cleaned its bundle. The SDK's
# shared library remains in the normal plugin bundle; these are its sources,
# configuration and original attributions, not another loader search path.
function(nonet_install_linux_webrtc destination)
  get_target_property(sdk nonet_linux_webrtc_sdk NONET_SDK_ROOT)
  install(DIRECTORY "${sdk}/licenses" "${sdk}/recipes" "${sdk}/configuration"
    DESTINATION "${destination}" COMPONENT Runtime)
  install(FILES "${sdk}/manifest.json" "${sdk}/sdk-complete.json"
    DESTINATION "${destination}" COMPONENT Runtime)
endfunction()
