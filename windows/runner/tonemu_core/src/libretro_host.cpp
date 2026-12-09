#include "libretro_host.h"
#include "core_options.h"
#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <cstring>
#include <deque>
#include <future>

#ifdef _WIN32
#include "hw_render_win.h"
#endif
#if defined(_WIN32) && defined(TONEMU_VULKAN)
#define TONEMU_HAVE_VK 1
#include "hw_render_vk.h"
#else
namespace tonemu { class VkFrontend {}; }   // no Vulkan headers at build time: the unique_ptr still needs a complete type
#endif

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <timeapi.h> // timeBeginPeriod (link winmm)
#ifndef LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR
#define LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR 0x00000100
#endif
#ifndef LOAD_LIBRARY_SEARCH_DEFAULT_DIRS
#define LOAD_LIBRARY_SEARCH_DEFAULT_DIRS 0x00001000
#endif
static DWORD g_lastLoadError = 0;
// Looks for the core's own helper DLLs in the core's folder first (a plain LoadLibrary with a full path
// does NOT: a core that ships libstdc++-6.dll / libwinpthread-1.dll next to it failed with error 126).
static void* openLib(const tonemu::fs::path& p) {
    HMODULE m = LoadLibraryExW(p.c_str(), nullptr, LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!m) m = LoadLibraryW(p.c_str()); // old Windows without those flags
    g_lastLoadError = m ? 0 : GetLastError();
    return (void*)m;
}
static void* sym(void* l, const char* n) { return (void*)GetProcAddress((HMODULE)l, n); }
static void closeLib(void* l) { FreeLibrary((HMODULE)l); }
static void dbg(const char* s) { OutputDebugStringA(s); fputs(s, stderr); fflush(stderr); } // stderr shows in the flutter run console
// Logs where a crash happened (fault kind, address, module+offset of the faulting instruction, short stack)
// while the faulting stack is still intact. Plain C only: it runs inside an __except filter / VEH.
static void logFault(EXCEPTION_POINTERS* ep, const char* tag) {
    const EXCEPTION_RECORD* r = ep->ExceptionRecord;
    char b[512];
    const char* kind = "";
    if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2)
        kind = r->ExceptionInformation[0] == 0 ? "read" : r->ExceptionInformation[0] == 1 ? "write" : "execute";
    snprintf(b, sizeof b, "[tonEMU] fault (%s): code 0x%08lX %s of address 0x%llX, thread %lu\n", tag,
             (unsigned long)r->ExceptionCode, kind,
             (unsigned long long)(r->NumberParameters >= 2 ? r->ExceptionInformation[1] : 0),
             (unsigned long)GetCurrentThreadId());
    dbg(b);
    void* frames[25];
    frames[0] = r->ExceptionAddress;                 // the faulting instruction itself, then the stack
    USHORT n = 1 + CaptureStackBackTrace(0, 24, &frames[1], nullptr);
    for (USHORT i = 0; i < n; i++) {
        HMODULE m = nullptr;
        char mod[MAX_PATH] = "?";
        if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)frames[i], &m) && m)
            GetModuleFileNameA(m, mod, sizeof mod);
        const char* base = strrchr(mod, '\\');
        snprintf(b, sizeof b, "[tonEMU]   %s %s+0x%llX\n", i == 0 ? "at" : "#", base ? base + 1 : mod,
                 (unsigned long long)((const char*)frames[i] - (const char*)m));
        dbg(b);
    }
}

static LONG faultFilter(EXCEPTION_POINTERS* ep, DWORD* code) {
    *code = ep->ExceptionRecord->ExceptionCode;
    logFault(ep, "guarded call");
    return EXCEPTION_EXECUTE_HANDLER;
}

// Process-wide: the core's emulator runs on a libco FIBER with its own stack, so a crash there never reaches the
// __try in guarded() and used to end the app without a word. A vectored handler sees every thread and fiber.
static LONG CALLBACK vehLog(EXCEPTION_POINTERS* ep) {
    switch (ep->ExceptionRecord->ExceptionCode) {
    case EXCEPTION_ACCESS_VIOLATION: case EXCEPTION_IN_PAGE_ERROR: case EXCEPTION_ILLEGAL_INSTRUCTION:
    case EXCEPTION_PRIV_INSTRUCTION: case EXCEPTION_INT_DIVIDE_BY_ZERO: case EXCEPTION_STACK_OVERFLOW:
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: case 0xC0000374 /* heap corruption */: {
        static std::atomic<int> count{0};
        if (count++ < 8) logFault(ep, "first chance");
        break;
    }
    default: break;
    }
    return EXCEPTION_CONTINUE_SEARCH;
}
static LONG WINAPI unhandledLog(EXCEPTION_POINTERS* ep) {
    logFault(ep, "UNHANDLED, the app is about to die");
    return EXCEPTION_CONTINUE_SEARCH;
}
static void installCrashLogging() {
    static const bool once = [] {
        AddVectoredExceptionHandler(1, vehLog);
        SetUnhandledExceptionFilter(unhandledLog);
        return true;
    }();
    (void)once;
}

// Safeguard: runs fn(ctx) and survives a crash (access violation ...) inside the core, which would
// otherwise take the whole app down (seen with PPSSPP when a game was quit / relaunched).
// Returns false when it crashed. Kept free of C++ objects because __try needs that.
// NOTE: this also covers our own callbacks that run inside the call (video / env / input / audio).
static bool guarded(const char* what, void (*fn)(void*), void* ctx) {
    DWORD code = 0;
    __try { fn(ctx); return true; }
    __except (faultFilter(GetExceptionInformation(), &code)) {
        char b[200];
        snprintf(b, sizeof b, "[tonEMU] SAFEGUARD: %s crashed (exception 0x%08lX), carrying on\n", what, (unsigned long)code);
        dbg(b);
        return false;
    }
}
#else
#include <dlfcn.h>
static void* openLib(const tonemu::fs::path& p) { return dlopen(p.c_str(), RTLD_NOW | RTLD_LOCAL); }
static void* sym(void* l, const char* n) { return dlsym(l, n); }
static void closeLib(void* l) { dlclose(l); }
static void dbg(const char* s) { fputs(s, stderr); }
static bool guarded(const char*, void (*fn)(void*), void* ctx) { fn(ctx); return true; }
#endif

namespace tonemu {
namespace co = core_options;

using Clock = std::chrono::steady_clock;
static int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}

struct LibretroHost::Api {
    void (*set_environment)(retro_environment_t);
    void (*set_video_refresh)(retro_video_refresh_t);
    void (*set_audio_sample)(retro_audio_sample_t);
    void (*set_audio_sample_batch)(retro_audio_sample_batch_t);
    void (*set_input_poll)(retro_input_poll_t);
    void (*set_input_state)(retro_input_state_t);
    void (*init)(void);
    void (*deinit)(void);
    unsigned (*api_version)(void);
    void (*get_system_info)(struct retro_system_info*);
    void (*get_system_av_info)(struct retro_system_av_info*);
    void (*set_controller_port_device)(unsigned, unsigned);
    void (*reset)(void);
    void (*run)(void);
    size_t (*serialize_size)(void);
    bool (*serialize)(void*, size_t);
    bool (*unserialize)(const void*, size_t);
    bool (*load_game)(const struct retro_game_info*);
    void (*unload_game)(void);
    void (*cheat_reset)(void) = nullptr;                       // optional
    void (*cheat_set)(unsigned, bool, const char*) = nullptr; // optional
    void* (*get_memory_data)(unsigned);
    size_t (*get_memory_size)(unsigned);
    retro_system_info info{};
};

// How stop() and the emulation thread agree on "give up". `exiting` is set by the loop once it is out of
// the core for good; `abandoned` is set by stop() when that did not happen in time. Both are decided
// under `m`, so exactly one of the two wins. A thread that finds `abandoned` set must return WITHOUT
// touching any LibretroHost member (they may already belong to the next game).
struct RunState {
    std::mutex m;
    std::condition_variable cv;
    bool exiting = false;
    std::atomic<bool> abandoned{false};
};
static thread_local RunState* tl_run = nullptr;   // set on the emulation thread only
// True on a thread stop() has given up on (a hung core that woke up later). Every callback the core can
// make into the host starts with this check, so a zombie core cannot feed frames / audio into a new game.
static bool onAbandonedThread() { return tl_run && tl_run->abandoned.load(std::memory_order_acquire); }
// How long stop() waits for the core to hand control back before it abandons the thread. A frame normally
// takes < 100 ms; the first frame of a GL core can spend several seconds compiling shaders.
static constexpr std::chrono::seconds kStopTimeout{8};

// ───── background file I/O for save states ─────
// retro_serialize has to run on the emulation thread, but writing the result (tmp file + fsync + rename, tens of
// MB for PS1 / N64 / PSP) and reading a state back must not: they used to stall the game for the whole disk
// round trip, and (through the blocking channel call) the UI as well. One serial thread keeps writes to the
// same file in order. Intentionally leaked: it ends with the process.
class IoWorker {
public:
    static IoWorker& get() { static IoWorker* w = new IoWorker; return *w; }
    void post(std::function<void()> f) {
        { std::lock_guard<std::mutex> l(m_); q_.push_back(std::move(f)); }
        cv_.notify_one();
    }
    /** Waits (bounded) until everything queued so far has finished: stop() uses it so a save in flight lands on disk. */
    void drain(std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> l(m_);
        idle_.wait_for(l, timeout, [&] { return q_.empty() && !busy_; });
    }
private:
    IoWorker() { std::thread([this] { run(); }).detach(); }
    void run() {
        std::unique_lock<std::mutex> l(m_);
        for (;;) {
            cv_.wait(l, [&] { return !q_.empty(); });
            std::function<void()> f = std::move(q_.front());
            q_.pop_front();
            busy_ = true;
            l.unlock();
            try { f(); } catch (...) {}
            f = nullptr;                    // drop the captures here, outside the lock
            l.lock();
            busy_ = false;
            if (q_.empty()) idle_.notify_all();
        }
    }
    std::mutex m_;
    std::condition_variable cv_, idle_;
    std::deque<std::function<void()>> q_;
    bool busy_ = false;
};

// Calls a completion callback exactly once. If the task that owned it is thrown away unrun (the game stopped,
// the core crashed), the destructor answers "false" so nobody waits forever.
struct OnceCb {
    explicit OnceCb(std::function<void(bool)> fn) : f(std::move(fn)) {}
    ~OnceCb() { call(false); }
    void call(bool v) { if (!fired.exchange(true) && f) f(v); }
    std::function<void(bool)> f;
    std::atomic<bool> fired{false};
};

// Same idea for a size query: answers 0 if the task is thrown away unrun.
struct OnceSizeCb {
    explicit OnceSizeCb(std::function<void(size_t)> fn) : f(std::move(fn)) {}
    ~OnceSizeCb() { call(0); }
    void call(size_t v) { if (!fired.exchange(true) && f) f(v); }
    std::function<void(size_t)> f;
    std::atomic<bool> fired{false};
};

// ONE thread owns every call into the core: retro_init, retro_load_game, retro_run, retro_unload_game,
// retro_deinit. Cores built on libco / Windows fibers (mupen64plus-next, ...) call ConvertThreadToFiber in
// retro_load_game and SwitchToFiber in retro_run: doing those on different OS threads is an access
// violation inside KERNELBASE. The thread also keeps the GL context on one thread for the core's whole life.
class CoreThread {
public:
    CoreThread() : th_([this] { run(); }) {}
    ~CoreThread() {                     // joins; a thread that must be abandoned is leaked with release() instead
        { std::lock_guard<std::mutex> l(m_); quit_ = true; }
        cv_.notify_all();
        if (th_.joinable()) th_.join();
    }
    CoreThread(const CoreThread&) = delete;
    CoreThread& operator=(const CoreThread&) = delete;

    void post(std::function<void()> f) {
        { std::lock_guard<std::mutex> l(m_); q_.push_back(std::move(f)); }
        cv_.notify_one();
    }
    /** Runs f on the core thread and waits until it has finished. f may use the caller's stack. */
    void callWait(const std::function<void()>& f) {
        auto done = std::make_shared<std::promise<void>>();
        std::future<void> fut = done->get_future();
        post([&f, done] { try { f(); } catch (...) {} done->set_value(); });
        fut.wait();
    }
    /** Same, but gives up after `timeout` (f must then not touch the caller's stack: capture by value). */
    bool callFor(std::function<void()> f, std::chrono::milliseconds timeout) {
        auto done = std::make_shared<std::promise<void>>();
        std::future<void> fut = done->get_future();
        post([f = std::move(f), done] { try { f(); } catch (...) {} done->set_value(); });
        return fut.wait_for(timeout) == std::future_status::ready;
    }
private:
    void run() {
        for (;;) {
            std::function<void()> f;
            {
                std::unique_lock<std::mutex> l(m_);
                cv_.wait(l, [&] { return quit_ || !q_.empty(); });
                if (q_.empty()) return;     // quit_ and drained
                f = std::move(q_.front());
                q_.pop_front();
            }
            f();
        }
    }
    std::mutex m_;
    std::condition_variable cv_;
    std::deque<std::function<void()>> q_;
    bool quit_ = false;
    std::thread th_;                        // declared last: starts after the rest exists
};

#ifdef _WIN32
struct LibretroHost::HwState {
    HwContext ctx;
    retro_hw_render_callback cb{};      // the core's own copy: context_reset / context_destroy / bottom_left_origin
    unsigned maxW = 0, maxH = 0;        // from the core's geometry: size of the render target
    bool resetDone = false;             // context_reset was called (so context_destroy must be, too)
    std::atomic<bool> attached{false};  // emulation thread owns the context
};
#else
struct LibretroHost::HwState {};
#endif

LibretroHost::LibretroHost() = default;

void LibretroHost::ensureVk() {
#ifdef TONEMU_HAVE_VK
    if (!vk_) vk_ = std::make_unique<VkFrontend>();
#endif
}
LibretroHost::~LibretroHost() { stop(); }

LibretroHost& LibretroHost::instance() { static LibretroHost h; return h; }

// ───────────────────────────── load / unload ─────────────────────────────

bool LibretroHost::loadCore(const fs::path& dll, const Dirs& dirs, std::string* err) {
    dbg("[tonEMU] build: single core thread\n");
#ifdef _WIN32
    installCrashLogging();
#endif
    dbg(("[tonEMU] loadCore " + dll.u8string() + "\n").c_str());
    stop();
    { std::lock_guard<std::mutex> l(taskMutex_); tasks_.clear(); }
    crashed_ = false;
    {
        corePath_ = co::lower(dll.lexically_normal().u8string());
        if (std::find(hungCores_.begin(), hungCores_.end(), corePath_) != hungCores_.end()) {
            if (err) *err = "This core stopped responding earlier and is still loaded in the background. "
                            "Restart the app to use it again, or pick another core.";
            return false;
        }
    }
    lib_ = openLib(dll);
    if (!lib_) {
        if (err) {
            *err = "cannot load " + dll.u8string();
#ifdef _WIN32
            *err += " (Windows error " + std::to_string((unsigned long)g_lastLoadError) +
                    (g_lastLoadError == 126 ? ": the core or one of the DLLs it needs is missing"
                     : g_lastLoadError == 193 ? ": wrong architecture, the core must be 64-bit"
                     : g_lastLoadError == 2 ? ": file not found" : "") + ")";
#endif
        }
        return false;
    }
    coreHung_ = false;
    api_ = std::make_unique<Api>();
    bool ok = true;
#define BIND(field, name) api_->field = (decltype(api_->field))sym(lib_, name); ok = ok && api_->field
    BIND(set_environment, "retro_set_environment");
    BIND(set_video_refresh, "retro_set_video_refresh");
    BIND(set_audio_sample, "retro_set_audio_sample");
    BIND(set_audio_sample_batch, "retro_set_audio_sample_batch");
    BIND(set_input_poll, "retro_set_input_poll");
    BIND(set_input_state, "retro_set_input_state");
    BIND(init, "retro_init");
    BIND(deinit, "retro_deinit");
    BIND(api_version, "retro_api_version");
    BIND(get_system_info, "retro_get_system_info");
    BIND(get_system_av_info, "retro_get_system_av_info");
    BIND(set_controller_port_device, "retro_set_controller_port_device");
    BIND(reset, "retro_reset");
    BIND(run, "retro_run");
    BIND(serialize_size, "retro_serialize_size");
    BIND(serialize, "retro_serialize");
    BIND(unserialize, "retro_unserialize");
    BIND(load_game, "retro_load_game");
    BIND(unload_game, "retro_unload_game");
    BIND(get_memory_data, "retro_get_memory_data");
    BIND(get_memory_size, "retro_get_memory_size");
    api_->cheat_reset = (decltype(api_->cheat_reset))sym(lib_, "retro_cheat_reset");
    api_->cheat_set = (decltype(api_->cheat_set))sym(lib_, "retro_cheat_set");
#undef BIND
    if (!ok || api_->api_version() != RETRO_API_VERSION) {
        if (err) *err = "not a libretro core (or wrong API version): " + dll.string();
        closeLib(lib_); lib_ = nullptr; api_.reset();
        return false;
    }

    coreName_ = dll.stem().string();
    dirs_ = dirs;
    std::error_code ec;
    fs::create_directories(dirs.system, ec);
    fs::create_directories(dirs.saves, ec);
    systemUtf8_ = dirs.system.u8string();
    savesUtf8_ = dirs.saves.u8string();

    for (auto& b : buttons_) b = 0;
    for (auto& p : axes_) for (auto& i : p) for (auto& a : i) a = 0;
    { std::lock_guard<std::mutex> l(varMutex_); vars_.clear(); pending_.clear(); optionDefs_.clear(); }
    // Everything below must start fresh for EVERY game. paused_ used to survive: quitting from the
    // in-game menu (which pauses) left it true, so the next game started paused = black screen.
    speed_ = 1; muted_ = false; paused_ = false;
    vkWanted_ = false; vkResetDone_ = false;
    frameSeq_ = 0; varsDirty_ = false; ptrDown_ = false;
    pixFmt_ = RETRO_PIXEL_FORMAT_0RGB1555; // a core that never calls SET_PIXEL_FORMAT must not inherit the last game's
    // The audio device / Flutter raster thread may still touch these: never reset them unlocked.
    { std::lock_guard<std::mutex> l(audioMutex_); ring_.assign(48000 * 2, 0); ringRead_ = ringCount_ = 0; }
    shutdownRequested_ = false;
    { std::lock_guard<std::mutex> l(frameMutex_); frame_.clear(); frameW_ = frameH_ = 0; }
    spare_.clear();

    dbg("[tonEMU] starting core thread, calling retro_init...\n");
    core_ = std::make_unique<CoreThread>();
    bool initOk = false;
    core_->callWait([&] {
        initOk = guarded("retro_init", [](void* p) {
            auto* s = static_cast<LibretroHost*>(p);
            s->api_->get_system_info(&s->api_->info);
            s->api_->set_environment(&LibretroHost::envCb);
            s->api_->init();
            s->api_->set_video_refresh(&LibretroHost::videoCb);
            s->api_->set_audio_sample(&LibretroHost::audioCb);
            s->api_->set_audio_sample_batch(&LibretroHost::audioBatchCb);
            s->api_->set_input_poll(&LibretroHost::pollCb);
            s->api_->set_input_state(&LibretroHost::inputCb);
        }, this);
    });
    dbg(initOk ? "[tonEMU] retro_init returned\n" : "[tonEMU] retro_init FAILED\n");
    if (!initOk) {
        if (err) *err = "The core crashed while starting. Try again, or use another core.";
        core_.reset();
        closeLib(lib_); lib_ = nullptr; api_.reset();
        return false;
    }
    return true;
}

bool LibretroHost::loadGame(const fs::path& rom, const fs::path& sramPath, std::string* err) {
    if (!api_ || !core_) { if (err) *err = "no core loaded"; return false; }
    hwError_.clear();
    {   // A missing ROM used to reach the core, which then crashed or reported nothing useful.
        std::error_code ec;
        if (!rom.empty() && !fs::exists(rom, ec)) { if (err) *err = "ROM not found: " + rom.u8string(); return false; }
    }
    romPathUtf8_ = rom.u8string(); // cores expect UTF-8; string() is the ANSI code page on Windows
    retro_game_info gi{};
    gi.path = romPathUtf8_.c_str();
    if (!api_->info.need_fullpath) {
        if (!readAll(rom, romData_)) { if (err) *err = "cannot read " + romPathUtf8_; return false; }
        gi.data = romData_.data();
        gi.size = romData_.size();
    }
    {
        char b[1400];
        snprintf(b, sizeof b, "[tonEMU] loading %s (core=%s, need_fullpath=%d, data=%zu bytes)\n",
                 romPathUtf8_.c_str(), coreName_.c_str(), (int)api_->info.need_fullpath, (size_t)gi.size);
        dbg(b);
    }
    bool result = false;
    // Everything that talks to the core runs on the core thread (see CoreThread).
    dbg("[tonEMU] loadGame: handing retro_load_game to the core thread\n");
    core_->callWait([&] {
#ifdef _WIN32
        // SET_HW_RENDER leaves the context current on the core thread. It is released here on every return
        // path; the loop's hwAttach() takes it again on the same thread.
        struct ReleaseGl {
            ~ReleaseGl() {
                const bool had = HwContext::anyContextCurrent();
                const bool ok = HwContext::release();
                const bool still = HwContext::anyContextCurrent();
                if (had || still) {
                    char b[200];
                    snprintf(b, sizeof b, "[tonEMU] GL hand-off: context was current on the core thread=%d, release ok=%d, still current=%d (err=%lu)\n",
                             (int)had, (int)ok, (int)still, (unsigned long)(ok ? 0 : GetLastError()));
                    dbg(b);
                }
            }
        } releaseGl;
#endif
        struct LoadArgs { LibretroHost* self; retro_game_info* gi; bool ok; } la{ this, &gi, false };
        const bool ran = guarded("retro_load_game", [](void* p) {
            auto* a = static_cast<LoadArgs*>(p);
            a->ok = a->self->api_->load_game(a->gi);
        }, &la);
        if (!ran) {
            if (err) *err = "The core crashed while loading the game. Try again, or use another core.";
            return;
        }
        if (!la.ok) {
            if (err) *err = hwError_.empty() ? std::string("core refused the game (see the console log)") : hwError_;
            return;
        }
        dbg("[tonEMU] core accepted the game\n");
        // The core already read every option during load_game. Leaving the "changed" flag set made it
        // re-read them on the first frame (SwanStation: "Renderer switch pending, please restart").
        varsDirty_ = false;
        gameLoaded_ = true;
#ifdef TONEMU_HAVE_VK
        if (vkWanted_) {   // the core chose Vulkan: bring the device up now so a failure can fall back to OpenGL
            std::string vkErr;
            if (!vk_ || !vk_->init(&vkErr)) {
                if (err) *err = "Vulkan could not start: " + vkErr;
                return;    // gameLoaded_ stays true: the caller's stop() unloads the game properly
            }
        }
#endif

        retro_system_av_info av{};
        api_->get_system_av_info(&av);
        updateAv(av);

        // Same controller fixes as Ps1Support.java / SaturnSupport.java (261 = DualShock subclass, 1 = Saturn pad).
        if (co::isPs1(coreName_)) { controllerTypes_[0] = controllerTypes_[1] = 261; }
        if (co::isSaturn(coreName_)) { controllerTypes_[0] = controllerTypes_[1] = 1; }
        for (auto& [port, dev] : controllerTypes_) api_->set_controller_port_device(port, dev);

        saver_ = std::make_unique<SramSaver>(sramPath);
        loadSram();
        result = true;
    });
    return result;
}

void LibretroHost::updateAv(const retro_system_av_info& av) {
    double a = av.geometry.aspect_ratio;
    if (a <= 0 && av.geometry.base_height > 0) a = (double)av.geometry.base_width / av.geometry.base_height;
    if (a > 0) aspect_ = a;
    if (av.timing.fps > 0) fps_ = av.timing.fps;
    if (av.timing.sample_rate > 0) sampleRate_ = av.timing.sample_rate;
#ifdef _WIN32
    if (hw_) {
        hw_->maxW = std::max(av.geometry.max_width, av.geometry.base_width);
        hw_->maxH = std::max(av.geometry.max_height, av.geometry.base_height);
        if (hw_->attached) hw_->ctx.ensureFbo(hw_->maxW, hw_->maxH); // SET_SYSTEM_AV_INFO: emulation thread, context is current
    }
#endif
}

void LibretroHost::start() {
    if (!gameLoaded_ || running_ || !core_) return;
    dbg("[tonEMU] start(): posting the run loop\n");
    auto rs = std::make_shared<RunState>();
    run_ = rs;
    running_ = true;
    core_->post([this, rs] { loop(rs); });  // the loop is just another job of the core thread
}

void LibretroHost::stop() {
    ++epoch_;                           // state saves / loads still queued belong to the game that is ending
    bool hung = false;
    if (run_) {
        running_ = false;
        // Waiting forever would freeze the UI if the core never returns from retro_run (or context_reset,
        // or a queued call). Wait a bounded time for the loop to leave the core, then give up on it.
        std::shared_ptr<RunState> rs = run_;
        std::unique_lock<std::mutex> l(rs->m);
        rs->cv.wait_for(l, kStopTimeout, [&] { return rs->exiting; });
        if (!rs->exiting) { rs->abandoned.store(true, std::memory_order_release); hung = true; }
    }
    running_ = false;
    run_.reset();
    IoWorker::get().drain(std::chrono::seconds(5)); // a state save in flight must land on disk before the core goes

    if (!hung && core_) {
        // Every call into the core below runs on the core thread (same thread as retro_load_game / retro_run)
        // and is guarded: if the core crashes while shutting down, the app logs it and carries on.
        const bool done = core_->callFor([this] {
            if (api_) {
                if (gameLoaded_) {
                    if (!crashed_)          // a crashed core's memory is not trusted: keep the old save
                        guarded("save SRAM", [](void* p) { static_cast<LibretroHost*>(p)->saveSram(false); }, this); // waits (bounded)
                    hwDetach();             // context current here, then the core's context_destroy
                    guarded("retro_unload_game", [](void* p) { static_cast<LibretroHost*>(p)->api_->unload_game(); }, this);
                    gameLoaded_ = false;
                }
                saver_.reset();             // drains the writer
                guarded("retro_deinit", [](void* p) { static_cast<LibretroHost*>(p)->api_->deinit(); }, this);
            }
            guarded("OpenGL teardown", [](void* p) { static_cast<LibretroHost*>(p)->hw_.reset(); }, this); // FBO, GL context, helper window; after the core is done with GL
            guarded("Vulkan teardown", [](void* p) { auto* s = static_cast<LibretroHost*>(p); s->vk_.reset(); s->vkWanted_ = false; }, this); // core's destroy_device, then device + instance
            api_.reset();
            if (lib_) {
                guarded("unloading the core DLL", [](void* p) { closeLib(static_cast<LibretroHost*>(p)->lib_); }, this);
                lib_ = nullptr;
            }
        }, std::chrono::seconds(15));
        if (done) {
            core_.reset();                  // joins the (idle) core thread
            std::vector<uint8_t>().swap(romData_);  // a loaded ISO can be hundreds of MB: do not keep it after the game
        } else {
            hung = true;                    // shutdown itself got stuck inside the core
        }
    }

    if (hung) {
        char b[300];
        snprintf(b, sizeof b, "[tonEMU] SAFEGUARD: the core did not leave its thread in time. Abandoning it: "
                              "its DLL stays loaded until the app exits.\n");
        dbg(b);
        crashed_ = true;
        coreHung_ = true;
        if (!corePath_.empty()) hungCores_.push_back(corePath_);
#ifdef _WIN32
        timeEndPeriod(1);               // the stuck thread will never reach its own timeEndPeriod
#endif
        // The SRAM writer is OUR thread: let it finish what the periodic flush already queued. The core's
        // memory is NOT read (retro_get_memory_data on a hung core is itself a risk), so the last
        // periodic save (<= 30 s old) is what stays on disk.
        saver_.reset();
        // Leak everything the stuck thread (or the core, if it ever wakes up) may still dereference:
        // the core thread itself, function table, GL context + helper window (current on the stuck
        // thread, cannot be destroyed from here), the ROM buffer handed to retro_load_game, and the DLL.
        (void)core_.release();
        (void)api_.release();
        (void)hw_.release();
        (void)vk_.release();
        static_cast<void>(new std::vector<uint8_t>(std::move(romData_)));
        lib_ = nullptr;
        gameLoaded_ = false;
    }
    controllerTypes_.clear();
    std::vector<uint8_t>().swap(spare_);
    { std::lock_guard<std::mutex> l(taskMutex_); tasks_.clear(); } // nothing queued may run on the next game
    playAccumMs_ = 0; playStartedMs_ = -1;
}

// ───────────────────────────── emulation thread ─────────────────────────────

void LibretroHost::loop(std::shared_ptr<RunState> rs) {
    tl_run = rs.get();
    constexpr auto flushEvery = std::chrono::seconds(30);
    auto next = Clock::now();
    auto lastFlush = next;
    const auto startedAt = next;
    bool warnedNoFrame = false;
    playStartedMs_ = nowMs();
#ifdef _WIN32
    timeBeginPeriod(1); // default Windows timer ticks every ~15.6 ms: sleep_until made 60 fps stutter
#endif
    dbg("[tonEMU] loop: attaching GL\n");
    const bool hwOk = hwAttach();
    dbg(hwOk ? "[tonEMU] loop: running retro_run\n" : "[tonEMU] loop: GL attach failed\n");       // false: error already logged, the loop does not start
    // Every `onAbandonedThread()` check below follows a call that may have hung inside the core: if stop()
    // gave up on this thread meanwhile, leave at once and touch nothing (the members may be the next game's).
    while (!onAbandonedThread() && running_ && hwOk) {
        drainTasks();
        if (onAbandonedThread()) break;
        if (crashed_) { dbg("[tonEMU] the core crashed in a queued task: stopping the game safely\n"); break; }
        applyPendingVars();
        if (paused_) {
            if (playStartedMs_ >= 0) { playAccumMs_ += nowMs() - playStartedMs_; playStartedMs_ = -1; }
            std::this_thread::sleep_for(std::chrono::milliseconds(16));
            next = Clock::now();
            continue;
        }
        if (playStartedMs_ < 0) playStartedMs_ = nowMs();

#ifdef _WIN32
        if (hw_) hw_->ctx.bindFbo();    // the core asks get_current_framebuffer, but some assume it is bound
#endif
        if (onAbandonedThread()) break;
        const bool ranOk = guarded("retro_run", [](void* p) { static_cast<LibretroHost*>(p)->api_->run(); }, this);
        if (onAbandonedThread()) break;     // retro_run finally returned, but stop() already gave up on us
        if (!ranOk) {
            dbg("[tonEMU] the core crashed while running: stopping the game safely\n");
            crashed_ = true;
            break;
        }
        if (shutdownRequested_) break;
        if (!warnedNoFrame && frameSeq_ == 0 && Clock::now() - startedAt > std::chrono::seconds(5)) {
            warnedNoFrame = true;
            dbg("[tonEMU] still no video frame 5 s after start (the core is running but has not drawn)\n");
        }

        if (Clock::now() - lastFlush > flushEvery) { saveSram(true); lastFlush = Clock::now(); }
        if (onAbandonedThread()) break;

        next += std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(1.0 / (fps_ * speed_.load())));
        auto now = Clock::now();
        if (next < now - std::chrono::milliseconds(100)) next = now; // fell behind: do not fast-forward
        else std::this_thread::sleep_until(next);
    }
    // Out of the core for good. Claim the exit under the lock: either stop() already abandoned us (then
    // we must not touch the host any more) or stop() will now wait for the rest of this function (join).
    {
        std::lock_guard<std::mutex> l(rs->m);
        if (rs->abandoned.load()) return;
        rs->exiting = true;
    }
    rs->cv.notify_all();
    if (playStartedMs_ >= 0) { playAccumMs_ += nowMs() - playStartedMs_; playStartedMs_ = -1; }
    // Still true here = the loop ended on its own (crash, core SHUTDOWN, no GL context); false = stop() asked.
    const bool endedBySelf = running_.exchange(false);
#ifdef _WIN32
    if (hw_) { hw_->attached = false; HwContext::release(); } // stop() makes it current again for context_destroy
    timeEndPeriod(1);
#endif
    // Tasks that will never run now: dropping them breaks their promises, so a save / load state call
    // waiting on one returns at once instead of freezing the UI thread for 15 s.
    { std::lock_guard<std::mutex> l(taskMutex_); tasks_.clear(); }
    if (endedBySelf && onCoreStopped) onCoreStopped();
    tl_run = nullptr;                   // this thread now runs the shutdown jobs: rs may be gone by then
}

int64_t LibretroHost::playTimeMs() const {
    int64_t s = playStartedMs_;
    return playAccumMs_ + (s >= 0 ? nowMs() - s : 0);
}

void LibretroHost::post(std::function<void()> t) {
    std::lock_guard<std::mutex> l(taskMutex_);
    tasks_.push_back(std::move(t));
}
void LibretroHost::drainTasks() {
    std::vector<std::function<void()>> t;
    { std::lock_guard<std::mutex> l(taskMutex_); t.swap(tasks_); }
    for (auto& f : t) {
        // save state / reset / cheats call straight into the core: a crash there must not kill the app
        const bool taskOk = guarded("queued core call", [](void* p) { (*static_cast<std::function<void()>*>(p))(); }, &f);
        if (onAbandonedThread()) return;    // the task hung and stop() gave up: do not run the rest
        if (!taskOk) {
            crashed_ = true;
            break;
        }
    }
}

void LibretroHost::setVariable(const std::string& key, const std::string& value) {
    auto safe = co::sanitize(key, value);   // same protection as CoreOptions.sanitize on Android
    if (!safe) return;
    std::lock_guard<std::mutex> l(varMutex_);
    pending_[key] = *safe;
    if (!running_) { vars_[key] = *safe; varsDirty_ = true; } // before start: apply immediately
}
void LibretroHost::applyPendingVars() {
    std::lock_guard<std::mutex> l(varMutex_);
    if (pending_.empty()) return;
    for (auto& [k, v] : pending_) {
        auto it = vars_.find(k);
        if (it == vars_.end() || it->second != v) { vars_[k] = v; varsDirty_ = true; }
    }
    pending_.clear();
}

void LibretroHost::setControllerType(unsigned port, unsigned device) {
    post([this, port, device] {
        controllerTypes_[port] = device;
        if (api_) api_->set_controller_port_device(port, device);
    });
}

std::string LibretroHost::rendererName() {
#ifdef TONEMU_HAVE_VK
    if (vk_ && vk_->ready()) return "Vulkan \xC2\xB7 " + vk_->deviceName();   // UTF-8 middle dot
#endif
    if (hw_) return "OpenGL";
    return "Software";
}

bool LibretroHost::hasFrame() { std::lock_guard<std::mutex> l(frameMutex_); return frameW_ > 0; }
double LibretroHost::frameAspect() {
    std::lock_guard<std::mutex> l(frameMutex_);
    return (frameW_ > 0 && frameH_ > 0) ? (double)frameW_ / frameH_ : 0.0;
}

void LibretroHost::setPaused(bool paused) {
    paused_ = paused;
    if (paused && running_) post([this] { saveSram(true); });
}

void LibretroHost::reset() { post([this] { if (api_) api_->reset(); }); }

void LibretroHost::setCheats(std::vector<CheatEntry> cheats) {
    post([this, cheats = std::move(cheats)] {
        if (!api_ || !api_->cheat_set) return;
        if (api_->cheat_reset) api_->cheat_reset();   // like RetroArch: rebuild the whole table
        for (auto& c : cheats) api_->cheat_set((unsigned)c.index, c.enabled, c.code.c_str());
    });
}

void LibretroHost::applyCheat(const CheatEntry& c) {
    post([this, c] {
        if (api_ && api_->cheat_set) api_->cheat_set((unsigned)c.index, c.enabled, c.code.c_str());
    });
}

std::vector<LibretroHost::OptionInfo> LibretroHost::options() {
    std::lock_guard<std::mutex> l(varMutex_);
    std::vector<OptionInfo> out;
    for (auto& [k, desc] : optionDefs_) {
        auto it = vars_.find(k);
        out.push_back({k, desc, it == vars_.end() ? "" : it->second});
    }
    return out;
}

// ───────────────────────────── save RAM / states ─────────────────────────────

void LibretroHost::saveSram(bool async) {
    if (!api_ || !gameLoaded_ || !saver_) return;
    void* p = api_->get_memory_data(RETRO_MEMORY_SAVE_RAM);
    size_t n = api_->get_memory_size(RETRO_MEMORY_SAVE_RAM);
    if (!p || n == 0) return;
    if (onAbandonedThread()) return;    // get_memory_data hung and stop() gave up: saver_ is gone
    saver_->flush(std::vector<uint8_t>((uint8_t*)p, (uint8_t*)p + n), async);
}
void LibretroHost::loadSram() {
    void* p = api_->get_memory_data(RETRO_MEMORY_SAVE_RAM);
    size_t n = api_->get_memory_size(RETRO_MEMORY_SAVE_RAM);
    std::vector<uint8_t> d;
    if (p && n && readAll(saver_->file(), d) && !d.empty()) std::memcpy(p, d.data(), std::min(n, d.size()));
}

static bool futureOk(std::future<bool>& f) { try { return f.get(); } catch (...) { return false; } } // broken promise = task died

// Waits for a task on the emulation thread, but gives up as soon as that thread is gone.
static bool waitTask(std::future<bool>& f, const std::atomic<bool>& running, int seconds) {
    const auto until = Clock::now() + std::chrono::seconds(seconds);
    while (Clock::now() < until) {
        if (f.wait_for(std::chrono::milliseconds(50)) == std::future_status::ready) return true;
        if (!running) return f.wait_for(std::chrono::seconds(2)) == std::future_status::ready; // loop ended: dropped or finishing
    }
    return false;
}

bool LibretroHost::saveState(const fs::path& file) {   // blocking wrapper around saveStateAsync
    if (!running_) return false;
    auto prom = std::make_shared<std::promise<bool>>();
    auto fut = prom->get_future();
    saveStateAsync(file, [prom](bool ok) { prom->set_value(ok); });
    bool done = waitTask(fut, running_, 15);
    if (!done) dbg("[tonEMU] saveState TIMED OUT (emulation thread not answering)\n");
    return done && futureOk(fut);
}
bool LibretroHost::loadState(const fs::path& file) {   // blocking wrapper around loadStateAsync
    if (!running_) return false;
    auto prom = std::make_shared<std::promise<bool>>();
    auto fut = prom->get_future();
    loadStateAsync(file, [prom](bool ok) { prom->set_value(ok); });
    bool done = waitTask(fut, running_, 15);
    if (!done) dbg("[tonEMU] loadState TIMED OUT (emulation thread not answering)\n");
    return done && futureOk(fut);
}

void LibretroHost::saveStateAsync(const fs::path& file, std::function<void(bool)> done) {
    auto once = std::make_shared<OnceCb>(std::move(done));
    if (!running_) { once->call(false); return; }
    const uint64_t epoch = epoch_;
    post([this, file, once, epoch] {
        if (!api_ || epoch_ != epoch) { once->call(false); return; }
        // The only work that has to happen on the emulation thread: the snapshot itself (a memory copy).
        const size_t n = api_->serialize_size();
        auto buf = std::make_shared<std::vector<uint8_t>>(n);
        const bool ok = n > 0 && api_->serialize(buf->data(), n);
        if (!ok) {
            char b[1400]; snprintf(b, sizeof b, "[tonEMU] saveState FAILED: serialize (%zu bytes) -> %s\n", n, file.string().c_str()); dbg(b);
            once->call(false);
            return;
        }
        IoWorker::get().post([file, buf, once] {          // the slow part, off the emulation thread
            const bool w = writeAtomically(file, *buf);
            char b[1400]; snprintf(b, sizeof b, "[tonEMU] saveState %s: %zu bytes -> %s\n", w ? "ok" : "FAILED", buf->size(), file.string().c_str()); dbg(b);
            once->call(w);
        });
    });
}

void LibretroHost::stateSizeAsync(std::function<void(size_t)> done) {
    auto once = std::make_shared<OnceSizeCb>(std::move(done));
    if (!running_) { once->call(0); return; }
    const uint64_t epoch = epoch_;
    post([this, once, epoch] {
        once->call((api_ && gameLoaded_ && epoch_ == epoch) ? api_->serialize_size() : 0);
    });
}

void LibretroHost::loadStateAsync(const fs::path& file, std::function<void(bool)> done) {
    auto once = std::make_shared<OnceCb>(std::move(done));
    if (!running_) { once->call(false); return; }
    const uint64_t epoch = epoch_;
    IoWorker::get().post([this, file, once, epoch] {      // read the file off the emulation thread first
        auto buf = std::make_shared<std::vector<uint8_t>>();
        const bool read = readAll(file, *buf) && !buf->empty();
        if (!read || epoch_ != epoch || !running_) {
            char b[1400]; snprintf(b, sizeof b, "[tonEMU] loadState FAILED: read=%d <- %s\n", (int)read, file.string().c_str()); dbg(b);
            once->call(false);
            return;
        }
        post([this, file, once, buf, epoch] {
            if (!api_ || epoch_ != epoch) { once->call(false); return; }   // the game changed while the file was read
            const bool ok = api_->unserialize(buf->data(), buf->size());
            char b[1400]; snprintf(b, sizeof b, "[tonEMU] loadState %s: file=%zu bytes core_expects=%zu <- %s\n",
                                   ok ? "ok" : "FAILED", buf->size(), api_->serialize_size(), file.string().c_str()); dbg(b);
            once->call(ok);
        });
    });
}

// ───────────────────────────── input ─────────────────────────────

void LibretroHost::setButton(unsigned port, unsigned id, bool pressed) {
    if (port >= 2 || id >= 16) return;
    if (pressed) buttons_[port].fetch_or(1u << id); else buttons_[port].fetch_and(~(1u << id));
}
void LibretroHost::setAxis(unsigned port, unsigned index, unsigned id, int16_t v) {
    if (port < 2 && index < 2 && id < 2) axes_[port][index][id] = v;
}
void LibretroHost::setPointer(int16_t x, int16_t y, bool down) { ptrX_ = x; ptrY_ = y; ptrDown_ = down; }

int16_t LibretroHost::onInput(unsigned port, unsigned device, unsigned index, unsigned id) {
    device &= RETRO_DEVICE_MASK; // subclass 261 & 0xFF == 5 == ANALOG
    switch (device) {
    case RETRO_DEVICE_JOYPAD:
        if (port >= 2) return 0;
        if (id == RETRO_DEVICE_ID_JOYPAD_MASK) return (int16_t)(buttons_[port].load() & 0xFFFF);
        return id < 16 ? (int16_t)((buttons_[port].load() >> id) & 1) : 0;
    case RETRO_DEVICE_ANALOG:
        if (port >= 2 || index >= 2) return 0;
        if (index == RETRO_DEVICE_INDEX_ANALOG_BUTTON) return 0;
        return id < 2 ? axes_[port][index][id].load() : 0;
    case RETRO_DEVICE_POINTER:
        if (port != 0 || index != 0) return 0;
        if (id == RETRO_DEVICE_ID_POINTER_X) return ptrX_;
        if (id == RETRO_DEVICE_ID_POINTER_Y) return ptrY_;
        if (id == RETRO_DEVICE_ID_POINTER_PRESSED) return ptrDown_ ? 1 : 0;
        return 0;
    default: return 0;
    }
}

// ───────────────────────────── video / audio ─────────────────────────────

void LibretroHost::onVideo(const void* data, unsigned w, unsigned h, size_t pitch) {
    if (!data || !w || !h) return; // duplicated frame: keep the last one
    // Reuse the buffer of the frame before the last one instead of allocating ~1-4 MB per frame.
    std::vector<uint8_t> out = std::move(spare_);
    // Hardware cores pass RETRO_HW_FRAME_BUFFER_VALID instead of pixels: read the finished FBO back.
    bool hwFrame = false;
#ifdef _WIN32
    hwFrame = data == RETRO_HW_FRAME_BUFFER_VALID;
    if (hwFrame) {
        // The picture handed back may be the previous frame (asynchronous readback): use ITS size.
        unsigned ow = w, oh = h;
        bool got = false;
#ifdef TONEMU_HAVE_VK
        if (vkWanted_ && vk_) got = vk_->readback(w, h, out, &ow, &oh);
        else
#endif
        got = hw_ && hw_->ctx.readback(w, h, hw_->cb.bottom_left_origin, out, &ow, &oh);
        {
            static int seen = 0;
            if (seen < 5 || seen % 600 == 0) {
                char b[200];
                snprintf(b, sizeof b, "[tonEMU] hw frame #%d: core says %ux%u, target %ux%u, readback %s\n", seen, w, h,
                         hw_ ? hw_->ctx.width() : 0u, hw_ ? hw_->ctx.height() : 0u, got ? "ok" : "FAILED");
                dbg(b);
            }
            seen++;
        }
        if (got) { w = ow; h = oh; }
        if (!got) {
            // Before, a frame bigger than the render target was dropped silently, forever: the game
            // stayed black until restarted. Grow the target (the core asks for the FBO every frame).
            static int logged = 0;
            if (hw_ && hw_->attached && (w > hw_->ctx.width() || h > hw_->ctx.height())) {
                if (logged++ < 5) {
                    char b[200]; snprintf(b, sizeof b, "[tonEMU] frame %ux%u is bigger than the render target %ux%u: growing it\n",
                                          w, h, hw_->ctx.width(), hw_->ctx.height());
                    dbg(b);
                }
                hw_->ctx.ensureFbo(std::max(w, hw_->ctx.width()), std::max(h, hw_->ctx.height()));
            } else if (logged++ < 5) {
                dbg("[tonEMU] hardware frame could not be read back (no context / empty size)\n");
            }
            spare_ = std::move(out);
            return;
        }
    }
#endif
    if (!hwFrame) {
        // A bad pitch / size from a misbehaving core would make the conversion read outside its buffer.
        const size_t bpp = pixFmt_ == RETRO_PIXEL_FORMAT_XRGB8888 ? 4 : 2;
        if (w > 16384 || h > 16384 || pitch < (size_t)w * bpp) { spare_ = std::move(out); return; }
        out.resize((size_t)w * h * 4);
    }
    const uint8_t* src = hwFrame ? nullptr : (const uint8_t*)data;
    for (unsigned y = 0; y < (hwFrame ? 0u : h); y++) {
        uint8_t* d = &out[(size_t)y * w * 4];
        const uint8_t* s = src + y * pitch;
        switch (pixFmt_) {
        case RETRO_PIXEL_FORMAT_XRGB8888:
            for (unsigned x = 0; x < w; x++, d += 4, s += 4) { d[0] = s[2]; d[1] = s[1]; d[2] = s[0]; d[3] = 255; }
            break;
        case RETRO_PIXEL_FORMAT_RGB565:
            for (unsigned x = 0; x < w; x++, d += 4, s += 2) {
                uint16_t v = (uint16_t)(s[0] | (s[1] << 8));
                uint8_t r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
                d[0] = (r << 3) | (r >> 2); d[1] = (g << 2) | (g >> 4); d[2] = (b << 3) | (b >> 2); d[3] = 255;
            }
            break;
        default: // 0RGB1555
            for (unsigned x = 0; x < w; x++, d += 4, s += 2) {
                uint16_t v = (uint16_t)(s[0] | (s[1] << 8));
                uint8_t r = (v >> 10) & 31, g = (v >> 5) & 31, b = v & 31;
                d[0] = (r << 3) | (r >> 2); d[1] = (g << 3) | (g >> 2); d[2] = (b << 3) | (b >> 2); d[3] = 255;
            }
        }
    }
    {
        std::lock_guard<std::mutex> l(frameMutex_);
        frame_.swap(out); frameW_ = (int)w; frameH_ = (int)h;
        frameSeq_++;
    }
    frameCv_.notify_all();   // wakes the texture notifier right now instead of on its next poll
    spare_ = std::move(out); // emulation thread only
}

uint64_t LibretroHost::waitFrame(uint64_t seen, int timeoutMs) {
    std::unique_lock<std::mutex> l(frameMutex_);
    frameCv_.wait_for(l, std::chrono::milliseconds(timeoutMs), [&] { return frameSeq_.load() != seen; });
    return frameSeq_;
}

bool LibretroHost::copyFrame(std::vector<uint8_t>& rgba, int& w, int& h) {
    std::lock_guard<std::mutex> l(frameMutex_);
    if (frame_.empty()) return false;
    rgba = frame_; w = frameW_; h = frameH_;
    return true;
}

size_t LibretroHost::audioBatchCb(const int16_t* data, size_t frames) {
    if (onAbandonedThread()) return frames;
    auto& s = instance();
    std::lock_guard<std::mutex> l(s.audioMutex_);
    size_t cap = s.ring_.size(), n = frames * 2;
    if (cap == 0) return frames;
    if (n >= cap) { data += n - cap; n = cap; s.ringRead_ = 0; s.ringCount_ = 0; }   // more than the whole ring: keep the newest
    if (n > cap - s.ringCount_) {                                                   // overrun: drop oldest
        size_t drop = n - (cap - s.ringCount_);
        s.ringRead_ = (s.ringRead_ + drop) % cap; s.ringCount_ -= drop;
    }
    const size_t w = (s.ringRead_ + s.ringCount_) % cap, first = std::min(n, cap - w);
    std::memcpy(&s.ring_[w], data, first * sizeof(int16_t));                        // two block copies instead of a
    if (n > first) std::memcpy(&s.ring_[0], data + first, (n - first) * sizeof(int16_t)); // modulo per sample
    s.ringCount_ += n;
    return frames;
}
void LibretroHost::audioCb(int16_t l, int16_t r) { int16_t d[2] = { l, r }; audioBatchCb(d, 1); }

size_t LibretroHost::popAudio(int16_t* out, size_t frames) {
    std::lock_guard<std::mutex> l(audioMutex_);
    if (muted_) { ringRead_ = ringCount_ = 0; std::fill(out, out + frames * 2, 0); return 0; }
    size_t cap = ring_.size(), want = frames * 2, got = 0;
    if (cap == 0) { std::fill(out, out + want, 0); return 0; }
    // Fast forward: the core makes `k` times more audio per second. It is played k times faster (higher
    // pitch, in time with the picture): every output frame is the average of k input frames.
    const size_t k = (size_t)std::max(1, std::min(8, speed_.load()));
    // Keep latency bounded: if the core ran ahead of the audio device, drop the oldest ~excess.
    size_t maxSamples = (size_t)(sampleRate_.load() * 0.15) * 2 * k;
    if (maxSamples < want * 2 * k) maxSamples = want * 2 * k;
    if (maxSamples > cap) maxSamples = cap;
    if (ringCount_ > maxSamples) { size_t drop = ringCount_ - maxSamples; ringRead_ = (ringRead_ + (drop & ~(size_t)1)) % cap; ringCount_ -= drop & ~(size_t)1; }
    if (k == 1) {
        got = std::min(want, ringCount_);
        const size_t first = std::min(got, cap - ringRead_);
        std::memcpy(out, &ring_[ringRead_], first * sizeof(int16_t));
        if (got > first) std::memcpy(out + first, &ring_[0], (got - first) * sizeof(int16_t));
        ringRead_ = (ringRead_ + got) % cap; ringCount_ -= got;
        std::fill(out + got, out + want, 0);
        return got / 2;
    }
    const size_t outFrames = std::min(frames, (ringCount_ / 2) / k);
    for (size_t i = 0; i < outFrames; i++) {
        int32_t sl = 0, sr = 0;
        for (size_t j = 0; j < k; j++) {
            sl += ring_[ringRead_]; sr += ring_[ringRead_ + 1];
            ringRead_ = (ringRead_ + 2) % cap;
        }
        out[i * 2] = (int16_t)(sl / (int32_t)k);
        out[i * 2 + 1] = (int16_t)(sr / (int32_t)k);
    }
    ringCount_ -= outFrames * k * 2;
    std::fill(out + outFrames * 2, out + want, 0);
    return outFrames;
}

// ───────────────────────────── libretro environment ─────────────────────────────

static void RETRO_CALLCONV logCb(enum retro_log_level lvl, const char* fmt, ...) {
    char buf[1100]; va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    if (lvl < RETRO_LOG_INFO) return; // skip debug spam
    dbg("[core] "); dbg(buf);
}

bool LibretroHost::envCb(unsigned c, void* d) { return !onAbandonedThread() && instance().onEnv(c, d); }
void LibretroHost::videoCb(const void* d, unsigned w, unsigned h, size_t p) { if (!onAbandonedThread()) instance().onVideo(d, w, h, p); }
void LibretroHost::pollCb() {}
int16_t LibretroHost::inputCb(unsigned p, unsigned dev, unsigned i, unsigned id) { return onAbandonedThread() ? 0 : instance().onInput(p, dev, i, id); }

bool LibretroHost::onEnv(unsigned cmd, void* data) {
    switch (cmd & 0xFFFF) {
    case RETRO_ENVIRONMENT_SET_ROTATION:            return true;
    case RETRO_ENVIRONMENT_GET_LANGUAGE:            *(unsigned*)data = RETRO_LANGUAGE_ENGLISH; return true;
    case (RETRO_ENVIRONMENT_GET_INPUT_BITMASKS & 0xFFFF): return true; // onInput answers RETRO_DEVICE_ID_JOYPAD_MASK
    case RETRO_ENVIRONMENT_GET_OVERSCAN:            *(bool*)data = false; return true;
    case RETRO_ENVIRONMENT_GET_CAN_DUPE:            *(bool*)data = true; return true;
    case RETRO_ENVIRONMENT_SET_MESSAGE:             return true;
    case RETRO_ENVIRONMENT_SHUTDOWN:                shutdownRequested_ = true; return true;
    case RETRO_ENVIRONMENT_SET_PERFORMANCE_LEVEL:   return true;
    case RETRO_ENVIRONMENT_GET_SYSTEM_DIRECTORY:    *(const char**)data = systemUtf8_.c_str(); return true;
    case RETRO_ENVIRONMENT_GET_SAVE_DIRECTORY:      *(const char**)data = savesUtf8_.c_str(); return true;
    case RETRO_ENVIRONMENT_GET_CORE_ASSETS_DIRECTORY: *(const char**)data = systemUtf8_.c_str(); return true;
    case RETRO_ENVIRONMENT_SET_PIXEL_FORMAT: {
        auto f = *(const retro_pixel_format*)data;
        if (f != RETRO_PIXEL_FORMAT_0RGB1555 && f != RETRO_PIXEL_FORMAT_XRGB8888 && f != RETRO_PIXEL_FORMAT_RGB565) return false;
        pixFmt_ = f; return true;
    }
    case RETRO_ENVIRONMENT_SET_INPUT_DESCRIPTORS:
    case RETRO_ENVIRONMENT_SET_CONTROLLER_INFO:
    case RETRO_ENVIRONMENT_SET_SUPPORT_NO_GAME:
    case RETRO_ENVIRONMENT_SET_SERIALIZATION_QUIRKS: return true;
    case RETRO_ENVIRONMENT_GET_LOG_INTERFACE:       ((retro_log_callback*)data)->log = logCb; return true;
    case RETRO_ENVIRONMENT_GET_CORE_OPTIONS_VERSION: *(unsigned*)data = 0; return true; // legacy SET_VARIABLES
    case RETRO_ENVIRONMENT_GET_VARIABLE: {
        auto* v = (retro_variable*)data;
        if (!v || !v->key) return false;
        std::lock_guard<std::mutex> l(varMutex_);
        auto it = vars_.find(v->key);
        if (it == vars_.end()) return false;
        v->value = it->second.c_str();   // stays valid: values are only replaced between frames
        return true;
    }
    case RETRO_ENVIRONMENT_SET_VARIABLES: {
        // "Description; first|second|third": the first entry is the core's default.
        std::lock_guard<std::mutex> l(varMutex_);
        for (auto* v = (const retro_variable*)data; v && v->key; v++) {
            if (!v->value) continue;
            bool known = false;
            for (auto& d : optionDefs_) if (d.first == v->key) { d.second = v->value; known = true; break; }
            if (!known) optionDefs_.push_back({v->key, v->value});
            if (vars_.count(v->key)) continue;
            std::string s = v->value;
            size_t semi = s.find("; ");
            if (semi == std::string::npos) continue;
            std::string rest = s.substr(semi + 2);
            vars_[v->key] = rest.substr(0, rest.find('|'));
        }
        return true;
    }
    case RETRO_ENVIRONMENT_GET_VARIABLE_UPDATE:     *(bool*)data = varsDirty_.exchange(false); return true;
    case RETRO_ENVIRONMENT_SET_GEOMETRY: {
        auto* g = (const retro_game_geometry*)data;
        double a = g->aspect_ratio > 0 ? g->aspect_ratio : (g->base_height ? (double)g->base_width / g->base_height : 0);
        if (a > 0) aspect_ = a;
        return true;
    }
    case RETRO_ENVIRONMENT_SET_SYSTEM_AV_INFO:      updateAv(*(const retro_system_av_info*)data); return true;
    case RETRO_ENVIRONMENT_SET_HW_RENDER:           return hwSetup((retro_hw_render_callback*)data);
#ifdef TONEMU_HAVE_VK
    // These ids carry the EXPERIMENTAL flag (0x10000) in libretro.h, but cmd was masked with 0xFFFF above.
    case (RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE & 0xFFFF): {
        auto* n = (const retro_hw_render_context_negotiation_interface*)data;
        if (!n || n->interface_type != RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN) return false;
        ensureVk();
        vk_->setNegotiation((const retro_hw_render_context_negotiation_interface_vulkan*)data);
        return true;
    }
#ifdef RETRO_ENVIRONMENT_GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT
    case (RETRO_ENVIRONMENT_GET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_SUPPORT & 0xFFFF): {
        auto* n = (retro_hw_render_context_negotiation_interface*)data;
        if (!n || n->interface_type != RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN) return false;
        n->interface_version = RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN_VERSION;
        return true;
    }
#endif
    case (RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE & 0xFFFF): {
        if (!vkWanted_ || !vk_) return false;
        if (!vk_->ready()) { std::string e; if (!vk_->init(&e)) return false; }   // a core that asks inside load_game
        *(const retro_hw_render_interface**)data = vk_->iface();
        return true;
    }
#endif
#ifdef RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER
    case RETRO_ENVIRONMENT_GET_PREFERRED_HW_RENDER: {
        // Cores with an "automatic" graphics API (Azahar) follow this answer. When the user picked Vulkan
        // (an option such as azahar_graphics_api / ppsspp_backend / *_gpu_renderer is "vulkan"), say Vulkan.
        unsigned want = RETRO_HW_CONTEXT_OPENGL;
#ifdef TONEMU_VULKAN
        {
            std::lock_guard<std::mutex> l(varMutex_);
            for (const auto& kv : vars_) {
                const std::string k = core_options::lower(kv.first);
                if ((k.find("graphics_api") != std::string::npos || k.find("backend") != std::string::npos ||
                     k.find("renderer") != std::string::npos) &&
                    core_options::lower(kv.second) == "vulkan") { want = RETRO_HW_CONTEXT_VULKAN; break; }
            }
        }
#endif
        *(unsigned*)data = want;
        return true;
    }
#endif
    default:                                        return false;
    }
}

// ───────────────────────────── hardware rendering (OpenGL) ─────────────────────────────

uintptr_t RETRO_CALLCONV LibretroHost::hwFboCb() {
#ifdef _WIN32
    if (onAbandonedThread()) return 0;
    auto& h = instance();
    return h.hw_ ? (uintptr_t)h.hw_->ctx.fbo() : 0;
#else
    return 0;
#endif
}

retro_proc_address_t RETRO_CALLCONV LibretroHost::hwProcCb(const char* sym) {
#ifdef _WIN32
    return HwContext::proc(sym);
#else
    (void)sym;
    return nullptr;
#endif
}

bool LibretroHost::hwSetup(retro_hw_render_callback* cb) {
#ifdef TONEMU_HAVE_VK
    if (cb->context_type == RETRO_HW_CONTEXT_VULKAN) {
        if (!VkFrontend::loaderAvailable()) {
            hwError_ = "Vulkan is not available on this PC (vulkan-1.dll not found). Pick OpenGL or Software in the core's settings.";
            dbg(("[tonEMU] " + hwError_ + "\n").c_str());
            return false;
        }
        hw_.reset();
        ensureVk();
        vkCb_ = *cb;           // context_reset / context_destroy run later, once the device exists
        vkWanted_ = true;
        dbg("[tonEMU] SET_HW_RENDER: Vulkan\n");
        return true;
    }
#endif
#ifdef _WIN32
    {
        char b[300];
        snprintf(b, sizeof b, "[tonEMU] SET_HW_RENDER: type=%u version=%u.%u depth=%d stencil=%d bottom_left=%d cache_context=%d debug=%d\n",
                 (unsigned)cb->context_type, cb->version_major, cb->version_minor, (int)cb->depth, (int)cb->stencil,
                 (int)cb->bottom_left_origin, (int)cb->cache_context, (int)cb->debug_context);
        dbg(b);
    }
    switch (cb->context_type) {
    case RETRO_HW_CONTEXT_OPENGL:
    case RETRO_HW_CONTEXT_OPENGL_CORE:
    case RETRO_HW_CONTEXT_OPENGLES2:
    case RETRO_HW_CONTEXT_OPENGLES3:
    case RETRO_HW_CONTEXT_OPENGLES_VERSION:
        break;
    default:
        hwError_ = "This core wants a Vulkan/Direct3D renderer, which tonEMU does not support yet. "
                   "Switch the core's graphics API to OpenGL in its settings, or use another core.";
        dbg(("[tonEMU] " + hwError_ + "\n").c_str());
        return false;
    }
    hw_.reset();
    auto st = std::make_unique<HwState>();
    std::string err;
    // Runs on the thread that calls retro_load_game; the context stays current there until loadGame returns.
    if (!st->ctx.create(cb->context_type, cb->version_major, cb->version_minor, cb->debug_context, &err)) {
        hwError_ = "Could not create an OpenGL context: " + err;
        dbg(("[tonEMU] OpenGL context failed: " + err + "\n").c_str());
        return false;
    }
    st->cb = *cb;
    cb->get_current_framebuffer = &LibretroHost::hwFboCb;
    cb->get_proc_address = &LibretroHost::hwProcCb;
    hw_ = std::move(st);
    dbg(("[tonEMU] OpenGL context ready: " + hw_->ctx.info() + "\n").c_str());
    return true;
#else
    (void)cb;
    return false;
#endif
}

bool LibretroHost::hwAttach() {
#ifdef TONEMU_HAVE_VK
    if (vkWanted_) {   // device already exists (loadGame); only the core's context_reset is left
        if (!vk_ || !vk_->ready()) return false;
        if (!vkResetDone_) {
            vkResetDone_ = true;
            if (vkCb_.context_reset &&
                !guarded("context_reset (Vulkan)", [](void* p) { static_cast<LibretroHost*>(p)->vkCb_.context_reset(); }, this))
                return false;
        }
        return true;
    }
#endif
#ifdef _WIN32
    HwState* hw = hw_.get();            // local: if this thread is abandoned inside the GL driver / context_reset,
    if (!hw) return true;               // hw_ is gone by the time it wakes, but the leaked HwState stays valid
    if (!hw->ctx.makeCurrent()) {
        char b[200];
        snprintf(b, sizeof b, "[tonEMU] cannot make the OpenGL context current on the emulation thread (GetLastError=%lu)\n",
                 (unsigned long)hw->ctx.lastError());
        dbg(b);
        return false;
    }
    unsigned w = hw->maxW ? hw->maxW : 1024, h = hw->maxH ? hw->maxH : 1024;
    if (!hw->ctx.ensureFbo(w, h)) { dbg("[tonEMU] cannot create the OpenGL render target\n"); HwContext::release(); return false; }
    hw->attached = true;
    if (!hw->resetDone) {
        hw->resetDone = true;
        if (hw->cb.context_reset) hw->cb.context_reset();
    }
#endif
    return true;
}

bool LibretroHost::hwDetach() {
    bool ok = true;
#ifdef TONEMU_HAVE_VK
    if (vkWanted_ && vk_) {
        vk_->waitIdle();
        if (vkResetDone_ && vkCb_.context_destroy)
            ok = guarded("context_destroy (Vulkan)", [](void* p) { static_cast<LibretroHost*>(p)->vkCb_.context_destroy(); }, this);
        vkResetDone_ = false;
        return ok;
    }
#endif
#ifdef _WIN32
    if (!hw_) return true;
    hw_->attached = false;
    hw_->ctx.makeCurrent();
    if (hw_->resetDone && hw_->cb.context_destroy)
        ok = guarded("context_destroy", [](void* p) { static_cast<LibretroHost*>(p)->hw_->cb.context_destroy(); }, this);
    hw_->resetDone = false;
#endif
    return ok;
}

} // namespace tonemu