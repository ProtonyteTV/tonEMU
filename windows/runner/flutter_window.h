#ifndef RUNNER_FLUTTER_WINDOW_H_
#define RUNNER_FLUTTER_WINDOW_H_

#include <flutter/dart_project.h>
#include <flutter/flutter_view_controller.h>
#include <flutter/plugin_registrar_windows.h>

#include <memory>

#include "tonemu_plugin.h"
#include "win32_window.h"

// A window that does nothing but host a Flutter view.
class FlutterWindow : public Win32Window {
 public:
  // Creates a new FlutterWindow hosting a Flutter view running |project|.
  explicit FlutterWindow(const flutter::DartProject& project);
  virtual ~FlutterWindow();

 protected:
  // Win32Window:
  bool OnCreate() override;
  void OnDestroy() override;
  LRESULT MessageHandler(HWND window, UINT const message, WPARAM const wparam,
                         LPARAM const lparam) noexcept override;

 private:
  // The project to run.
  flutter::DartProject project_;

  // The Flutter instance hosted by this window.
  std::unique_ptr<flutter::FlutterViewController> flutter_controller_;

  // Registrar that owns the messenger + texture registrar the plugin uses (declared between the
  // controller and the plugin: destroyed after the plugin, before the engine).
  std::unique_ptr<flutter::PluginRegistrarWindows> tonemu_registrar_;

  // tonEMU native core ("com.jedplatforms.jedEmu/core" channel). Declared AFTER the controller so
  // it is destroyed before the engine.
  std::unique_ptr<tonemu::TonEmuPlugin> tonemu_plugin_;
};

#endif  // RUNNER_FLUTTER_WINDOW_H_