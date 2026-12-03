# tonemu_core (C++ port of the Android Java layer)

| Java | C++ | Status |
|---|---|---|
| FileUtil, GameSession.writeAtomically | src/file_util.h | done, tested |
| CoreOptions | src/core_options.{h,cpp} | done, tested |
| SystemProfileWriter | src/system_profile_writer.{h,cpp} | done, tested |
| GameSession (SRAM / .bak) | src/sram_saver.h | done, tested |
| GLRetroView + GameSession run loop, Ps1Support, SaturnSupport, VideoAspect | src/libretro_host.{h,cpp} | written, syntax-checked only (needs real libretro.h, Windows run) |
| BiosZipInstaller, PpssppAssetsInstaller | todo (needs a zip lib, e.g. miniz) | |
| EmulatorViewFactory / MainActivity | todo: Flutter Windows plugin (method channel + Texture) | |
| ScreenMirror, TimeZoneSync, DeviceInfo, ApkInstaller, DocumentsProvider, LegacyFolderImporter | not needed on Windows | |
