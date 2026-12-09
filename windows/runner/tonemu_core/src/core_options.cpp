#include "core_options.h"
#include <algorithm>
#include <cctype>
#include <climits>
#include <regex>

namespace tonemu {
namespace core_options {

const char* const RENDERER_KEY = "xemu_renderer";

std::string lower(const std::string& s) {
    std::string o = s;
    std::transform(o.begin(), o.end(), o.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    return o;
}
bool has(const std::string& core, const char* needle) {
    return !core.empty() && lower(core).find(needle) != std::string::npos;
}
bool isMelonDs(const std::string& c) { return has(c, "melonds"); }
bool isAzahar(const std::string& c)  { return has(c, "azahar"); }
bool isPs1(const std::string& c)     { return has(c, "swanstation") || has(c, "duckstation"); }
bool is3ds(const std::string& c)     { return has(c, "azahar") || has(c, "citra"); }
bool isSaturn(const std::string& c)  { return has(c, "yabause"); }

bool wantsGles(const OptionMap& user) {
    auto it = user.find(RENDERER_KEY);
    return it != user.end() && lower(it->second).find("opengl") != std::string::npos;
}

bool wantsSoftware(const OptionMap& user) {
    auto it = user.find(RENDERER_KEY);
    return it != user.end() && lower(it->second) == "software";
}

bool wantsVulkan(const OptionMap& user) {
    auto it = user.find(RENDERER_KEY);
    return it != user.end() && lower(it->second).find("vulkan") != std::string::npos;
}

bool supportsVulkan(const std::string& core) { return isPs1(core) || has(core, "ppsspp") || is3ds(core); }

bool requiresRestart(const std::string& key) {
    static const std::regex re(
        "(region|bios|firmware|language|jit|cpu_core|cpucore|cpu_mode|dynarec|drc|recompiler|"
        "execution_mode|renderer|backend|graphics_api|threaded|usethread|boot|sdcard|sd_card|"
        "virtual_sd|memcard|memory_card|multitap|console_mode|hwmode|gb_model|colorization|"
        "is_new_3ds|fast_memory|io_timing|button_preference|inflight|plugin|fbemulation|"
        "screensize|add_?on|cart|numthreads|sgb_borders|custom_textures|preload_textures|pak\\d|"
        "video_scale|gfx_colors)");
    std::string k = lower(key);
    if (k == "mupen64plus-aspect" || k == "xemu_renderer") return true;
    return std::regex_search(k, re);
}

static int leadingInt(const std::string& v) {
    size_t i = 0;
    while (i < v.size() && std::isdigit((unsigned char)v[i])) i++;
    if (i == 0) return 0;
    if (i > 6) return INT_MAX;
    return std::stoi(v.substr(0, i));
}
static int width(const std::string& v) {
    try { return std::stoi(v.substr(0, v.find('x'))); } catch (...) { return 0; }
}
static std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (unsigned char)s[a] <= ' ') a++;
    while (b > a && (unsigned char)s[b - 1] <= ' ') b--;
    return s.substr(a, b - a);
}

std::optional<std::string> sanitize(const std::string& key, const std::string& value) {
    std::string v = trim(value);
    if (v.empty()) return std::nullopt;
    std::string k = lower(key);
    if (k == "ppsspp_skip_buffer_effects" || k == "ppsspp_auto_frameskip") return std::string("disabled");
    if (k == "ppsspp_texture_scaling_level") return lower(v) == "5x" ? std::string("4x") : v;
    if (k == "ppsspp_internal_resolution") return width(v) > 2880 ? std::string("2880x1632") : v;
    if (k == "mupen64plus-43screensize") return width(v) > 1920 ? std::string("1920x1440") : v;
    if (k == "mupen64plus-169screensize") return width(v) > 1920 ? std::string("1920x1080") : v;
    if (k == "swanstation_gpu_resolutionscale" || k == "duckstation_gpu_resolutionscale") {
        if (leadingInt(v) > 8) return v.find('x') != std::string::npos ? std::string("8x") : std::string("8");
        return v;
    }
    if (k == "azahar_graphics_api" || k == "citra_graphics_api") return std::string("OpenGL");
    if (k == "citra_resolution_factor" || k == "azahar_resolution_factor")
        return width(v) > 6 ? std::string("6x") : v;
    return v;
}

bool isRegionKey(const std::string& key) {
    std::string k = lower(key);
    if (k.rfind("blastem_", 0) == 0 || k.rfind("gearsystem_", 0) == 0) return false;
    return k.find("region") != std::string::npos;
}

// Both spellings: "swanstation_GPU_Renderer" (what the core exposes) and "swanstation_GPU.Renderer".
static void addBoth(std::vector<Variable>& out, const std::string& prefix, const std::string& section,
                    const std::string& name, const std::string& value) {
    out.push_back({prefix + "_" + section + "_" + name, value});
    out.push_back({prefix + "_" + section + "." + name, value});
}

std::vector<Variable> usRegion(const std::string& core) {
    std::vector<Variable> out;
    if (is3ds(core)) {
        out.push_back({"azahar_region_value", "Auto"});
        out.push_back({"citra_region_value", "Auto"});
    }
    if (has(core, "swanstation")) addBoth(out, "swanstation", "Console", "Region", "Auto");
    if (has(core, "duckstation")) addBoth(out, "duckstation", "Console", "Region", "Auto");
    return out;
}

std::vector<Variable> screenLayout(const std::string& core, const std::string& layout) {
    std::vector<Variable> out;
    if (layout.empty()) return out;
    if (isMelonDs(core)) {
        std::string val = "Top/Bottom", ds = "top-bottom";
        if (layout == "bottom_top")         { val = "Bottom/Top";    ds = "bottom-top"; }
        else if (layout == "left_right")    { val = "Left/Right";    ds = "left-right"; }
        else if (layout == "right_left")    { val = "Right/Left";    ds = "right-left"; }
        else if (layout == "top_only")      { val = "Top Only";      ds = "top"; }
        else if (layout == "bottom_only")   { val = "Bottom Only";   ds = "bottom"; }
        else if (layout == "hybrid_top")    { val = "Hybrid Top";    ds = "hybrid-top"; }
        else if (layout == "hybrid_bottom") { val = "Hybrid Bottom"; ds = "hybrid-bottom"; }
        out.push_back({"melonds_screen_layout", val});
        out.push_back({"melonds_number_of_screen_layouts", "1"});
        out.push_back({"melonds_screen_layout1", ds});
    } else if (is3ds(core)) {
        std::string val = "Default Top-Bottom", swap = "Top Screen";
        if (layout == "top_only")           { val = "Single Screen Only"; swap = "Top Screen"; }
        else if (layout == "bottom_only")   { val = "Single Screen Only"; swap = "Bottom Screen"; }
        else if (layout == "hybrid_top")    { val = "Large Screen, Small Screen"; swap = "Top Screen"; }
        else if (layout == "hybrid_bottom") { val = "Large Screen, Small Screen"; swap = "Bottom Screen"; }
        else if (layout == "left_right")    { val = "Side by Side"; }
        out.push_back({"citra_layout_option", val});
        out.push_back({"citra_swap_screen", swap});
    }
    return out;
}

std::vector<Variable> initial(const std::string& core, const std::string& layout,
                              const OptionMap& user, bool bootBios, bool vulkan) {
    std::vector<Variable> out;
    if (isMelonDs(core)) out.push_back({"melonds_touch_mode", "Touch"});
    if (isSaturn(core)) out.push_back({"yabause_frameskip", "disabled"});

    for (const auto& [k, v] : user) {
        if (isRegionKey(k) || k == RENDERER_KEY) continue;
        auto safe = sanitize(k, v);
        if (!safe) continue;
        out.push_back({k, *safe});
    }

    if (is3ds(core)) {
        // vulkan = the user picked Vulkan and the Vulkan frontend is up; otherwise (also the fallback after a
        // failed Vulkan start) OpenGL. Pushed after the user's options, so it always wins.
        const char* api = vulkan ? "Vulkan" : "OpenGL";
        out.push_back({"azahar_graphics_api", api});
        out.push_back({"citra_graphics_api", api});
    }
    if (has(core, "ppsspp")) {
        out.push_back({"ppsspp_backend", vulkan ? "vulkan" : "opengl"});
        // Desktop renderer choice: GPU (OpenGL context from hw_render_win.h) or PPSSPP's software renderer.
        out.push_back({"ppsspp_software_rendering", wantsSoftware(user) ? "enabled" : "disabled"});
        out.push_back({"ppsspp_skip_buffer_effects", "disabled"});
        out.push_back({"ppsspp_auto_frameskip", "disabled"});
    }

    // vulkan=false with a Vulkan choice = the fallback after Vulkan failed: OpenGL, not the slow software renderer.
    std::string ps1Renderer = vulkan ? "Vulkan" : (wantsGles(user) || wantsVulkan(user)) ? "OpenGL" : "Software";
    if (has(core, "swanstation")) addBoth(out, "swanstation", "GPU", "Renderer", ps1Renderer);
    if (has(core, "duckstation")) addBoth(out, "duckstation", "GPU", "Renderer", ps1Renderer);

    for (auto& v : screenLayout(core, layout)) out.push_back(v);
    for (auto& v : usRegion(core)) out.push_back(v);

    if (isMelonDs(core) && bootBios) {
        out.push_back({"melonds_boot_directly", "disabled"});
        out.push_back({"melonds_use_fw_settings", "enabled"});
    }
    if (isPs1(core) && bootBios) {
        addBoth(out, "swanstation", "BIOS", "PatchFastBoot", "false");
        addBoth(out, "duckstation", "BIOS", "PatchFastBoot", "false");
    }
    return out;
}

} // namespace core_options
} // namespace tonemu