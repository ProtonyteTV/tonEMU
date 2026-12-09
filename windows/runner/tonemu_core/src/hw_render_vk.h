// Vulkan frontend for libretro cores that ask for RETRO_HW_CONTEXT_VULKAN (SwanStation / DuckStation, PPSSPP).
//
// Headless: no window, no swapchain. The core renders into images it owns; after every frame the finished
// image is copied by the GPU into a host-visible buffer and converted to the same RGBA frame the software and
// OpenGL paths produce, so the Flutter texture path does not change.
//
//   * vulkan-1.dll is loaded at run time (LoadLibrary): no vulkan-1.lib to link, and a PC without a Vulkan
//     driver simply gets "not available" and the caller falls back to OpenGL.
//   * Needs <vulkan/vulkan.h> (Khronos Vulkan-Headers) and libretro_vulkan.h at build time. CMake defines
//     TONEMU_VULKAN when it finds them; without them the project still builds, without Vulkan.
//   * Every call here runs on the core thread (the same one that calls retro_run), except the Vulkan interface
//     callbacks, which a core may call from its own threads: those only touch the queue mutex.
//
// Readback is delayed by one frame (the copy of frame N is queued, frame N-1 is read), so the CPU never waits
// for the GPU to finish the frame it just submitted. kSlots = 2 sync indices.
#pragma once
#if defined(_WIN32) && defined(TONEMU_VULKAN)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef VK_NO_PROTOTYPES
#define VK_NO_PROTOTYPES
#endif
#include <windows.h>
#include "libretro.h"
#include <vulkan/vulkan.h>
#include "libretro_vulkan.h"
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace tonemu {

class VkFrontend {
public:
    VkFrontend() { fillInterface(); }
    ~VkFrontend() { shutdown(); }
    VkFrontend(const VkFrontend&) = delete;
    VkFrontend& operator=(const VkFrontend&) = delete;

    /** True when a Vulkan loader (vulkan-1.dll) is installed. Cheap; the DLL stays loaded. */
    static bool loaderAvailable() { return loader() != nullptr; }

    bool ready() const { return ready_; }
    const retro_hw_render_interface* iface() const { return reinterpret_cast<const retro_hw_render_interface*>(&iface_); }
    std::string deviceName() const { return deviceName_; }

    /** SET_HW_RENDER_CONTEXT_NEGOTIATION_INTERFACE. Only the fields the core's version really has are copied. */
    void setNegotiation(const retro_hw_render_context_negotiation_interface_vulkan* n) {
        neg_ = {};
        haveNeg_ = false;
        if (!n) return;
        const unsigned ver = n->interface_version;
        const size_t sz = ver >= 2 ? sizeof(neg_)
                                   : offsetof(retro_hw_render_context_negotiation_interface_vulkan, create_instance);
        std::memcpy(&neg_, n, sz);
        haveNeg_ = true;
    }

    /** Creates instance + device + per-frame readback resources. Call on the core thread, after retro_load_game. */
    bool init(std::string* err) {
        if (ready_) return true;
        auto fail = [&](const std::string& m) {
            if (err) *err = m;
            log(("init failed: " + m).c_str());
            shutdown();
            return false;
        };
        HMODULE lib = loader();
        if (!lib) return fail("no Vulkan driver found (vulkan-1.dll is missing)");
        gipa_ = (PFN_vkGetInstanceProcAddr)GetProcAddress(lib, "vkGetInstanceProcAddr");
        if (!gipa_) return fail("vulkan-1.dll has no vkGetInstanceProcAddr");
        vkCreateInstance_ = (PFN_vkCreateInstance)gipa_(nullptr, "vkCreateInstance");
        auto enumVersion = (PFN_vkEnumerateInstanceVersion)gipa_(nullptr, "vkEnumerateInstanceVersion");
        if (!vkCreateInstance_) return fail("vkCreateInstance not found");
        uint32_t loaderVersion = VK_API_VERSION_1_0;   // a 1.0 loader has no vkEnumerateInstanceVersion
        if (enumVersion) enumVersion(&loaderVersion);

        // ── instance ──
        VkApplicationInfo app{};
        bool haveApp = false;
        if (haveNeg_ && neg_.get_application_info) {
            const VkApplicationInfo* a = neg_.get_application_info();
            if (a) { app = *a; app.pNext = nullptr; haveApp = true; }
        }
        if (!haveApp) {
            app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
            app.pApplicationName = "tonEMU";
            app.pEngineName = "tonEMU";
            app.apiVersion = VK_API_VERSION_1_1;
        }
        app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
        // An old loader refuses an instance that asks for a newer API (VK_ERROR_INCOMPATIBLE_DRIVER).
        if (app.apiVersion > loaderVersion) app.apiVersion = loaderVersion;
        if (app.apiVersion < VK_API_VERSION_1_0) app.apiVersion = VK_API_VERSION_1_0;

        if (haveNeg_ && neg_.interface_version >= 2 && neg_.create_instance)
            instance_ = neg_.create_instance(gipa_, &app, &VkFrontend::createInstanceWrapper, this);
        if (!instance_) {
            VkInstanceCreateInfo ci{};
            ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
            ci.pApplicationInfo = &app;
            if (vkCreateInstance_(&ci, nullptr, &instance_) != VK_SUCCESS) instance_ = VK_NULL_HANDLE;
        }
        if (!instance_) return fail("vkCreateInstance failed (driver too old for the Vulkan version the core wants?)");

#define TE_VKI(name) name##_ = (PFN_##name)gipa_(instance_, #name)
        TE_VKI(vkDestroyInstance);
        TE_VKI(vkEnumeratePhysicalDevices);
        TE_VKI(vkGetPhysicalDeviceProperties);
        TE_VKI(vkGetPhysicalDeviceQueueFamilyProperties);
        TE_VKI(vkGetPhysicalDeviceFeatures);
        TE_VKI(vkGetPhysicalDeviceMemoryProperties);
        TE_VKI(vkCreateDevice);
        TE_VKI(vkGetDeviceProcAddr);
#undef TE_VKI
        if (!vkEnumeratePhysicalDevices_ || !vkGetPhysicalDeviceProperties_ || !vkGetPhysicalDeviceQueueFamilyProperties_ ||
            !vkGetPhysicalDeviceMemoryProperties_ || !vkCreateDevice_ || !vkGetDeviceProcAddr_ || !vkGetPhysicalDeviceFeatures_)
            return fail("the Vulkan driver is missing core entry points");

        // ── physical device: prefer a discrete GPU that has a graphics + compute queue ──
        uint32_t n = 0;
        vkEnumeratePhysicalDevices_(instance_, &n, nullptr);
        std::vector<VkPhysicalDevice> gpus(n);
        if (n) vkEnumeratePhysicalDevices_(instance_, &n, gpus.data());
        if (!n) return fail("no Vulkan-capable GPU");
        int bestScore = -1;
        for (VkPhysicalDevice g : gpus) {
            VkPhysicalDeviceProperties p{};
            vkGetPhysicalDeviceProperties_(g, &p);
            uint32_t fam = pickQueueFamily(g);
            if (fam == UINT32_MAX) continue;
            int score = p.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3
                      : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2
                      : p.deviceType == VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU ? 1 : 0;
            if (score > bestScore) { bestScore = score; gpu_ = g; qfam_ = fam; deviceName_ = p.deviceName; }
        }
        if (!gpu_) return fail("no GPU with a graphics + compute queue");

        // ── device: the core's own negotiation first, then ours ──
        bool coreDevice = false;
        if (haveNeg_) {
            retro_vulkan_context ctx{};
            bool ok = false;
            if (neg_.interface_version >= 2 && neg_.create_device2) {
                ok = neg_.create_device2(&ctx, instance_, gpu_, VK_NULL_HANDLE, gipa_, &VkFrontend::createDeviceWrapper, this);
                if (!ok) { ctx = {}; ok = neg_.create_device2(&ctx, instance_, VK_NULL_HANDLE, VK_NULL_HANDLE, gipa_, &VkFrontend::createDeviceWrapper, this); }
            } else if (neg_.create_device) {
                VkPhysicalDeviceFeatures none{};
                ok = neg_.create_device(&ctx, instance_, gpu_, VK_NULL_HANDLE, gipa_, nullptr, 0, nullptr, 0, &none);
            }
            if (ok && ctx.device && ctx.queue) {
                gpu_ = ctx.gpu ? ctx.gpu : gpu_;
                device_ = ctx.device;
                queue_ = ctx.queue;
                qfam_ = ctx.queue_family_index;
                coreDevice = true;
            } else {
                log("the core's device negotiation failed or was not offered: creating our own device");
            }
        }
        usedCoreDevice_ = coreDevice;
        if (!device_) {
            float prio = 1.0f;
            VkDeviceQueueCreateInfo qi{};
            qi.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
            qi.queueFamilyIndex = qfam_;
            qi.queueCount = 1;
            qi.pQueuePriorities = &prio;
            VkPhysicalDeviceFeatures feats{};
            vkGetPhysicalDeviceFeatures_(gpu_, &feats);
            feats.robustBufferAccess = VK_FALSE;   // a core must not get robustness it did not ask for
            VkDeviceCreateInfo di{};
            di.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
            di.queueCreateInfoCount = 1;
            di.pQueueCreateInfos = &qi;
            di.pEnabledFeatures = &feats;
            if (vkCreateDevice_(gpu_, &di, nullptr, &device_) != VK_SUCCESS) { device_ = VK_NULL_HANDLE; return fail("vkCreateDevice failed"); }
        }

#define TE_VKD(name) name##_ = (PFN_##name)vkGetDeviceProcAddr_(device_, #name)
        TE_VKD(vkDestroyDevice); TE_VKD(vkDeviceWaitIdle); TE_VKD(vkGetDeviceQueue);
        TE_VKD(vkCreateCommandPool); TE_VKD(vkDestroyCommandPool); TE_VKD(vkAllocateCommandBuffers);
        TE_VKD(vkResetCommandBuffer); TE_VKD(vkBeginCommandBuffer); TE_VKD(vkEndCommandBuffer);
        TE_VKD(vkCmdPipelineBarrier); TE_VKD(vkCmdCopyImageToBuffer); TE_VKD(vkQueueSubmit);
        TE_VKD(vkCreateFence); TE_VKD(vkDestroyFence); TE_VKD(vkWaitForFences); TE_VKD(vkResetFences);
        TE_VKD(vkCreateBuffer); TE_VKD(vkDestroyBuffer); TE_VKD(vkGetBufferMemoryRequirements);
        TE_VKD(vkAllocateMemory); TE_VKD(vkFreeMemory); TE_VKD(vkBindBufferMemory);
        TE_VKD(vkMapMemory); TE_VKD(vkUnmapMemory); TE_VKD(vkInvalidateMappedMemoryRanges);
#undef TE_VKD
        if (!vkDestroyDevice_ || !vkCreateCommandPool_ || !vkQueueSubmit_ || !vkCreateFence_ || !vkCreateBuffer_ ||
            !vkMapMemory_ || !vkCmdCopyImageToBuffer_ || !vkWaitForFences_ || !vkAllocateCommandBuffers_)
            return fail("the Vulkan device is missing core entry points");
        if (!queue_) {
            if (!vkGetDeviceQueue_) return fail("vkGetDeviceQueue not found");
            vkGetDeviceQueue_(device_, qfam_, 0, &queue_);
        }

        // ── per-sync-index readback resources ──
        VkCommandPoolCreateInfo pi{};
        pi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        pi.queueFamilyIndex = qfam_;
        if (vkCreateCommandPool_(device_, &pi, nullptr, &pool_) != VK_SUCCESS) return fail("vkCreateCommandPool failed");
        for (Slot& s : slots_) {
            VkCommandBufferAllocateInfo ai{};
            ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
            ai.commandPool = pool_;
            ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            ai.commandBufferCount = 1;
            if (vkAllocateCommandBuffers_(device_, &ai, &s.cmd) != VK_SUCCESS) return fail("vkAllocateCommandBuffers failed");
            VkFenceCreateInfo fi{};
            fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
            if (vkCreateFence_(device_, &fi, nullptr, &s.fence) != VK_SUCCESS) return fail("vkCreateFence failed");
        }

        // ── the interface the core gets from GET_HW_RENDER_INTERFACE ──
        iface_.instance = instance_;
        iface_.gpu = gpu_;
        iface_.device = device_;
        iface_.get_device_proc_addr = vkGetDeviceProcAddr_;
        iface_.get_instance_proc_addr = gipa_;
        iface_.queue = queue_;
        iface_.queue_index = qfam_;   // like RetroArch: despite its name this is the queue FAMILY index
        ready_ = true;
        char b[300];
        snprintf(b, sizeof b, "Vulkan ready on \"%s\" (api 0x%X, core device=%d, queue family %u)", deviceName_.c_str(),
                 (unsigned)app.apiVersion, (int)usedCoreDevice_, (unsigned)qfam_);
        log(b);
        return true;
    }

    /** Waits for the GPU (before the core's context_destroy). */
    void waitIdle() {
        if (!device_ || !vkDeviceWaitIdle_) return;
        std::lock_guard<std::mutex> l(queueMutex_);
        vkDeviceWaitIdle_(device_);
    }

    /** After the core's context_destroy. Safe to call twice. */
    void shutdown() {
        ready_ = false;
        if (device_ && vkDeviceWaitIdle_) vkDeviceWaitIdle_(device_);
        for (Slot& s : slots_) {
            if (device_) {
                if (s.map && vkUnmapMemory_) vkUnmapMemory_(device_, s.mem);
                if (s.buf && vkDestroyBuffer_) vkDestroyBuffer_(device_, s.buf, nullptr);
                if (s.mem && vkFreeMemory_) vkFreeMemory_(device_, s.mem, nullptr);
                if (s.fence && vkDestroyFence_) vkDestroyFence_(device_, s.fence, nullptr);
            }
            s = Slot{};
        }
        if (device_ && pool_ && vkDestroyCommandPool_) vkDestroyCommandPool_(device_, pool_, nullptr);
        pool_ = VK_NULL_HANDLE;
        // The core frees whatever it created next to the device, BEFORE the device and the instance go.
        if (haveNeg_ && neg_.destroy_device && usedCoreDevice_) neg_.destroy_device();
        haveNeg_ = false;
        if (device_ && vkDestroyDevice_) vkDestroyDevice_(device_, nullptr);
        device_ = VK_NULL_HANDLE;
        if (instance_ && vkDestroyInstance_) vkDestroyInstance_(instance_, nullptr);
        instance_ = VK_NULL_HANDLE;
        queue_ = VK_NULL_HANDLE;
        gpu_ = VK_NULL_HANDLE;
        haveImage_ = false;
    }

    /**
     * Copies the image the core handed over with set_image into out (RGBA, alpha 255, top row first).
     * Returns the picture of the PREVIOUS frame (one frame of latency); *ow x *oh is ITS size.
     */
    bool readback(unsigned w, unsigned h, std::vector<uint8_t>& out, unsigned* ow, unsigned* oh) {
        if (!ready_ || lost_ || !haveImage_ || !w || !h || w > 16384 || h > 16384) return false;
        const VkFormat fmt = img_.create_info.format;
        int kind;   // 0 = bytes already R,G,B,A   1 = bytes are B,G,R,A
        switch (fmt) {
        case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: kind = 0; break;
        case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB: kind = 1; break;
        default: {
            static int logged = 0;
            if (logged++ < 3) { char b[120]; snprintf(b, sizeof b, "unsupported image format %d (only 8-bit RGBA / BGRA)", (int)fmt); log(b); }
            return false;
        }
        }
        Slot& s = slots_[idx_];
        if (!waitSlot(s)) return false;
        if (!ensureBuffer(s, (size_t)w * h * 4)) return false;

        VkImageSubresourceRange range = img_.create_info.subresourceRange;
        if (range.aspectMask == 0) range.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        const bool transfer = srcFamily_ != VK_QUEUE_FAMILY_IGNORED && srcFamily_ != qfam_;
        const VkImageLayout orig = img_.image_layout;

        if (vkResetCommandBuffer_) vkResetCommandBuffer_(s.cmd, 0);
        VkCommandBufferBeginInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer_(s.cmd, &bi);

        VkImageMemoryBarrier toSrc{};
        toSrc.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        toSrc.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        toSrc.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        toSrc.oldLayout = orig;
        toSrc.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        toSrc.srcQueueFamilyIndex = transfer ? srcFamily_ : VK_QUEUE_FAMILY_IGNORED;
        toSrc.dstQueueFamilyIndex = transfer ? qfam_ : VK_QUEUE_FAMILY_IGNORED;
        toSrc.image = img_.create_info.image;
        toSrc.subresourceRange = range;
        vkCmdPipelineBarrier_(s.cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 0, nullptr, 1, &toSrc);

        VkBufferImageCopy rg{};
        rg.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        rg.imageSubresource.mipLevel = range.baseMipLevel;
        rg.imageSubresource.baseArrayLayer = range.baseArrayLayer;
        rg.imageSubresource.layerCount = 1;
        rg.imageExtent = { w, h, 1 };
        vkCmdCopyImageToBuffer_(s.cmd, img_.create_info.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, s.buf, 1, &rg);

        // Hand the image back in the layout the core left it in (it may not transition from "whatever").
        VkImageMemoryBarrier back = toSrc;
        back.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        back.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        back.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        back.newLayout = (orig == VK_IMAGE_LAYOUT_UNDEFINED || orig == VK_IMAGE_LAYOUT_PREINITIALIZED) ? VK_IMAGE_LAYOUT_GENERAL : orig;
        back.srcQueueFamilyIndex = transfer ? qfam_ : VK_QUEUE_FAMILY_IGNORED;
        back.dstQueueFamilyIndex = transfer ? srcFamily_ : VK_QUEUE_FAMILY_IGNORED;
        VkBufferMemoryBarrier toHost{};
        toHost.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        toHost.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        toHost.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        toHost.srcQueueFamilyIndex = toHost.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        toHost.buffer = s.buf;
        toHost.offset = 0;
        toHost.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier_(s.cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT, 0,
                              0, nullptr, 1, &toHost, 1, &back);
        vkEndCommandBuffer_(s.cmd);

        // Command buffers the core gave us with set_command_buffers go first (and then its semaphores are ignored).
        std::vector<VkCommandBuffer> cmds(pendingCmds_);
        cmds.push_back(s.cmd);
        std::vector<VkPipelineStageFlags> waitStages(sems_.size(), VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        if (pendingCmds_.empty() && !sems_.empty()) {
            si.waitSemaphoreCount = (uint32_t)sems_.size();
            si.pWaitSemaphores = sems_.data();
            si.pWaitDstStageMask = waitStages.data();
        }
        si.commandBufferCount = (uint32_t)cmds.size();
        si.pCommandBuffers = cmds.data();
        if (signalSem_) { si.signalSemaphoreCount = 1; si.pSignalSemaphores = &signalSem_; }
        VkResult r;
        {
            std::lock_guard<std::mutex> l(queueMutex_);
            vkResetFences_(device_, 1, &s.fence);
            r = vkQueueSubmit_(queue_, 1, &si, s.fence);
        }
        sems_.clear(); pendingCmds_.clear(); signalSem_ = VK_NULL_HANDLE;
        if (r != VK_SUCCESS) {
            char b[120]; snprintf(b, sizeof b, "vkQueueSubmit failed (%d)%s", (int)r, r == VK_ERROR_DEVICE_LOST ? ": device lost" : "");
            log(b);
            if (r == VK_ERROR_DEVICE_LOST) lost_ = true;
            return false;
        }
        s.pending = true; s.valid = true; s.w = w; s.h = h; s.kind = kind;

        // Show the previous frame (its copy has long finished); on the very first frame wait for this one, once.
        Slot& prev = slots_[(idx_ + kSlots - 1) % kSlots];
        Slot& show = prev.valid ? prev : s;
        idx_ = (idx_ + 1) % kSlots;
        if (!waitSlot(show) || !show.map) return false;
        if (!show.coherent) {
            VkMappedMemoryRange mr{};
            mr.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
            mr.memory = show.mem;
            mr.offset = 0;
            mr.size = VK_WHOLE_SIZE;
            vkInvalidateMappedMemoryRanges_(device_, 1, &mr);
        }
        out.resize((size_t)show.w * show.h * 4);
        convert((const uint32_t*)show.map, (uint32_t*)out.data(), (size_t)show.w * show.h, show.kind);
        *ow = show.w; *oh = show.h;
        return true;
    }

private:
    static constexpr int kSlots = 2;

    struct Slot {
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        VkFence fence = VK_NULL_HANDLE;
        VkBuffer buf = VK_NULL_HANDLE;
        VkDeviceMemory mem = VK_NULL_HANDLE;
        void* map = nullptr;
        size_t cap = 0;
        bool coherent = true;
        bool pending = false;   // submitted and not yet waited for
        bool valid = false;     // holds a finished picture
        unsigned w = 0, h = 0;
        int kind = 0;
    };

    // ── HMODULE of vulkan-1.dll (never freed: unloading a driver DLL mid-process is asking for trouble) ──
    static HMODULE loader() {
        static HMODULE m = LoadLibraryW(L"vulkan-1.dll");
        return m;
    }
    static void log(const char* s) {
        char b[400];
        snprintf(b, sizeof b, "[tonEMU] Vulkan: %s\n", s);
        OutputDebugStringA(b);
        fputs(b, stderr);
        fflush(stderr);
    }

    uint32_t pickQueueFamily(VkPhysicalDevice g) {
        uint32_t n = 0;
        vkGetPhysicalDeviceQueueFamilyProperties_(g, &n, nullptr);
        std::vector<VkQueueFamilyProperties> q(n);
        if (n) vkGetPhysicalDeviceQueueFamilyProperties_(g, &n, q.data());
        for (uint32_t i = 0; i < n; i++)
            if ((q[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && (q[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && q[i].queueCount) return i;
        return UINT32_MAX;
    }

    // The core calls these instead of vkCreateInstance / vkCreateDevice so the frontend could add its own extensions
    // (we need none: there is no swapchain).
    static VkInstance createInstanceWrapper(void* opaque, const VkInstanceCreateInfo* ci) {
        auto* self = static_cast<VkFrontend*>(opaque);
        VkInstance inst = VK_NULL_HANDLE;
        return self->vkCreateInstance_(ci, nullptr, &inst) == VK_SUCCESS ? inst : VK_NULL_HANDLE;
    }
    static VkDevice createDeviceWrapper(VkPhysicalDevice gpu, void* opaque, const VkDeviceCreateInfo* ci) {
        auto* self = static_cast<VkFrontend*>(opaque);
        VkDevice dev = VK_NULL_HANDLE;
        return self->vkCreateDevice_(gpu, ci, nullptr, &dev) == VK_SUCCESS ? dev : VK_NULL_HANDLE;
    }

    bool waitSlot(Slot& s) {
        if (!s.pending) return true;
        const VkResult r = vkWaitForFences_(device_, 1, &s.fence, VK_TRUE, 2000000000ull);   // 2 s
        if (r == VK_SUCCESS) { s.pending = false; return true; }
        char b[100]; snprintf(b, sizeof b, "vkWaitForFences returned %d", (int)r);
        log(b);
        if (r == VK_ERROR_DEVICE_LOST) lost_ = true;
        return false;
    }

    bool ensureBuffer(Slot& s, size_t bytes) {
        if (s.cap >= bytes && s.buf) return true;
        if (s.map) { vkUnmapMemory_(device_, s.mem); s.map = nullptr; }
        if (s.buf) { vkDestroyBuffer_(device_, s.buf, nullptr); s.buf = VK_NULL_HANDLE; }
        if (s.mem) { vkFreeMemory_(device_, s.mem, nullptr); s.mem = VK_NULL_HANDLE; }
        s.cap = 0; s.valid = false;
        bytes = std::max<size_t>(bytes, (size_t)1280 * 720 * 4);   // room for the usual sizes: fewer re-creations
        VkBufferCreateInfo bi{};
        bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
        bi.size = bytes;
        bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        if (vkCreateBuffer_(device_, &bi, nullptr, &s.buf) != VK_SUCCESS) { s.buf = VK_NULL_HANDLE; return false; }
        VkMemoryRequirements req{};
        vkGetBufferMemoryRequirements_(device_, s.buf, &req);
        VkPhysicalDeviceMemoryProperties mp{};
        vkGetPhysicalDeviceMemoryProperties_(gpu_, &mp);
        // CPU reads from write-combined memory are extremely slow: want HOST_CACHED.
        static const VkMemoryPropertyFlags want[] = {
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
        };
        uint32_t type = UINT32_MAX;
        VkMemoryPropertyFlags got = 0;
        for (VkMemoryPropertyFlags w : want) {
            for (uint32_t i = 0; i < mp.memoryTypeCount && type == UINT32_MAX; i++)
                if ((req.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & w) == w) { type = i; got = mp.memoryTypes[i].propertyFlags; }
            if (type != UINT32_MAX) break;
        }
        if (type == UINT32_MAX) { log("no host-visible memory type for the readback buffer"); return false; }
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.allocationSize = req.size;
        ai.memoryTypeIndex = type;
        if (vkAllocateMemory_(device_, &ai, nullptr, &s.mem) != VK_SUCCESS) { s.mem = VK_NULL_HANDLE; return false; }
        if (vkBindBufferMemory_(device_, s.buf, s.mem, 0) != VK_SUCCESS) return false;
        if (vkMapMemory_(device_, s.mem, 0, VK_WHOLE_SIZE, 0, &s.map) != VK_SUCCESS) { s.map = nullptr; return false; }
        s.coherent = (got & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
        s.cap = bytes;
        return true;
    }

    /** RGBA / BGRA bytes -> RGBA with alpha forced to 255. Raw pointers: millions of pixels per frame. */
    static void convert(const uint32_t* src, uint32_t* dst, size_t count, int kind) {
        if (kind == 0) {
            for (size_t i = 0; i < count; i++) dst[i] = src[i] | 0xFF000000u;
        } else {
            for (size_t i = 0; i < count; i++) {
                const uint32_t v = src[i];
                dst[i] = (v & 0x0000FF00u) | ((v >> 16) & 0xFFu) | ((v & 0xFFu) << 16) | 0xFF000000u;
            }
        }
    }

    // ── retro_hw_render_interface_vulkan callbacks (a core may call them from any thread) ──
    static VkFrontend* self(void* h) { return static_cast<VkFrontend*>(h); }
    static void cbSetImage(void* h, const retro_vulkan_image* image, uint32_t n, const VkSemaphore* sems, uint32_t srcFamily) {
        VkFrontend* f = self(h);
        if (!image) return;
        f->img_ = *image;
        f->img_.create_info.pNext = nullptr;   // not deep-copied by the core's contract: never follow it
        f->sems_.assign(sems, sems ? sems + n : sems);
        f->srcFamily_ = srcFamily;
        f->haveImage_ = true;
    }
    static uint32_t cbGetSyncIndex(void* h) { return (uint32_t)self(h)->idx_; }
    static uint32_t cbGetSyncIndexMask(void*) { return (1u << kSlots) - 1u; }
    static void cbSetCommandBuffers(void* h, uint32_t n, const VkCommandBuffer* cmds) {
        VkFrontend* f = self(h);
        f->pendingCmds_.assign(cmds, cmds ? cmds + n : cmds);
    }
    static void cbWaitSyncIndex(void* h) {
        VkFrontend* f = self(h);
        if (f->ready_ && !f->lost_) f->waitSlot(f->slots_[f->idx_]);
    }
    static void cbLockQueue(void* h) { self(h)->queueMutex_.lock(); }
    static void cbUnlockQueue(void* h) { self(h)->queueMutex_.unlock(); }
    static void cbSetSignalSemaphore(void* h, VkSemaphore s) { self(h)->signalSem_ = s; }

    void fillInterface() {
        iface_ = {};
        iface_.interface_type = RETRO_HW_RENDER_INTERFACE_VULKAN;
        iface_.interface_version = RETRO_HW_RENDER_INTERFACE_VULKAN_VERSION;
        iface_.handle = this;
        iface_.set_image = &VkFrontend::cbSetImage;
        iface_.get_sync_index = &VkFrontend::cbGetSyncIndex;
        iface_.get_sync_index_mask = &VkFrontend::cbGetSyncIndexMask;
        iface_.set_command_buffers = &VkFrontend::cbSetCommandBuffers;
        iface_.wait_sync_index = &VkFrontend::cbWaitSyncIndex;
        iface_.lock_queue = &VkFrontend::cbLockQueue;
        iface_.unlock_queue = &VkFrontend::cbUnlockQueue;
        iface_.set_signal_semaphore = &VkFrontend::cbSetSignalSemaphore;
    }

    retro_hw_render_interface_vulkan iface_{};
    retro_hw_render_context_negotiation_interface_vulkan neg_{};
    bool haveNeg_ = false;
    bool ready_ = false, lost_ = false, usedCoreDevice_ = false;
    std::string deviceName_;

    PFN_vkGetInstanceProcAddr gipa_ = nullptr;
    VkInstance instance_ = VK_NULL_HANDLE;
    VkPhysicalDevice gpu_ = VK_NULL_HANDLE;
    VkDevice device_ = VK_NULL_HANDLE;
    VkQueue queue_ = VK_NULL_HANDLE;
    uint32_t qfam_ = 0;
    VkCommandPool pool_ = VK_NULL_HANDLE;
    std::mutex queueMutex_;

    Slot slots_[kSlots];
    int idx_ = 0;

    // state handed over by the core for the next video_refresh
    retro_vulkan_image img_{};
    bool haveImage_ = false;
    uint32_t srcFamily_ = VK_QUEUE_FAMILY_IGNORED;
    std::vector<VkSemaphore> sems_;
    std::vector<VkCommandBuffer> pendingCmds_;
    VkSemaphore signalSem_ = VK_NULL_HANDLE;

#define TE_PFN(name) PFN_##name name##_ = nullptr
    TE_PFN(vkCreateInstance); TE_PFN(vkDestroyInstance); TE_PFN(vkEnumeratePhysicalDevices);
    TE_PFN(vkGetPhysicalDeviceProperties); TE_PFN(vkGetPhysicalDeviceQueueFamilyProperties);
    TE_PFN(vkGetPhysicalDeviceFeatures); TE_PFN(vkGetPhysicalDeviceMemoryProperties);
    TE_PFN(vkCreateDevice); TE_PFN(vkGetDeviceProcAddr);
    TE_PFN(vkDestroyDevice); TE_PFN(vkDeviceWaitIdle); TE_PFN(vkGetDeviceQueue);
    TE_PFN(vkCreateCommandPool); TE_PFN(vkDestroyCommandPool); TE_PFN(vkAllocateCommandBuffers);
    TE_PFN(vkResetCommandBuffer); TE_PFN(vkBeginCommandBuffer); TE_PFN(vkEndCommandBuffer);
    TE_PFN(vkCmdPipelineBarrier); TE_PFN(vkCmdCopyImageToBuffer); TE_PFN(vkQueueSubmit);
    TE_PFN(vkCreateFence); TE_PFN(vkDestroyFence); TE_PFN(vkWaitForFences); TE_PFN(vkResetFences);
    TE_PFN(vkCreateBuffer); TE_PFN(vkDestroyBuffer); TE_PFN(vkGetBufferMemoryRequirements);
    TE_PFN(vkAllocateMemory); TE_PFN(vkFreeMemory); TE_PFN(vkBindBufferMemory);
    TE_PFN(vkMapMemory); TE_PFN(vkUnmapMemory); TE_PFN(vkInvalidateMappedMemoryRanges);
#undef TE_PFN
};

} // namespace tonemu
#endif