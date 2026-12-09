#pragma once
#include "file_util.h"
#include "sram_saver.h"
#include "libretro.h"
#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace tonemu {

struct RunState;   // per-run handshake between stop() and the emulation thread (see .cpp)
class CoreThread;  // the one thread that makes every call into the core (see .cpp)
class VkFrontend;  // Vulkan context for cores that ask for RETRO_HW_CONTEXT_VULKAN (hw_render_vk.h)

class LibretroHost {
public:
    static LibretroHost& instance();

    struct Dirs { fs::path system, saves; };

    /** Loads the core DLL, calls retro_init. */
    bool loadCore(const fs::path& dll, const Dirs& dirs, std::string* err);
    /** Loads the ROM (+ battery save from sramPath). Call after setVariable()s you want applied at boot. */
    bool loadGame(const fs::path& rom, const fs::path& sramPath, std::string* err);
    void start();                       // spawns the emulation thread
    void stop();                        // joins it, saves SRAM, unloads core + DLL (always safe to call)
    bool isRunning() const { return running_; }
    /** True when stop() had to give up on an emulation thread stuck inside the core (retro_run never
     *  returned). The core DLL is then deliberately leaked and cannot be loaded again until the app is
     *  restarted; loadCore() of OTHER cores still works. Cleared by the next successful loadCore(). */
    bool coreHung() const { return coreHung_; }
    /** Called on the emulation thread when the loop ends BY ITSELF (core crash, core SHUTDOWN, no GL
     *  context), never when stop() asked for it. Set once, before loadCore(). */
    std::function<void()> onCoreStopped;

    void setPaused(bool paused);        // pausing also flushes the battery save
    /** Thread-safe. Applied between frames; the core sees it through GET_VARIABLE_UPDATE. */
    void setVariable(const std::string& key, const std::string& value);
    void post(std::function<void()> task);

    // Input (thread-safe, lock-free). id = RETRO_DEVICE_ID_JOYPAD_*.
    void setButton(unsigned port, unsigned id, bool pressed);
    void setAxis(unsigned port, unsigned index, unsigned id, int16_t value); // index: 0 left, 1 right; id: 0 X, 1 Y
    void setPointer(int16_t x, int16_t y, bool down);                        // -32768..32767 (melonDS touch, ...)
    void setControllerType(unsigned port, unsigned device);                  // e.g. 261 PS1 DualShock, 1 Saturn pad

    // Video / audio for the Flutter side.
    bool copyFrame(std::vector<uint8_t>& rgba, int& w, int& h); // false until the first frame
    double aspect() const { return aspect_; }                    // video aspect, like VideoAspect.java
    double fps() const { return fps_; }
    double frameAspect();                                        // width / height of the last frame actually drawn, 0 = none yet
    double sampleRate() const { return sampleRate_; }
    size_t popAudio(int16_t* out, size_t frames);                // stereo; fills silence on underrun

    // States (run on the emulation thread; block until done).
    bool saveState(const fs::path& file);
    bool loadState(const fs::path& file);
    /** Non-blocking versions: the emulation thread only pays for retro_serialize / retro_unserialize, the file
     *  write (fsync) and read happen on a background I/O thread. done(ok) is called exactly once, from another
     *  thread, also when the game stops first (ok = false). */
    void saveStateAsync(const fs::path& file, std::function<void(bool)> done);
    void loadStateAsync(const fs::path& file, std::function<void(bool)> done);
    /** Size in bytes of one save state (retro_serialize_size, asked on the emulation thread). done(0) = not
     *  known / not running. Called exactly once, from the emulation thread or the caller's thread. */
    void stateSizeAsync(std::function<void(size_t)> done);

    /** Real play time: only counts while running and not paused. */
    int64_t playTimeMs() const;

    uint64_t frameSeq() const { return frameSeq_; }    // bumps on every new frame (drives the Flutter texture)
    /** Sleeps until frameSeq() differs from `seen` (or timeoutMs passed) and returns it: no polling. */
    uint64_t waitFrame(uint64_t seen, int timeoutMs);
    bool hasFrame();                                   // true once the core has drawn a frame ("ready")
    void reset();                                      // retro_reset on the emulation thread
    struct CheatEntry { int index; bool enabled; std::string code; };
    void applyCheat(const CheatEntry& c);              // one cheat, WITHOUT resetting the others
    void setCheats(std::vector<CheatEntry> cheats);    // retro_cheat_reset + retro_cheat_set (if the core has them)
    void setSpeed(int x) { speed_ = std::max(1, std::min(8, x)); }  // fast-forward multiplier (audio is dropped above 1x)
    void setMuted(bool m) { muted_ = m; }
    const std::string& coreName() const { return coreName_; }
    /** What the running game draws with: "Vulkan · <GPU>", "OpenGL" or "Software". */
    std::string rendererName();
    bool isPaused() const { return paused_; }

    struct OptionInfo { std::string key, description, value; };  // description: "Label; a|b|c"
    std::vector<OptionInfo> options();

private:
    LibretroHost();
    ~LibretroHost();

    struct Api;                                   // function pointers, defined in the .cpp
    struct HwState;                               // OpenGL context for hardware-rendering cores (Windows)
    std::unique_ptr<HwState> hw_;
    std::unique_ptr<VkFrontend> vk_;              // Vulkan: instance / device / readback (null until a core asks)
    retro_hw_render_callback vkCb_{};             // the core's own copy: context_reset / context_destroy
    bool vkWanted_ = false, vkResetDone_ = false; // SET_HW_RENDER chose Vulkan / context_reset was called
    void ensureVk();
    static uintptr_t RETRO_CALLCONV hwFboCb();
    static retro_proc_address_t RETRO_CALLCONV hwProcCb(const char* sym);
    bool hwSetup(retro_hw_render_callback* cb);   // SET_HW_RENDER: creates the context (current on the caller)
    bool hwAttach();                              // emulation thread: make current, FBO, context_reset
    bool hwDetach();                              // stop(): make current, context_destroy (false = the core crashed in it)
    std::unique_ptr<Api> api_;
    void* lib_ = nullptr;

    // libretro callbacks (static trampolines to instance())
    static bool RETRO_CALLCONV envCb(unsigned cmd, void* data);
    static void RETRO_CALLCONV videoCb(const void* data, unsigned w, unsigned h, size_t pitch);
    static void RETRO_CALLCONV audioCb(int16_t l, int16_t r);
    static size_t RETRO_CALLCONV audioBatchCb(const int16_t* data, size_t frames);
    static void RETRO_CALLCONV pollCb();
    static int16_t RETRO_CALLCONV inputCb(unsigned port, unsigned device, unsigned index, unsigned id);

    bool onEnv(unsigned cmd, void* data);
    void onVideo(const void* data, unsigned w, unsigned h, size_t pitch);
    int16_t onInput(unsigned port, unsigned device, unsigned index, unsigned id);
    void loop(std::shared_ptr<RunState> rs);
    void drainTasks();
    void applyPendingVars();
    void saveSram(bool async);
    void loadSram();
    void updateAv(const retro_system_av_info& av);

    std::string coreName_;
    Dirs dirs_;
    std::string systemUtf8_, savesUtf8_;
    std::vector<uint8_t> romData_;
    std::string romPathUtf8_;
    std::unique_ptr<SramSaver> saver_;
    bool gameLoaded_ = false;
    std::string hwError_;                          // why SET_HW_RENDER was refused (shown if load_game fails)

    // variables
    std::mutex varMutex_;
    std::map<std::string, std::string> vars_;      // what GET_VARIABLE answers (emulation thread only after start)
    std::map<std::string, std::string> pending_;   // from the UI
    std::atomic<bool> varsDirty_{false};
    std::vector<std::pair<std::string, std::string>> optionDefs_; // key, raw "Label; a|b|c" (varMutex_)
    std::atomic<uint64_t> frameSeq_{0};
    std::atomic<int> speed_{1};
    std::atomic<bool> muted_{false};

    std::mutex taskMutex_;
    std::vector<std::function<void()>> tasks_;

    std::unique_ptr<CoreThread> core_;             // init / load_game / run / unload / deinit all run on it
    std::shared_ptr<RunState> run_;                // handshake of the current / last emulation thread
    std::string corePath_;                         // normalised + lower-cased path of the loaded core
    std::vector<std::string> hungCores_;           // cores that were abandoned: never load them again
    std::atomic<bool> coreHung_{false};
    std::atomic<uint64_t> epoch_{0};               // bumped by stop(): state tasks of an earlier game are dropped
    std::atomic<bool> running_{false}, paused_{false}, shutdownRequested_{false};
    std::atomic<bool> crashed_{false};             // the core crashed inside retro_run / a guarded call: stop calling into it

    // video
    std::mutex frameMutex_;
    std::condition_variable frameCv_;              // notified (after frameMutex_ is released) on every new frame
    std::vector<uint8_t> frame_;
    std::vector<uint8_t> spare_;                   // recycled frame buffer (emulation thread only)
    int frameW_ = 0, frameH_ = 0;
    retro_pixel_format pixFmt_ = RETRO_PIXEL_FORMAT_0RGB1555;
    std::atomic<double> aspect_{4.0 / 3.0}, fps_{60.0}, sampleRate_{44100.0};

    // audio ring (interleaved stereo)
    std::mutex audioMutex_;
    std::vector<int16_t> ring_;
    size_t ringRead_ = 0, ringCount_ = 0; // in samples

    // input
    std::atomic<uint32_t> buttons_[2];
    std::atomic<int16_t> axes_[2][2][2];
    std::atomic<int16_t> ptrX_{0}, ptrY_{0};
    std::atomic<bool> ptrDown_{false};
    std::map<unsigned, unsigned> controllerTypes_;

    // play time
    std::atomic<int64_t> playAccumMs_{0};
    std::atomic<int64_t> playStartedMs_{-1};
};

} // namespace tonemu