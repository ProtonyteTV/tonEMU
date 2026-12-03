# Hooking tonemu_core into the Flutter Windows runner

## 1. Files
Copy this folder's `src/` to `windows/runner/tonemu_core/src/` and `libretro.h`
(libretro-common/include/libretro.h) to `windows/third_party/libretro/libretro.h`.

## 2. windows/runner/CMakeLists.txt  (paste AFTER the add_executable(...) block)
```cmake
add_library(tonemu_core STATIC
  "tonemu_core/src/core_options.cpp"
  "tonemu_core/src/system_profile_writer.cpp"
  "tonemu_core/src/libretro_host.cpp"
  "tonemu_core/src/tonemu_plugin.cpp"
)
target_compile_features(tonemu_core PUBLIC cxx_std_17)
target_compile_definitions(tonemu_core PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
target_include_directories(tonemu_core PUBLIC
  "${CMAKE_CURRENT_SOURCE_DIR}/tonemu_core/src"
  "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/libretro")
target_link_libraries(tonemu_core PUBLIC flutter flutter_wrapper_app xinput windowscodecs ole32 shell32 uuid)
target_link_libraries(${BINARY_NAME} PRIVATE tonemu_core)
```

## 3. windows/runner/flutter_window.h
```cpp
#include "tonemu_plugin.h"
...
  std::unique_ptr<tonemu::TonEmuPlugin> tonemu_plugin_;   // declare AFTER flutter_controller_
```

## 4. windows/runner/flutter_window.cpp  (in OnCreate(), right after RegisterPlugins(...))
```cpp
  tonemu_plugin_ = std::make_unique<tonemu::TonEmuPlugin>(
      flutter_controller_->engine()->messenger(),
      flutter_controller_->engine()->texture_registrar());
```
and in OnDestroy() add `tonemu_plugin_ = nullptr;` before `flutter_controller_ = nullptr;`.

## 5. Cores
Put the Windows x64 DLLs next to the exe in a `cores` folder:
`build\windows\x64\runner\Release\cores\mgba_libretro.dll` (and `Debug\cores` for flutter run).
Names come from the Android ones: libmgba_libretro_android.so -> mgba_libretro.dll,
libmupen64plus_next_gles3_libretro_android.so -> mupen64plus_next_libretro.dll.

## 6. Dart
See DART_CHANGES.md.
