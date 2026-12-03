// Windows side of the "com.jedplatforms.jedEmu/core" method channel (replaces MainActivity.java +
// EmulatorViewFactory.java). Owns the Flutter texture the game is drawn into and the gamepad poller.
// Register it from windows/runner/flutter_window.cpp (see README).
#ifndef TONEMU_PLUGIN_H_
#define TONEMU_PLUGIN_H_

#include <flutter/binary_messenger.h>
#include <flutter/texture_registrar.h>
#include <memory>

namespace tonemu {

class TonEmuPlugin {
public:
    TonEmuPlugin(flutter::BinaryMessenger* messenger, flutter::TextureRegistrar* textures);
    ~TonEmuPlugin();
    TonEmuPlugin(const TonEmuPlugin&) = delete;
    TonEmuPlugin& operator=(const TonEmuPlugin&) = delete;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace tonemu

#endif // TONEMU_PLUGIN_H_