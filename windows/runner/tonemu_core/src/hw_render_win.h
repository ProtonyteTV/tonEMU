// OpenGL context for libretro cores that ask for hardware rendering (PPSSPP, Azahar / Citra,
// mupen64plus-next, SwanStation / DuckStation GL renderer, ...).
//
// How it works: a hidden 1x1 window owns a WGL context. The core renders into an FBO (colour
// texture + packed depth/stencil). After every retro_run the finished frame is read back with
// glReadPixels into the same RGBA buffer the software cores use, so the Flutter texture path
// does not change. The context is only ever current on ONE thread at a time:
//   load thread (SET_HW_RENDER / retro_load_game) ->  released at the end of loadGame (also when it fails)
//   emulation thread (context_reset, retro_run)   ->  released when the loop ends
//   stopping thread (context_destroy, unload)     ->  inside LibretroHost::stop()
// The load thread and the stopping thread may be different (a worker loads, the UI thread stops), so the
// hidden window is NOT created on any of them: HwWindowThread owns every helper window for its whole life
// (a window can only be destroyed by the thread that created it, and dies with that thread).
#pragma once
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <GL/gl.h>
#include "libretro.h"
#include <algorithm>
#include <cstddef>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <future>
#include <memory>
#include <string>
#include <thread>
#include <vector>

// GL debug output (KHR_debug) makes NVIDIA create a debug context and report every call synchronously: great for
// finding a bad GL call, but it costs frame time. Off by default; build with /DTONEMU_GL_DEBUG=1 to turn it on.
#ifndef TONEMU_GL_DEBUG
#define TONEMU_GL_DEBUG 0
#endif

namespace tonemu {

namespace hwgl { // values newer than the GL 1.1 header Windows ships
constexpr GLenum kFramebuffer = 0x8D40, kRenderbuffer = 0x8D41, kColor0 = 0x8CE0;
constexpr GLenum kDepthStencilAttachment = 0x821A, kDepth24Stencil8 = 0x88F0;
constexpr GLenum kFramebufferComplete = 0x8CD5, kRgba8 = 0x8058, kClampToEdge = 0x812F;
constexpr GLenum kPixelPackBuffer = 0x88EB, kStreamRead = 0x88E1, kReadOnly = 0x88B8;
constexpr unsigned kMaxSide = 8192;

using GenFramebuffers = void (APIENTRY*)(GLsizei, GLuint*);
using DeleteFramebuffers = void (APIENTRY*)(GLsizei, const GLuint*);
using BindFramebuffer = void (APIENTRY*)(GLenum, GLuint);
using FramebufferTexture2D = void (APIENTRY*)(GLenum, GLenum, GLenum, GLuint, GLint);
using FramebufferRenderbuffer = void (APIENTRY*)(GLenum, GLenum, GLenum, GLuint);
using CheckFramebufferStatus = GLenum (APIENTRY*)(GLenum);
using GenRenderbuffers = void (APIENTRY*)(GLsizei, GLuint*);
using DeleteRenderbuffers = void (APIENTRY*)(GLsizei, const GLuint*);
using BindRenderbuffer = void (APIENTRY*)(GLenum, GLuint);
using RenderbufferStorage = void (APIENTRY*)(GLenum, GLenum, GLsizei, GLsizei);
using BindBuffer = void (APIENTRY*)(GLenum, GLuint);
using GenBuffers = void (APIENTRY*)(GLsizei, GLuint*);
using DeleteBuffers = void (APIENTRY*)(GLsizei, const GLuint*);
using BufferData = void (APIENTRY*)(GLenum, ptrdiff_t, const void*, GLenum);
using MapBuffer = void* (APIENTRY*)(GLenum, GLenum);
using UnmapBuffer = GLboolean (APIENTRY*)(GLenum);
using CreateContextAttribsARB = HGLRC (WINAPI*)(HDC, HGLRC, const int*);
using DebugProc = void (APIENTRY*)(GLenum, GLenum, GLuint, GLenum, GLsizei, const char*, const void*);
using DebugMessageCallback = void (APIENTRY*)(DebugProc, const void*);

// KHR_debug sink: the driver says which GL call was wrong, right when it happens (synchronous).
inline void APIENTRY debugSink(GLenum source, GLenum type, GLuint id, GLenum severity, GLsizei, const char* msg, const void*) {
    if (severity == 0x826B || type == 0x8250) return;     // notifications and PERFORMANCE warnings: spam, they hid real errors
    static int n = 0;
    if (n++ > 60) return;
    char b[700];
    snprintf(b, sizeof b, "[tonEMU] GL debug: src=0x%X type=0x%X id=%u sev=0x%X: %s\n", source, type, id, severity, msg ? msg : "");
    OutputDebugStringA(b); fputs(b, stderr); fflush(stderr);
}
} // namespace hwgl

/**
 * One long-lived thread with a message loop that creates and destroys the hidden GL windows on request.
 * Callers block (bounded) until the request ran. Intentionally leaked: it ends with the process.
 */
class HwWindowThread {
public:
    static HwWindowThread& get() { static HwWindowThread* t = new HwWindowThread; return *t; }

    // The window AND its device context both belong to the helper thread. A DC taken with GetDC on a
    // short-lived thread (the game loader) is freed by Windows when that thread exits, and
    // wglMakeCurrent then fails on the emulation thread with error 2004.
    struct Win { HWND hwnd = nullptr; HDC dc = nullptr; };

    Win createWindow() {
        auto out = std::make_shared<Win>();
        run([out] {
            out->hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, L"tonEMU_hw", L"", WS_POPUP, 0, 0, 1, 1, nullptr, nullptr,
                                        GetModuleHandleW(nullptr), nullptr);
            if (out->hwnd) out->dc = GetDC(out->hwnd);
        });
        return *out;
    }
    void destroyWindow(HWND h, HDC dc) {
        if (h) run([h, dc] { if (dc) ReleaseDC(h, dc); DestroyWindow(h); });
    }

private:
    static constexpr UINT kRequest = WM_APP + 7;
    DWORD tid_ = 0;

    HwWindowThread() {
        std::promise<DWORD> ready;
        std::future<DWORD> f = ready.get_future();
        std::thread([p = std::move(ready)]() mutable {
            MSG m;
            PeekMessageW(&m, nullptr, WM_USER, WM_USER, PM_NOREMOVE); // creates this thread's message queue
            p.set_value(GetCurrentThreadId());
            while (GetMessageW(&m, nullptr, 0, 0) > 0) {
                if (m.message == kRequest && !m.hwnd) {
                    auto* fn = reinterpret_cast<std::function<void()>*>(m.lParam);
                    (*fn)();
                    delete fn;
                } else {
                    TranslateMessage(&m);
                    DispatchMessageW(&m);
                }
            }
        }).detach();
        tid_ = f.get();
    }

    /** Runs fn on the helper thread and waits for it (at most 5 s: a stuck driver must not freeze the caller). */
    bool run(std::function<void()> fn) {
        auto done = std::make_shared<std::promise<void>>();
        std::future<void> fut = done->get_future();
        auto* job = new std::function<void()>([fn = std::move(fn), done] {
            try { fn(); } catch (...) {}
            done->set_value();
        });
        if (!PostThreadMessageW(tid_, kRequest, 0, reinterpret_cast<LPARAM>(job))) { delete job; return false; }
        return fut.wait_for(std::chrono::seconds(5)) == std::future_status::ready;
    }
};

class HwContext {
public:
    HwContext() = default;
    HwContext(const HwContext&) = delete;
    HwContext& operator=(const HwContext&) = delete;
    ~HwContext() { destroy(); }

    /** Creates the window + context and leaves it current on the calling thread. */
    bool create(unsigned type, unsigned major, unsigned minor, bool debug, std::string* err) {
        destroy();
        auto fail = [&](const std::string& m) {
            if (err) *err = m;
            destroy();
            return false;
        };
        if (!registerClass()) return fail("cannot register the helper window class");
        const HwWindowThread::Win w = HwWindowThread::get().createWindow(); // window + DC on the helper thread
        hwnd_ = w.hwnd;
        dc_ = w.dc;
        if (!hwnd_) return fail("cannot create the helper window");
        if (!dc_) return fail("GetDC failed");

        PIXELFORMATDESCRIPTOR pfd{};
        pfd.nSize = sizeof pfd;
        pfd.nVersion = 1;
        pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
        pfd.iPixelType = PFD_TYPE_RGBA;
        pfd.cColorBits = 32;
        pfd.cAlphaBits = 8;
        pfd.cDepthBits = 24;
        pfd.cStencilBits = 8;
        pfd.iLayerType = PFD_MAIN_PLANE;
        int pf = ChoosePixelFormat(dc_, &pfd);
        if (!pf || !SetPixelFormat(dc_, pf, &pfd)) return fail("no usable OpenGL pixel format (graphics driver?)");

        // A plain context is a compatibility context of the highest version the driver has. It is
        // also needed to look up wglCreateContextAttribsARB.
        rc_ = wglCreateContext(dc_);
        if (!rc_ || !wglMakeCurrent(dc_, rc_)) return fail("wglCreateContext failed (graphics driver?)");

        const bool core = type == RETRO_HW_CONTEXT_OPENGL_CORE;
        const bool es = type == RETRO_HW_CONTEXT_OPENGLES2 || type == RETRO_HW_CONTEXT_OPENGLES3 ||
                        type == RETRO_HW_CONTEXT_OPENGLES_VERSION;
        if (core || es) {
            auto createAttribs = (hwgl::CreateContextAttribsARB)wglGetProcAddress("wglCreateContextAttribsARB");
            if (!createAttribs) return fail("driver has no wglCreateContextAttribsARB");
            int maj, min, mask;
            if (es) { // WGL_EXT_create_context_es2_profile (NVIDIA / AMD / Intel all have it)
                maj = type == RETRO_HW_CONTEXT_OPENGLES3 ? 3 : type == RETRO_HW_CONTEXT_OPENGLES2 ? 2 : (major ? (int)major : 2);
                min = type == RETRO_HW_CONTEXT_OPENGLES_VERSION ? (int)minor : 0;
                mask = 0x0004;
            } else {
                maj = major < 3 ? 3 : (int)major;
                min = major < 3 ? 3 : (int)minor;
                mask = 0x0001; // core profile
            }
            const int attr[] = { 0x2091, maj, 0x2092, min, 0x9126, mask, 0x2094, (debug || TONEMU_GL_DEBUG) ? 1 : 0, 0 };
            HGLRC modern = createAttribs(dc_, nullptr, attr);
            wglMakeCurrent(nullptr, nullptr);
            if (!modern) return fail("the driver refused OpenGL " + std::string(es ? "ES " : "") +
                                     std::to_string(maj) + "." + std::to_string(min));
            wglDeleteContext(rc_);
            rc_ = modern;
            if (!wglMakeCurrent(dc_, rc_)) return fail("cannot make the new OpenGL context current");
        }

        #define TE_LOAD(field, name) field = (decltype(field))wglGetProcAddress(name); if (!field) return fail("OpenGL function missing: " name)
        TE_LOAD(genFbo_, "glGenFramebuffers");
        TE_LOAD(delFbo_, "glDeleteFramebuffers");
        TE_LOAD(bindFbo_, "glBindFramebuffer");
        TE_LOAD(fboTex2D_, "glFramebufferTexture2D");
        TE_LOAD(fboRb_, "glFramebufferRenderbuffer");
        TE_LOAD(fboStatus_, "glCheckFramebufferStatus");
        TE_LOAD(genRb_, "glGenRenderbuffers");
        TE_LOAD(delRb_, "glDeleteRenderbuffers");
        TE_LOAD(bindRb_, "glBindRenderbuffer");
        TE_LOAD(rbStorage_, "glRenderbufferStorage");
        #undef TE_LOAD
        bindBuffer_ = (hwgl::BindBuffer)wglGetProcAddress("glBindBuffer"); // optional
        // Pixel-pack buffers (GL 1.5) make readback asynchronous. Optional: without them the old
        // blocking glReadPixels path is used.
        genBuf_ = (hwgl::GenBuffers)wglGetProcAddress("glGenBuffers");
        delBuf_ = (hwgl::DeleteBuffers)wglGetProcAddress("glDeleteBuffers");
        bufData_ = (hwgl::BufferData)wglGetProcAddress("glBufferData");
        mapBuf_ = (hwgl::MapBuffer)wglGetProcAddress("glMapBuffer");
        unmapBuf_ = (hwgl::UnmapBuffer)wglGetProcAddress("glUnmapBuffer");
        pboOk_ = bindBuffer_ && genBuf_ && delBuf_ && bufData_ && mapBuf_ && unmapBuf_;

        const char* v = (const char*)glGetString(GL_VERSION);
        const char* r = (const char*)glGetString(GL_RENDERER);
        info_ = std::string(v ? v : "?") + " | " + (r ? r : "?");
        if (TONEMU_GL_DEBUG)
        if (auto dbgCb = (hwgl::DebugMessageCallback)wglGetProcAddress("glDebugMessageCallback")) {
            dbgCb(hwgl::debugSink, nullptr);
            glEnable(0x92E0);   // GL_DEBUG_OUTPUT
            glEnable(0x8242);   // GL_DEBUG_OUTPUT_SYNCHRONOUS: reported on the offending call, with its stack intact
        }
        return true;
    }

    bool valid() const { return rc_ != nullptr; }
    const std::string& info() const { return info_; }
    /** Makes the context current on the calling thread. ERROR_BUSY (still current on another thread, e.g. a
     *  hand-off that has not finished) is retried for ~250 ms; the Windows error of the last failure is kept. */
    bool makeCurrent() {
        if (!rc_) { lastErr_ = ERROR_INVALID_HANDLE; return false; }
        for (int i = 0; i < 25; i++) {
            if (wglMakeCurrent(dc_, rc_) == TRUE) { lastErr_ = 0; return true; }
            lastErr_ = GetLastError();
            if (lastErr_ != ERROR_BUSY) break;
            Sleep(10);
        }
        return false;
    }
    DWORD lastError() const { return lastErr_; }
    static bool release() { return wglMakeCurrent(nullptr, nullptr) == TRUE; }
    static bool anyContextCurrent() { return wglGetCurrentContext() != nullptr; }
    unsigned fbo() const { return fbo_; }
    unsigned width() const { return w_; }   // current render target size (0 = none)
    unsigned height() const { return h_; }
    void bindFbo() { if (fbo_ && bindFbo_) bindFbo_(hwgl::kFramebuffer, fbo_); }

    /** Makes the render target at least w x h (never shrinks). Context must be current. */
    bool ensureFbo(unsigned w, unsigned h) {
        if (!rc_) return false;
        w = std::max(1u, std::min(w, hwgl::kMaxSide));
        h = std::max(1u, std::min(h, hwgl::kMaxSide));
        if (fbo_ && w <= w_ && h <= h_) return true;
        w = std::max(w, w_);
        h = std::max(h, h_);
        if (fbo_ && tex_ && rb_) {
            // Grow IN PLACE. A new FBO means a new id, and cores (GLideN64) may keep the id they were handed
            // earlier: binding a deleted FBO is "Framebuffer name must be generated" and nothing gets drawn.
            // The core's own bindings are put back afterwards.
            GLint oldTex = 0, oldRb = 0, oldFbo = 0;
            glGetIntegerv(0x8069, &oldTex);   // GL_TEXTURE_BINDING_2D
            glGetIntegerv(0x8CA7, &oldRb);    // GL_RENDERBUFFER_BINDING
            glGetIntegerv(0x8CA6, &oldFbo);   // GL_FRAMEBUFFER_BINDING
            glBindTexture(GL_TEXTURE_2D, tex_);
            glTexImage2D(GL_TEXTURE_2D, 0, hwgl::kRgba8, (GLsizei)w, (GLsizei)h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            bindRb_(hwgl::kRenderbuffer, rb_);
            rbStorage_(hwgl::kRenderbuffer, hwgl::kDepth24Stencil8, (GLsizei)w, (GLsizei)h);
            bindFbo_(hwgl::kFramebuffer, fbo_);
            const bool ok = fboStatus_(hwgl::kFramebuffer) == hwgl::kFramebufferComplete;
            glBindTexture(GL_TEXTURE_2D, (GLuint)oldTex);
            bindRb_(hwgl::kRenderbuffer, (GLuint)oldRb);
            bindFbo_(hwgl::kFramebuffer, (GLuint)oldFbo);
            if (!ok) { deleteFbo(); return false; }
            char b[160];
            snprintf(b, sizeof b, "[tonEMU] render target grown in place: %ux%u -> %ux%u (fbo %u unchanged)\n", w_, h_, w, h, fbo_);
            OutputDebugStringA(b); fputs(b, stderr);
            w_ = w; h_ = h;
            return true;
        }
        deleteFbo();

        glGenTextures(1, &tex_);
        glBindTexture(GL_TEXTURE_2D, tex_);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR); // no mipmaps: default filter would be incomplete
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, hwgl::kClampToEdge);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, hwgl::kClampToEdge);
        glTexImage2D(GL_TEXTURE_2D, 0, hwgl::kRgba8, (GLsizei)w, (GLsizei)h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        glBindTexture(GL_TEXTURE_2D, 0);

        genRb_(1, &rb_);
        bindRb_(hwgl::kRenderbuffer, rb_);
        rbStorage_(hwgl::kRenderbuffer, hwgl::kDepth24Stencil8, (GLsizei)w, (GLsizei)h);
        bindRb_(hwgl::kRenderbuffer, 0);

        genFbo_(1, &fbo_);
        bindFbo_(hwgl::kFramebuffer, fbo_);
        fboTex2D_(hwgl::kFramebuffer, hwgl::kColor0, GL_TEXTURE_2D, tex_, 0);
        fboRb_(hwgl::kFramebuffer, hwgl::kDepthStencilAttachment, hwgl::kRenderbuffer, rb_);
        if (fboStatus_(hwgl::kFramebuffer) != hwgl::kFramebufferComplete) { deleteFbo(); return false; }
        w_ = w; h_ = h;
        {
            char b[120];
            snprintf(b, sizeof b, "[tonEMU] render target created: %ux%u (fbo %u)\n", w, h, fbo_);
            OutputDebugStringA(b); fputs(b, stderr);
        }
        glViewport(0, 0, (GLsizei)w, (GLsizei)h);
        glClearColor(0.f, 0.f, 0.f, 1.f);
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
        return true;
    }

    /**
     * Copies the finished picture of the FBO into out as RGBA with alpha 255, top row first.
     * flipY: the core uses a bottom-left origin (normal GL), so rows are flipped on the way out.
     *
     * With pixel-pack buffers (normal case) glReadPixels only QUEUES a GPU->PBO copy and returns at
     * once; the picture handed back is the one read the previous frame, so the GPU never has to
     * finish the frame before the CPU continues (one frame of extra latency, ~16 ms at 60 fps).
     * The returned size (*ow x *oh) is the size of THAT picture, which can differ from w x h
     * while the core changes resolution. The flip and the alpha fix are one single pass over
     * the pixels, done while copying out of the mapped buffer.
     */
    bool readback(unsigned w, unsigned h, bool flipY, std::vector<uint8_t>& out, unsigned* ow, unsigned* oh) {
        if (!fbo_ || !w || !h || w > w_ || h > h_) return false;
        bindFbo();
        if (bindBuffer_) bindBuffer_(hwgl::kPixelPackBuffer, 0); // a core may have left a PBO bound
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glPixelStorei(GL_PACK_ROW_LENGTH, 0);
        glPixelStorei(GL_PACK_SKIP_ROWS, 0);
        glPixelStorei(GL_PACK_SKIP_PIXELS, 0);
        const size_t bytes = (size_t)w * h * 4;

        if (!pboOk_) { // blocking fallback
            scratch_.resize(bytes);
            glReadPixels(0, 0, (GLsizei)w, (GLsizei)h, GL_RGBA, GL_UNSIGNED_BYTE, scratch_.data());
            out.resize(bytes);
            copyOpaque(scratch_.data(), w, h, flipY, out.data());
            *ow = w; *oh = h;
            return true;
        }

        if (!pbo_[0].id) {
            GLuint ids[2] = { 0, 0 };
            genBuf_(2, ids);
            if (!ids[0] || !ids[1]) { pboOk_ = false; return readback(w, h, flipY, out, ow, oh); }
            pbo_[0].id = ids[0]; pbo_[1].id = ids[1];
        }
        Pbo& cur = pbo_[pboIdx_];
        Pbo& prev = pbo_[pboIdx_ ^ 1];
        bindBuffer_(hwgl::kPixelPackBuffer, cur.id);
        if (cur.cap < bytes) { bufData_(hwgl::kPixelPackBuffer, (ptrdiff_t)bytes, nullptr, hwgl::kStreamRead); cur.cap = bytes; }
        glReadPixels(0, 0, (GLsizei)w, (GLsizei)h, GL_RGBA, GL_UNSIGNED_BYTE, nullptr); // queued: offset 0 into the PBO
        cur.w = w; cur.h = h; cur.flip = flipY; cur.valid = true;

        // Show the previous frame (its copy has long finished). On the very first frame there is
        // none yet: wait for this one, once.
        Pbo& show = prev.valid ? prev : cur;
        bindBuffer_(hwgl::kPixelPackBuffer, show.id);
        const void* p = mapBuf_(hwgl::kPixelPackBuffer, hwgl::kReadOnly);
        bool ok = p != nullptr;
        if (ok) {
            out.resize((size_t)show.w * show.h * 4);
            copyOpaque((const uint8_t*)p, show.w, show.h, show.flip, out.data());
            *ow = show.w; *oh = show.h;
            unmapBuf_(hwgl::kPixelPackBuffer);
        }
        bindBuffer_(hwgl::kPixelPackBuffer, 0); // leave no pack buffer bound: the core's own GL code must not see ours
        pboIdx_ ^= 1;
        return ok;
    }

    /** libretro get_proc_address: wglGetProcAddress for GL 1.2+, opengl32.dll for the old ones. */
    static retro_proc_address_t proc(const char* name) {
        void* p = (void*)wglGetProcAddress(name);
        if (!p || p == (void*)1 || p == (void*)2 || p == (void*)3 || p == (void*)-1) {
            static HMODULE gl = LoadLibraryW(L"opengl32.dll");
            p = gl ? (void*)GetProcAddress(gl, name) : nullptr;
            if (!p) { static int n = 0; if (n++ < 40) { char b[200]; snprintf(b, sizeof b, "[tonEMU] get_proc_address: %s -> NOT FOUND\n", name ? name : "?"); OutputDebugStringA(b); fputs(b, stderr); } }
        }
        return (retro_proc_address_t)p;
    }

    /** Deletes the render target, the context and the helper window. */
    void destroy() {
        if (rc_) {
            const bool cur = wglGetCurrentContext() == rc_ || wglMakeCurrent(dc_, rc_) == TRUE;
            deletePbos(cur);
            if (cur) deleteFbo();
            else { fbo_ = rb_ = tex_ = 0; w_ = h_ = 0; } // current on another thread: leak the GL objects, never call GL without the context
            wglMakeCurrent(nullptr, nullptr);
            wglDeleteContext(rc_);
            rc_ = nullptr;
        }
        if (hwnd_) { HwWindowThread::get().destroyWindow(hwnd_, dc_); hwnd_ = nullptr; } // DC + window: the thread that created them
        dc_ = nullptr;
        w_ = h_ = 0;
    }

private:
    /** dst = src with alpha forced to 255, rows flipped when flip is set. Raw pointers on purpose:
     *  this runs over millions of pixels per frame and must stay fast even in a Debug build. */
    static void copyOpaque(const uint8_t* src, size_t w, size_t h, bool flip, uint8_t* dst) {
        const size_t stride = w * 4;
        for (size_t y = 0; y < h; y++) {
            const uint32_t* s = reinterpret_cast<const uint32_t*>(src + (flip ? h - 1 - y : y) * stride);
            uint32_t* d = reinterpret_cast<uint32_t*>(dst + y * stride);
            for (size_t x = 0; x < w; x++) d[x] = s[x] | 0xFF000000u; // little endian: A is the top byte of RGBA
        }
    }

    void deletePbos(bool haveContext) {
        if (haveContext && delBuf_)
            for (auto& p : pbo_) if (p.id) delBuf_(1, &p.id);
        pbo_[0] = pbo_[1] = Pbo{};
        pboIdx_ = 0;
    }

    static bool registerClass() {
        static const bool ok = [] {
            WNDCLASSW wc{};
            wc.style = CS_OWNDC;
            wc.lpfnWndProc = DefWindowProcW;
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpszClassName = L"tonEMU_hw";
            return RegisterClassW(&wc) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
        }();
        return ok;
    }

    void deleteFbo() {
        if (fbo_ && delFbo_) delFbo_(1, &fbo_);
        if (rb_ && delRb_) delRb_(1, &rb_);
        if (tex_) glDeleteTextures(1, &tex_);
        fbo_ = rb_ = tex_ = 0;
        w_ = h_ = 0;
    }

    HWND hwnd_ = nullptr;
    HDC dc_ = nullptr;
    HGLRC rc_ = nullptr;
    DWORD lastErr_ = 0;
    GLuint fbo_ = 0, rb_ = 0, tex_ = 0;
    unsigned w_ = 0, h_ = 0;
    std::string info_;

    hwgl::GenFramebuffers genFbo_ = nullptr;
    hwgl::DeleteFramebuffers delFbo_ = nullptr;
    hwgl::BindFramebuffer bindFbo_ = nullptr;
    hwgl::FramebufferTexture2D fboTex2D_ = nullptr;
    hwgl::FramebufferRenderbuffer fboRb_ = nullptr;
    hwgl::CheckFramebufferStatus fboStatus_ = nullptr;
    hwgl::GenRenderbuffers genRb_ = nullptr;
    hwgl::DeleteRenderbuffers delRb_ = nullptr;
    hwgl::BindRenderbuffer bindRb_ = nullptr;
    hwgl::RenderbufferStorage rbStorage_ = nullptr;
    hwgl::BindBuffer bindBuffer_ = nullptr;
    hwgl::GenBuffers genBuf_ = nullptr;
    hwgl::DeleteBuffers delBuf_ = nullptr;
    hwgl::BufferData bufData_ = nullptr;
    hwgl::MapBuffer mapBuf_ = nullptr;
    hwgl::UnmapBuffer unmapBuf_ = nullptr;
    bool pboOk_ = false;

    struct Pbo { GLuint id = 0; size_t cap = 0; unsigned w = 0, h = 0; bool flip = false, valid = false; };
    Pbo pbo_[2];
    int pboIdx_ = 0;
    std::vector<uint8_t> scratch_; // only for the blocking fallback
};

} // namespace tonemu
#endif