cmake_minimum_required(VERSION 3.14)
project(runner LANGUAGES CXX)

# Define the application target. To change its name, change BINARY_NAME in the
# top-level CMakeLists.txt, not the value here, or `flutter run` will no longer
# work.
#
# Any new source files that you add to the application should be added here.
add_executable(${BINARY_NAME} WIN32
  "flutter_window.cpp"
  "main.cpp"
  "utils.cpp"
  "win32_window.cpp"
  "${FLUTTER_MANAGED_DIR}/generated_plugin_registrant.cc"
  "Runner.rc"
  "runner.exe.manifest"
)

# Apply the standard set of build settings. This can be removed for applications
# that need different build settings.
apply_standard_settings(${BINARY_NAME})

# Add preprocessor definitions for the build version.
target_compile_definitions(${BINARY_NAME} PRIVATE "FLUTTER_VERSION=\"${FLUTTER_VERSION}\"")
target_compile_definitions(${BINARY_NAME} PRIVATE "FLUTTER_VERSION_MAJOR=${FLUTTER_VERSION_MAJOR}")
target_compile_definitions(${BINARY_NAME} PRIVATE "FLUTTER_VERSION_MINOR=${FLUTTER_VERSION_MINOR}")
target_compile_definitions(${BINARY_NAME} PRIVATE "FLUTTER_VERSION_PATCH=${FLUTTER_VERSION_PATCH}")
target_compile_definitions(${BINARY_NAME} PRIVATE "FLUTTER_VERSION_BUILD=${FLUTTER_VERSION_BUILD}")

# Disable Windows macros that collide with C++ standard library functions.
target_compile_definitions(${BINARY_NAME} PRIVATE "NOMINMAX")

# Add dependency libraries and include directories. Add any application-specific
# dependencies here.
target_link_libraries(${BINARY_NAME} PRIVATE flutter flutter_wrapper_app flutter_wrapper_plugin)
target_link_libraries(${BINARY_NAME} PRIVATE "dwmapi.lib")
target_include_directories(${BINARY_NAME} PRIVATE "${CMAKE_SOURCE_DIR}")

# Run the Flutter tool portions of the build. This must not be removed.
add_dependencies(${BINARY_NAME} flutter_assemble)

# ───────────────────────── tonEMU native core (added) ─────────────────────────
# libretro.h may sit in windows/third_party/libretro/ or directly in windows/third_party/.
# The first folder that contains it is used; if neither does, configuring stops with a clear message.
set(TONEMU_LIBRETRO_INC "")
foreach(_cand
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/libretro"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party")
  if(NOT TONEMU_LIBRETRO_INC AND EXISTS "${_cand}/libretro.h")
    set(TONEMU_LIBRETRO_INC "${_cand}")
  endif()
endforeach()
if(NOT TONEMU_LIBRETRO_INC)
  message(FATAL_ERROR
    "libretro.h not found. Put it in windows/third_party/ or windows/third_party/libretro/")
endif()

# `flutter run` builds Debug: /Od + /RTC1 + /JMC make the per-frame pixel loops (frame copy, flip,
# colour conversion, filters) many times slower than Release, so a game that is fine in --release
# stutters in debug. Optimise the native code even there. /RTC1 cannot be combined with /O2, so it is
# removed from the Debug flags of this directory (the runner exe and tonemu_core).
if(MSVC)
  foreach(_v CMAKE_CXX_FLAGS_DEBUG CMAKE_C_FLAGS_DEBUG)
    string(REGEX REPLACE "/RTC[1csu]+" "" ${_v} "${${_v}}")
    string(REGEX REPLACE "/Ob0" "" ${_v} "${${_v}}")
    string(REGEX REPLACE "/Od" "" ${_v} "${${_v}}")
  endforeach()
endif()

# Vulkan (optional). Needs <vulkan/vulkan.h> (Khronos Vulkan-Headers: put the "vulkan" folder in
# windows/third_party/ or windows/third_party/vulkan/, or install the Vulkan SDK) and libretro_vulkan.h next to
# libretro.h. Without them the app still builds, just without the Vulkan renderer. vulkan-1.dll is loaded at run time.
set(TONEMU_VULKAN_INC "")
# An unzipped "Vulkan-Headers-main" (or similar) folder dropped into third_party also works.
file(GLOB _tonemu_vkh "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/Vulkan-Headers*/include")
foreach(_cand
    ${_tonemu_vkh}
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/libretro"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/vulkan"
    "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/Vulkan-Headers/include"
    "$ENV{VULKAN_SDK}/Include")
  if(NOT TONEMU_VULKAN_INC AND EXISTS "${_cand}/vulkan/vulkan.h")
    set(TONEMU_VULKAN_INC "${_cand}")
  endif()
endforeach()
if(TONEMU_VULKAN_INC AND EXISTS "${TONEMU_LIBRETRO_INC}/libretro_vulkan.h")
  message(STATUS "tonEMU: Vulkan renderer enabled (headers: ${TONEMU_VULKAN_INC})")
else()
  message(WARNING "tonEMU: Vulkan renderer DISABLED.\n"
    "  vulkan/vulkan.h found:      ${TONEMU_VULKAN_INC}  (empty = NOT found; expected windows/third_party/vulkan/vulkan.h)\n"
    "  libretro_vulkan.h expected: ${TONEMU_LIBRETRO_INC}/libretro_vulkan.h")
  if(EXISTS "${TONEMU_LIBRETRO_INC}/libretro_vulkan.h")
    message(STATUS "tonEMU: libretro_vulkan.h is present")
  else()
    message(STATUS "tonEMU: libretro_vulkan.h is MISSING from ${TONEMU_LIBRETRO_INC}")
  endif()
  set(TONEMU_VULKAN_INC "")
endif()

add_library(tonemu_core STATIC
  "tonemu_core/src/core_options.cpp"
  "tonemu_core/src/system_profile_writer.cpp"
  "tonemu_core/src/libretro_host.cpp"
  "tonemu_core/src/tonemu_plugin.cpp"
)
target_compile_features(tonemu_core PUBLIC cxx_std_17)
if(MSVC)
  # The sources contain UTF-8 comments; without this MSVC decodes them with the system code page (C4819).
  target_compile_options(tonemu_core PRIVATE /utf-8)
  target_compile_options(tonemu_core PRIVATE $<$<CONFIG:Debug>:/O2 /Ob2 /Oi /JMC->)
endif()
target_compile_definitions(tonemu_core PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS UNICODE _UNICODE)
target_include_directories(tonemu_core PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/tonemu_core/src"
  "${TONEMU_LIBRETRO_INC}")
target_link_libraries(tonemu_core PUBLIC
  flutter flutter_wrapper_app flutter_wrapper_plugin xinput windowscodecs ole32 shell32 uuid winmm opengl32 gdi32 user32)
if(TONEMU_VULKAN_INC)
  target_include_directories(tonemu_core PRIVATE "${TONEMU_VULKAN_INC}")
  target_compile_definitions(tonemu_core PRIVATE TONEMU_VULKAN VK_NO_PROTOTYPES)
endif()
target_link_libraries(${BINARY_NAME} PRIVATE tonemu_core)

# ───────────────────────── libretro core DLLs ─────────────────────────
# Put the *_libretro.dll files in windows/cores/. They are copied to <exe folder>/cores/ on EVERY
# build (also when the exe itself did not need relinking), which is where the app loads them from.
set(TONEMU_CORES_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../cores")
file(MAKE_DIRECTORY "${TONEMU_CORES_DIR}") # so the copy below never fails on a missing folder
add_custom_target(tonemu_copy_cores ALL
  COMMAND ${CMAKE_COMMAND} -E copy_directory
    "${TONEMU_CORES_DIR}"
    "$<TARGET_FILE_DIR:${BINARY_NAME}>/cores"
  COMMENT "Copying libretro cores")
# No add_dependencies(${BINARY_NAME} ...) here: $<TARGET_FILE_DIR:xemu> above already makes this
# target depend on the exe, and the reverse dependency would form a cycle.