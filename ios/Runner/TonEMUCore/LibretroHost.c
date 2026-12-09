#include "LibretroHost.h"

#include <dlfcn.h>
#ifndef RTLD_DEFAULT
#define RTLD_DEFAULT ((void *)0)
#endif
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#ifdef __APPLE__
#include <pthread/qos.h>
#endif
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* JIT enforcement state (the guard itself is Apple-only, see below). */
#include <dlfcn.h>
static atomic_int       lh_nojit_on;          /* 1 while the loaded core was told "no JIT" */
static atomic_uintptr_t lh_core_base;         /* load address of that core's image */
static atomic_int       lh_blocked_count;     /* requests refused so far */
static atomic_int       lh_redirect_enabled;  /* app opted in to the MAP_JIT redirect (lh_jit_set_redirect) */
static atomic_int       lh_redirect_on;       /* 1 while the loaded core's executable memory is redirected to MAP_JIT */

#ifdef __APPLE__
/* iOS: the sandbox denies shm_open (errno 1), and SwanStation needs it for its memory arena, so it
   aborts with "Failed to allocate memory". dyld interposing applies to EVERY image in the process
   (libnotify maps its own shared page this way), so the real call goes first and the temp-file
   stand-in is used only when it is denied. mmap(MAP_SHARED) treats an unlinked temp file the same. */
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <stdarg.h>
static int lh_shm_open(const char *name, int oflag, ...) {
  mode_t mode = 0;
  if (oflag & O_CREAT) { va_list ap; va_start(ap, oflag); mode = (mode_t)va_arg(ap, int); va_end(ap); }
  int fd = shm_open(name, oflag, mode);            /* inside the interposing image: the real one */
  if (fd >= 0 || (errno != EPERM && errno != EACCES)) return fd;
  if (!(oflag & O_CREAT)) return fd;               /* only stand in for "create a new region" */
  char path[1024], tmp[1024];
  const char *t = getenv("TMPDIR");
  if (!t || !*t) { if (confstr(_CS_DARWIN_USER_TEMP_DIR, tmp, sizeof tmp)) t = tmp; }
  snprintf(path, sizeof path, "%s/lh_shm_XXXXXX", (t && *t) ? t : "/tmp");
  fd = mkstemp(path);
  if (fd >= 0) unlink(path);
  { static int logged; if (!logged) { logged = 1;
      fprintf(stderr, "[tonEMU] shm_open(%s) denied by iOS: using an unlinked temp file (fd=%d)\n", name ? name : "?", fd); } }
  return fd;
}
static int lh_shm_unlink(const char *name) {
  int r = shm_unlink(name);
  if (r != 0 && (errno == EPERM || errno == EACCES || errno == ENOENT)) return 0;
  return r;
}
/* "No JIT" is enforced, not just announced.
   Telling a core "GET_JIT_CAPABLE = no" only works if the core listens. A core (or a library inside it, such as
   PPSSPP's vertex decoder) that makes executable memory anyway gets a page iOS refuses to run: EXC_BAD_ACCESS,
   code=2, address == PC. With a debugger attached mprotect(PROT_EXEC) can even SUCCEED while the process is not
   really allowed to run the code, which fits "Debug crashes, Release works".
   So while a core runs with JIT off, executable-memory requests made BY THAT CORE'S OWN CODE fail with EPERM and the
   core falls back to its interpreter. Only the core's image is judged (the return address is looked up), so
   Flutter's debug-mode Dart JIT and everything else in the process are left alone. */
static int lh_caller_is_core(void *ra) {
  Dl_info di;
  return dladdr(ra, &di) && (uintptr_t)di.dli_fbase == atomic_load(&lh_core_base);
}
static void lh_note_blocked(const char *what, void *ra, int prot) {
  int n = atomic_fetch_add(&lh_blocked_count, 1) + 1;
  if (n <= 3) {                                 /* the first few are enough to learn who asked */
    Dl_info di; const char *sym = (dladdr(ra, &di) && di.dli_sname) ? di.dli_sname : "?";
    fprintf(stderr, "[tonEMU] JIT is off: refused %s(prot=%d) from the core (in %s)%s\n", what, prot, sym,
            n == 3 ? " (further refusals not logged)" : "");
  }
}
/* ── MAP_JIT redirect ───────────────────────────────────────────────────────────────────────────────────────
   This phone refuses to run code from pages a core made with mmap(RW) + mprotect(RX), but MAP_JIT pages work
   (Flutter's own JIT uses them). While the redirect is on, the core's executable memory is moved onto MAP_JIT
   pages without the core noticing:
     - mmap(... PROT_EXEC ...) from the core gets MAP_JIT added;
     - mprotect(PROT_EXEC) on ordinary pages: the range is replaced, at the same address, by a MAP_JIT mapping that
       holds the same bytes, and the call succeeds. Later mprotect calls on that range pass straight through.
   Any step that fails answers EPERM, which is what the core already gets when JIT is off. */
#define LH_JR_MAX 64
static struct { uintptr_t a; size_t n; } lh_jr[LH_JR_MAX];
static int lh_jr_count;
static pthread_mutex_t lh_jr_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_int lh_redirect_logged;

static int lh_jr_has(uintptr_t a, size_t n) {
  int hit = 0;
  pthread_mutex_lock(&lh_jr_lock);
  for (int i = 0; i < lh_jr_count && !hit; i++) hit = a >= lh_jr[i].a && a + n <= lh_jr[i].a + lh_jr[i].n;
  pthread_mutex_unlock(&lh_jr_lock);
  return hit;
}
static void lh_jr_add(uintptr_t a, size_t n) {
  pthread_mutex_lock(&lh_jr_lock);
  if (lh_jr_count < LH_JR_MAX) { lh_jr[lh_jr_count].a = a; lh_jr[lh_jr_count].n = n; lh_jr_count++; }
  pthread_mutex_unlock(&lh_jr_lock);
}
static void lh_jr_clear(void) { pthread_mutex_lock(&lh_jr_lock); lh_jr_count = 0; pthread_mutex_unlock(&lh_jr_lock); }
static void lh_redirect_note(const char *what, void *addr, size_t len) {
  if (atomic_fetch_add(&lh_redirect_logged, 1) < 6)
    fprintf(stderr, "[tonEMU] JIT redirect: %s %p len=%zu moved to MAP_JIT\n", what, addr, len);
}
/* Replaces [addr, addr+len) by a MAP_JIT mapping with the same contents. addr is page aligned (mprotect needs it). */
static int lh_to_jit(void *addr, size_t len) {
  const size_t page = 16384;
  len = (len + page - 1) & ~(page - 1);
  if (len == 0 || len > ((size_t)256 << 20) || ((uintptr_t)addr & (page - 1))) return -1;
  void *tmp = malloc(len);
  if (!tmp) return -1;
  memcpy(tmp, addr, len);
  void *p = mmap(addr, len, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANON | MAP_JIT | MAP_FIXED, -1, 0);
  if (p == MAP_FAILED) { free(tmp); return -1; }
  memcpy(addr, tmp, len);
  free(tmp);
  lh_jr_add((uintptr_t)addr, len);
  return 0;
}
static int lh_mprotect(void *addr, size_t len, int prot) {
  if ((prot & PROT_EXEC) && atomic_load(&lh_nojit_on) && lh_caller_is_core(__builtin_return_address(0))) {
    lh_note_blocked("mprotect", __builtin_return_address(0), prot);
    errno = EPERM; return -1;
  }
  if ((prot & PROT_EXEC) && atomic_load(&lh_redirect_on) && lh_caller_is_core(__builtin_return_address(0))
      && !lh_jr_has((uintptr_t)addr, len)) {
    if (lh_to_jit(addr, len) == 0) { lh_redirect_note("mprotect", addr, len); return 0; }
    lh_note_blocked("mprotect(redirect failed)", __builtin_return_address(0), prot);
    errno = EPERM; return -1;
  }
  return mprotect(addr, len, prot);
}
static void *lh_mmap(void *addr, size_t len, int prot, int flags, int fd, off_t off) {
  if ((prot & PROT_EXEC) && atomic_load(&lh_nojit_on) && lh_caller_is_core(__builtin_return_address(0))) {
    lh_note_blocked("mmap", __builtin_return_address(0), prot);
    errno = EPERM; return MAP_FAILED;
  }
  if ((prot & PROT_EXEC) && atomic_load(&lh_redirect_on) && (flags & MAP_ANON) && !(flags & MAP_JIT)
      && lh_caller_is_core(__builtin_return_address(0))) {
    void *p = mmap(addr, len, prot, flags | MAP_JIT, fd, off);
    if (p != MAP_FAILED) { lh_jr_add((uintptr_t)p, len); lh_redirect_note("mmap", p, len); }
    return p;
  }
  return mmap(addr, len, prot, flags, fd, off);
}

struct lh_interpose { const void *replacement; const void *replacee; };
__attribute__((used)) static const struct lh_interpose lh_interposers[]
    __attribute__((section("__DATA,__interpose"))) = {
  { (const void *)lh_shm_open,   (const void *)shm_open },
  { (const void *)lh_shm_unlink, (const void *)shm_unlink },
  { (const void *)lh_mprotect,   (const void *)mprotect },
  { (const void *)lh_mmap,       (const void *)mmap },
};
#endif

#ifdef __APPLE__
/* ───────────── rebind the core's own shm_open / shm_unlink ─────────────
   The __interpose table above did not reach the core in practice (a dlopen'd image: the log still said
   "[Create] shm_open failed: 1"). So the core's imported symbol pointers are patched directly, fishhook style:
   walk its Mach-O, find the lazy / non-lazy symbol pointer slots that point at shm_open and shm_unlink, and
   point them at lh_shm_open / lh_shm_unlink. Only the core's image is touched. */
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#include <mach-o/nlist.h>
#include <mach/mach.h>
#include <mach/vm_map.h>

typedef struct { const char *name; void *replacement; int hits; } LHRebind;

static void lh_rebind_section(const struct section_64 *sec, intptr_t slide, int readOnlySeg,
                              const struct nlist_64 *symtab, const char *strtab, const uint32_t *indirect,
                              LHRebind *tab, int n) {
  void **slots = (void **)((uintptr_t)slide + sec->addr);
  size_t count = (size_t)(sec->size / sizeof(void *));
  const uint32_t *idx = indirect + sec->reserved1;
  vm_address_t pg = (vm_address_t)slots & ~((vm_address_t)vm_page_size - 1);
  vm_size_t len = ((((vm_address_t)slots + (vm_address_t)sec->size) + vm_page_size - 1) & ~((vm_address_t)vm_page_size - 1)) - pg;
  int writable = 0;
  for (size_t k = 0; k < count; k++) {
    uint32_t si = idx[k];
    if (si == INDIRECT_SYMBOL_ABS || si == INDIRECT_SYMBOL_LOCAL || si == (INDIRECT_SYMBOL_LOCAL | INDIRECT_SYMBOL_ABS)) continue;
    const char *nm = strtab + symtab[si].n_un.n_strx;
    if (nm[0] != '_') continue;
    for (int t = 0; t < n; t++) {
      if (strcmp(nm + 1, tab[t].name) != 0) continue;
      if (!writable) {
        if (vm_protect(mach_task_self(), pg, len, 0, VM_PROT_READ | VM_PROT_WRITE | VM_PROT_COPY) != KERN_SUCCESS) {
          fprintf(stderr, "[tonEMU] shm rebind: could not make the symbol table writable\n");
          return;
        }
        writable = 1;
      }
      slots[k] = tab[t].replacement;
      tab[t].hits++;
    }
  }
  if (writable && readOnlySeg) vm_protect(mach_task_self(), pg, len, 0, VM_PROT_READ);
}

static void lh_rebind_image(const struct mach_header_64 *mh, intptr_t slide, LHRebind *tab, int n) {
  if (!mh || mh->magic != MH_MAGIC_64) return;
  const struct segment_command_64 *linkedit = NULL;
  const struct symtab_command *st = NULL;
  const struct dysymtab_command *dy = NULL;
  const uint8_t *cur = (const uint8_t *)(mh + 1);
  for (uint32_t i = 0; i < mh->ncmds; i++, cur += ((const struct load_command *)cur)->cmdsize) {
    const struct load_command *lc = (const struct load_command *)cur;
    if (lc->cmd == LC_SEGMENT_64) {
      const struct segment_command_64 *sg = (const struct segment_command_64 *)cur;
      if (strcmp(sg->segname, SEG_LINKEDIT) == 0) linkedit = sg;
    } else if (lc->cmd == LC_SYMTAB) st = (const struct symtab_command *)cur;
    else if (lc->cmd == LC_DYSYMTAB) dy = (const struct dysymtab_command *)cur;
  }
  if (!linkedit || !st || !dy || dy->nindirectsyms == 0) return;
  uintptr_t base = (uintptr_t)slide + linkedit->vmaddr - linkedit->fileoff;
  const struct nlist_64 *symtab = (const struct nlist_64 *)(base + st->symoff);
  const char *strtab = (const char *)(base + st->stroff);
  const uint32_t *indirect = (const uint32_t *)(base + dy->indirectsymoff);
  cur = (const uint8_t *)(mh + 1);
  for (uint32_t i = 0; i < mh->ncmds; i++, cur += ((const struct load_command *)cur)->cmdsize) {
    if (((const struct load_command *)cur)->cmd != LC_SEGMENT_64) continue;
    const struct segment_command_64 *sg = (const struct segment_command_64 *)cur;
    int isConst = strcmp(sg->segname, "__DATA_CONST") == 0;
    if (!isConst && strcmp(sg->segname, SEG_DATA) != 0) continue;
    const struct section_64 *sec = (const struct section_64 *)((uintptr_t)sg + sizeof *sg);
    for (uint32_t j = 0; j < sg->nsects; j++, sec++) {
      uint32_t type = sec->flags & SECTION_TYPE;
      if (type == S_LAZY_SYMBOL_POINTERS || type == S_NON_LAZY_SYMBOL_POINTERS)
        lh_rebind_section(sec, slide, isConst, symtab, strtab, indirect, tab, n);
    }
  }
}

static void lh_shim_core_shm(void *lib) {
  void *sym = lib ? dlsym(lib, "retro_run") : NULL;
  Dl_info di;
  if (!sym || !dladdr(sym, &di)) return;
  LHRebind tab[2] = { { "shm_open", (void *)lh_shm_open, 0 }, { "shm_unlink", (void *)lh_shm_unlink, 0 } };
  for (uint32_t i = 0; i < _dyld_image_count(); i++) {
    if ((const void *)_dyld_get_image_header(i) != di.dli_fbase) continue;
    lh_rebind_image((const struct mach_header_64 *)di.dli_fbase, _dyld_get_image_vmaddr_slide(i), tab, 2);
    fprintf(stderr, "[tonEMU] shm rebind in core: shm_open x%d, shm_unlink x%d%s\n", tab[0].hits, tab[1].hits,
            tab[0].hits ? "" : " (core does not import shm_open)");
    return;
  }
}
#endif

#ifdef __APPLE__
#include <setjmp.h>
#include <signal.h>
#include <libkern/OSCacheControl.h>
#include <sys/sysctl.h>
extern int csops(pid_t pid, unsigned int ops, void *useraddr, size_t usersize);
#define LH_CS_OPS_STATUS 0
#define LH_CS_DEBUGGED   0x10000000

/* 1 while a debugger is attached to this process right now (P_TRACED). StikDebug attaches, sets CS_DEBUGGED and detaches:
   after that the flag stays set but nothing is attached any more, so a failing code test can no longer stop anything. */
static int lh_is_traced(void) {
  int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, (int)getpid() };
  struct kinfo_proc kp; memset(&kp, 0, sizeof kp);
  size_t n = sizeof kp;
  if (sysctl(mib, 4, &kp, &n, NULL, 0) != 0) return 1;       /* cannot tell: assume attached, do not risk a stop */
  return (kp.kp_proc.p_flag & 0x00000800 /* P_TRACED */) != 0;
}
int lh_jit_debugger_attached(void) { return lh_is_traced(); }

/* CS_DEBUGGED only says "a debugger attached". It does not prove this process can run generated code, so the flag
   is followed by a real test: build `mov w0,#42; ret` in fresh memory, call it, check the answer. A fault is caught
   and counts as "no JIT". The test only runs when the flag is set, so a normal launch never faults. Under lldb a
   failing test stops once on EXC_BAD_ACCESS: press Continue, the app handles it. */
static sigjmp_buf lh_probe_jmp;
static volatile sig_atomic_t lh_probe_armed;
static void lh_probe_sig(int s) {
  if (lh_probe_armed) siglongjmp(lh_probe_jmp, 1);
  signal(s, SIG_DFL); raise(s);
}
static int lh_probe_try(int mapJit) {
  const size_t sz = 16384;
  static const uint32_t code[2] = { 0x52800540u /* mov w0,#42 */, 0xD65F03C0u /* ret */ };
  void *p = mmap(NULL, sz, mapJit ? (PROT_READ | PROT_WRITE | PROT_EXEC) : (PROT_READ | PROT_WRITE),
                 MAP_PRIVATE | MAP_ANON | (mapJit ? MAP_JIT : 0), -1, 0);
  if (p == MAP_FAILED) {
    fprintf(stderr, "[tonEMU] JIT test: mmap(%s) refused, errno=%d (%s)\n", mapJit ? "MAP_JIT RWX" : "RW", errno, strerror(errno));
    return 0;
  }

  /* Handlers first: every step below that can fault is covered by them. */
  struct sigaction sa, oldBus, oldSegv, oldIll;
  memset(&sa, 0, sizeof sa); sa.sa_handler = lh_probe_sig; sigemptyset(&sa.sa_mask);
  sigaction(SIGBUS, &sa, &oldBus); sigaction(SIGSEGV, &sa, &oldSegv); sigaction(SIGILL, &sa, &oldIll);

  volatile int ok = 0;
  if (sigsetjmp(lh_probe_jmp, 1) == 0) {
    lh_probe_armed = 1;
    memcpy(p, code, sizeof code);                          /* iOS: MAP_JIT pages are written directly, no per-thread toggle */
    if (mapJit || mprotect(p, sz, PROT_READ | PROT_EXEC) == 0) {
      sys_icache_invalidate(p, sizeof code);
      ok = ((int (*)(void))p)() == 42;
    }
  }
  lh_probe_armed = 0;
  fprintf(stderr, "[tonEMU] JIT test (%s): generated code %s\n", mapJit ? "MAP_JIT" : "mmap+mprotect", ok ? "RAN" : "did not run (fault caught)");
  sigaction(SIGBUS, &oldBus, NULL); sigaction(SIGSEGV, &oldSegv, NULL); sigaction(SIGILL, &oldIll, NULL);
  munmap(p, sz);
  return ok;
}
#endif

static atomic_int lh_probe_allowed;         /* 0 = never run the code-execution test (default) */
void lh_jit_set_probe_allowed(int on) { atomic_store(&lh_probe_allowed, on ? 1 : 0); }
static atomic_int lh_jit_state = -1;       /* cached: 0 none, 1 flag only, 2 mprotect works, 3 MAP_JIT works */
static char lh_cache_path[1024], lh_cache_stamp[64];
/* The test faults once per build when JIT does not work, and a debugger stops on that fault. So the answer is kept in
   a file keyed by the app build: the same build never repeats the test. "busy" is written first, so a test that
   killed the process is remembered as "no JIT" too. */
void lh_jit_set_cache(const char *path, const char *stamp) {
  snprintf(lh_cache_path, sizeof lh_cache_path, "%s", path ? path : "");
  snprintf(lh_cache_stamp, sizeof lh_cache_stamp, "%s", stamp ? stamp : "");
}
static int lh_cache_read(void) {
  if (!lh_cache_path[0]) return -1;
  FILE *f = fopen(lh_cache_path, "r"); if (!f) return -1;
  char st[64] = {0}, val[16] = {0};
  int n = fscanf(f, "%63s %15s", st, val); fclose(f);
  if (n != 2 || strcmp(st, lh_cache_stamp) != 0) return -1;
  return strcmp(val, "busy") == 0 ? 1 : atoi(val);
}
static void lh_cache_write(const char *val) {
  if (!lh_cache_path[0]) return;
  FILE *f = fopen(lh_cache_path, "w"); if (!f) return;
  fprintf(f, "%s %s\n", lh_cache_stamp, val); fflush(f); fsync(fileno(f)); fclose(f);
}
/* Forget the answer so the next lh_jit_status() asks the system again (StikDebug may have enabled JIT meanwhile). */
void lh_jit_recheck(void) { atomic_store(&lh_jit_state, -1); }
/* JIT support is switched off in this build: no debugger probing, no code test, cores always get "no JIT" and
   executable-memory requests from the core are refused so it stays on its interpreter. Set to 1 to bring it back. */
#define LH_JIT_SUPPORT 0
int lh_jit_status(void) {
#if !LH_JIT_SUPPORT
  return 0;
#endif
  int c = atomic_load(&lh_jit_state);
  if (c >= 0) return c;
  int st = 0;
#ifdef __APPLE__
  int flags = 0;
  if (csops(getpid(), LH_CS_OPS_STATUS, &flags, sizeof flags) == 0 && (flags & LH_CS_DEBUGGED)) {
    st = 1;
    int cached = lh_cache_read();
    if (atomic_load(&lh_redirect_enabled)) {
      /* MAP_JIT only: a refused MAP_JIT mmap just fails (no fault), so this is cheap and safe to repeat each launch. */
      st = lh_probe_try(1) ? 3 : 0;
    }
    else if (!lh_is_traced()) {
      /* The flag is set and nobody is attached (StikDebug did its job and detached): the test is safe, a fault is
         caught by our handler. Never cached, so every launch re-tests what the system really allows now. */
      if (lh_probe_try(0)) st = 2;
      else if (lh_probe_try(1)) st = 3;
      else st = 0;
    }
    else if (cached >= 0) st = cached;
    else if (atomic_load(&lh_probe_allowed)) {
      /* Opt-in only: running generated code that the kernel refuses stops the debugger (EXC_BAD_ACCESS). */
      lh_cache_write("busy");
      if (lh_probe_try(0)) st = 2;
      else if (lh_probe_try(1)) st = 3;
      char v[8]; snprintf(v, sizeof v, "%d", st); lh_cache_write(v);
    }
    /* else: st stays 1 = debugger attached, generated code NOT tested. Cores get "no JIT", nothing faults. */
  }
#else
  st = 3;
#endif
  atomic_store(&lh_jit_state, st);
  return st;
}
/* Cores make code pages with mmap(RW) + mprotect(RX); only that route counts. Status 3 (only MAP_JIT works, as the
   Dart VM does) is reported in the log but cores cannot use it, so it is not "available" to them. */
void lh_jit_set_redirect(int on) { atomic_store(&lh_redirect_enabled, on ? 1 : 0); }
int lh_jit_available(void) {
  int s = lh_jit_status();
  return s == 2 || (s == 3 && atomic_load(&lh_redirect_enabled));
}
/* The answer so far WITHOUT running the test: -1 = not tested yet. For status screens and logs, so merely
   looking at them never triggers the deliberate fault that makes lldb stop. */
int lh_jit_peek(void) {
#if !LH_JIT_SUPPORT
  return 0;
#endif
  return atomic_load(&lh_jit_state);
}
int lh_jit_blocked(void) { return atomic_load(&lh_blocked_count); }

/* ───────────── the part of the libretro ABI this host uses ───────────── */

struct retro_game_info { const char *path; const void *data; size_t size; const char *meta; };
struct retro_system_info { const char *library_name; const char *library_version;
                           const char *valid_extensions; bool need_fullpath; bool block_extract; };
struct retro_game_geometry { unsigned base_width, base_height, max_width, max_height; float aspect_ratio; };
struct retro_system_timing { double fps; double sample_rate; };
struct retro_system_av_info { struct retro_game_geometry geometry; struct retro_system_timing timing; };
struct retro_variable { const char *key; const char *value; };
struct retro_log_callback { void (*log)(int level, const char *fmt, ...); };

typedef void (*retro_proc_address_t)(void);
struct retro_hw_render_callback {
  unsigned context_type;
  void (*context_reset)(void);
  uintptr_t (*get_current_framebuffer)(void);
  retro_proc_address_t (*get_proc_address)(const char *sym);
  bool depth, stencil, bottom_left_origin;
  unsigned version_major, version_minor;
  bool cache_context;
  void (*context_destroy)(void);
  bool debug_context;
};
#define HW_GLES2 2
#define HW_GLES3 4
#define HW_GLES_VERSION 5
#define GL_MAX_DIM 4096

#define ENV_EXPERIMENTAL 0x10000
enum {
  ENV_GET_CAN_DUPE = 3, ENV_SET_MESSAGE = 6, ENV_SET_PERFORMANCE_LEVEL = 8,
  ENV_GET_SYSTEM_DIRECTORY = 9, ENV_SET_PIXEL_FORMAT = 10, ENV_SET_INPUT_DESCRIPTORS = 11,
  ENV_SET_DISK_CONTROL_INTERFACE = 13, ENV_SET_HW_RENDER = 14, ENV_GET_VARIABLE = 15,
  ENV_SET_VARIABLES = 16, ENV_GET_VARIABLE_UPDATE = 17, ENV_SET_SUPPORT_NO_GAME = 18,
  ENV_GET_LIBRETRO_PATH = 19, ENV_GET_RUMBLE_INTERFACE = 23, ENV_GET_INPUT_DEVICE_CAPABILITIES = 24,
  ENV_GET_LOG_INTERFACE = 27, ENV_GET_CORE_ASSETS_DIRECTORY = 30, ENV_GET_SAVE_DIRECTORY = 31,
  ENV_SET_SYSTEM_AV_INFO = 32, ENV_SET_CONTROLLER_INFO = 35, ENV_SET_GEOMETRY = 37,
  ENV_GET_USERNAME = 38, ENV_GET_LANGUAGE = 39, ENV_SET_SERIALIZATION_QUIRKS = 44,
  ENV_GET_INPUT_MAX_USERS = 61, ENV_GET_JIT_CAPABLE = 74, ENV_SET_CORE_OPTIONS_DISPLAY = 55, ENV_GET_PREFERRED_HW_RENDER = 56
};
#define HW_VULKAN 6                                              /* checked against libretro.h in LHVulkan.c */
#define ENV_GET_HW_RENDER_INTERFACE (41 | ENV_EXPERIMENTAL)
#define ENV_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE (43 | ENV_EXPERIMENTAL)
#define ENV_SET_MEMORY_MAPS (36 | ENV_EXPERIMENTAL)
#define ENV_SET_SUPPORT_ACHIEVEMENTS (42 | ENV_EXPERIMENTAL)
#define ENV_GET_FASTFORWARDING (49 | ENV_EXPERIMENTAL)
#define ENV_GET_TARGET_REFRESH_RATE (50 | ENV_EXPERIMENTAL)
#define ENV_GET_INPUT_BITMASKS (51 | ENV_EXPERIMENTAL)
#define ENV_GET_AUDIO_VIDEO_ENABLE (47 | ENV_EXPERIMENTAL)   /* bit0 video, bit1 audio, bit3 hard-disable audio */

#define DEV_JOYPAD 1
#define DEV_ANALOG 5
#define DEV_POINTER 6
#define ID_JOYPAD_MASK 256
#define MEM_SAVE_RAM 0

typedef bool (*env_t)(unsigned, void *);
typedef void (*video_t)(const void *, unsigned, unsigned, size_t);
typedef void (*audio_t)(int16_t, int16_t);
typedef size_t (*audio_batch_t)(const int16_t *, size_t);
typedef void (*poll_t)(void);
typedef int16_t (*input_t)(unsigned, unsigned, unsigned, unsigned);

#define LH_PORTS 4
#define RING_FRAMES 32768u            /* power of two */
#define SRAM_FLUSH_NS (30ull * 1000000000ull)
#define BACKUP_NS (300ull * 1000000000ull)

typedef struct { char *key, *desc, *def; } Opt;
typedef struct { char *key, *val; int warned; } Ovr;

struct LHost {
  void *lib;
  char *core_path, *sys_dir, *save_dir, *sram_path, *username;

  void (*r_set_env)(env_t);
  void (*r_set_video)(video_t);
  void (*r_set_audio)(audio_t);
  void (*r_set_audio_batch)(audio_batch_t);
  void (*r_set_poll)(poll_t);
  void (*r_set_input)(input_t);
  void (*r_init)(void);
  void (*r_deinit)(void);
  void (*r_run)(void);
  void (*r_reset)(void);
  unsigned (*r_api_version)(void);
  void (*r_get_sysinfo)(struct retro_system_info *);
  void (*r_get_avinfo)(struct retro_system_av_info *);
  void (*r_set_port_dev)(unsigned, unsigned);
  bool (*r_load)(const struct retro_game_info *);
  void (*r_unload)(void);
  size_t (*r_ser_size)(void);
  bool (*r_ser)(void *, size_t);
  bool (*r_unser)(const void *, size_t);
  void *(*r_mem_data)(unsigned);
  size_t (*r_mem_size)(unsigned);
  void (*r_cheat_reset)(void);
  void (*r_cheat_set)(unsigned, bool, const char *);

  int inited, loaded, started;
  void *rom_data; size_t rom_size; char *rom_path;
  int pixfmt;
  int ctrl_dev[LH_PORTS];

  Opt *opts; int nopts;
  Ovr *ovr; int novr;
  atomic_int var_dirty;
  pthread_mutex_t opt_lock;

  pthread_mutex_t core_lock;      /* serialises retro_run with every other core call */
  pthread_t thread;
  atomic_int quit, paused, speed, muted;
  atomic_int frames;              /* retro_run calls so far (states are refused while the game is still booting) */
  int present;                    /* run thread only: draw this frame? */

  /* hardware rendering (OpenGL ES through the app's hooks) */
  LHGLHooks gl;
  struct retro_hw_render_callback hw;
  int hw_req, hw_on;
  int jit_override;                     /* -1 = ask the process (debugger attached?), 0 / 1 = forced answer to the core */
  unsigned gl_fbo; int gl_w, gl_h;      /* size of the core's render target */
  unsigned max_w, max_h;                /* largest picture the core said it will draw */

  /* hardware rendering (Vulkan through the app's hooks) */
  LHVKHooks vk;
  const void *vk_neg;                   /* the core's negotiation interface, if it sent one */
  int vk_req, vk_on;

  pthread_mutex_t frame_lock;
  uint32_t *frame; size_t frame_cap; int frame_w, frame_h; atomic_int has_frame;
  LHFrameCb frame_cb; void *frame_ctx;
  LHFrameSink sink; int frame_via_sink;   /* the newest picture went straight to the sink, h->frame is stale */
  double fps, sample_rate, aspect;

  /* input */
  atomic_uint pad[2][LH_PORTS];
  atomic_int axis[2][LH_PORTS][3][2];
  atomic_int ptr_x, ptr_y, ptr_down;

  /* audio ring (stereo int16) */
  int16_t *ring; atomic_uint rd, wr; double apos;
  /* audio thread only: smoothed rate correction, underrun/prime state, last output for fades */
  double rate_adj; int primed; float last_l, last_r, gain;
  double spd;                     /* audio thread only: smoothed fast-forward factor (>= 1) */

  /* perf: written by the run thread, read by lh_perf */
  atomic_int perf_run_us, perf_fps100;

  /* battery save */
  uint8_t *last_sram; size_t last_sram_n; uint64_t last_backup;
};

static LHost *G = NULL;   /* libretro callbacks carry no user pointer; one core at a time */

/* ───────────── small helpers ───────────── */

static uint64_t now_ns(void) {
  struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}
static void sleep_until(uint64_t t) {
  uint64_t n = now_ns();
  if (t <= n) return;
  uint64_t d = t - n;
  struct timespec ts = { (time_t)(d / 1000000000ull), (long)(d % 1000000000ull) };
  nanosleep(&ts, NULL);
}
static char *sdup(const char *s) { return s ? strdup(s) : NULL; }
static void set_err(char *err, int n, const char *msg) { if (err && n > 0) snprintf(err, (size_t)n, "%s", msg); }

static int write_atomic(const char *path, const void *data, size_t n) {
  char tmp[4096];
  snprintf(tmp, sizeof tmp, "%s.tmp", path);
  FILE *f = fopen(tmp, "wb");
  if (!f) return -1;
  int ok = fwrite(data, 1, n, f) == n;
  fflush(f);
  if (ok) fsync(fileno(f));
  fclose(f);
  if (!ok || rename(tmp, path) != 0) { remove(tmp); return -1; }
  return 0;
}
static uint8_t *read_file(const char *path, size_t *n) {
  FILE *f = fopen(path, "rb");
  if (!f) return NULL;
  fseek(f, 0, SEEK_END); long len = ftell(f); fseek(f, 0, SEEK_SET);
  if (len < 0) { fclose(f); return NULL; }
  uint8_t *buf = malloc(len > 0 ? (size_t)len : 1);
  size_t got = buf ? fread(buf, 1, (size_t)len, f) : 0;
  fclose(f);
  if (!buf || got != (size_t)len) { free(buf); return NULL; }
  *n = (size_t)len;
  return buf;
}

/* ───────────── options ───────────── */

/* "Label; a|b|c": is `val` one of the values the core lists? */
static int opt_value_listed(const char *desc, const char *val) {
  const char *s = desc ? strstr(desc, "; ") : NULL;
  if (!s) return 1;                                  /* no list to check against */
  s += 2;
  size_t vl = strlen(val);
  while (*s) {
    const char *bar = strchr(s, '|');
    size_t n = bar ? (size_t)(bar - s) : strlen(s);
    if (n == vl && strncmp(s, val, n) == 0) return 1;
    if (!bar) break;
    s = bar + 1;
  }
  return 0;
}

static const char *ovr_find(LHost *h, const char *key) {
  for (int i = 0; i < h->novr; i++) if (strcmp(h->ovr[i].key, key) == 0) return h->ovr[i].val;
  return NULL;
}

void lh_set_option(LHost *h, const char *key, const char *value) {
  if (!h || !key || !value) return;
  pthread_mutex_lock(&h->opt_lock);
  for (int i = 0; i < h->novr; i++) {
    if (strcmp(h->ovr[i].key, key) == 0) {
      free(h->ovr[i].val); h->ovr[i].val = strdup(value);
      goto done;
    }
  }
  h->ovr = realloc(h->ovr, sizeof(Ovr) * (size_t)(h->novr + 1));
  h->ovr[h->novr].key = strdup(key);
  h->ovr[h->novr].val = strdup(value);
  h->novr++;
done:
  pthread_mutex_unlock(&h->opt_lock);
  atomic_store(&h->var_dirty, 1);
}

static void set_variables(LHost *h, const struct retro_variable *v) {
  pthread_mutex_lock(&h->opt_lock);
  for (int i = 0; i < h->nopts; i++) { free(h->opts[i].key); free(h->opts[i].desc); free(h->opts[i].def); }
  free(h->opts); h->opts = NULL; h->nopts = 0;
  for (; v && v->key; v++) {
    h->opts = realloc(h->opts, sizeof(Opt) * (size_t)(h->nopts + 1));
    Opt *o = &h->opts[h->nopts++];
    o->key = strdup(v->key);
    o->desc = sdup(v->value);
    if (v->value && (strcasestr(v->key, "render") || strcasestr(v->key, "graphics_api") || strcasestr(v->key, "jit")
                     || strcasestr(v->key, "fastmem") || strcasestr(v->key, "recompiler") || strcasestr(v->key, "execution")
                     || strcasestr(v->key, "citra") || strcasestr(v->key, "azahar")))
      fprintf(stderr, "[tonEMU] option %s = %s\n", v->key, v->value);   /* real key + value spellings */
    /* "Label; first|second|third": the first value is the default */
    const char *s = v->value ? strstr(v->value, "; ") : NULL;
    if (s) {
      s += 2;
      const char *bar = strchr(s, '|');
      size_t n = bar ? (size_t)(bar - s) : strlen(s);
      o->def = strndup(s, n);
    } else o->def = strdup("");
  }
  pthread_mutex_unlock(&h->opt_lock);
}

int lh_option_count(LHost *h) { return h ? h->nopts : 0; }
int lh_option_info(LHost *h, int i, const char **key, const char **desc, const char **value) {
  if (!h || i < 0 || i >= h->nopts) return 0;
  Opt *o = &h->opts[i];
  const char *u = ovr_find(h, o->key);
  *key = o->key; *desc = o->desc ? o->desc : ""; *value = u ? u : o->def;
  return 1;
}

/* ───────────── libretro callbacks ───────────── */

static void cb_log(int level, const char *fmt, ...) {
  if (level < 2) return;
  va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap);
}

/* ───────────── hardware rendering helpers ───────────── */

static uintptr_t cb_hw_fbo(void) { return G ? (uintptr_t)G->gl_fbo : 0; }
static retro_proc_address_t cb_hw_proc(const char *sym) { return (retro_proc_address_t)dlsym(RTLD_DEFAULT, sym); }

/* Context is only current on the thread that is inside the core. */
static void gl_enter(LHost *h) { if (h->hw_on) h->gl.make_current(h->gl.ctx, 1); }
static void gl_leave(LHost *h) { if (h->hw_on) h->gl.make_current(h->gl.ctx, 0); }

/* The core announced a bigger picture: grow the render target (called inside retro_run, context current). */
static void gl_grow(LHost *h, unsigned w, unsigned hh) {
  if (w > GL_MAX_DIM) w = GL_MAX_DIM;
  if (hh > GL_MAX_DIM) hh = GL_MAX_DIM;
  if (w > h->max_w) h->max_w = w;
  if (hh > h->max_h) h->max_h = hh;
  if (!h->hw_on) return;
  if ((int)h->max_w <= h->gl_w && (int)h->max_h <= h->gl_h) return;
  unsigned f = h->gl.alloc(h->gl.ctx, (int)h->max_w, (int)h->max_h, h->hw.depth, h->hw.stencil);
  if (f) { h->gl_fbo = f; h->gl_w = (int)h->max_w; h->gl_h = (int)h->max_h; }
}

static int gl_setup(LHost *h, char *err, int errLen) {
  if (!h->gl.create || !h->gl.alloc || !h->gl.present || !h->gl.make_current) {
    set_err(err, errLen, "OpenGL ES is not available.");
    return 0;
  }
  if (!h->gl.create(h->gl.ctx)) { set_err(err, errLen, "Could not create an OpenGL ES context."); return 0; }
  unsigned mw = h->max_w ? h->max_w : 1024, mh = h->max_h ? h->max_h : 1024;
  if (mw > GL_MAX_DIM) mw = GL_MAX_DIM;
  if (mh > GL_MAX_DIM) mh = GL_MAX_DIM;
  unsigned fbo = h->gl.alloc(h->gl.ctx, (int)mw, (int)mh, h->hw.depth, h->hw.stencil);
  if (!fbo) {
    h->gl.destroy(h->gl.ctx);
    set_err(err, errLen, "Could not create the render target.");
    return 0;
  }
  h->gl_fbo = fbo; h->gl_w = (int)mw; h->gl_h = (int)mh; h->hw_on = 1;
  if (h->hw.context_reset) h->hw.context_reset();     /* the core builds its GL objects now */
  h->gl.make_current(h->gl.ctx, 0);                   /* the run thread binds it per frame */
  return 1;
}

static int vk_setup(LHost *h, char *err, int errLen) {
  if (!h->vk.setup || !h->vk.iface || !h->vk.read_frame || !h->vk.destroy) {
    set_err(err, errLen, "Vulkan is not available.");
    return 0;
  }
  if (!h->vk.setup(h->vk.ctx, h->vk_neg)) { set_err(err, errLen, "Could not start Vulkan (MoltenVK)."); return 0; }
  h->vk_on = 1;                                       /* the core asks for the interface inside context_reset */
  if (h->hw.context_reset) h->hw.context_reset();
  return 1;
}

static bool cb_env(unsigned cmd, void *data) {
  LHost *h = G;
  if (!h) return false;
  switch (cmd) {
    case ENV_GET_CAN_DUPE: *(bool *)data = true; return true;
    case ENV_SET_MESSAGE: case ENV_SET_PERFORMANCE_LEVEL: case ENV_SET_INPUT_DESCRIPTORS:
    case ENV_SET_DISK_CONTROL_INTERFACE: case ENV_SET_SUPPORT_NO_GAME: case ENV_SET_CONTROLLER_INFO:
    case ENV_SET_SERIALIZATION_QUIRKS: case ENV_SET_CORE_OPTIONS_DISPLAY: case ENV_SET_MEMORY_MAPS:
    case ENV_SET_SUPPORT_ACHIEVEMENTS:
      return true;
    case ENV_GET_SYSTEM_DIRECTORY: case ENV_GET_CORE_ASSETS_DIRECTORY:
      *(const char **)data = h->sys_dir; return h->sys_dir != NULL;
    case ENV_GET_SAVE_DIRECTORY:
      *(const char **)data = h->save_dir; return h->save_dir != NULL;
    case ENV_GET_LIBRETRO_PATH:
      *(const char **)data = h->core_path; return true;
    case ENV_SET_PIXEL_FORMAT: h->pixfmt = *(const int *)data; return true;
    case ENV_SET_VARIABLES: set_variables(h, (const struct retro_variable *)data); return true;
    case ENV_GET_VARIABLE: {
      struct retro_variable *v = data;
      if (!v || !v->key) return false;
      pthread_mutex_lock(&h->opt_lock);
      const char *u = ovr_find(h, v->key);
      if (u) {                                       /* one-time warning for a value the core does not list */
        for (int i = 0; i < h->novr; i++) if (strcmp(h->ovr[i].key, v->key) == 0 && !h->ovr[i].warned) {
          h->ovr[i].warned = 1;
          for (int j = 0; j < h->nopts; j++) if (strcmp(h->opts[j].key, v->key) == 0 && !opt_value_listed(h->opts[j].desc, u))
            fprintf(stderr, "[tonEMU] WARNING: option %s=%s is not in the core's list (%s)\n", v->key, u, h->opts[j].desc);
        }
      }
      if (!u) for (int i = 0; i < h->nopts; i++) if (strcmp(h->opts[i].key, v->key) == 0) { u = h->opts[i].def; break; }
      v->value = u;
      pthread_mutex_unlock(&h->opt_lock);
      return u != NULL;
    }
    case ENV_GET_VARIABLE_UPDATE: *(bool *)data = atomic_exchange(&h->var_dirty, 0) != 0; return true;
    case ENV_GET_LOG_INTERFACE: ((struct retro_log_callback *)data)->log = cb_log; return true;
    case ENV_GET_USERNAME: *(const char **)data = h->username ? h->username : "tonEMU"; return true;
    case ENV_GET_LANGUAGE: *(unsigned *)data = 0; return true;   /* English */
    case ENV_GET_INPUT_MAX_USERS: *(unsigned *)data = 2; return true;
    case ENV_GET_INPUT_BITMASKS: return true;
    case ENV_GET_JIT_CAPABLE: *(bool *)data = (h->jit_override >= 0 ? h->jit_override != 0 : lh_jit_available() != 0); return true;
    case ENV_GET_AUDIO_VIDEO_ENABLE: {
      /* Tells a core it may skip work nobody will see or hear. Fast-forward runs several retro_run per slot and
         shows only the last one: the others need no picture. Sound is kept and played faster. Video is only
         dropped for software-picture cores; GPU cores (OpenGL ES / Vulkan) must keep their queues in step. */
      int mask = 0;
      if (h->present || h->hw_req || h->vk_req) mask |= 1;
      if (!atomic_load(&h->muted)) mask |= 2; else mask |= 8;   /* fast-forward keeps its sound (played faster) */
      *(int *)data = mask; return true;
    }
    case ENV_GET_FASTFORWARDING: *(bool *)data = atomic_load(&h->speed) > 1; return true;
    case ENV_GET_TARGET_REFRESH_RATE: *(float *)data = 60.0f; return true;
    case ENV_GET_INPUT_DEVICE_CAPABILITIES:
      *(uint64_t *)data = (1u << DEV_JOYPAD) | (1u << DEV_ANALOG) | (1u << DEV_POINTER); return true;
    case ENV_GET_PREFERRED_HW_RENDER:
      *(unsigned *)data = HW_GLES3; return h->gl.create != NULL;
    case ENV_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE:
      if (!h->vk.setup) return false;
      h->vk_neg = data;
      return true;
    case ENV_GET_HW_RENDER_INTERFACE:
      if (!h->vk_on || !h->vk.iface) return false;
      *(const void **)data = h->vk.iface(h->vk.ctx);
      return *(const void **)data != NULL;
    case ENV_SET_HW_RENDER: {
      struct retro_hw_render_callback *r = data;
      if (r) fprintf(stderr, "[tonEMU] core asks for hw render, type=%u\n", r->context_type);
      if (r && r->context_type == HW_VULKAN) {
        if (!h->vk.setup) {
          fprintf(stderr, "[tonEMU] Vulkan refused: no Vulkan hooks, core must use another renderer\n");
          return false;
        }
        h->hw = *r; h->vk_req = 1;
        return true;
      }
      if (!r || !h->gl.create) return false;                       /* no GL bridge: software fallback */
      if (r->context_type != HW_GLES2 && r->context_type != HW_GLES3 && r->context_type != HW_GLES_VERSION) {
        fprintf(stderr, "[tonEMU] hw render type %u refused (iOS only has OpenGL ES): core must use its software renderer\n", r->context_type);
        return false;                                              /* desktop GL / Vulkan: not on iOS */
      }
      if (r->version_major > 3 || (r->version_major == 3 && r->version_minor > 0))
        fprintf(stderr, "[tonEMU] WARNING: core wants OpenGL ES %u.%u, iOS provides 3.0 at most\n", r->version_major, r->version_minor);
      h->hw = *r; h->hw_req = 1;
      r->get_current_framebuffer = cb_hw_fbo;
      r->get_proc_address = cb_hw_proc;
      return true;
    }
    case ENV_SET_GEOMETRY: {
      const struct retro_game_geometry *g = data;
      gl_grow(h, g->max_width, g->max_height);
      if (g->aspect_ratio > 0) h->aspect = g->aspect_ratio;
      else if (g->base_height) h->aspect = (double)g->base_width / g->base_height;
      return true;
    }
    case ENV_SET_SYSTEM_AV_INFO: {
      const struct retro_system_av_info *av = data;
      if (av->timing.fps > 1) h->fps = av->timing.fps;
      if (av->timing.sample_rate > 1000) h->sample_rate = av->timing.sample_rate;
      if (av->geometry.aspect_ratio > 0) h->aspect = av->geometry.aspect_ratio;
      gl_grow(h, av->geometry.max_width, av->geometry.max_height);
      return true;
    }
    case ENV_GET_RUMBLE_INTERFACE:
    default: {
      static unsigned seen[64]; static int n;                      /* log each unhandled command once */
      int known = 0; for (int i = 0; i < n; i++) if (seen[i] == cmd) known = 1;
      if (!known && n < 64) { seen[n++] = cmd; fprintf(stderr, "[tonEMU] env cmd %u not handled\n", cmd); }
      return false;
    }
  }
}

static void cb_video(const void *data, unsigned w, unsigned hgt, size_t pitch) {
  LHost *h = G;
  if (!h) return;
  static int logged;
  if (!logged) { logged = 1; fprintf(stderr, "[tonEMU] first video callback: data=%p %ux%u\n", data, w, hgt); }
  if (!data) {                                       /* duplicate frame: show the last one again */
    if (h->present && h->frame_via_sink && h->sink.again) { h->sink.again(h->sink.ctx); return; }
    if (h->present && h->frame_cb && h->frame_w > 0)
      h->frame_cb(h->frame_ctx, h->frame, h->frame_w, h->frame_h);
    return;
  }
  if (data == (const void *)-1 && h->vk_on) {        /* Vulkan frame: submit the core's work, copy the picture out */
    if (w == 0 || hgt == 0) return;
    if (h->present && h->sink.acquire && h->sink.publish && h->sink.discard) {
      /* Straight into the pixel buffer Flutter shows: no second CPU copy of the frame. */
      size_t pitch = 0;
      uint32_t *dst = h->sink.acquire(h->sink.ctx, (int)w, (int)hgt, &pitch);
      if (dst) {
        int ok = h->vk.read_frame(h->vk.ctx, (int)w, (int)hgt, dst, pitch);
        if (ok) {
          h->sink.publish(h->sink.ctx, (int)w, (int)hgt);
          pthread_mutex_lock(&h->frame_lock);
          h->frame_w = (int)w; h->frame_h = (int)hgt; h->frame_via_sink = 1; atomic_store(&h->has_frame, 1);
          pthread_mutex_unlock(&h->frame_lock);
        } else h->sink.discard(h->sink.ctx);   /* first frame of the pipeline, a skipped frame or a size change */
        return;
      }
    }
    pthread_mutex_lock(&h->frame_lock);
    size_t need = (size_t)w * hgt;
    if (h->present && need > h->frame_cap) {
      free(h->frame);
      h->frame = malloc(need * 4);
      h->frame_cap = h->frame ? need : 0;
    }
    int ok = h->vk.read_frame(h->vk.ctx, (int)w, (int)hgt, (h->present && h->frame) ? h->frame : NULL, 0);
    if (ok && h->present) { h->frame_w = (int)w; h->frame_h = (int)hgt; h->frame_via_sink = 0; atomic_store(&h->has_frame, 1); }
    pthread_mutex_unlock(&h->frame_lock);
    if (ok && h->present && h->frame_cb) h->frame_cb(h->frame_ctx, h->frame, (int)w, (int)hgt);
    return;
  }
  if (data == (const void *)-1) {                    /* hardware frame: it is in the core's FBO */
    if (!h->hw_on || w == 0 || hgt == 0) return;
    if ((int)w > h->gl_w || (int)hgt > h->gl_h) {
      /* The core draws more than it announced (a resolution change without SET_GEOMETRY). We are inside
         retro_run with the context current, so grow now. This frame is lost; the next one fits. */
      static int warned;
      if (!warned) { warned = 1; fprintf(stderr, "[tonEMU] hw frame %ux%u > target %dx%d: growing\n", w, hgt, h->gl_w, h->gl_h); }
      gl_grow(h, w, hgt);
      return;
    }
    pthread_mutex_lock(&h->frame_lock);
    h->frame_w = (int)w; h->frame_h = (int)hgt;
    pthread_mutex_unlock(&h->frame_lock);
    atomic_store(&h->has_frame, 1);
    if (h->present) h->gl.present(h->gl.ctx, (int)w, (int)hgt, h->hw.bottom_left_origin ? 1 : 0);
    return;
  }
  if (w == 0 || hgt == 0) return;
  if (!h->present) return;                           /* fast-forward: this frame is never shown, skip the conversion */

  pthread_mutex_lock(&h->frame_lock);
  size_t need = (size_t)w * hgt;
  if (need > h->frame_cap) {
    free(h->frame);
    h->frame = malloc(need * 4);
    h->frame_cap = h->frame ? need : 0;
    if (!h->frame) { pthread_mutex_unlock(&h->frame_lock); return; }
  }
  uint32_t *dst = h->frame;
  for (unsigned y = 0; y < hgt; y++) {
    const uint8_t *row = (const uint8_t *)data + y * pitch;
    uint32_t *o = dst + (size_t)y * w;
    if (h->pixfmt == 1) {                            /* XRGB8888 */
      const uint32_t *s = (const uint32_t *)row;
      for (unsigned x = 0; x < w; x++) o[x] = s[x] | 0xFF000000u;
    } else if (h->pixfmt == 2) {                     /* RGB565 */
      const uint16_t *s = (const uint16_t *)row;
      for (unsigned x = 0; x < w; x++) {
        uint32_t p = s[x], r = (p >> 11) & 31, g = (p >> 5) & 63, b = p & 31;
        o[x] = 0xFF000000u | (((r << 3) | (r >> 2)) << 16) | (((g << 2) | (g >> 4)) << 8) | ((b << 3) | (b >> 2));
      }
    } else {                                         /* 0RGB1555 */
      const uint16_t *s = (const uint16_t *)row;
      for (unsigned x = 0; x < w; x++) {
        uint32_t p = s[x], r = (p >> 10) & 31, g = (p >> 5) & 31, b = p & 31;
        o[x] = 0xFF000000u | (((r << 3) | (r >> 2)) << 16) | (((g << 3) | (g >> 2)) << 8) | ((b << 3) | (b >> 2));
      }
    }
  }
  h->frame_w = (int)w; h->frame_h = (int)hgt;
  atomic_store(&h->has_frame, 1);
  pthread_mutex_unlock(&h->frame_lock);
  if (h->present && h->frame_cb) h->frame_cb(h->frame_ctx, h->frame, (int)w, (int)hgt);
}

static size_t cb_audio_batch(const int16_t *data, size_t frames) {
  LHost *h = G;
  if (!h || !h->ring) return frames;
  if (atomic_load(&h->muted)) return frames;
  unsigned wr = atomic_load(&h->wr), rd = atomic_load(&h->rd);
  size_t space = RING_FRAMES - (wr - rd);
  size_t n = frames < space ? frames : space;
  for (size_t i = 0; i < n; i++) {
    unsigned idx = (wr + (unsigned)i) & (RING_FRAMES - 1);
    h->ring[idx * 2] = data[i * 2];
    h->ring[idx * 2 + 1] = data[i * 2 + 1];
  }
  atomic_store(&h->wr, wr + (unsigned)n);
  return frames;
}
static void cb_audio_sample(int16_t l, int16_t r) { int16_t s[2] = { l, r }; cb_audio_batch(s, 1); }
static void cb_poll(void) {}

static int16_t cb_input(unsigned port, unsigned device, unsigned index, unsigned id) {
  LHost *h = G;
  if (!h || port >= LH_PORTS) return 0;
  switch (device & 0xFF) {
    case DEV_JOYPAD: {
      uint32_t m = atomic_load(&h->pad[0][port]) | atomic_load(&h->pad[1][port]);
      for (int s = 0; s < 2; s++) {                  /* "dpad as stick" source acts as the d-pad */
        int x = atomic_load(&h->axis[s][port][0][0]), y = atomic_load(&h->axis[s][port][0][1]);
        if (y < -16000) m |= 1u << 4;
        if (y >  16000) m |= 1u << 5;
        if (x < -16000) m |= 1u << 6;
        if (x >  16000) m |= 1u << 7;
      }
      if (id == ID_JOYPAD_MASK) return (int16_t)(m & 0xFFFF);
      return id < 16 ? (int16_t)((m >> id) & 1) : 0;
    }
    case DEV_ANALOG: {
      if (index > 1 || id > 1) return 0;
      int a = atomic_load(&h->axis[1][port][index + 1][id]);
      if (a == 0) a = atomic_load(&h->axis[0][port][index + 1][id]);
      return (int16_t)a;
    }
    case DEV_POINTER:
      if (index != 0) return 0;
      if (id == 0) return (int16_t)atomic_load(&h->ptr_x);
      if (id == 1) return (int16_t)atomic_load(&h->ptr_y);
      return (int16_t)(atomic_load(&h->ptr_down) ? 1 : 0);   /* PRESSED and COUNT */
  }
  return 0;
}

/* ───────────── public: setup ───────────── */

LHost *lh_create(void) {
  LHost *h = calloc(1, sizeof *h);
  if (!h) return NULL;
  pthread_mutex_init(&h->core_lock, NULL);
  pthread_mutex_init(&h->frame_lock, NULL);
  pthread_mutex_init(&h->opt_lock, NULL);
  atomic_store(&h->speed, 1);
  h->jit_override = -1;
  h->pixfmt = 0;
  h->fps = 60.0; h->sample_rate = 44100.0;
  for (int i = 0; i < LH_PORTS; i++) h->ctrl_dev[i] = -1;
  h->ring = calloc((size_t)RING_FRAMES * 2, sizeof(int16_t));
  G = h;
  return h;
}

#define SYM(field, name) do { *(void **)(&h->field) = dlsym(h->lib, name); } while (0)

void lh_set_jit_allowed(LHost *h, int allowed) { if (h) h->jit_override = allowed ? 1 : 0; }

int lh_load_core(LHost *h, const char *corePath, char *err, int errLen) {
  h->core_path = sdup(corePath);
  h->lib = dlopen(corePath, RTLD_LAZY | RTLD_LOCAL);
  if (!h->lib) { set_err(err, errLen, dlerror()); return 0; }
#ifdef __APPLE__
  lh_shim_core_shm(h->lib);                          /* iOS denies shm_open; SwanStation needs it for its RAM arena */
#endif
  SYM(r_set_env, "retro_set_environment");  SYM(r_set_video, "retro_set_video_refresh");
  SYM(r_set_audio, "retro_set_audio_sample"); SYM(r_set_audio_batch, "retro_set_audio_sample_batch");
  SYM(r_set_poll, "retro_set_input_poll");  SYM(r_set_input, "retro_set_input_state");
  SYM(r_init, "retro_init");  SYM(r_deinit, "retro_deinit");  SYM(r_run, "retro_run");
  SYM(r_reset, "retro_reset"); SYM(r_api_version, "retro_api_version");
  SYM(r_get_sysinfo, "retro_get_system_info"); SYM(r_get_avinfo, "retro_get_system_av_info");
  SYM(r_set_port_dev, "retro_set_controller_port_device");
  SYM(r_load, "retro_load_game"); SYM(r_unload, "retro_unload_game");
  SYM(r_ser_size, "retro_serialize_size"); SYM(r_ser, "retro_serialize"); SYM(r_unser, "retro_unserialize");
  SYM(r_mem_data, "retro_get_memory_data"); SYM(r_mem_size, "retro_get_memory_size");
  SYM(r_cheat_reset, "retro_cheat_reset"); SYM(r_cheat_set, "retro_cheat_set");
  if (!h->r_set_env || !h->r_init || !h->r_run || !h->r_load || !h->r_api_version || !h->r_get_avinfo) {
    set_err(err, errLen, "This file is not a libretro core.");
    return 0;
  }
  if (h->r_api_version() != 1) { set_err(err, errLen, "Unsupported libretro API version."); return 0; }
  /* Enforce the JIT answer the core will be given (see the exec guard near the top). */
  {
    int allowed = h->jit_override >= 0 ? h->jit_override != 0 : lh_jit_available() != 0;
    Dl_info di;
    if (dladdr((void *)h->r_run, &di)) atomic_store(&lh_core_base, (uintptr_t)di.dli_fbase);
    atomic_store(&lh_blocked_count, 0);
    atomic_store(&lh_nojit_on, allowed ? 0 : 1);
#ifdef __APPLE__
    lh_jr_clear(); atomic_store(&lh_redirect_logged, 0);
#endif
    atomic_store(&lh_redirect_on, (allowed && lh_jit_status() == 3 && atomic_load(&lh_redirect_enabled)) ? 1 : 0);
    fprintf(stderr, "[tonEMU] JIT answer for the core: %s (process status %d)\n", allowed ? "yes" : "no", lh_jit_peek());
  }
  h->r_set_env(cb_env);
  return 1;
}

void lh_set_dirs(LHost *h, const char *s, const char *v) { free(h->sys_dir); free(h->save_dir); h->sys_dir = sdup(s); h->save_dir = sdup(v); }
void lh_set_username(LHost *h, const char *n) { free(h->username); h->username = sdup(n); }
void lh_set_sram_path(LHost *h, const char *p) { free(h->sram_path); h->sram_path = sdup(p); }
void lh_set_controller(LHost *h, int port, int dev) { if (port >= 0 && port < LH_PORTS) h->ctrl_dev[port] = dev; }
void lh_set_frame_cb(LHost *h, LHFrameCb cb, void *ctx) { h->frame_cb = cb; h->frame_ctx = ctx; }
void lh_set_frame_sink(LHost *h, const LHFrameSink *sink) { if (h) { if (sink) h->sink = *sink; else memset(&h->sink, 0, sizeof h->sink); } }
void lh_set_gl_hooks(LHost *h, const LHGLHooks *hooks) { if (h && hooks) h->gl = *hooks; }
void lh_set_vk_hooks(LHost *h, const LHVKHooks *hooks) { if (h && hooks) h->vk = *hooks; }

static void sram_load(LHost *h) {
  if (!h->sram_path || !h->r_mem_size || !h->r_mem_data) return;
  size_t n = h->r_mem_size(MEM_SAVE_RAM);
  void *p = n ? h->r_mem_data(MEM_SAVE_RAM) : NULL;
  if (!p) return;
  size_t got = 0;
  uint8_t *file = read_file(h->sram_path, &got);
  if (file) { memcpy(p, file, got < n ? got : n); free(file); }
  h->last_sram = malloc(n); h->last_sram_n = n;               /* what is on disk now: do not rewrite it */
  if (h->last_sram) memcpy(h->last_sram, p, n);
}

int lh_load_game(LHost *h, const char *path, char *err, int errLen) {
  struct retro_system_info si; memset(&si, 0, sizeof si);
  h->r_get_sysinfo(&si);
  fprintf(stderr, "[tonEMU] core='%s' v=%s game=%s\n",
          si.library_name ? si.library_name : "?", si.library_version ? si.library_version : "?",
          path ? path : "(none)");
  h->r_init(); h->inited = 1;
  h->r_set_video(cb_video); h->r_set_audio(cb_audio_sample); h->r_set_audio_batch(cb_audio_batch);
  h->r_set_poll(cb_poll); h->r_set_input(cb_input);

  struct retro_game_info gi; memset(&gi, 0, sizeof gi);
  bool hasPath = path && *path;
  if (hasPath) {
    h->rom_path = strdup(path);
    gi.path = h->rom_path;
    if (!si.need_fullpath) {
      h->rom_data = read_file(path, &h->rom_size);
      if (!h->rom_data) { set_err(err, errLen, "Could not read the game file."); return 0; }
      gi.data = h->rom_data; gi.size = h->rom_size;
    }
  }
  if (!h->r_load(hasPath ? &gi : NULL)) { set_err(err, errLen, "The core could not load this game."); return 0; }
  h->loaded = 1;

  struct retro_system_av_info av; memset(&av, 0, sizeof av);
  h->r_get_avinfo(&av);
  if (av.timing.fps > 1) h->fps = av.timing.fps;
  if (av.timing.sample_rate > 1000) h->sample_rate = av.timing.sample_rate;
  h->max_w = av.geometry.max_width; h->max_h = av.geometry.max_height;
  if (!h->max_w) h->max_w = av.geometry.base_width;
  if (!h->max_h) h->max_h = av.geometry.base_height;
  h->aspect = av.geometry.aspect_ratio > 0 ? av.geometry.aspect_ratio
            : (av.geometry.base_height ? (double)av.geometry.base_width / av.geometry.base_height : 0);

  if (h->r_set_port_dev)
    for (int p = 0; p < LH_PORTS; p++) if (h->ctrl_dev[p] >= 0) h->r_set_port_dev((unsigned)p, (unsigned)h->ctrl_dev[p]);
  sram_load(h);
  return 1;
}

/* ───────────── run thread ───────────── */

void lh_flush_sram(LHost *h) {
  if (!h || !h->loaded || !h->sram_path || !h->r_mem_size || !h->r_mem_data) return;
  pthread_mutex_lock(&h->core_lock);
  size_t n = h->r_mem_size(MEM_SAVE_RAM);
  void *p = n ? h->r_mem_data(MEM_SAVE_RAM) : NULL;
  uint8_t *copy = NULL;
  if (p) { copy = malloc(n); if (copy) memcpy(copy, p, n); }
  pthread_mutex_unlock(&h->core_lock);
  if (!copy) return;
  if (h->last_sram && h->last_sram_n == n && memcmp(h->last_sram, copy, n) == 0) { free(copy); return; }

  uint64_t now = now_ns();
  if (now - h->last_backup > BACKUP_NS || h->last_backup == 0) {         /* keep the old save as .bak */
    size_t on = 0; uint8_t *old = read_file(h->sram_path, &on);
    if (old && on > 0) {
      char bak[4096]; snprintf(bak, sizeof bak, "%s.bak", h->sram_path);
      write_atomic(bak, old, on); h->last_backup = now;
    }
    free(old);
  }
  if (write_atomic(h->sram_path, copy, n) == 0) { free(h->last_sram); h->last_sram = copy; h->last_sram_n = n; }
  else free(copy);
}

/* Shutdown order with a Vulkan core: retro_unload_game before or after hw.context_destroy?
   Azahar / Citra: a worker thread of the core keeps using our device until the game is unloaded, so unload first.
   Every other core (SwanStation, PPSSPP...) frees its GPU objects in context_destroy and still needs the loaded
   game then, the way RetroArch does it (context_destroy, then unload). Reversed, SwanStation dereferences a null
   pointer inside context_destroy and the app dies with EXC_BAD_ACCESS at address 0 when the game is quit. */
static int unload_before_ctx_destroy(LHost *h) {
  const char *base = h->core_path ? strrchr(h->core_path, '/') : NULL;
  base = base ? base + 1 : (h->core_path ? h->core_path : "");
  char low[128]; size_t i = 0;
  for (; base[i] && i < sizeof low - 1; i++) low[i] = (char)((base[i] >= 'A' && base[i] <= 'Z') ? base[i] + 32 : base[i]);
  low[i] = 0;
  return strstr(low, "azahar") != NULL || strstr(low, "citra") != NULL;
}

static void *run_thread(void *arg) {
  LHost *h = arg;
#ifdef __APPLE__
  /* Without this iOS may park the emulation thread on an efficiency core. Slow cores (3DS, PS1 in
     software) then miss their frame time and look laggy. */
  pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
  uint64_t next = now_ns(), lastFlush = next;
  uint64_t runNs = 0, winStart = next; int winFrames = 0;
  while (!atomic_load(&h->quit)) {
    if (atomic_load(&h->paused)) { usleep(8000); next = now_ns(); continue; }
    int speed = atomic_load(&h->speed); if (speed < 1) speed = 1; if (speed > 8) speed = 8;
    for (int i = 0; i < speed; i++) {
      h->present = (i == speed - 1);
      pthread_mutex_lock(&h->core_lock);
      /* Checked under the lock: lh_set_paused(1) takes the same lock, so once it returns no frame is running
         and none starts. iOS kills an app that submits GPU work (OpenGL ES or Vulkan) from the background. */
      if (atomic_load(&h->paused) || atomic_load(&h->quit)) { pthread_mutex_unlock(&h->core_lock); break; }
      gl_enter(h);
      uint64_t t0 = now_ns();
      h->r_run();
      atomic_fetch_add(&h->frames, 1);
      runNs += now_ns() - t0;
      gl_leave(h);
      pthread_mutex_unlock(&h->core_lock);
      winFrames++;
    }
    {
      uint64_t tn = now_ns();
      if (tn - winStart >= 1000000000ull && winFrames > 0) {
        double secs = (double)(tn - winStart) / 1e9;
        atomic_store(&h->perf_run_us, (int)(runNs / (uint64_t)winFrames / 1000));
        atomic_store(&h->perf_fps100, (int)(winFrames / secs * 100.0));
        winStart = tn; runNs = 0; winFrames = 0;
      }
    }
    double fps = h->fps > 1 ? h->fps : 60.0;
    next += (uint64_t)(1e9 / fps);
    uint64_t now = now_ns();
    if (next > now) sleep_until(next);
    else if (now - next > 100000000ull) next = now;                     /* far behind: do not "catch up" */
    if (now - lastFlush > SRAM_FLUSH_NS) { lh_flush_sram(h); lastFlush = now; }
  }
  if (h->hw_on) {                                   /* the core frees its GL objects while the context is alive */
    pthread_mutex_lock(&h->core_lock);
    gl_enter(h);
    if (h->hw.context_destroy) h->hw.context_destroy();
    h->gl.destroy(h->gl.ctx);
    h->hw_on = 0;
    pthread_mutex_unlock(&h->core_lock);
  }
  if (h->vk_on) {
    /* The core (Azahar) owns a worker thread ("VulkanWorker") that keeps using our device, queue and
       retro_hw_render_interface_vulkan until the core has unloaded. So the core goes first, while the
       device is still alive, and only then the device is destroyed (which also frees the interface). */
    pthread_mutex_lock(&h->core_lock);
    int unloadFirst = unload_before_ctx_destroy(h);
    if (unloadFirst && h->loaded && h->r_unload) { h->r_unload(); h->loaded = 0; }
    if (h->hw.context_destroy) h->hw.context_destroy();
    if (!unloadFirst && h->loaded && h->r_unload) { h->r_unload(); h->loaded = 0; }
    if (h->inited && h->r_deinit) { h->r_deinit(); h->inited = 0; }
    h->vk.destroy(h->vk.ctx);
    h->vk.ctx = NULL; h->vk_on = 0;
    pthread_mutex_unlock(&h->core_lock);
  }
  return NULL;
}

int lh_start(LHost *h, char *err, int errLen) {
  if (h->started) return 1;
  if (h->hw_req && !gl_setup(h, err, errLen)) return 0;
  if (h->vk_req && !vk_setup(h, err, errLen)) return 0;
  h->started = 1;
  /* A secondary thread gets only 512 KB of stack on iOS. Cores that compile shaders or recurse deeply inside
     retro_run (PPSSPP and SwanStation on Vulkan: MoltenVK / the Metal compiler run on this thread and warned
     "stack nearly exhausted") overflow it and die with EXC_BAD_ACCESS in retro_run. Desktop-sized stack instead;
     it is only reserved address space until it is used. */
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setstacksize(&attr, (size_t)16 << 20);
  int rc = pthread_create(&h->thread, &attr, run_thread, h);
  pthread_attr_destroy(&attr);
  if (rc != 0) { h->started = 0; set_err(err, errLen, "Could not start the emulation thread."); return 0; }
  return 1;
}

void lh_destroy(LHost *h) {
  if (!h) return;
  atomic_store(&h->quit, 1);
  if (h->started) pthread_join(h->thread, NULL);
  lh_flush_sram(h);
  if (h->loaded && h->r_unload) h->r_unload();
  if (h->inited && h->r_deinit) h->r_deinit();
  if (h->vk.ctx && h->vk.destroy) { h->vk.destroy(h->vk.ctx); h->vk.ctx = NULL; }   /* never started, or start failed */
  atomic_store(&lh_nojit_on, 0); atomic_store(&lh_redirect_on, 0); atomic_store(&lh_core_base, 0);
  if (h->lib) dlclose(h->lib);
  if (G == h) G = NULL;
  for (int i = 0; i < h->nopts; i++) { free(h->opts[i].key); free(h->opts[i].desc); free(h->opts[i].def); }
  for (int i = 0; i < h->novr; i++) { free(h->ovr[i].key); free(h->ovr[i].val); }
  free(h->opts); free(h->ovr); free(h->frame); free(h->ring); free(h->rom_data); free(h->rom_path);
  free(h->last_sram); free(h->core_path); free(h->sys_dir); free(h->save_dir); free(h->sram_path); free(h->username);
  free(h);
}

/* ───────────── public: control ───────────── */

int lh_ready(LHost *h) { return h && atomic_load(&h->has_frame); }
double lh_aspect(LHost *h) {
  if (!h) return 0;
  if (h->aspect > 0) return h->aspect;
  return h->frame_h > 0 ? (double)h->frame_w / h->frame_h : 0;
}
void lh_set_paused(LHost *h, int p) {
  if (!h) return;
  atomic_store(&h->paused, p);
  /* Pausing waits for a frame that is already running (at most one), see run_thread. */
  if (p) { pthread_mutex_lock(&h->core_lock); pthread_mutex_unlock(&h->core_lock); }
}
void lh_set_speed(LHost *h, int s) { if (h) atomic_store(&h->speed, s < 1 ? 1 : s); }
void lh_set_muted(LHost *h, int m) { if (h) atomic_store(&h->muted, m); }
void lh_perf(LHost *h, double *runMs, double *fps) {
  if (!h) return;
  if (runMs) *runMs = atomic_load(&h->perf_run_us) / 1000.0;
  if (fps) *fps = atomic_load(&h->perf_fps100) / 100.0;
}

int lh_reset(LHost *h) {
  if (!h || !h->loaded) return 0;
  pthread_mutex_lock(&h->core_lock); gl_enter(h); h->r_reset(); gl_leave(h); pthread_mutex_unlock(&h->core_lock);
  return 1;
}

/* ───────────── save states ─────────────
   File layout: "TEMU" | u32 version | u64 config tag | u64 payload size | payload.
   The tag hashes the core and every option that changes the emulated machine (3DS model, JIT, renderer...).
   A state made under another configuration is refused here, because some cores (Azahar) hit an ASSERT
   inside retro_unserialize and kill the whole app instead of returning false. */

#define STATE_MAGIC 0x554D4554u   /* "TEMU" little endian */
#define STATE_VERSION 1u
#define STATE_MIN_FRAMES 180      /* about 3 s: services and the kernel memory map must exist before a load */

static uint64_t fnv1a(uint64_t x, const char *s) {
  for (; s && *s; s++) { x ^= (uint8_t)*s; x *= 1099511628211ull; }
  return x;
}

/* Options that change the EMULATED MACHINE (CPU model, JIT, region, audio core...). The renderer is NOT one of them:
   Azahar, SwanStation and PPSSPP states are the same bytes with Software, OpenGL ES or Vulkan, and the picture
   settings (graphics api, GPU renderer, backend, internal resolution) are rebuilt from the loaded state. Keeping them
   in the tag made "Continue where you left off" fail every time the renderer was switched, and after the automatic
   Vulkan -> Software fallback start. `legacy` = the old list that still contained them, so states written by
   earlier builds keep loading under the renderer they were saved with. */
static int state_key_matters(const char *k, int legacy) {
  static const char *needles[] = { "is_new_3ds", "use_cpu_jit", "use_shader_jit", "cpu_core", "fast_memory",
                                   "execution_mode", "audio_emulation", "region", "fastinterp", NULL };
  static const char *renderer_needles[] = { "graphics_api", "gpu_renderer", "resolution_factor", "backend", NULL };
  char low[128]; size_t i = 0;
  for (; k[i] && i < sizeof low - 1; i++) low[i] = (char)((k[i] >= 'A' && k[i] <= 'Z') ? k[i] + 32 : k[i]);
  low[i] = 0;
  for (int n = 0; needles[n]; n++) if (strstr(low, needles[n])) return 1;
  if (legacy) for (int n = 0; renderer_needles[n]; n++) if (strstr(low, renderer_needles[n])) return 1;
  return 0;
}

/* Order independent, so the order the options were set in does not matter. */
static uint64_t state_tag_ex(LHost *h, int legacy) {
  const char *base = h->core_path ? strrchr(h->core_path, '/') : NULL;
  base = base ? base + 1 : (h->core_path ? h->core_path : "");
  uint64_t tag = fnv1a(1469598103934665603ull, base);
  uint64_t sum = 0;
  for (int i = 0; i < h->novr; i++) {
    if (!h->ovr[i].key || !h->ovr[i].val || !state_key_matters(h->ovr[i].key, legacy)) continue;
    uint64_t e = fnv1a(fnv1a(1469598103934665603ull, h->ovr[i].key), "=");
    e = fnv1a(e, h->ovr[i].val);
    sum += e;
  }
  return tag ^ sum;
}
static uint64_t state_tag(LHost *h) { return state_tag_ex(h, 0); }

size_t lh_state_size(LHost *h) {
  if (!h || !h->loaded || !h->r_ser_size) return 0;
  if (atomic_load(&h->frames) < STATE_MIN_FRAMES) return 0;       /* same gate as lh_save_state */
  pthread_mutex_lock(&h->core_lock);
  gl_enter(h);
  size_t n = h->r_ser_size();
  gl_leave(h);
  pthread_mutex_unlock(&h->core_lock);
  return n;
}

int lh_uses_gpu(LHost *h) { return h && (h->hw_req || h->vk_req); }

int lh_save_state(LHost *h, const char *path) {
  if (!h || !h->loaded || !h->r_ser_size || !h->r_ser) { fprintf(stderr, "[tonEMU] save state: core not ready or has no serialize\n"); return 0; }
  if (atomic_load(&h->frames) < STATE_MIN_FRAMES) {
    fprintf(stderr, "[tonEMU] save state refused: only %d frames run, need %d\n", (int)atomic_load(&h->frames), STATE_MIN_FRAMES);
    return 0;
  }
  pthread_mutex_lock(&h->core_lock);
  gl_enter(h);
  size_t n = h->r_ser_size();
  uint8_t *buf = n ? malloc(24 + n) : NULL;
  int ok = buf && h->r_ser(buf + 24, n);
  if (!ok) fprintf(stderr, "[tonEMU] save state failed: size=%zu buffer=%s retro_serialize=%s\n", n, buf ? "ok" : "NULL", buf ? "refused" : "-");
  uint64_t tag = state_tag(h);
  gl_leave(h);
  pthread_mutex_unlock(&h->core_lock);
  if (ok) {
    uint32_t magic = STATE_MAGIC, ver = STATE_VERSION; uint64_t size = n;
    memcpy(buf, &magic, 4); memcpy(buf + 4, &ver, 4); memcpy(buf + 8, &tag, 8); memcpy(buf + 16, &size, 8);
    ok = write_atomic(path, buf, 24 + n) == 0;
    if (!ok) fprintf(stderr, "[tonEMU] save state: could not write %s\n", path);
  }
  free(buf);
  return ok;
}

int lh_load_state(LHost *h, const char *path) {
  if (!h || !h->loaded || !h->r_unser) return 0;
  if (!atomic_load(&h->has_frame) || atomic_load(&h->frames) < STATE_MIN_FRAMES) {
    fprintf(stderr, "[tonEMU] load state refused: core not ready (%d frames run, need %d)\n", (int)atomic_load(&h->frames), STATE_MIN_FRAMES);
    return 0;
  }
  size_t n = 0; uint8_t *buf = read_file(path, &n);
  if (!buf || n < 24) { fprintf(stderr, "[tonEMU] load state: cannot read %s\n", path); free(buf); return 0; }
  uint32_t magic, ver; uint64_t tag, size;
  memcpy(&magic, buf, 4); memcpy(&ver, buf + 4, 4); memcpy(&tag, buf + 8, 8); memcpy(&size, buf + 16, 8);
  if (magic != STATE_MAGIC || ver != STATE_VERSION || size == 0 || size != (uint64_t)(n - 24)) {
    fprintf(stderr, "[tonEMU] load state: old format or damaged file\n");
    free(buf); return 0;                        /* old format or damaged file */
  }
  pthread_mutex_lock(&h->core_lock);
  int ok = 0;
  /* Same core + same machine configuration, whatever the renderer. The second tag is the old format (renderer
     options included): a state written by an earlier build still loads under the renderer it was saved with. */
  int match = (tag == state_tag(h)) || (tag == state_tag_ex(h, 1));
  if (match) {
    gl_enter(h);
    ok = h->r_unser(buf + 24, (size_t)size);
    gl_leave(h);
  }
  else fprintf(stderr, "[tonEMU] load state: saved with other core options (tag mismatch)\n");
  if (!ok && match) fprintf(stderr, "[tonEMU] load state: core refused retro_unserialize\n");
  pthread_mutex_unlock(&h->core_lock);
  free(buf);
  return ok;
}

int lh_snapshot(LHost *h, uint32_t **out, int *w, int *hgt) {
  if (!h) return 0;
  pthread_mutex_lock(&h->frame_lock);
  int ok = 0;
  if (h->frame_w > 0 && h->frame_h > 0 && h->frame && !h->frame_via_sink) {
    size_t n = (size_t)h->frame_w * h->frame_h * 4;
    uint32_t *c = malloc(n);
    if (c) { memcpy(c, h->frame, n); *out = c; *w = h->frame_w; *hgt = h->frame_h; ok = 1; }
  }
  pthread_mutex_unlock(&h->frame_lock);
  return ok;
}
void lh_free(void *p) { free(p); }

void lh_cheat_reset(LHost *h) {
  if (!h || !h->loaded || !h->r_cheat_reset) return;
  pthread_mutex_lock(&h->core_lock); h->r_cheat_reset(); pthread_mutex_unlock(&h->core_lock);
}
void lh_cheat_set(LHost *h, unsigned idx, int en, const char *code) {
  if (!h || !h->loaded || !h->r_cheat_set || !code) return;
  pthread_mutex_lock(&h->core_lock); h->r_cheat_set(idx, en != 0, code); pthread_mutex_unlock(&h->core_lock);
}

/* ───────────── public: input ───────────── */

void lh_pad_set(LHost *h, int src, int port, int id, int down) {
  if (!h || src < 0 || src > 1 || port < 0 || port >= LH_PORTS || id < 0 || id > 15) return;
  if (down) atomic_fetch_or(&h->pad[src][port], 1u << id);
  else atomic_fetch_and(&h->pad[src][port], ~(1u << id));
}
void lh_pad_set_mask(LHost *h, int src, int port, uint32_t mask) {
  if (!h || src < 0 || src > 1 || port < 0 || port >= LH_PORTS) return;
  atomic_store(&h->pad[src][port], mask);
}
void lh_axis_set(LHost *h, int src, int port, int source, float x, float y) {
  if (!h || src < 0 || src > 1 || port < 0 || port >= LH_PORTS || source < 0 || source > 2) return;
  x = x > 1 ? 1 : (x < -1 ? -1 : x);
  y = y > 1 ? 1 : (y < -1 ? -1 : y);
  atomic_store(&h->axis[src][port][source][0], (int)(x * 32767.0f));
  atomic_store(&h->axis[src][port][source][1], (int)(y * 32767.0f));
}
void lh_pointer(LHost *h, int pressed, float x, float y) {
  if (!h) return;
  x = x > 1 ? 1 : (x < 0 ? 0 : x);
  y = y > 1 ? 1 : (y < 0 ? 0 : y);
  atomic_store(&h->ptr_x, (int)((x * 2.0f - 1.0f) * 32767.0f));
  atomic_store(&h->ptr_y, (int)((y * 2.0f - 1.0f) * 32767.0f));
  atomic_store(&h->ptr_down, pressed);
}

/* ───────────── public: audio (called by AVAudioSourceNode) ───────────── */

void lh_audio_render(LHost *h, float *out, int frames, double outRate) {
  if (!h || !h->ring || outRate < 8000) { memset(out, 0, sizeof(float) * 2 * (size_t)frames); return; }
  /* Fast-forward: every retro_run feeds the ring, so it fills `speed` times faster. Consume it that much faster too
     (pitch goes up, the way RetroArch does it). The factor glides, so a speed change does not click. */
  int sp = atomic_load(&h->speed); if (sp < 1) sp = 1; if (sp > 8) sp = 8;
  if (h->spd < 1.0) h->spd = 1.0;
  h->spd += ((double)sp - h->spd) * 0.15;
  if (sp == 1 && h->spd < 1.01) h->spd = 1.0;
  const double target = h->sample_rate * 0.08 * (h->spd > 4.0 ? 4.0 : h->spd);   /* ~80 ms of buffered audio, in source frames */
  unsigned rd = atomic_load(&h->rd);
  unsigned avail = atomic_load(&h->wr) - rd;
  if (h->rate_adj < 0.9) h->rate_adj = 1.0;              /* first call */

  /* The emulator clock and the speaker clock drift apart a little. Correct that with a SMALL, SMOOTH rate
     change (max +-0.4% = a few cents, inaudible). A big step (the old +-2%) is what made the pitch dip. */
  double err = ((double)avail - target) / target;        /* >0: too full, play a bit faster */
  if (err > 1.0) err = 1.0; else if (err < -1.0) err = -1.0;
  h->rate_adj += ((1.0 + 0.004 * err) - h->rate_adj) * 0.02;
  double ratio = (h->sample_rate / outRate) * h->rate_adj * h->spd;

  /* Far too much queued (the emulator ran ahead for a moment): drop the excess instead of lagging. */
  if (avail > (unsigned)(target * 4.0)) { rd += avail - (unsigned)(target * 1.5); avail = (unsigned)(target * 1.5); }

  const int muted = atomic_load(&h->muted);
  const float fade = 1.0f / 128.0f;
  for (int i = 0; i < frames; i++) {
    avail = atomic_load(&h->wr) - rd;
    if (muted || avail < 2) {
      /* Underrun: do not play a pitch-bent stretch of audio. Fade out, stay silent and refill first. */
      h->primed = 0;
    } else if (!h->primed && (double)avail >= target * 0.5) {
      h->primed = 1;                                     /* refilled: fade back in */
    }
    if (!h->primed) {
      if (h->gain > 0.0f) { h->gain -= fade; if (h->gain < 0.0f) h->gain = 0.0f; }
      out[i * 2] = h->last_l * h->gain; out[i * 2 + 1] = h->last_r * h->gain;
      continue;
    }
    if (h->gain < 1.0f) { h->gain += fade; if (h->gain > 1.0f) h->gain = 1.0f; }
    unsigned a = rd & (RING_FRAMES - 1), b = (rd + 1) & (RING_FRAMES - 1);
    float f = (float)h->apos;
    float l = (h->ring[a * 2]     + (h->ring[b * 2]     - h->ring[a * 2])     * f) / 32768.0f;
    float r = (h->ring[a * 2 + 1] + (h->ring[b * 2 + 1] - h->ring[a * 2 + 1]) * f) / 32768.0f;
    h->last_l = l; h->last_r = r;
    out[i * 2] = l * h->gain; out[i * 2 + 1] = r * h->gain;
    h->apos += ratio;
    while (h->apos >= 1.0) { h->apos -= 1.0; rd++; }
  }
  atomic_store(&h->rd, rd);
}
