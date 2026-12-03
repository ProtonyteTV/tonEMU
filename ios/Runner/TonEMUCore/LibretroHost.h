// LibretroHost.h - tiny libretro frontend in plain C (one core at a time).
// Swift talks to it through the bridging header. No Apple APIs in here, so it stays portable.
#ifndef LIBRETRO_HOST_H
#define LIBRETRO_HOST_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct LHost LHost;

/// OpenGL ES bridge supplied by the app (Swift). The C host stays free of Apple APIs: it only calls
/// these hooks. A context is created lazily, and only when the core asks for hardware rendering.
typedef struct {
  void *ctx;
  int (*create)(void *ctx);                       /// make an OpenGL ES 3 context, current on this thread. 1 = ok
  void (*make_current)(void *ctx, int on);        /// bind (1) / release (0) the context on the calling thread
  unsigned (*alloc)(void *ctx, int w, int h, int depth, int stencil); /// core render target; returns its FBO (0 = failed)
  void (*present)(void *ctx, int w, int h, int flip);  /// copy the top-left w*h of the render target to the screen texture
  void (*destroy)(void *ctx);
} LHGLHooks;

/// Vulkan bridge supplied by the app (LHVulkan.c, on top of MoltenVK). Nothing Vulkan is created until the
/// core asks for a Vulkan context; the C host only forwards the libretro environment calls.
typedef struct {
  void *ctx;
  int (*setup)(void *ctx, const void *negotiation);   /// make instance + device. negotiation = the core's (may be NULL). 1 = ok
  const void *(*iface)(void *ctx);                     /// the retro_hw_render_interface_vulkan the core asked for
  /// Submit what the core queued for this frame. When dst is not NULL also write the newest finished picture there
  /// as BGRA (alpha 255, w rows of h pixels, rows dst_pitch bytes apart; 0 = tightly packed). It may be the previous
  /// frame (the GPU is not waited for). Returns 1 when dst holds a new picture.
  int (*read_frame)(void *ctx, int w, int h, uint32_t *dst, size_t dst_pitch);
  void (*destroy)(void *ctx);                          /// frees everything including ctx
} LHVKHooks;

/// Optional zero-extra-copy path for GPU (Vulkan) frames. The host asks for a destination, the picture is written
/// straight into it and then published, so the frame never exists as a second CPU copy. All four run on the
/// emulation thread. Without a sink (or when acquire returns NULL) the LHFrameCb path below is used.
typedef struct {
  void *ctx;
  uint32_t *(*acquire)(void *ctx, int w, int h, size_t *pitchBytes);  /// writable BGRA rows, NULL = not available now
  void (*publish)(void *ctx, int w, int h);                            /// the acquired destination holds a finished picture
  void (*discard)(void *ctx);                                          /// nothing was written: release the destination
  void (*again)(void *ctx);                                            /// show the previous picture again (duplicate frame)
} LHFrameSink;

/// Called on the emulation thread with a BGRA (0xAARRGGBB little endian) frame, alpha already 255.
typedef void (*LHFrameCb)(void *ctx, const uint32_t *bgra, int width, int height);

LHost *lh_create(void);
/// Stops the thread, flushes the battery save, unloads game + core, frees everything.
void lh_destroy(LHost *h);

/// Opens the core library and checks it. Returns 1 on success, 0 on failure (message in err).
int lh_load_core(LHost *h, const char *corePath, char *err, int errLen);
void lh_set_dirs(LHost *h, const char *systemDir, const char *saveDir);
void lh_set_username(LHost *h, const char *name);
void lh_set_sram_path(LHost *h, const char *path);       // before lh_load_game; NULL = no battery save
void lh_set_controller(LHost *h, int port, int device);   // before lh_load_game (PS1: 261, Saturn: 1)
void lh_set_frame_cb(LHost *h, LHFrameCb cb, void *ctx);
/// Optional, before lh_start. Copied by value; the ctx must outlive the host.
void lh_set_frame_sink(LHost *h, const LHFrameSink *sink);
/// Before lh_load_game. Without hooks, cores that want a GPU context are told "not supported".
void lh_set_gl_hooks(LHost *h, const LHGLHooks *hooks);
/// Before lh_load_game. Without hooks, cores that ask for Vulkan are told "not supported". The host takes
/// ownership of hooks->ctx and frees it in lh_destroy.
void lh_set_vk_hooks(LHost *h, const LHVKHooks *hooks);

/// Core options the user / app forces. Safe before and after the game starts.
void lh_set_option(LHost *h, const char *key, const char *value);

/// Loads the game (path may be NULL for cores that run without content). 1 = ok.
int lh_load_game(LHost *h, const char *gamePath, char *err, int errLen);
int  lh_start(LHost *h, char *err, int errLen);            // starts the emulation thread. 1 = ok (sets up the GL context first)

int  lh_ready(LHost *h);                                   // 1 once a frame was drawn
double lh_aspect(LHost *h);                                // width/height of the picture, 0 if unknown
void lh_set_paused(LHost *h, int paused);
void lh_set_speed(LHost *h, int speed);                    // 1 = normal, 2/3/4... fast forward
void lh_set_muted(LHost *h, int muted);
/// 1 when this process may run JIT code (iOS: a debugger is attached / CS_DEBUGGED is set). Cores that
/// have a recompiler are much faster with it (3DS, PSP, PS1); everything else must stay on the interpreter.
int  lh_jit_available(void);
/// What the process can really do: 0 = no debugger (no JIT), 1 = debugger attached but generated code did not run,
/// 2 = generated code runs through mmap+mprotect (what cores use), 3 = only MAP_JIT works (cores cannot use it). Tested once, by running a tiny function.
int  lh_jit_status(void);
/// Same answer as lh_jit_status() but never runs the test: -1 = not tested yet. Use it for logs and info screens.
int  lh_jit_peek(void);
/// Forget the cached JIT answer: the next lh_jit_status() / lh_jit_available() asks the system again. Call it when the
/// app comes back from StikDebug (which enables JIT by attaching to the process and then detaching), with no game running.
void lh_jit_recheck(void);
/// 1 while a debugger is attached right now (Xcode / lldb, or StikDebug before it detaches); 0 when none is.
int  lh_jit_debugger_attached(void);
/// Call before anything asks for JIT. 0 (default): never run the code-execution test, so a debugger never stops
/// on its deliberate fault; with a debugger attached the status is then 1 (not tested) and cores get "no JIT".
/// 1: run the real test once per device + iOS build (lldb stops once on EXC_BAD_ACCESS: press Continue).
void lh_jit_set_probe_allowed(int on);
/// Call before anything asks for JIT. 1: executable memory the core asks for is moved onto MAP_JIT pages (the only
/// kind this phone runs under a debugger) and JIT is offered to cores when a MAP_JIT test page runs (status 3).
/// Also makes the start-up test MAP_JIT-only, so no deliberate fault and no debugger stop.
void lh_jit_set_redirect(int on);
/// Call once at start-up: where to remember the JIT test result and a stamp that changes with every app build.
void lh_jit_set_cache(const char *path, const char *stamp);
/// Executable-memory requests the loaded core made while JIT was off (they are refused, the core falls back).
int  lh_jit_blocked(void);
/// Before lh_load_core. What the core is told when it asks "can I JIT?" (libretro GET_JIT_CAPABLE). Without this
/// call the answer is lh_jit_available(). Lets the app say "no" for a core whose JIT crashes even with a debugger.
void lh_set_jit_allowed(LHost *h, int allowed);
/// Rolling averages over the last ~second: milliseconds spent inside retro_run per frame, and the frames
/// per second the core really delivers. If runMs is above 1000/fps the core itself is the bottleneck.
void lh_perf(LHost *h, double *runMs, double *fps);
int  lh_reset(LHost *h);

/// Size in bytes of the core's serialized state (0 = unknown / core not ready yet). Cheap enough to ask once per
/// game, so the app can refuse a state-based feature for a core whose states are huge BEFORE writing one.
size_t lh_state_size(LHost *h);
/// 1 when the core draws with OpenGL ES or Vulkan. iOS kills an app that submits GPU work from the background,
/// so a state must not be written for such a core while the app is in the background.
int  lh_uses_gpu(LHost *h);
int  lh_save_state(LHost *h, const char *path);
int  lh_load_state(LHost *h, const char *path);
void lh_flush_sram(LHost *h);

int  lh_snapshot(LHost *h, uint32_t **outPixels, int *w, int *hgt);  // free with lh_free
void lh_free(void *p);

void lh_cheat_reset(LHost *h);
void lh_cheat_set(LHost *h, unsigned index, int enabled, const char *code);

int  lh_option_count(LHost *h);
int  lh_option_info(LHost *h, int i, const char **key, const char **desc, const char **value);

/// src: 0 = on-screen controls, 1 = physical gamepad. id = RETRO_DEVICE_ID_JOYPAD_*.
void lh_pad_set(LHost *h, int src, int port, int id, int down);
void lh_pad_set_mask(LHost *h, int src, int port, uint32_t mask);
/// source: 0 = dpad-as-stick, 1 = left stick, 2 = right stick. x/y in -1..1 (y down = positive).
void lh_axis_set(LHost *h, int src, int port, int source, float x, float y);
/// x/y in 0..1 over the picture.
void lh_pointer(LHost *h, int pressed, float x, float y);

/// Fills interleaved stereo floats for the audio output. Call from the audio render thread.
void lh_audio_render(LHost *h, float *out, int frames, double outRate);

#ifdef __cplusplus
}
#endif
#endif
