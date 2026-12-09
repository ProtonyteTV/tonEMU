// Port of CoreOptions.java. Option keys / values are plain libretro core variables, so they are
// unchanged. LibretroDroid-only workarounds (forcing GL, no Vulkan) are kept for now: the first
// Windows host only offers a software framebuffer / GL context, same limits as before.
#pragma once
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace tonemu {

struct Variable { std::string key, value; };
using OptionMap = std::map<std::string, std::string>;

namespace core_options {

using tonemu::OptionMap;
using tonemu::Variable;

std::string lower(const std::string& s);
bool has(const std::string& core, const char* needle);

bool isMelonDs(const std::string& core);
bool isAzahar(const std::string& core);
bool isPs1(const std::string& core);
bool is3ds(const std::string& core);
bool isSaturn(const std::string& core);

extern const char* const RENDERER_KEY; // "xemu_renderer": app-level, never forwarded to the core
bool wantsGles(const OptionMap& user);
bool wantsSoftware(const OptionMap& user); // app-level renderer = "Software" (PPSSPP on desktop)
bool wantsVulkan(const OptionMap& user);   // app-level renderer contains "Vulkan"
bool supportsVulkan(const std::string& core); // cores with a Vulkan renderer that tonEMU drives: PS1, PSP, 3DS

bool requiresRestart(const std::string& key);
/** Value that is safe to send to the core, or nullopt to drop the option. */
std::optional<std::string> sanitize(const std::string& key, const std::string& value);
bool isRegionKey(const std::string& key);

std::vector<Variable> usRegion(const std::string& core);
std::vector<Variable> screenLayout(const std::string& core, const std::string& layout);

/** Core defaults -> user overrides -> forced backends -> layout -> region -> BIOS boot override. */
std::vector<Variable> initial(const std::string& core, const std::string& layout,
                              const OptionMap& user, bool bootBios = false, bool vulkan = false);

} // namespace core_options
} // namespace tonemu