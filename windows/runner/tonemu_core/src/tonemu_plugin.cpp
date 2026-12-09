#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "tonemu_plugin.h"
#include "audio_out.h"
#include "core_options.h"
#include "file_util.h"
#include "libretro_host.h"
#include "system_profile_writer.h"

#include <flutter/encodable_value.h>
#include <flutter/method_channel.h>
#include <flutter/standard_method_codec.h>

#include <windows.h>
#include <ocidl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wincodec.h>
#include <wrl/client.h>
#include <xinput.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <thread>

using flutter::EncodableList;
using flutter::EncodableMap;
using flutter::EncodableValue;
using Microsoft::WRL::ComPtr;

namespace tonemu {
namespace {

using MethodCall = flutter::MethodCall<EncodableValue>;
using Result = flutter::MethodResult<EncodableValue>;

// Answers the Dart call exactly once. If a handler throws half-way, the catch block can still send an
// error (an unanswered call leaves the Dart future hanging, an exception out of the channel callback
// terminates the whole app).
class OnceResult : public Result {
public:
    explicit OnceResult(std::unique_ptr<Result> inner) : inner_(std::move(inner)) {}
protected:
    void SuccessInternal(const EncodableValue* v) override {
        if (replied_) return;
        replied_ = true;
        if (v) inner_->Success(*v); else inner_->Success();
    }
    void ErrorInternal(const std::string& code, const std::string& msg, const EncodableValue* d) override {
        if (replied_) return;
        replied_ = true;
        if (d) inner_->Error(code, msg, *d); else inner_->Error(code, msg);
    }
    void NotImplementedInternal() override {
        if (replied_) return;
        replied_ = true;
        inner_->NotImplemented();
    }
private:
    std::unique_ptr<Result> inner_;
    bool replied_ = false;
};

// Runs closures on the platform (UI) thread. Shared with every callback that may fire from another thread, so a
// callback that outlives the plugin finds a closed queue instead of a dangling pointer.
struct UiQueue {
    static constexpr UINT kMsg = WM_APP + 43;
    void post(std::function<void()> f) {
        HWND w;
        { std::lock_guard<std::mutex> l(m); if (!wnd) return; q.push_back(std::move(f)); w = wnd; }
        PostMessageW(w, kMsg, 0, 0);
    }
    void run() {                      // UI thread
        std::deque<std::function<void()>> batch;
        { std::lock_guard<std::mutex> l(m); batch.swap(q); }
        for (auto& f : batch) f();
    }
    void close() { std::lock_guard<std::mutex> l(m); wnd = nullptr; q.clear(); }
    std::mutex m;
    std::deque<std::function<void()>> q;
    HWND wnd = nullptr;
};

// ───────────── argument helpers ─────────────
const EncodableMap* Args(const MethodCall& c) {
    return c.arguments() ? std::get_if<EncodableMap>(c.arguments()) : nullptr;
}
const EncodableValue* Find(const EncodableMap* m, const char* k) {
    if (!m) return nullptr;
    auto it = m->find(EncodableValue(k));
    return it == m->end() ? nullptr : &it->second;
}
std::string Str(const EncodableMap* m, const char* k, const std::string& d = "") {
    auto* v = Find(m, k);
    auto* s = v ? std::get_if<std::string>(v) : nullptr;
    return s ? *s : d;
}
bool Bool(const EncodableMap* m, const char* k, bool d = false) {
    auto* v = Find(m, k);
    auto* b = v ? std::get_if<bool>(v) : nullptr;
    return b ? *b : d;
}
int64_t Int(const EncodableMap* m, const char* k, int64_t d = 0) {
    auto* v = Find(m, k);
    if (!v) return d;
    if (auto* i = std::get_if<int32_t>(v)) return *i;
    if (auto* i = std::get_if<int64_t>(v)) return *i;
    if (auto* x = std::get_if<double>(v)) return (int64_t)*x;
    return d;
}
double Dbl(const EncodableMap* m, const char* k, double d = 0) {
    auto* v = Find(m, k);
    if (!v) return d;
    if (auto* x = std::get_if<double>(v)) return *x;
    if (auto* i = std::get_if<int32_t>(v)) return *i;
    if (auto* i = std::get_if<int64_t>(v)) return (double)*i;
    return d;
}
fs::path Path(const std::string& utf8) { return fs::u8path(utf8); }

std::string Utf8(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

fs::path ExeDir() {
    wchar_t buf[MAX_PATH * 2];
    DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof buf / sizeof buf[0]));
    return fs::path(std::wstring(buf, n)).parent_path();
}

// Android core file name -> Windows DLL name: "libmgba_libretro_android.so" -> "mgba_libretro.dll".
std::string WinCoreName(std::string n) {
    if (n.rfind("lib", 0) == 0) n = n.substr(3);
    const std::string suffix = "_android.so";
    if (endsWith(n, suffix)) n.resize(n.size() - suffix.size());
    for (const char* g : { "_gles3", "_gles2" }) {
        size_t p = n.find(g);
        if (p != std::string::npos) n.erase(p, strlen(g));
    }
    return n + ".dll";
}

// ───────────── Android keycode -> RetroPad id (change here if the layout feels wrong) ─────────────
int RetroIdFromAndroid(int key) {
    switch (key) {
    case 19: return RETRO_DEVICE_ID_JOYPAD_UP;     case 20: return RETRO_DEVICE_ID_JOYPAD_DOWN;
    case 21: return RETRO_DEVICE_ID_JOYPAD_LEFT;   case 22: return RETRO_DEVICE_ID_JOYPAD_RIGHT;
    case 96: return RETRO_DEVICE_ID_JOYPAD_A;      case 97: return RETRO_DEVICE_ID_JOYPAD_B;
    case 99: return RETRO_DEVICE_ID_JOYPAD_X;      case 100: return RETRO_DEVICE_ID_JOYPAD_Y;
    case 102: return RETRO_DEVICE_ID_JOYPAD_L;     case 103: return RETRO_DEVICE_ID_JOYPAD_R;
    case 104: return RETRO_DEVICE_ID_JOYPAD_L2;    case 105: return RETRO_DEVICE_ID_JOYPAD_R2;
    case 106: return RETRO_DEVICE_ID_JOYPAD_L3;    case 107: return RETRO_DEVICE_ID_JOYPAD_R3;
    case 108: return RETRO_DEVICE_ID_JOYPAD_START; case 109: return RETRO_DEVICE_ID_JOYPAD_SELECT;
    default: return -1;
    }
}

// ───────────── PNG / JPG writer (WIC) ─────────────
bool SaveImage(const fs::path& path, const std::vector<uint8_t>& rgba, int w, int h, int maxWidth) {
    if (w <= 0 || h <= 0) return false;
    int ow = w, oh = h;
    if (maxWidth > 0 && w > maxWidth) { ow = maxWidth; oh = std::max(1, h * maxWidth / w); }
    std::string ext = core_options::lower(path.extension().u8string());
    bool jpg = ext == ".jpg" || ext == ".jpeg";
    int bpp = jpg ? 3 : 4;
    std::vector<uint8_t> px((size_t)ow * oh * bpp);
    for (int y = 0; y < oh; y++) {
        const uint8_t* srow = &rgba[(size_t)(y * h / oh) * w * 4];
        uint8_t* d = &px[(size_t)y * ow * bpp];
        for (int x = 0; x < ow; x++, d += bpp) {
            const uint8_t* s = srow + (size_t)(x * w / ow) * 4;
            d[0] = s[2]; d[1] = s[1]; d[2] = s[0];  // BGR(A)
            if (!jpg) d[3] = 255;
        }
    }
    struct ComScope {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED); // S_FALSE / RPC_E_CHANGED_MODE: fine, WIC still works
        ~ComScope() { if (SUCCEEDED(hr)) CoUninitialize(); }
    } comScope;
    ComPtr<IWICImagingFactory> f;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) return false;
    std::error_code ec;
    if (path.has_parent_path()) fs::create_directories(path.parent_path(), ec);
    ComPtr<IWICStream> stream;
    if (FAILED(f->CreateStream(&stream)) || FAILED(stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE))) return false;
    ComPtr<IWICBitmapEncoder> enc;
    if (FAILED(f->CreateEncoder(jpg ? GUID_ContainerFormatJpeg : GUID_ContainerFormatPng, nullptr, &enc))) return false;
    if (FAILED(enc->Initialize(stream.Get(), WICBitmapEncoderNoCache))) return false;
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> props;
    if (FAILED(enc->CreateNewFrame(&frame, &props)) || FAILED(frame->Initialize(props.Get()))) return false;
    frame->SetSize(ow, oh);
    WICPixelFormatGUID fmt = jpg ? GUID_WICPixelFormat24bppBGR : GUID_WICPixelFormat32bppBGRA;
    frame->SetPixelFormat(&fmt);
    if (FAILED(frame->WritePixels(oh, (UINT)(ow * bpp), (UINT)px.size(), px.data()))) return false;
    return SUCCEEDED(frame->Commit()) && SUCCEEDED(enc->Commit());
}

std::string RegString(HKEY root, const wchar_t* key, const wchar_t* name) {
    wchar_t buf[256]; DWORD sz = sizeof buf;
    if (RegGetValueW(root, key, name, RRF_RT_REG_SZ, nullptr, buf, &sz) != ERROR_SUCCESS) return {};
    return Utf8(buf);
}

} // namespace

// ═══════════════════════════════════════════════════════════════════════════
struct TonEmuPlugin::Impl {
    flutter::TextureRegistrar* textures;
    std::unique_ptr<flutter::MethodChannel<EncodableValue>> channel;
    LibretroHost& host = LibretroHost::instance();
    AudioOut audio;

    // texture
    std::unique_ptr<flutter::TextureVariant> texture;
    int64_t textureId = -1;
    std::mutex texMutex;
    std::vector<uint8_t> texBuf;
    std::atomic<int> filterMode{0};   // 0 none, 1 sharp, 2 crt, 3 lcd (video filter, CPU post-process)
    std::vector<uint8_t> filtOut;     // filtered / upscaled copy of the frame (what Flutter reads)
    FlutterDesktopPixelBuffer pixelBuffer{};
    std::thread notifier;
    std::atomic<bool> notifierRun{false};

    // input
    std::thread padThread;
    std::atomic<bool> padRun{false}, uiCaptured{false}, swapAB{false}, swapXY{false};
    std::atomic<bool> comboHotkeys{false};  // Select + button = menu / quick save / ... (like Android)
    std::atomic<bool> pauseGate{false};     // auto-paused: only A / B ("resumeGate") does anything
    std::atomic<bool> gameActive{false};    // a game is running (otherwise the pad drives the app UI)
    // Buttons held through sendVirtualInput / sendVirtualAnalog (the keyboard and touch overlay are handled in Dart).
    // A key-up that goes to another window or to a dialog never arrives, so the pad thread lets go of these when
    // the app loses the foreground, a menu captures the UI, or a new game starts.
    std::atomic<uint32_t> virtMask[2]{};
    std::atomic<bool> releaseVirt{false};
    void VirtButton(unsigned port, unsigned id, bool down) {
        if (port < 2 && id < 32) { if (down) virtMask[port].fetch_or(1u << id); else virtMask[port].fetch_and(~(1u << id)); }
        host.setButton(port, id, down);
    }
    void ReleaseVirtual() {            // pad thread: padMask is its own
        for (unsigned p = 0; p < 2; p++) {
            uint32_t m = virtMask[p].exchange(0);
            for (unsigned id = 0; m; id++, m >>= 1)
                if ((m & 1) && !((padMask[p] >> id) & 1)) host.setButton(p, id, false);   // a held pad button stays
        }
    }
    static bool AppIsForeground() {
        HWND f = GetForegroundWindow();
        DWORD pid = 0;
        if (f) GetWindowThreadProcessId(f, &pid);
        return pid == GetCurrentProcessId();
    }
    std::atomic<int> gameGen{0};            // bumps per game so the pad thread re-sends held buttons
    std::atomic<float> deadzone{0.15f};
    uint16_t padMask[2] = {0, 0};      // pad thread only
    WORD hkPrev[2] = {0, 0};           // pad thread only: previous raw buttons, for hotkey edges
    fs::path root;

    // native -> Dart events. MethodChannel may only be used on the platform (UI) thread, so other
    // threads queue an event and wake a hidden message-only window created on the UI thread.
    static constexpr UINT kMsgEvent = WM_APP + 41;
    static constexpr UINT kMsgLoadDone = WM_APP + 42;
    HWND msgWnd = nullptr;
    std::mutex evMutex;
    std::shared_ptr<UiQueue> ui = std::make_shared<UiQueue>();
    std::deque<std::pair<std::string, EncodableValue>> events;

    static LRESULT CALLBACK MsgProc(HWND h, UINT m, WPARAM w, LPARAM l) {
        if (m == kMsgEvent) {
            if (auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(h, GWLP_USERDATA))) self->DrainEvents();
            return 0;
        }
        if (m == UiQueue::kMsg) {
            if (auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(h, GWLP_USERDATA))) self->ui->run();
            return 0;
        }
        if (m == kMsgLoadDone) {
            if (auto* self = reinterpret_cast<Impl*>(GetWindowLongPtrW(h, GWLP_USERDATA))) self->OnLoadDone();
            return 0;
        }
        return DefWindowProcW(h, m, w, l);
    }
    void CreateMsgWindow() {
        WNDCLASSW wc{};
        wc.lpfnWndProc = MsgProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"tonEMU_events";
        RegisterClassW(&wc); // fails harmlessly when already registered
        msgWnd = CreateWindowExW(0, L"tonEMU_events", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
        if (msgWnd) SetWindowLongPtrW(msgWnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
        { std::lock_guard<std::mutex> l(ui->m); ui->wnd = msgWnd; }
    }
    void DrainEvents() { // UI thread
        std::deque<std::pair<std::string, EncodableValue>> batch;
        { std::lock_guard<std::mutex> l(evMutex); batch.swap(events); }
        if (channel) for (auto& e : batch) channel->InvokeMethod(e.first, std::make_unique<EncodableValue>(e.second));
    }
    /** Thread-safe. Dart side: EmulatorBridge.init() handles 'hotkey', 'gamepad' and 'nav'. */
    void Emit(const char* method, EncodableValue arg) {
        if (!msgWnd) return;
        { std::lock_guard<std::mutex> l(evMutex); if (events.size() < 256) events.emplace_back(method, std::move(arg)); }
        PostMessageW(msgWnd, kMsgEvent, 0, 0);
    }
    void Hotkey(const char* name) { Emit("hotkey", EncodableValue(std::string(name))); }

    // fullscreen (borderless, on the monitor the window is on)
    bool fullscreen = false;
    WINDOWPLACEMENT prevPlace{};
    LONG_PTR prevStyle = 0;

    HWND fsWnd = nullptr;
    // Our own top-level window. GetForegroundWindow() alone could be ANOTHER program's window when tonEMU
    // is in the background, and that one would have been made borderless / fullscreen.
    static HWND OwnWindow() {
        for (HWND h : { GetActiveWindow(), GetForegroundWindow() }) {
            if (!h) continue;
            DWORD pid = 0;
            GetWindowThreadProcessId(h, &pid);
            if (pid == GetCurrentProcessId()) return GetAncestor(h, GA_ROOT);
        }
        return nullptr;
    }

    void SetFullscreen(bool on) {
        if (on == fullscreen) return;
        HWND h = on ? OwnWindow() : ((fsWnd && IsWindow(fsWnd)) ? fsWnd : OwnWindow());
        if (!h) { if (!on) fullscreen = false; return; }
        if (on) {
            prevPlace.length = sizeof prevPlace;
            GetWindowPlacement(h, &prevPlace);
            prevStyle = GetWindowLongPtr(h, GWL_STYLE);
            MONITORINFO mi{}; mi.cbSize = sizeof mi;
            if (!GetMonitorInfo(MonitorFromWindow(h, MONITOR_DEFAULTTONEAREST), &mi)) return;
            SetWindowLongPtr(h, GWL_STYLE, prevStyle & ~(LONG_PTR)WS_OVERLAPPEDWINDOW);
            SetWindowPos(h, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top,
                         mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top,
                         SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            fsWnd = h;
        } else {
            SetWindowLongPtr(h, GWL_STYLE, prevStyle);
            SetWindowPlacement(h, &prevPlace);
            SetWindowPos(h, nullptr, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_FRAMECHANGED);
            fsWnd = nullptr;
        }
        fullscreen = on;
    }

    Impl(flutter::BinaryMessenger* m, flutter::TextureRegistrar* t) : textures(t) {
        channel = std::make_unique<flutter::MethodChannel<EncodableValue>>(
            m, "com.jedplatforms.jedEmu/core", &flutter::StandardMethodCodec::GetInstance());
        channel->SetMethodCallHandler([this](const MethodCall& c, std::unique_ptr<Result> r) {
            const std::string& mn = c.method_name();
            if (mn == "startGame") { RequestStart(c, std::move(r)); return; }            // answered when the load is done
            if (mn == "saveState" || mn == "loadState") { RequestState(c, std::move(r), mn == "saveState"); return; }
            if (mn == "stateSize") { RequestStateSize(std::move(r)); return; }           // asked on the emulation thread
            if (mn == "takeScreenshot") { RequestScreenshot(c, std::move(r)); return; }  // both: answered from a background thread
            OnceResult once(std::move(r));
            try { Handle(c, &once); }
            catch (const std::exception& e) {
                OutputDebugStringA(("[tonEMU] native exception in " + c.method_name() + ": " + e.what() + "\n").c_str());
                once.Error("native_error", e.what());
            }
            catch (...) {
                OutputDebugStringA(("[tonEMU] unknown native exception in " + c.method_name() + "\n").c_str());
                once.Error("native_error", "unexpected native error");
            }
        });
        CreateMsgWindow();
        audio.onDeviceLost = [this] { if (gameActive) Hotkey("audioNoisy"); }; // headphones unplugged etc.
        // The core crashed / shut itself down: without this the game just froze on its last frame.
        // Dart: case 'coreStopped' in the hotkey switch (unknown names are ignored by the current build).
        host.onCoreStopped = [this] { if (gameActive) Hotkey("coreStopped"); };
        StartPads(); // runs for the whole app: in the library / menus the pad navigates the UI
    }
    ~Impl() {
        ++startGen;                                  // cancels a load in flight ...
        if (loader.joinable()) loader.join();        // ... which cannot be interrupted: wait for it, then tear it down below
        loading = false; pending.reset(); activeResult.reset();
        StopGame();
        host.onCoreStopped = nullptr;
        padRun = false; if (padThread.joinable()) padThread.join();
        ui->close();
        if (msgWnd) { SetWindowLongPtrW(msgWnd, GWLP_USERDATA, 0); DestroyWindow(msgWnd); msgWnd = nullptr; }
    }

    // ───────────── video filter ─────────────
    // Works for EVERY core: they all hand the host a plain RGBA frame. When a filter is on, the
    // frame is first enlarged by a whole-number factor with nearest-neighbour (pixels stay square and
    // hard-edged: Flutter's smooth scaling then only touches the last small fraction), and the effect
    // is drawn on that enlarged picture, so scanlines / LCD grid have real pixels to work with.
    // Returns the buffer to show (src itself when no filter) and updates w / h.
    const std::vector<uint8_t>& ApplyFilter(const std::vector<uint8_t>& src, int& w, int& h) {
        const int mode = filterMode;
        if (mode == 0 || w < 1 || h < 1 || src.size() < (size_t)w * h * 4) return src;

        int k = std::max(1, 1080 / h);                   // aim for roughly 1080 px tall
        k = std::min(k, std::max(1, 3840 / w));          // never wider than ~4K
        k = std::min(k, 8);
        while (k > 1 && (size_t)w * k * h * k > 3000000) k--; // CPU / memory cap for big frames
        const int ow = w * k, oh = h * k;
        filtOut.resize((size_t)ow * oh * 4);

        auto mul = [](uint8_t* p, int f) { // f/256 of the brightness
            p[0] = (uint8_t)((p[0] * f) >> 8);
            p[1] = (uint8_t)((p[1] * f) >> 8);
            p[2] = (uint8_t)((p[2] * f) >> 8);
        };

        // 1) nearest-neighbour enlarge by k
        const uint32_t* s32 = (const uint32_t*)src.data();
        uint32_t* o32 = (uint32_t*)filtOut.data();
        for (int y = 0; y < h; y++) {
            const uint32_t* sr = s32 + (size_t)y * w;
            uint32_t* row = o32 + (size_t)y * k * ow;
            for (int x = 0; x < w; x++) {
                uint32_t px = sr[x];
                for (int i = 0; i < k; i++) row[(size_t)x * k + i] = px;
            }
            for (int j = 1; j < k; j++) std::memcpy(row + (size_t)j * ow, row, (size_t)ow * 4);
        }

        // 2) the effect
        uint8_t* o = filtOut.data();
        if (mode == 1) {                 // sharp
            if (k == 1 && w >= 3 && h >= 3) { // HD frame (nothing to enlarge): mild 3x3 sharpen
                for (int y = 1; y < h - 1; y++)
                    for (int x = 1; x < w - 1; x++) {
                        const uint8_t* c = &src[((size_t)y * w + x) * 4];
                        uint8_t* d = &o[((size_t)y * w + x) * 4];
                        for (int ch = 0; ch < 3; ch++) {
                            const ptrdiff_t st = (ptrdiff_t)w * 4;
                            int v = 5 * c[ch] - c[ch - 4] - c[ch + 4] - c[ch - st] - c[ch + st];
                            d[ch] = (uint8_t)std::max(0, std::min(255, v));
                        }
                    }
            }
        } else if (mode == 2) {          // crt: scanlines, one dark band at the bottom of every source line
            if (k == 1) {
                for (int y = 1; y < oh; y += 2)
                    for (int x = 0; x < ow; x++) mul(&o[((size_t)y * ow + x) * 4], 180);
            } else {
                int fac[8];
                const int dark = std::max(1, k / 3);
                for (int j = 0; j < k; j++)
                    fac[j] = j >= k - dark ? 112 : (k >= 4 && j == k - dark - 1 ? 205 : 256);
                for (int y = 0; y < oh; y++) {
                    int f = fac[y % k];
                    if (f == 256) continue;
                    uint8_t* row = &o[(size_t)y * ow * 4];
                    for (int x = 0; x < ow; x++) mul(row + (size_t)x * 4, f);
                }
            }
        } else if (mode == 3) {          // lcd: dark gap on the right and bottom of every source pixel
            if (k == 1) {
                for (int y = 0; y < oh; y++)
                    for (int x = 0; x < ow; x++)
                        if (x % 3 == 2 || y % 4 == 3) mul(&o[((size_t)y * ow + x) * 4], 217);
            } else {
                const int gap = std::max(1, k / 5);
                for (int y = 0; y < oh; y++) {
                    const bool darkRow = (y % k) >= k - gap;
                    uint8_t* row = &o[(size_t)y * ow * 4];
                    for (int x = 0; x < ow; x++) {
                        if (darkRow || (x % k) >= k - gap) mul(row + (size_t)x * 4, 150);
                    }
                }
            }
        }
        w = ow; h = oh;
        return filtOut;
    }

    const FlutterDesktopPixelBuffer* CopyBuffer(size_t, size_t) {
        std::lock_guard<std::mutex> l(texMutex);
        int w = 0, h = 0;
        if (!host.copyFrame(texBuf, w, h)) return nullptr;
        const std::vector<uint8_t>& shown = ApplyFilter(texBuf, w, h); // may enlarge: w / h follow
        pixelBuffer.buffer = shown.data();
        pixelBuffer.width = (size_t)w;
        pixelBuffer.height = (size_t)h;
        pixelBuffer.release_callback = nullptr;
        pixelBuffer.release_context = nullptr;
        return &pixelBuffer;
    }

    void CreateTexture() {
        texture = std::make_unique<flutter::TextureVariant>(flutter::PixelBufferTexture(
            [this](size_t w, size_t h) -> const FlutterDesktopPixelBuffer* { return CopyBuffer(w, h); }));
        textureId = textures->RegisterTexture(texture.get());
        notifierRun = true;
        notifier = std::thread([this] {
            uint64_t seen = 0;
            while (notifierRun) {
                // Sleeps until the emulation thread publishes a frame (was: polling every 4 ms, 250 wake-ups/s).
                // The timeout only bounds how long StopGame() waits for this thread to notice it must end.
                uint64_t s = host.waitFrame(seen, 50);
                if (s != seen) { seen = s; textures->MarkTextureFrameAvailable(textureId); }
            }
        });
    }

    // ───────────── gamepad (XInput) ─────────────
    int Swap(int id) {
        if (swapAB) { if (id == RETRO_DEVICE_ID_JOYPAD_A) id = RETRO_DEVICE_ID_JOYPAD_B; else if (id == RETRO_DEVICE_ID_JOYPAD_B) id = RETRO_DEVICE_ID_JOYPAD_A; }
        if (swapXY) { if (id == RETRO_DEVICE_ID_JOYPAD_X) id = RETRO_DEVICE_ID_JOYPAD_Y; else if (id == RETRO_DEVICE_ID_JOYPAD_Y) id = RETRO_DEVICE_ID_JOYPAD_X; }
        return id;
    }

    static int16_t Axis(SHORT v, float dz, bool invert) {
        float f = v / 32768.f;
        if (std::fabs(f) < dz) return 0;
        f = (f > 0 ? f - dz : f + dz) / (1.f - dz);
        int out = (int)(f * 32767.f);
        return (int16_t)std::max(-32767, std::min(32767, invert ? -out : out));
    }

    // Pad -> app UI (library, settings, dialogs, in-game menu): D-pad / left stick move the focus,
    // A activates, B goes back. Held directions repeat. Names match EmulatorBridge.nav on the Dart side.
    struct NavState {
        bool down[6] = {};
        std::chrono::steady_clock::time_point next[6];
        bool primed = false;
    } nav;
    void NavPad(const XINPUT_GAMEPAD& g, bool active) {
        using Clock = std::chrono::steady_clock;
        static const char* names[6] = { "up", "down", "left", "right", "a", "b" };
        const bool now[6] = {
            (g.wButtons & XINPUT_GAMEPAD_DPAD_UP) != 0 || g.sThumbLY > 16000,
            (g.wButtons & XINPUT_GAMEPAD_DPAD_DOWN) != 0 || g.sThumbLY < -16000,
            (g.wButtons & XINPUT_GAMEPAD_DPAD_LEFT) != 0 || g.sThumbLX < -16000,
            (g.wButtons & XINPUT_GAMEPAD_DPAD_RIGHT) != 0 || g.sThumbLX > 16000,
            (g.wButtons & XINPUT_GAMEPAD_A) != 0,
            (g.wButtons & XINPUT_GAMEPAD_B) != 0,
        };
        if (!active) { nav.primed = false; return; }
        if (!nav.primed) { // just switched to UI mode: a button already held (the one that opened the menu) must not fire
            for (int i = 0; i < 6; i++) nav.down[i] = now[i];
            nav.primed = true;
            return;
        }
        const auto t = Clock::now();
        for (int i = 0; i < 6; i++) {
            if (!now[i]) { nav.down[i] = false; continue; }
            if (!nav.down[i]) {
                nav.down[i] = true;
                nav.next[i] = t + std::chrono::milliseconds(380);
                Emit("nav", EncodableValue(std::string(names[i])));
            } else if (i < 4 && t >= nav.next[i]) {
                nav.next[i] = t + std::chrono::milliseconds(90);
                Emit("nav", EncodableValue(std::string(names[i])));
            }
        }
    }

    void ApplyPad(int port, const XINPUT_GAMEPAD& raw, bool blocked) {
        XINPUT_GAMEPAD g = raw;
        const bool inGame = gameActive && !uiCaptured && !pauseGate;
        // Auto-paused: "press A or B to continue" (the buttons themselves never reach the game).
        if (gameActive && pauseGate && !uiCaptured) {
            const WORD edge = g.wButtons & ~hkPrev[port] & (XINPUT_GAMEPAD_A | XINPUT_GAMEPAD_B);
            if (edge) Hotkey("resumeGate");
        }
        // Combo hotkeys: hold Select, press another button (same table as the settings footer).
        if (inGame && comboHotkeys && (g.wButtons & XINPUT_GAMEPAD_BACK)) {
            struct H { WORD bit; const char* name; };
            static const H hk[] = {
                { XINPUT_GAMEPAD_START, "menu" },          { XINPUT_GAMEPAD_RIGHT_SHOULDER, "quickSave" },
                { XINPUT_GAMEPAD_LEFT_SHOULDER, "quickLoad" }, { XINPUT_GAMEPAD_Y, "fastForward" },
                { XINPUT_GAMEPAD_X, "nextSlot" },          { XINPUT_GAMEPAD_RIGHT_THUMB, "screenshot" },
                { XINPUT_GAMEPAD_LEFT_THUMB, "mute" },
            };
            const WORD edge = g.wButtons & ~hkPrev[port];
            for (auto& h : hk) {
                if (edge & h.bit) Hotkey(h.name);
                g.wButtons &= ~h.bit; // the game never sees a hotkey press
            }
        }
        hkPrev[port] = raw.wButtons;

        struct M { WORD bit; int id; };
        static const M map[] = {
            { XINPUT_GAMEPAD_DPAD_UP, RETRO_DEVICE_ID_JOYPAD_UP }, { XINPUT_GAMEPAD_DPAD_DOWN, RETRO_DEVICE_ID_JOYPAD_DOWN },
            { XINPUT_GAMEPAD_DPAD_LEFT, RETRO_DEVICE_ID_JOYPAD_LEFT }, { XINPUT_GAMEPAD_DPAD_RIGHT, RETRO_DEVICE_ID_JOYPAD_RIGHT },
            { XINPUT_GAMEPAD_A, RETRO_DEVICE_ID_JOYPAD_B }, { XINPUT_GAMEPAD_B, RETRO_DEVICE_ID_JOYPAD_A },   // Xbox bottom = RetroPad B
            { XINPUT_GAMEPAD_X, RETRO_DEVICE_ID_JOYPAD_Y }, { XINPUT_GAMEPAD_Y, RETRO_DEVICE_ID_JOYPAD_X },
            { XINPUT_GAMEPAD_LEFT_SHOULDER, RETRO_DEVICE_ID_JOYPAD_L }, { XINPUT_GAMEPAD_RIGHT_SHOULDER, RETRO_DEVICE_ID_JOYPAD_R },
            { XINPUT_GAMEPAD_LEFT_THUMB, RETRO_DEVICE_ID_JOYPAD_L3 }, { XINPUT_GAMEPAD_RIGHT_THUMB, RETRO_DEVICE_ID_JOYPAD_R3 },
            { XINPUT_GAMEPAD_START, RETRO_DEVICE_ID_JOYPAD_START }, { XINPUT_GAMEPAD_BACK, RETRO_DEVICE_ID_JOYPAD_SELECT },
        };
        uint32_t now = 0; // bit n = retro id n
        if (!blocked) {
            for (auto& m : map) if (g.wButtons & m.bit) now |= 1u << Swap(m.id);
            if (g.bLeftTrigger > 40) now |= 1u << RETRO_DEVICE_ID_JOYPAD_L2;
            if (g.bRightTrigger > 40) now |= 1u << RETRO_DEVICE_ID_JOYPAD_R2;
        }
        uint32_t diff = now ^ padMask[port];
        for (unsigned id = 0; id < 16; id++)
            if (diff & (1u << id)) host.setButton((unsigned)port, id, (now >> id) & 1);
        padMask[port] = (uint16_t)now;
        float dz = deadzone;
        host.setAxis((unsigned)port, 0, 0, blocked ? 0 : Axis(g.sThumbLX, dz, false));
        host.setAxis((unsigned)port, 0, 1, blocked ? 0 : Axis(g.sThumbLY, dz, true));   // XInput up is +, libretro up is -
        host.setAxis((unsigned)port, 1, 0, blocked ? 0 : Axis(g.sThumbRX, dz, false));
        host.setAxis((unsigned)port, 1, 1, blocked ? 0 : Axis(g.sThumbRY, dz, true));
    }

    void StartPads() {
        if (padRun) return;
        padRun = true;
        padThread = std::thread([this] {
            using Clock = std::chrono::steady_clock;
            bool present[4] = { false, false, false, false };
            bool active[2] = { false, false };
            bool anyPad = false;
            int seenGen = gameGen;
            auto lastScan = Clock::now() - std::chrono::seconds(2);
            while (padRun) {
                // XInputGetState on an EMPTY slot is slow; polling all four every 4 ms cost real
                // time. Known pads are polled every tick, empty slots are only re-checked each second.
                bool scan = Clock::now() - lastScan >= std::chrono::seconds(1);
                if (scan) lastScan = Clock::now();
                if (seenGen != gameGen) { seenGen = gameGen; padMask[0] = padMask[1] = 0; ReleaseVirtual(); } // a new game starts with nothing held
                const bool isActive = gameActive;
                const bool uiMode = !isActive || uiCaptured; // pad drives the app, not the game
                if (releaseVirt.exchange(false) || (isActive && !AppIsForeground())) ReleaseVirtual();
                int port = 0;
                bool navDone = false;
                for (DWORD u = 0; u < 4 && port < 2; u++) {
                    if (!present[u] && !scan) continue;
                    XINPUT_STATE st{};
                    if (XInputGetState(u, &st) != ERROR_SUCCESS) { present[u] = false; continue; }
                    present[u] = true;
                    active[port] = true;
                    if (!navDone && port == 0) { NavPad(st.Gamepad, uiMode && !pauseGate); navDone = true; }
                    ApplyPad(port++, st.Gamepad, uiMode || pauseGate); // game input is held back while paused too
                }
                if (!navDone) NavPad(XINPUT_GAMEPAD{}, false);
                // A pad that vanished mid-game must not leave a button or stick held down.
                for (int p = port; p < 2; p++)
                    if (active[p]) { ApplyPad(p, XINPUT_GAMEPAD{}, true); active[p] = false; }
                // Plug / unplug -> Dart (hides the touch buttons, "pause when disconnected", toasts).
                bool now = present[0] || present[1] || present[2] || present[3];
                if (now != anyPad) { anyPad = now; Emit("gamepad", EncodableValue(now)); }
                std::this_thread::sleep_for(std::chrono::milliseconds(now || isActive ? 4 : 16));
            }
        });
    }
    static bool AnyPad() {
        for (DWORD u = 0; u < 4; u++) { XINPUT_STATE st{}; if (XInputGetState(u, &st) == ERROR_SUCCESS) return true; }
        return false;
    }

    // ───────────── game lifecycle ─────────────
    void StopGame() {
        SetThreadExecutionState(ES_CONTINUOUS);   // let the screen sleep again (UI thread, same one that set it)
        gameActive = false; pauseGate = false;
        if (loading) { ++startGen; return; }  // the load worker owns the host: it is cancelled, OnLoadDone() tears it down
        notifierRun = false; if (notifier.joinable()) notifier.join();
        audio.stop();
        host.stop();
        if (textureId >= 0) {
            // Unregistering is asynchronous: the raster thread can still be inside CopyBuffer. Wait for the
            // engine's "done" callback before the texture object (and the buffers it points at) go away.
            auto done = std::make_shared<std::promise<void>>();
            auto fut = done->get_future();
            textures->UnregisterTexture(textureId, [done] { done->set_value(); });
            fut.wait_for(std::chrono::seconds(2));
            textureId = -1;
        }
        texture.reset();
    }

    // ───────────── save states / screenshots (off the UI thread) ─────────────
    // jedTimeMachine and auto-save call these in the background. They used to block the platform thread until the
    // file was on disk (the whole app froze), and the emulation thread for the write as well. Now the emulation
    // thread only snapshots, the disk work runs on a background thread, and the reply to Dart is posted back to
    // the platform thread through `ui`.
    void RequestState(const MethodCall& c, std::unique_ptr<Result> r, bool save) {
        auto result = std::make_shared<OnceResult>(std::move(r));
        try {
            if (loading) { result->Success(EncodableValue(false)); return; }
            fs::path path = Path(Str(Args(c), "path"));
            auto reply = [q = ui, result](bool ok) {          // called from the I/O thread (or the emulation thread)
                q->post([result, ok] { result->Success(EncodableValue(ok)); });
            };
            if (save) host.saveStateAsync(path, reply); else host.loadStateAsync(path, reply);
        } catch (const std::exception& e) {
            result->Error("native_error", e.what());
        } catch (...) {
            result->Error("native_error", "unexpected native error");
        }
    }

    /** Dart: EmulatorBridge.stateSize(). Without this the call was "not implemented" -> 0 forever, so the
     *  resume-from-autosave wait loop spun for 120 s and jedTimeMachine never took a snapshot. */
    void RequestStateSize(std::unique_ptr<Result> r) {
        auto result = std::make_shared<OnceResult>(std::move(r));
        try {
            if (loading) { result->Success(EncodableValue(int64_t(0))); return; }
            host.stateSizeAsync([q = ui, result](size_t n) {
                q->post([result, n] { result->Success(EncodableValue((int64_t)n)); });
            });
        } catch (const std::exception& e) {
            result->Error("native_error", e.what());
        } catch (...) {
            result->Error("native_error", "unexpected native error");
        }
    }

    void RequestScreenshot(const MethodCall& c, std::unique_ptr<Result> r) {
        auto result = std::make_shared<OnceResult>(std::move(r));
        try {
            const EncodableMap* a = Args(c);
            auto px = std::make_shared<std::vector<uint8_t>>();
            int w = 0, h = 0;
            if (!host.copyFrame(*px, w, h)) { result->Success(EncodableValue(false)); return; }   // a quick memory copy
            fs::path path = Path(Str(a, "path"));
            const int maxW = (int)Int(a, "maxWidth");
            std::thread([q = ui, result, px, w, h, path, maxW] {   // scaling + PNG / JPG encoding is the slow part
                bool ok = false;
                try { ok = SaveImage(path, *px, w, h, maxW); } catch (...) {}
                q->post([result, ok] { result->Success(EncodableValue(ok)); });
            }).detach();
        } catch (const std::exception& e) {
            result->Error("native_error", e.what());
        } catch (...) {
            result->Error("native_error", "unexpected native error");
        }
    }

    // ───────────── game start (off the UI thread) ─────────────
    // loadCore + retro_load_game take seconds (ISOs, BIOS boot, shader caches) and used to freeze the whole app.
    // They now run on a worker thread while the UI keeps pumping. While the worker runs it OWNS the LibretroHost:
    // the UI thread must not stop() / start() it. A stopGame or a second startGame during the load only bumps
    // `startGen`; the worker notices at its next checkpoint. Everything that must happen on the platform thread
    // (texture, host.start, the reply to Dart, tearing a cancelled / failed load down) is done in OnLoadDone(),
    // which runs when the worker posts kMsgLoadDone, and only after the worker is finished with the host.
    struct StartReq {
        std::string core, rom, root, shader, nickname, layout;
        int month = 1, day = 1;
        bool bootBios = false;
        OptionMap options;
    };
    struct LoadDone { int gen = 0; bool ok = false; std::string err; };
    struct Pending { std::shared_ptr<const StartReq> req; std::unique_ptr<OnceResult> result; };

    bool loading = false;                    // UI thread only: a worker is loading (it owns `host`)
    std::atomic<int> startGen{0};            // bumped by every start / stop: a load whose gen is stale is cancelled
    std::thread loader;
    std::mutex doneMutex;                    // worker -> UI hand-over of the outcome
    LoadDone outcome;
    bool hasOutcome = false;
    std::unique_ptr<OnceResult> activeResult;  // the Dart call of the load in flight (UI thread only)
    std::unique_ptr<Pending> pending;          // a start that arrived during a load; runs when that load is over

    static StartReq ParseStart(const EncodableMap* a) {
        StartReq q;
        q.core = Str(a, "core"); q.rom = Str(a, "romPath"); q.root = Str(a, "root");
        q.shader = Str(a, "shader");       // saved video filter sent by the Dart side at start
        q.nickname = Str(a, "nickname"); q.layout = Str(a, "layout");
        q.month = (int)Int(a, "birthMonth", 1); q.day = (int)Int(a, "birthDay", 1);
        q.bootBios = Bool(a, "bootBios");
        if (auto* o = Find(a, "options"))
            if (auto* m = std::get_if<EncodableMap>(o))
                for (auto& [k, v] : *m) {
                    auto* ks = std::get_if<std::string>(&k); auto* vs = std::get_if<std::string>(&v);
                    if (ks && vs) q.options[*ks] = *vs;
                }
        return q;
    }

    /** UI thread. Takes over the Dart result: it is answered from OnLoadDone() (or at once on an early error). */
    void RequestStart(const MethodCall& c, std::unique_ptr<Result> r) {
        auto result = std::make_unique<OnceResult>(std::move(r));
        try {
            if (!msgWnd) { result->Error("start_failed", "internal error: no message window"); return; }
            auto req = std::make_shared<const StartReq>(ParseStart(Args(c)));
            if (loading) {
                ++startGen;   // cancels the load in flight; the newest request wins
                if (pending && pending->result) pending->result->Error("start_cancelled", "replaced by a newer start");
                pending = std::make_unique<Pending>(Pending{ req, std::move(result) });
                return;
            }
            BeginLoad(req, std::move(result));
        } catch (const std::exception& e) {
            if (result) result->Error("start_failed", std::string("unexpected error: ") + e.what());
        } catch (...) {
            if (result) result->Error("start_failed", "unexpected error while starting the game");
        }
    }

    /** UI thread, no load in flight. */
    void BeginLoad(std::shared_ptr<const StartReq> req, std::unique_ptr<OnceResult> result) {
        StopGame();
        uiCaptured = false; // the menu of the previous game sets it; it used to stay on and block the new game's pad
        if (req->core.empty() || req->root.empty()) { result->Error("start_failed", "core/root missing"); return; }
        root = Path(req->root);
        filterMode = req->shader == "sharp" ? 1 : req->shader == "crt" ? 2 : req->shader == "lcd" ? 3 : 0;
        const int gen = ++startGen;
        activeResult = std::move(result);
        loading = true;
        try {
            loader = std::thread([this, req, gen] {
                std::string err;
                bool ok = false;
                try { ok = LoadOnWorker(*req, gen, &err); }
                catch (const std::exception& e) { err = std::string("unexpected error: ") + e.what(); }
                catch (...) { err = "unexpected error while starting the game"; }
                { std::lock_guard<std::mutex> l(doneMutex); outcome = LoadDone{ gen, ok, err }; hasOutcome = true; }
                PostMessageW(msgWnd, kMsgLoadDone, 0, 0);   // last thing the worker does with `this`
            });
        } catch (const std::exception& e) {
            loading = false;
            activeResult->Error("start_failed", std::string("cannot start the loader thread: ") + e.what());
            activeResult.reset();
        }
    }

    /** Worker thread: only host + file work here, nothing that needs the platform thread. */
    bool LoadOnWorker(const StartReq& q, int gen, std::string* err) {
        auto cancelled = [&] { if (startGen.load() != gen) { *err = "cancelled"; return true; } return false; };
        fs::path dll = ExeDir() / "cores" / q.core;
        LibretroHost::Dirs dirs{ Path(q.root) / "system", Path(q.root) / "saves" };

        system_profile::apply(q.core, dirs.system, dirs.saves, q.nickname, q.month, q.day);
        if (cancelled()) return false;
        // One start attempt. vulkan = true asks the PS1 / PSP core for its Vulkan renderer.
        auto attempt = [&](bool vulkan) -> bool {
        if (!host.loadCore(dll, dirs, err)) return false;
        if (cancelled()) return false;

        for (auto& v : core_options::initial(host.coreName(), q.layout, q.options, q.bootBios, vulkan))
            host.setVariable(v.key, v.value);

        // "<rom file name>.<core>.srm", e.g. saves/Game.gba.mgba.srm (same shape the old Android folder used)
        std::string coreShort = host.coreName();
        size_t p = coreShort.find("_libretro");
        if (p != std::string::npos) coreShort.resize(p);
        // u8string + u8path: string() is the ANSI code page on Windows and garbled non-ASCII ROM names.
        std::string romName = q.rom.empty() ? "game" : Path(q.rom).filename().u8string();
        fs::path sram = dirs.saves / Path(romName + "." + coreShort + ".srm");
        if (cancelled()) return false;
        return host.loadGame(Path(q.rom), sram, err);   // the long part; releases the GL context on every path
        };

        if (core_options::wantsVulkan(q.options) && core_options::supportsVulkan(q.core)) {
            if (attempt(true)) return true;
            if (cancelled()) return false;
            // Old GPU / driver without a usable Vulkan: the game still starts, on OpenGL.
            OutputDebugStringA(("[tonEMU] Vulkan start failed (" + *err + "): retrying with OpenGL\n").c_str());
            fputs(("[tonEMU] Vulkan start failed (" + *err + "): retrying with OpenGL\n").c_str(), stderr);
            err->clear();
        }
        return attempt(false);
    }

    /** UI thread, from kMsgLoadDone. The worker is finished with `host` by now. */
    void OnLoadDone() {
        LoadDone d;
        { std::lock_guard<std::mutex> l(doneMutex); if (!hasOutcome) return; d = std::move(outcome); hasOutcome = false; }
        if (loader.joinable()) loader.join();       // it only has to return from its lambda
        loading = false;
        std::unique_ptr<OnceResult> result = std::move(activeResult);
        const bool cancelled = d.gen != startGen.load();   // stopGame / a newer start arrived during the load
        if (!d.ok || cancelled) {
            host.stop();                            // always safe: unloads whatever got loaded, frees the GL context
            gameActive = false;
            if (result) {
                if (cancelled) result->Error("start_cancelled", "the game was stopped while it was loading");
                else result->Error("start_failed", d.err);
            }
        } else {
            try {
                CreateTexture();                    // platform thread only
                ++gameGen;
                pauseGate = false;
                gameActive = true;
                // A gamepad does not count as user activity for Windows: without this the screen saver / display
                // sleep kicks in during long gamepad-only sessions.
                SetThreadExecutionState(ES_CONTINUOUS | ES_DISPLAY_REQUIRED | ES_SYSTEM_REQUIRED);
                host.start();
                audio.start(host);
                if (result) result->Success(EncodableValue(textureId));
            } catch (const std::exception& e) {
                StopGame();
                if (result) result->Error("start_failed", std::string("unexpected error: ") + e.what());
            } catch (...) {
                StopGame();
                if (result) result->Error("start_failed", "unexpected error while starting the game");
            }
        }
        if (pending) {                              // a start that came in during the load runs now
            auto next = std::move(pending);
            BeginLoad(std::move(next->req), std::move(next->result));
        }
    }

    // Calls that read or change game state the load worker is still building (coreName_, tasks, paused_ ...):
    // answered with a harmless default while loading, so they cannot race with it or leak into the new game.
    static bool NeedsLoadedGame(const std::string& m) {
        static const char* const names[] = { "getFrameAspect", "getRenderer", "setScreenLayout", "setPaused", "setFastForward", "setMuted",
                                             "resetGame", "setCheats", "applyCheat", "setCoreOptions" };
        for (const char* n : names) if (m == n) return true;
        return false;
    }

    // ───────────── method channel ─────────────
    void Handle(const MethodCall& c, Result* r) {
        const std::string& m = c.method_name();
        const EncodableMap* a = Args(c);
        auto ok = [&](bool v) { r->Success(EncodableValue(v)); };

        // "startGame" never gets here: RequestStart() answers it once the load worker is done.
        if (loading && NeedsLoadedGame(m)) {
            if (m == "resetGame" || m == "setCheats" || m == "applyCheat" || m == "setCoreOptions") ok(false);
            else r->Success();
            return;
        }
        if (m == "stopGame") { StopGame(); ok(true); }
        else if (m == "resolveCore") {
            std::string name = WinCoreName(Str(a, "core"));
            std::error_code ec;
            if (fs::exists(ExeDir() / "cores" / name, ec)) r->Success(EncodableValue(name)); else r->Success();
        }
        else if (m == "getFrameAspect") {
            // DS / 3DS: the frame is both screens with square pixels, so its own width / height is the
            // shape. Every other core (PS1, N64, ...) has non-square pixels or changes resolution
            // mid-game: the core's own display aspect is the right shape, not the raw pixel size.
            const std::string& cn = host.coreName();
            bool dual = core_options::isMelonDs(cn) || core_options::is3ds(cn);
            double fa = dual ? host.frameAspect() : (host.hasFrame() ? host.aspect() : 0.0);
            if (fa > 0) r->Success(EncodableValue(fa)); else r->Success();
        }
        else if (m == "getRenderer") r->Success(EncodableValue(host.isRunning() ? host.rendererName() : std::string()));
        else if (m == "isReady") ok(host.isRunning() && host.hasFrame());
        else if (m == "getVideoAspect") { if (host.hasFrame()) r->Success(EncodableValue(host.aspect())); else r->Success(); }
        else if (m == "hasGamepad") ok(Impl::AnyPad());
        else if (m == "setUiCaptured") {
            const bool cap = Bool(a, "captured");
            if (cap && !uiCaptured) releaseVirt = true;   // a menu / dialog opened: its key-ups will not reach the game
            uiCaptured = cap;
            r->Success();
        }
        else if (m == "setInputConfig") {
            swapAB = Bool(a, "swapAB"); swapXY = Bool(a, "swapXY");
            deadzone = (float)std::max(0.0, std::min(0.9, Dbl(a, "deadzone", 0.15)));
            comboHotkeys = Bool(a, "comboHotkeys");
            r->Success();
        }
        else if (m == "setShader") {
            std::string sh = Str(a, "shader");
            filterMode = sh == "sharp" ? 1 : sh == "crt" ? 2 : sh == "lcd" ? 3 : 0;
            if (textureId >= 0) textures->MarkTextureFrameAvailable(textureId); // also updates while paused
            r->Success();
        }
        else if (m == "refreshVideo") {
            if (textureId >= 0) textures->MarkTextureFrameAvailable(textureId);
            r->Success();
        }
        else if (m == "setPauseGate") { pauseGate = Bool(a, "on"); r->Success(); } // pad A / B then sends 'resumeGate'
        else if (m == "sendVirtualInput") {
            int id = RetroIdFromAndroid((int)Int(a, "keyCode", -1));
            if (id >= 0) VirtButton((unsigned)Int(a, "port"), (unsigned)Swap(id), Bool(a, "isDown"));
            r->Success();
        }
        else if (m == "sendVirtualAnalog") {
            unsigned port = (unsigned)Int(a, "port"); int src = (int)Int(a, "source");
            double x = Dbl(a, "x"), y = Dbl(a, "y");
            if (src == 0) { // d-pad from a stick-like control
                VirtButton(port, RETRO_DEVICE_ID_JOYPAD_LEFT,  x < -0.5);
                VirtButton(port, RETRO_DEVICE_ID_JOYPAD_RIGHT, x > 0.5);
                VirtButton(port, RETRO_DEVICE_ID_JOYPAD_UP,    y < -0.5);
                VirtButton(port, RETRO_DEVICE_ID_JOYPAD_DOWN,  y > 0.5);
            } else {
                unsigned idx = src == 1 ? 0 : 1;
                host.setAxis(port, idx, 0, (int16_t)(std::max(-1.0, std::min(1.0, x)) * 32767));
                host.setAxis(port, idx, 1, (int16_t)(std::max(-1.0, std::min(1.0, y)) * 32767));
            }
            r->Success();
        }
        else if (m == "sendTouch") {
            int action = (int)Int(a, "action");
            double x = std::max(0.0, std::min(1.0, Dbl(a, "x"))), y = std::max(0.0, std::min(1.0, Dbl(a, "y")));
            host.setPointer((int16_t)(x * 65534 - 32767), (int16_t)(y * 65534 - 32767), action != 2);
            r->Success();
        }
        else if (m == "setFastForward") { host.setSpeed((int)Int(a, "speed", 1)); r->Success(); }
        else if (m == "setPaused") { host.setPaused(Bool(a, "paused")); r->Success(); }
        else if (m == "setMuted") { host.setMuted(Bool(a, "muted")); r->Success(); }
        else if (m == "resetGame") { host.reset(); ok(true); }
        else if (m == "setScreenLayout") {
            for (auto& v : core_options::screenLayout(host.coreName(), Str(a, "layout"))) host.setVariable(v.key, v.value);
            r->Success();
        }
        else if (m == "setCoreOption") { host.setVariable(Str(a, "key"), Str(a, "value")); r->Success(); }
        else if (m == "setCoreOptions") {
            if (!host.isRunning()) { ok(false); return; }
            if (auto* o = Find(a, "options"))
                if (auto* mp = std::get_if<EncodableMap>(o))
                    for (auto& [k, v] : *mp) {
                        auto* ks = std::get_if<std::string>(&k); auto* vs = std::get_if<std::string>(&v);
                        if (ks && vs) host.setVariable(*ks, *vs);
                    }
            ok(true);
        }
        else if (m == "getCoreOptions") {
            EncodableList out;
            for (auto& o : host.options())
                out.emplace_back(EncodableMap{ { EncodableValue("key"), EncodableValue(o.key) },
                                               { EncodableValue("description"), EncodableValue(o.description) },
                                               { EncodableValue("value"), EncodableValue(o.value) } });
            r->Success(EncodableValue(out));
        }
        else if (m == "setCheats") {
            std::vector<LibretroHost::CheatEntry> list;
            if (auto* v = Find(a, "cheats"))
                if (auto* l = std::get_if<EncodableList>(v))
                    for (auto& e : *l)
                        if (auto* em = std::get_if<EncodableMap>(&e))
                            list.push_back({ (int)Int(em, "index"), Bool(em, "enabled"), Str(em, "code") });
            host.setCheats(std::move(list));
            ok(true);
        }
        else if (m == "applyCheat") { host.applyCheat({ (int)Int(a, "index"), Bool(a, "enabled"), Str(a, "code") }); ok(true); }
        else if (m == "exportToGallery") {
            PWSTR pics = nullptr; bool done = false;
            if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Pictures, 0, nullptr, &pics))) {
                fs::path src = Path(Str(a, "path"));
                fs::path dst = fs::path(pics) / Path(Str(a, "album", "tonEMU")) / src.filename();
                done = copyFile(src, dst);
                CoTaskMemFree(pics);
            }
            ok(done);
        }
        else if (m == "startMirror") { // the one texture already holds the full picture: Flutter shows it twice, cropped
            if (textureId < 0) { r->Success(); return; }
            r->Success(EncodableValue(EncodableMap{ { EncodableValue("id"), EncodableValue(textureId) } }));
        }
        else if (m == "stopMirror") ok(true);
        else if (m == "openUrl") {
            auto s = Str(a, "url");
            // Only web links: ShellExecute "open" would happily start any file or program it is given.
            bool web = s.rfind("http://", 0) == 0 || s.rfind("https://", 0) == 0;
            std::wstring w;
            if (web) {
                int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
                if (n > 0) {
                    w.assign((size_t)n, L'\0');
                    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
                }
            }
            ok(!w.empty() && (INT_PTR)ShellExecuteW(nullptr, L"open", w.c_str(), nullptr, nullptr, SW_SHOWNORMAL) > 32);
        }
        else if (m == "openStorageInFiles") {
            ok(!root.empty() && (INT_PTR)ShellExecuteW(nullptr, L"explore", root.c_str(), nullptr, nullptr, SW_SHOWNORMAL) > 32);
        }
        else if (m == "toggleFullscreen") { SetFullscreen(!fullscreen); ok(fullscreen); }
        else if (m == "isFullscreen") ok(fullscreen);
        else if (m == "getDeviceInfo") r->Success(EncodableValue(DeviceInfoMap()));
        else r->NotImplemented();   // Android-only: installApk, canInstallApks, pickLegacyFolder, importLegacyTree, ...
    }

    static EncodableMap DeviceInfoMap() {
        auto put = [](EncodableMap& m, const char* k, const std::string& v) { m[EncodableValue(k)] = EncodableValue(v); };
        EncodableMap m;
        std::string maker = RegString(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\BIOS", L"SystemManufacturer");
        std::string prod = RegString(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\BIOS", L"SystemProductName");
        std::string model = (maker + " " + prod);
        put(m, "model", model.size() > 1 ? model : "Windows PC");
        put(m, "cpu", RegString(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"ProcessorNameString"));
        SYSTEM_INFO si; GetNativeSystemInfo(&si);
        put(m, "cores", std::to_string(si.dwNumberOfProcessors));
        DWORD mhz = 0, sz = sizeof mhz;
        if (RegGetValueW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0", L"~MHz", RRF_RT_REG_DWORD, nullptr, &mhz, &sz) == ERROR_SUCCESS)
            put(m, "maxMhz", std::to_string(mhz));
        DISPLAY_DEVICEW dd{}; dd.cb = sizeof dd;
        if (EnumDisplayDevicesW(nullptr, 0, &dd, 0)) put(m, "gpu", Utf8(dd.DeviceString));
        MEMORYSTATUSEX ms{}; ms.dwLength = sizeof ms;
        long long ramMb = 0;
        if (GlobalMemoryStatusEx(&ms)) ramMb = (long long)(ms.ullTotalPhys / (1024 * 1024));
        put(m, "ramMb", std::to_string(ramMb));
        put(m, "android", "Windows"); put(m, "api", "0"); put(m, "abi", "x86_64"); put(m, "is64", "true");
        put(m, "tier", ramMb >= 12000 && si.dwNumberOfProcessors >= 8 ? "high" : (ramMb < 4000 || si.dwNumberOfProcessors < 4 ? "low" : "mid"));
        return m;
    }
};

TonEmuPlugin::TonEmuPlugin(flutter::BinaryMessenger* m, flutter::TextureRegistrar* t) : impl_(new Impl(m, t)) {}
TonEmuPlugin::~TonEmuPlugin() = default;

} // namespace tonemu