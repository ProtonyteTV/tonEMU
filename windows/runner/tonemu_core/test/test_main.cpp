#include "../src/core_options.h"
#include "../src/sram_saver.h"
#include "../src/system_profile_writer.h"
#include <cassert>
#include <iostream>
using namespace tonemu;

int main() {
    fs::path tmp = fs::temp_directory_path() / "tonemu_test";
    fs::remove_all(tmp);
    fs::create_directories(tmp / "system"); fs::create_directories(tmp / "saves");

    // CoreOptions
    assert(core_options::sanitize("ppsspp_texture_scaling_level", "5x") == "4x");
    assert(core_options::sanitize("swanstation_GPU_ResolutionScale", "16x") == "8x");
    assert(!core_options::sanitize("x", "  ").has_value());
    assert(core_options::requiresRestart("swanstation_GPU_Renderer"));
    assert(!core_options::requiresRestart("melonds_screen_layout"));
    assert(core_options::isRegionKey("pcsx_region") && !core_options::isRegionKey("blastem_region"));
    auto v = core_options::initial("melonds_libretro", "bottom_top", {{"melonds_foo", "bar"}}, true);
    assert(v.front().key == "melonds_touch_mode");
    bool sawBoot = false; for (auto& x : v) if (x.key == "melonds_boot_directly") sawBoot = true;
    assert(sawBoot);
    auto ps1 = core_options::initial("swanstation_libretro", "", {{"xemu_renderer", "OpenGL ES"}});
    assert(ps1.back().key.find("Region") != std::string::npos);
    bool gl = false; for (auto& x : ps1) if (x.key == "swanstation_GPU_Renderer") gl = x.value == "OpenGL";
    assert(gl);

    // Nickname (emoji kept whole at the 10-unit cut)
    assert(system_profile::sanitizeNickname("  ").size() == 6);
    assert(system_profile::sanitizeNickname("abcdefghi\xF0\x9F\x98\x80").size() == 9);
    assert(system_profile::sanitizeNickname("abcdefghijklmn").size() == 10);

    // DS profile: written once, second run must not rewrite (update counter stays)
    system_profile::apply("melonds_libretro", tmp / "system", tmp / "saves", "Jed", 2, 31, 7);
    std::vector<uint8_t> a, b;
    assert(readAll(tmp / "system" / "wfcsettings.bin", a) && a.size() == 256);
    assert(a[3] == 2 && a[4] == 29 && (a[2] & 15) == 7 && a[0x1A] == 3);
    assert(system_profile::crc16Ds(a.data(), 0x70) == (a[0x72] | (a[0x73] << 8)));
    system_profile::apply("melonds_libretro", tmp / "system", tmp / "saves", "Jed", 2, 31, 7);
    assert(readAll(tmp / "system" / "wfcsettings.bin", b) && a == b);

    // SRAM saver: atomic, dedupes, backup, restore
    fs::path srm = tmp / "saves" / "Game.gba.mgba.srm";
    {
        SramSaver s(srm);
        s.flush({1, 2, 3}, false);
        s.flush({1, 2, 3}, true);   // identical: skipped
        s.flush({9, 9, 9, 9}, false);
        s.flush({}, false);         // empty never overwrites
    }
    std::vector<uint8_t> r;
    assert(readAll(srm, r) && r == std::vector<uint8_t>({9, 9, 9, 9}));
    assert(SramSaver::hasBackup(srm));
    assert(!fs::exists(fs::path(srm.string() + ".tmp")));
    assert(SramSaver::restoreBackup(srm));
    assert(readAll(srm, r) && r == std::vector<uint8_t>({1, 2, 3}));

    assert(hasFreeSpace(tmp / "a" / "b", 1024) && !hasFreeSpace(tmp, UINT64_MAX));
    assert(deleteTree(tmp));
    std::cout << "all tests passed\n";
}
