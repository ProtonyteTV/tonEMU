//
//  LHVulkan.c
//  Runner
//
//  Created by Kyle on 12/2/26.
//

// LHVulkan.c - gives a libretro core a Vulkan device (MoltenVK) and turns every frame it renders into a
// BGRA buffer the existing frame path (FrameTexture.push) already knows how to show.
//
// Needs, on the include path:  vulkan/vulkan.h (MoltenVK), libretro.h and libretro_vulkan.h (libretro-common).
// The real libretro headers are used on purpose: every struct below is checked against them by the compiler.
//
// Frame path:
//   core renders into its own VkImage -> set_image() -> video_refresh(RETRO_HW_FRAME_BUFFER_VALID)
//   -> host calls read_frame() -> we submit [core's command buffers + our image->buffer copy] and do NOT wait for
//   it: the picture of the PREVIOUS frame (finished while the core was emulating this one) is converted to BGRA
//   straight into the host's destination (the pixel buffer Flutter shows, row pitch aware, no extra copy).
//   Two frames are in flight, so the GPU works on frame N while the CPU emulates frame N+1; the price is one
//   frame of display latency. TONEMU_VK_FRAMES=1 in the Xcode scheme goes back to one frame in flight.
//   Apple GPUs share memory with the CPU, so the "readback" is a plain memory copy, not a PCIe transfer.
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <vulkan/vulkan.h>
#include "libretro.h"
#include "libretro_vulkan.h"
#include "LHVulkan.h"

/* The host (LibretroHost.c) hard-codes these three numbers so it does not need the libretro headers. */
_Static_assert(RETRO_HW_CONTEXT_VULKAN == 6, "host HW_VULKAN is wrong");
_Static_assert(RETRO_ENVIRONMENT_GET_HW_RENDER_INTERFACE == (41 | 0x10000), "host ENV_GET_HW_RENDER_INTERFACE is wrong");
_Static_assert(RETRO_ENVIRONMENT_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE == (43 | 0x10000),
               "host ENV_SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE is wrong");

#define MAX_SEMS 16
#define MAX_CMDS 16
#define NFRAMES 2                               /* readback slots = frames in flight */
#define FENCE_TIMEOUT_NS 2000000000ull

#define LOGF(...) fprintf(stderr, "[tonEMU vk] " __VA_ARGS__)

typedef struct {
  const struct retro_hw_render_context_negotiation_interface_vulkan *neg;
  int ready;

  VkInstance instance;
  VkPhysicalDevice gpu;
  VkDevice device;
  VkQueue queue;
  uint32_t qfam;
  int core_made_device;                       /* the core created it through the v1 negotiation call */
  bool has_gpdp2, has_port_enum, has_port_subset;

  pthread_mutex_t queue_lock;
  struct retro_hw_render_interface_vulkan iface;

  /* what the core handed us for the frame in flight */
  int img_valid; VkImage img; VkFormat fmt; VkImageLayout layout; uint32_t src_qf;
  VkSemaphore sems[MAX_SEMS]; uint32_t nsem;
  VkCommandBuffer cmds[MAX_CMDS]; uint32_t ncmd;
  VkSemaphore signal;

  /* our own copy resources: one slot per frame in flight */
  VkCommandPool pool;
  uint32_t nframes;                           /* 1 or 2 slots in use */
  uint32_t cur;                               /* the slot the core records into now (= its sync index) */
  VkCommandBuffer cbs[NFRAMES]; VkFence fences[NFRAMES]; int inflight[NFRAMES];
  VkBuffer bufs[NFRAMES]; VkDeviceMemory mems[NFRAMES]; VkDeviceSize caps[NFRAMES]; void *maps[NFRAMES];
  struct { int valid, w, h, kind; } pend[NFRAMES];   /* a copy was submitted into this slot and not shown yet */
  VkPhysicalDeviceMemoryProperties memprops;
  int warned_fmt, warned_cmds, warned_qf;

  /* timing, logged every 600 frames so the next round of tuning has numbers */
  uint64_t t_wait_ns, t_conv_ns; int t_frames;
} LHVKState;

static uint64_t now_ns(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }

/* ───────────── instance / device creation ───────────── */

static bool in_list(const char *const *l, uint32_t n, const char *name) {
  for (uint32_t i = 0; i < n; i++) if (l[i] && strcmp(l[i], name) == 0) return true;
  return false;
}

static void query_instance_exts(LHVKState *s) {
  uint32_t n = 0;
  if (vkEnumerateInstanceExtensionProperties(NULL, &n, NULL) != VK_SUCCESS || n == 0) return;
  VkExtensionProperties *p = calloc(n, sizeof *p);
  if (!p) return;
  if (vkEnumerateInstanceExtensionProperties(NULL, &n, p) == VK_SUCCESS)
    for (uint32_t i = 0; i < n; i++) {
      if (!strcmp(p[i].extensionName, "VK_KHR_get_physical_device_properties2")) s->has_gpdp2 = true;
      if (!strcmp(p[i].extensionName, "VK_KHR_portability_enumeration")) s->has_port_enum = true;
    }
  free(p);
}

static void query_device_exts(LHVKState *s) {
  uint32_t n = 0;
  if (vkEnumerateDeviceExtensionProperties(s->gpu, NULL, &n, NULL) != VK_SUCCESS || n == 0) return;
  VkExtensionProperties *p = calloc(n, sizeof *p);
  if (!p) return;
  if (vkEnumerateDeviceExtensionProperties(s->gpu, NULL, &n, p) == VK_SUCCESS)
    for (uint32_t i = 0; i < n; i++)
      if (!strcmp(p[i].extensionName, "VK_KHR_portability_subset")) s->has_port_subset = true;
  free(p);
}

static uint32_t max_api_version(void) {
  uint32_t v = VK_API_VERSION_1_0;
  PFN_vkEnumerateInstanceVersion f = (PFN_vkEnumerateInstanceVersion)vkGetInstanceProcAddr(NULL, "vkEnumerateInstanceVersion");
  if (f) f(&v);
  return v;
}

/* Adds what MoltenVK wants on top of whatever the caller (core or us) asked for. */
static VkInstance make_instance(LHVKState *s, const VkInstanceCreateInfo *in) {
  /* MoltenVK prints every warning to stderr (hundreds of "primitive restart" lines while pipelines are built), which
     is slow and drowns the console. Errors only, unless the scheme already sets MVK_CONFIG_LOG_LEVEL. Read once, at
     the first instance. */
  setenv("MVK_CONFIG_LOG_LEVEL", "1", 0);
  const char **names = malloc(((size_t)in->enabledExtensionCount + 2) * sizeof *names);
  if (!names) return VK_NULL_HANDLE;
  uint32_t n = 0;
  for (uint32_t i = 0; i < in->enabledExtensionCount; i++) names[n++] = in->ppEnabledExtensionNames[i];
  VkInstanceCreateInfo ci = *in;
  if (s->has_gpdp2 && !in_list(names, n, "VK_KHR_get_physical_device_properties2")) names[n++] = "VK_KHR_get_physical_device_properties2";
  if (s->has_port_enum && !in_list(names, n, "VK_KHR_portability_enumeration")) {
    names[n++] = "VK_KHR_portability_enumeration";
    ci.flags |= 0x00000001;                   /* VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR */
  }
  ci.enabledExtensionCount = n; ci.ppEnabledExtensionNames = names;
  VkInstance inst = VK_NULL_HANDLE;
  if (vkCreateInstance(&ci, NULL, &inst) != VK_SUCCESS) inst = VK_NULL_HANDLE;
  free(names);
  return inst;
}

static VkInstance instance_wrapper(void *opaque, const VkInstanceCreateInfo *ci) { return make_instance(opaque, ci); }

static VkDevice make_device(LHVKState *s, VkPhysicalDevice gpu, const VkDeviceCreateInfo *in) {
  const char **names = malloc(((size_t)in->enabledExtensionCount + 1) * sizeof *names);
  if (!names) return VK_NULL_HANDLE;
  uint32_t n = 0;
  for (uint32_t i = 0; i < in->enabledExtensionCount; i++) names[n++] = in->ppEnabledExtensionNames[i];
  if (s->has_port_subset && !in_list(names, n, "VK_KHR_portability_subset")) names[n++] = "VK_KHR_portability_subset";
  VkDeviceCreateInfo ci = *in;
  ci.enabledExtensionCount = n; ci.ppEnabledExtensionNames = names;
  VkDevice d = VK_NULL_HANDLE;
  if (vkCreateDevice(gpu, &ci, NULL, &d) != VK_SUCCESS) d = VK_NULL_HANDLE;
  free(names);
  return d;
}

static VkDevice device_wrapper(VkPhysicalDevice gpu, void *opaque, const VkDeviceCreateInfo *ci) {
  return make_device(opaque, gpu, ci);
}

static bool pick_gpu(LHVKState *s) {
  uint32_t n = 0;
  if (vkEnumeratePhysicalDevices(s->instance, &n, NULL) != VK_SUCCESS || n == 0) return false;
  VkPhysicalDevice *d = calloc(n, sizeof *d);
  if (!d) return false;
  bool ok = vkEnumeratePhysicalDevices(s->instance, &n, d) == VK_SUCCESS && n > 0;
  if (ok) s->gpu = d[0];
  free(d);
  if (!ok) return false;

  uint32_t qn = 0;
  vkGetPhysicalDeviceQueueFamilyProperties(s->gpu, &qn, NULL);
  VkQueueFamilyProperties *q = calloc(qn ? qn : 1, sizeof *q);
  if (!q) return false;
  vkGetPhysicalDeviceQueueFamilyProperties(s->gpu, &qn, q);
  bool found = false;
  for (uint32_t i = 0; i < qn && !found; i++)
    if (q[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { s->qfam = i; found = true; }
  free(q);
  return found;
}

/* ───────────── the retro_hw_render_interface_vulkan functions ───────────── */

static void i_set_image(void *h, const struct retro_vulkan_image *image, uint32_t num, const VkSemaphore *sems, uint32_t src_qf) {
  LHVKState *s = h;
  if (!image) { s->img_valid = 0; return; }
  s->img = image->create_info.image;
  s->fmt = image->create_info.format;
  s->layout = image->image_layout;
  s->src_qf = src_qf;
  s->img_valid = 1;
  s->nsem = num > MAX_SEMS ? MAX_SEMS : num;
  for (uint32_t i = 0; i < s->nsem; i++) s->sems[i] = sems[i];
}
/* Waits until the GPU is done with slot i (its copy was submitted earlier). Returns false on a timeout. */
static bool wait_slot(LHVKState *s, uint32_t i) {
  if (!s->inflight[i]) return true;
  uint64_t t0 = now_ns();
  VkResult r = vkWaitForFences(s->device, 1, &s->fences[i], VK_TRUE, FENCE_TIMEOUT_NS);
  s->t_wait_ns += now_ns() - t0;
  s->inflight[i] = 0;
  if (r != VK_SUCCESS) { LOGF("GPU did not finish in time\n"); return false; }
  return true;
}
static uint32_t i_sync_index(void *h) { return ((LHVKState *)h)->cur; }
static uint32_t i_sync_mask(void *h) { return (1u << ((LHVKState *)h)->nframes) - 1; }
static void i_wait_sync(void *h) { LHVKState *s = h; wait_slot(s, s->cur); }
static void i_set_cmds(void *h, uint32_t n, const VkCommandBuffer *c) {
  LHVKState *s = h;
  if (n > MAX_CMDS) {
    if (!s->warned_cmds) { s->warned_cmds = 1; LOGF("core gave %u command buffers, only %d are used\n", n, MAX_CMDS); }
    n = MAX_CMDS;
  }
  s->ncmd = n;
  for (uint32_t i = 0; i < n; i++) s->cmds[i] = c[i];
}
static void i_lock(void *h) { pthread_mutex_lock(&((LHVKState *)h)->queue_lock); }
static void i_unlock(void *h) { pthread_mutex_unlock(&((LHVKState *)h)->queue_lock); }
static void i_set_signal(void *h, VkSemaphore sem) { ((LHVKState *)h)->signal = sem; }

/* ───────────── readback resources ───────────── */

static int find_mem(const VkPhysicalDeviceMemoryProperties *mp, uint32_t bits, VkMemoryPropertyFlags want) {
  for (uint32_t i = 0; i < mp->memoryTypeCount; i++)
    if ((bits & (1u << i)) && (mp->memoryTypes[i].propertyFlags & want) == want) return (int)i;
  return -1;
}

static bool res_init(LHVKState *s) {
  VkCommandPoolCreateInfo pi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
  pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT; pi.queueFamilyIndex = s->qfam;
  if (vkCreateCommandPool(s->device, &pi, NULL, &s->pool) != VK_SUCCESS) return false;
  VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
  ai.commandPool = s->pool; ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY; ai.commandBufferCount = NFRAMES;
  if (vkAllocateCommandBuffers(s->device, &ai, s->cbs) != VK_SUCCESS) return false;
  VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
  for (uint32_t i = 0; i < NFRAMES; i++)
    if (vkCreateFence(s->device, &fi, NULL, &s->fences[i]) != VK_SUCCESS) return false;
  vkGetPhysicalDeviceMemoryProperties(s->gpu, &s->memprops);
  return true;
}

static void buf_free(LHVKState *s, uint32_t i) {
  if (s->maps[i]) { vkUnmapMemory(s->device, s->mems[i]); s->maps[i] = NULL; }
  if (s->bufs[i]) { vkDestroyBuffer(s->device, s->bufs[i], NULL); s->bufs[i] = VK_NULL_HANDLE; }
  if (s->mems[i]) { vkFreeMemory(s->device, s->mems[i], NULL); s->mems[i] = VK_NULL_HANDLE; }
  s->caps[i] = 0;
}

/* Slot i must be idle (read_frame waits for it before calling this). */
static bool buf_ensure(LHVKState *s, uint32_t i, VkDeviceSize need) {
  if (need <= s->caps[i] && s->bufs[i]) return true;
  buf_free(s, i);
  VkDeviceSize size = (need + 0x3FFFF) & ~(VkDeviceSize)0x3FFFF;
  VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
  bi.size = size; bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT; bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
  if (vkCreateBuffer(s->device, &bi, NULL, &s->bufs[i]) != VK_SUCCESS) { s->bufs[i] = VK_NULL_HANDLE; return false; }
  VkMemoryRequirements mr; vkGetBufferMemoryRequirements(s->device, s->bufs[i], &mr);
  VkMemoryPropertyFlags base = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
  int t = find_mem(&s->memprops, mr.memoryTypeBits, base | VK_MEMORY_PROPERTY_HOST_CACHED_BIT);   /* cached = fast CPU reads */
  if (t < 0) t = find_mem(&s->memprops, mr.memoryTypeBits, base);
  if (t < 0) { buf_free(s, i); return false; }
  VkMemoryAllocateInfo mi = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
  mi.allocationSize = mr.size; mi.memoryTypeIndex = (uint32_t)t;
  if (vkAllocateMemory(s->device, &mi, NULL, &s->mems[i]) != VK_SUCCESS) { s->mems[i] = VK_NULL_HANDLE; buf_free(s, i); return false; }
  if (vkBindBufferMemory(s->device, s->bufs[i], s->mems[i], 0) != VK_SUCCESS ||
      vkMapMemory(s->device, s->mems[i], 0, VK_WHOLE_SIZE, 0, &s->maps[i]) != VK_SUCCESS) { s->maps[i] = NULL; buf_free(s, i); return false; }
  s->caps[i] = size;
  return true;
}

/* ───────────── hooks the host calls ───────────── */

static int hook_setup(void *ctx, const void *negotiation) {
  LHVKState *s = ctx;
  if (!s || s->ready) return s && s->ready;
  const struct retro_hw_render_context_negotiation_interface_vulkan *neg = negotiation;
  if (neg && neg->interface_type != RETRO_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE_VULKAN) neg = NULL;
  s->neg = neg;
  query_instance_exts(s);

  /* instance */
  VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
  app.pApplicationName = "tonEMU"; app.apiVersion = VK_API_VERSION_1_1;
  if (neg && neg->get_application_info) {
    const VkApplicationInfo *c = neg->get_application_info();
    if (c) app = *c;
  }
  uint32_t maxv = max_api_version();
  if (app.apiVersion > maxv) app.apiVersion = maxv;

  if (neg && neg->interface_version >= 2 && neg->create_instance) {
    s->instance = neg->create_instance(vkGetInstanceProcAddr, &app, instance_wrapper, s);
  } else {
    VkInstanceCreateInfo ci = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    ci.pApplicationInfo = &app;
    s->instance = make_instance(s, &ci);
  }
  if (!s->instance) { LOGF("could not create a Vulkan instance\n"); return 0; }
  if (!pick_gpu(s)) { LOGF("no GPU with a graphics queue\n"); return 0; }
  query_device_exts(s);

  /* device */
  if (neg && ((neg->interface_version >= 2 && neg->create_device2) || neg->create_device)) {
    struct retro_vulkan_context vc; memset(&vc, 0, sizeof vc);
    VkPhysicalDeviceFeatures feats; memset(&feats, 0, sizeof feats);
    const char *ps[1] = { "VK_KHR_portability_subset" };
    bool ok;
    if (neg->interface_version >= 2 && neg->create_device2)
      ok = neg->create_device2(&vc, s->instance, s->gpu, VK_NULL_HANDLE, vkGetInstanceProcAddr, device_wrapper, s);
    else {
      ok = neg->create_device(&vc, s->instance, s->gpu, VK_NULL_HANDLE, vkGetInstanceProcAddr,
                              s->has_port_subset ? ps : NULL, s->has_port_subset ? 1 : 0, NULL, 0, &feats);
      s->core_made_device = 1;
    }
    if (!ok || !vc.device) { LOGF("the core could not create its Vulkan device\n"); return 0; }
    s->gpu = vc.gpu ? vc.gpu : s->gpu;
    s->device = vc.device; s->queue = vc.queue; s->qfam = vc.queue_family_index;
  } else {
    float prio = 1.0f;
    VkDeviceQueueCreateInfo qi = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    qi.queueFamilyIndex = s->qfam; qi.queueCount = 1; qi.pQueuePriorities = &prio;
    VkDeviceCreateInfo di = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    di.queueCreateInfoCount = 1; di.pQueueCreateInfos = &qi;
    s->device = make_device(s, s->gpu, &di);
    if (!s->device) { LOGF("vkCreateDevice failed\n"); return 0; }
    vkGetDeviceQueue(s->device, s->qfam, 0, &s->queue);
  }
  if (!s->queue) { LOGF("no queue\n"); return 0; }
  s->nframes = NFRAMES;
  { const char *e = getenv("TONEMU_VK_FRAMES"); if (e && atoi(e) == 1) s->nframes = 1; }
  if (!res_init(s)) { LOGF("could not create the copy resources\n"); return 0; }

  memset(&s->iface, 0, sizeof s->iface);
  s->iface.interface_type = RETRO_HW_RENDER_INTERFACE_VULKAN;
  s->iface.interface_version = RETRO_HW_RENDER_INTERFACE_VULKAN_VERSION;
  s->iface.handle = s;
  s->iface.instance = s->instance; s->iface.gpu = s->gpu; s->iface.device = s->device;
  s->iface.get_device_proc_addr = vkGetDeviceProcAddr;
  s->iface.get_instance_proc_addr = vkGetInstanceProcAddr;
  s->iface.queue = s->queue; s->iface.queue_index = s->qfam;
  s->iface.set_image = i_set_image;
  s->iface.get_sync_index = i_sync_index;
  s->iface.get_sync_index_mask = i_sync_mask;
  s->iface.set_command_buffers = i_set_cmds;
  s->iface.wait_sync_index = i_wait_sync;
  s->iface.lock_queue = i_lock;
  s->iface.unlock_queue = i_unlock;
  s->iface.set_signal_semaphore = i_set_signal;
  s->ready = 1;
  LOGF("ready (core made device: %d, portability subset: %d, frames in flight: %u)\n", s->core_made_device, (int)s->has_port_subset, s->nframes);
  return 1;
}

static const void *hook_iface(void *ctx) {
  LHVKState *s = ctx;
  return (s && s->ready) ? (const void *)&s->iface : NULL;
}

static void record_copy(LHVKState *s, uint32_t i, int w, int h) {
  VkCommandBuffer cb = s->cbs[i];
  VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
  bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
  vkResetCommandBuffer(cb, 0);
  vkBeginCommandBuffer(cb, &bi);

  VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
  b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT; b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
  b.oldLayout = s->layout; b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
  b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  b.image = s->img;
  b.subresourceRange = (VkImageSubresourceRange){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
  vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);

  VkBufferImageCopy r; memset(&r, 0, sizeof r);
  r.imageSubresource = (VkImageSubresourceLayers){ VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 };
  r.imageExtent = (VkExtent3D){ (uint32_t)w, (uint32_t)h, 1 };
  vkCmdCopyImageToBuffer(cb, s->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s->bufs[i], 1, &r);

  b.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT; b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
  b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; b.newLayout = s->layout;     /* give it back as the core left it */
  vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);

  VkBufferMemoryBarrier hb = { VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER };
  hb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT; hb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
  hb.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; hb.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
  hb.buffer = s->bufs[i]; hb.offset = 0; hb.size = VK_WHOLE_SIZE;
  vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 1, &hb, 0, NULL);
  vkEndCommandBuffer(cb);
}

/* The GPU's w*h pixels -> BGRA rows of the destination (alpha 255). kind 1 = already BGRA, 2 = RGBA. The loops
   are plain on purpose: the compiler turns them into NEON. */
static void convert_rows(const uint32_t *src, int kind, int w, int h, uint32_t *dst, size_t pitch_bytes) {
  size_t stride = pitch_bytes ? pitch_bytes / 4 : (size_t)w;
  for (int y = 0; y < h; y++) {
    const uint32_t *sp = src + (size_t)y * (size_t)w;
    uint32_t *dp = dst + (size_t)y * stride;
    if (kind == 1) for (int x = 0; x < w; x++) dp[x] = sp[x] | 0xFF000000u;
    else for (int x = 0; x < w; x++) {
      uint32_t p = sp[x];
      dp[x] = 0xFF000000u | (p & 0x0000FF00u) | ((p & 0xFFu) << 16) | ((p >> 16) & 0xFFu);
    }
  }
}

/* Submits what the core queued for this frame and starts the copy of its picture (it does not wait for it). When dst
   is non-NULL it also writes the newest FINISHED picture into dst as BGRA rows of dst_pitch bytes (0 = tightly packed):
   with two frames in flight that is the previous frame, with one it is this frame. Returns 1 when dst holds a picture.
   dst == NULL still submits: the core's command buffers and semaphores must be consumed every frame, even skipped ones. */
static int hook_read_frame(void *ctx, int w, int h, uint32_t *dst, size_t dst_pitch) {
  LHVKState *s = ctx;
  if (!s || !s->ready) return 0;
  const uint32_t cur = s->cur;

  bool copy = dst && s->img_valid && w > 0 && h > 0;
  int kind = 0;                                /* 1 = BGRA bytes, 2 = RGBA bytes */
  if (copy) {
    switch (s->fmt) {
      case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB: kind = 1; break;
      case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: kind = 2; break;
      default:
        if (!s->warned_fmt) { s->warned_fmt = 1; LOGF("unsupported image format %d, picture not shown\n", (int)s->fmt); }
        copy = false;
    }
  }
  if (copy && s->src_qf != VK_QUEUE_FAMILY_IGNORED && s->src_qf != s->qfam && !s->warned_qf) {
    s->warned_qf = 1; LOGF("image comes from queue family %u, ours is %u (no ownership transfer)\n", s->src_qf, s->qfam);
  }

  wait_slot(s, cur);                           /* normally already idle: the core waited through wait_sync_index */
  s->pend[cur].valid = 0;
  if (copy && !buf_ensure(s, cur, (VkDeviceSize)w * (VkDeviceSize)h * 4)) copy = false;

  VkCommandBuffer all[MAX_CMDS + 1]; uint32_t n = 0;
  for (uint32_t i = 0; i < s->ncmd; i++) all[n++] = s->cmds[i];
  if (copy) { record_copy(s, cur, w, h); all[n++] = s->cbs[cur]; }

  if (n > 0 || s->nsem > 0 || s->signal) {
    VkPipelineStageFlags stages[MAX_SEMS];
    for (uint32_t i = 0; i < s->nsem; i++) stages[i] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    si.waitSemaphoreCount = s->nsem; si.pWaitSemaphores = s->sems; si.pWaitDstStageMask = stages;
    si.commandBufferCount = n; si.pCommandBuffers = all;
    si.signalSemaphoreCount = s->signal ? 1 : 0; si.pSignalSemaphores = &s->signal;

    pthread_mutex_lock(&s->queue_lock);
    vkResetFences(s->device, 1, &s->fences[cur]);
    VkResult r = vkQueueSubmit(s->queue, 1, &si, s->fences[cur]);
    pthread_mutex_unlock(&s->queue_lock);

    if (r != VK_SUCCESS) LOGF("vkQueueSubmit failed (%d)\n", (int)r);
    else {
      s->inflight[cur] = 1;
      if (copy) { s->pend[cur].valid = 1; s->pend[cur].w = w; s->pend[cur].h = h; s->pend[cur].kind = kind; }
    }
  }
  s->img_valid = 0; s->nsem = 0; s->ncmd = 0; s->signal = VK_NULL_HANDLE;   /* the core sets all of these again every frame */
  s->cur = (cur + 1) % s->nframes;

  /* The slot to show: with one frame in flight that is the one just submitted (we wait for it), with two it is the
     other one, submitted last frame, which the GPU finished while the core was emulating this one. */
  const uint32_t d = s->cur;
  int result = 0;
  if (dst) {
    /* Normal play: show the previous frame (slot d), the GPU finished it while the core emulated this one.
       Fast-forward (and the first frame after it, or after a resolution change): the frame before this one was
       skipped (dst == NULL cleared every pending slot) or has another size, so slot d holds nothing usable.
       Showing nothing here froze the picture for good, because with an even speed the presented frame always
       lands in the same slot. Fall back to the frame just submitted and wait for it: one short GPU wait per
       PRESENTED frame, which fast-forward can afford. */
    uint32_t show = d;
    if (!(s->pend[d].valid && s->pend[d].w == w && s->pend[d].h == h)) show = cur;
    if (s->pend[show].valid && s->pend[show].w == w && s->pend[show].h == h && wait_slot(s, show)) {
      uint64_t t0 = now_ns();
      convert_rows(s->maps[show], s->pend[show].kind, w, h, dst, dst_pitch);
      s->t_conv_ns += now_ns() - t0;
      result = 1;
    }
    s->pend[d].valid = 0;                      /* shown, or a resolution change made it useless */
    s->pend[show].valid = 0;
  } else {
    for (uint32_t i = 0; i < NFRAMES; i++) s->pend[i].valid = 0;
  }

  if (++s->t_frames >= 600) {
    LOGF("last %d frames: GPU wait %.2f ms, convert %.2f ms per frame (%u in flight)\n", s->t_frames,
         (double)s->t_wait_ns / 1e6 / s->t_frames, (double)s->t_conv_ns / 1e6 / s->t_frames, s->nframes);
    s->t_wait_ns = s->t_conv_ns = 0; s->t_frames = 0;
  }
  return result;
}

static void hook_destroy(void *ctx) {
  LHVKState *s = ctx;
  if (!s) return;
  if (s->device) vkDeviceWaitIdle(s->device);
  for (uint32_t i = 0; i < NFRAMES; i++) {
    if (s->device) buf_free(s, i);
    if (s->device && s->fences[i]) vkDestroyFence(s->device, s->fences[i], NULL);
  }
  if (s->device && s->pool) vkDestroyCommandPool(s->device, s->pool, NULL);
  if (s->device) vkDestroyDevice(s->device, NULL);
  if (s->core_made_device && s->neg && s->neg->destroy_device) s->neg->destroy_device();
  if (s->instance) vkDestroyInstance(s->instance, NULL);
  pthread_mutex_destroy(&s->queue_lock);
  free(s);
}

LHVKHooks lhvk_hooks(void) {
  LHVKHooks k; memset(&k, 0, sizeof k);
  LHVKState *s = calloc(1, sizeof *s);
  if (!s) return k;
  pthread_mutex_init(&s->queue_lock, NULL);
  k.ctx = s;
  k.setup = hook_setup;
  k.iface = hook_iface;
  k.read_frame = hook_read_frame;
  k.destroy = hook_destroy;
  return k;
}

int lhvk_probe(void) {
  static int cached = -1;
  if (cached >= 0) return cached;
  LHVKState s; memset(&s, 0, sizeof s);
  query_instance_exts(&s);
  VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
  app.pApplicationName = "tonEMU probe"; app.apiVersion = VK_API_VERSION_1_1;
  if (app.apiVersion > max_api_version()) app.apiVersion = max_api_version();
  VkInstanceCreateInfo ci = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
  ci.pApplicationInfo = &app;
  s.instance = make_instance(&s, &ci);
  cached = (s.instance && pick_gpu(&s)) ? 1 : 0;
  if (s.instance) vkDestroyInstance(s.instance, NULL);
  LOGF("probe: %s\n", cached ? "MoltenVK + GPU available" : "Vulkan not available");
  return cached;
}
