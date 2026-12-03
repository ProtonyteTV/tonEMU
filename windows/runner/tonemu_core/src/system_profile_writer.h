// Port of SystemProfileWriter.java: writes the player's nickname / birthday into the DS user
// settings (melonDS) and the 3DS config savegame (Azahar / Citra) before the core starts.
#pragma once
#include "file_util.h"
#include <string>

namespace tonemu {
namespace system_profile {

/** nickname is UTF-8. favoriteColor: 0..15 (DS only) or -1 to leave it. */
void apply(const std::string& coreName, const fs::path& systemDir, const fs::path& savesDir,
           const std::string& nickname, int month, int day, int favoriteColor = -1);

// Exposed for tests.
uint16_t crc16Ds(const uint8_t* data, size_t len);
std::u16string sanitizeNickname(const std::string& utf8);

} // namespace system_profile
} // namespace tonemu
