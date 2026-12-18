cmake_minimum_required(VERSION 3.13)
project(runner LANGUAGES CXX)

# Define the application target. To change its name, change BINARY_NAME in the
# top-level CMakeLists.txt, not the value here, or `flutter run` will no longer
# work.
#
# Any new source files that you add to the application should be added here.
find_program(GLIB_COMPILE_RESOURCES glib-compile-resources REQUIRED)
set(APP_RESOURCE_SOURCE "${CMAKE_CURRENT_BINARY_DIR}/app_resources.cc")
add_custom_command(OUTPUT ${APP_RESOURCE_SOURCE}
  COMMAND ${GLIB_COMPILE_RESOURCES} --generate-source
    --target=${APP_RESOURCE_SOURCE}
    --sourcedir=${CMAKE_CURRENT_SOURCE_DIR}/resources
    ${CMAKE_CURRENT_SOURCE_DIR}/resources/app.gresource.xml
  DEPENDS resources/app.gresource.xml resources/icon.png
  VERBATIM)
add_executable(${BINARY_NAME}
  ${APP_RESOURCE_SOURCE}
  "main.cc"
  "my_application.cc"
  "local_media_indicator.cc"
  "local_media_presentation.cc"
  "voice_memo_window.cc"
  "../native/voice_memo_take.cc"
  "../native/voice_memo_input.cc"
  "../native/monitor_codec_process.cc"
  "../native/monitor_recording_ipc.cc"
  "../native/monitor_recording_program.cc"
  "../native/monitor_recording_support.cc"
  "${FLUTTER_MANAGED_DIR}/generated_plugin_registrant.cc"
)

# Apply the standard set of build settings. This can be removed for applications
# that need different build settings.
apply_standard_settings(${BINARY_NAME})
# This runner owns the shared scoped-media kernel (std::optional/weak_from_this).
# Keep the C++17 requirement local; unrelated plugin compilation is unchanged.
target_compile_features(${BINARY_NAME} PRIVATE cxx_std_17)

# Add preprocessor definitions for the application ID.
add_definitions(-DAPPLICATION_ID="${APPLICATION_ID}")

# Add dependency libraries. Add any application-specific dependencies here.
target_link_libraries(${BINARY_NAME} PRIVATE flutter)
target_link_libraries(${BINARY_NAME} PRIVATE PkgConfig::GTK)

target_include_directories(${BINARY_NAME} PRIVATE "${CMAKE_SOURCE_DIR}"
  "${CMAKE_CURRENT_SOURCE_DIR}/../..")
