#include "system_profile_writer.h"
#include "core_options.h"
#include <algorithm>
#include <cstring>

namespace tonemu {
namespace system_profile {
namespace {

std::u16string utf8ToUtf16(const std::string& s) {
    std::u16string out;
    size_t i = 0;
    while (i < s.size()) {
        unsigned char c = (unsigned char)s[i];
        int n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
        uint32_t cp = n == 1 ? c : (c & (0xFFu >> (n + 1)));
        for (int k = 1; k < n && i + k < s.size(); k++) cp = (cp << 6) | ((unsigned char)s[i + k] & 0x3F);
        i += n;
        if (cp >= 0x10000) {
            cp -= 0x10000;
            out.push_back((char16_t)(0xD800 + (cp >> 10)));
            out.push_back((char16_t)(0xDC00 + (cp & 0x3FF)));
        } else {
            out.push_back((char16_t)cp);
        }
    }
    return out;
}

std::vector<uint8_t> utf16le(const std::u16string& s) {
    std::vector<uint8_t> b;
    for (char16_t c : s) { b.push_back(c & 0xFF); b.push_back((c >> 8) & 0xFF); }
    return b;
}

uint16_t rd16(const std::vector<uint8_t>& b, size_t o) { return (uint16_t)(b[o] | (b[o + 1] << 8)); }
uint32_t rd32(const std::vector<uint8_t>& b, size_t o) {
    return (uint32_t)b[o] | ((uint32_t)b[o + 1] << 8) | ((uint32_t)b[o + 2] << 16) | ((uint32_t)b[o + 3] << 24);
}
void wr16(std::vector<uint8_t>& b, size_t o, uint16_t v) { b[o] = v & 0xFF; b[o + 1] = v >> 8; }
void wr32(std::vector<uint8_t>& b, size_t o, uint32_t v) {
    for (int i = 0; i < 4; i++) b[o + i] = (v >> (8 * i)) & 0xFF;
}

// ───────────────────────── Nintendo DS (melonDS) ─────────────────────────

bool userBlockMatches(const std::vector<uint8_t>& buf, size_t base, const std::vector<uint8_t>& nick,
                      int month, int day, int color) {
    if (base + 0x74 > buf.size()) return false;
    if (buf[base] != 5 || buf[base + 1] != 0) return false;
    if (buf[base + 3] != (uint8_t)month || buf[base + 4] != (uint8_t)day) return false;
    if (color >= 0 && (buf[base + 2] & 0x0F) != color) return false;
    size_t copyLen = std::min<size_t>(20, nick.size());
    for (size_t i = 0; i < 20; i++) {
        uint8_t want = i < copyLen ? nick[i] : 0;
        if (buf[base + 6 + i] != want) return false;
    }
    if (rd16(buf, base + 0x1A) != copyLen / 2) return false;
    return crc16Ds(buf.data() + base, 0x70) == rd16(buf, base + 0x72);
}

void patchDsUserBlock(std::vector<uint8_t>& buf, size_t base, const std::vector<uint8_t>& nick,
                      int month, int day, int color, bool defaultEnglish) {
    buf[base] = 5;
    buf[base + 1] = 0;
    if (color >= 0) buf[base + 2] = (uint8_t)color;
    buf[base + 3] = (uint8_t)month;
    buf[base + 4] = (uint8_t)day;

    std::fill(buf.begin() + base + 6, buf.begin() + base + 26, 0);
    size_t copyLen = std::min<size_t>(20, nick.size());
    std::memcpy(&buf[base + 6], nick.data(), copyLen);
    wr16(buf, base + 0x1A, (uint16_t)(copyLen / 2));

    if (defaultEnglish && (buf[base + 0x64] & 0x07) == 0)
        buf[base + 0x64] = (uint8_t)((buf[base + 0x64] & ~0x07) | 1);

    wr16(buf, base + 0x70, (uint16_t)(rd16(buf, base + 0x70) + 1)); // update counter
    wr16(buf, base + 0x72, crc16Ds(buf.data() + base, 0x70));
}

void writeNdsProfile(const fs::path& systemDir, const fs::path& savesDir, const std::vector<uint8_t>& nick,
                     int month, int day, int color) {
    for (const fs::path& target : { systemDir / "wfcsettings.bin", savesDir / "wfcsettings.bin" }) {
        std::error_code ec;
        bool exists = fs::exists(target, ec);
        std::vector<uint8_t> buf;
        if (exists) { if (!readAll(target, buf)) continue; }
        if (buf.size() < 256) buf.resize(256, 0);
        if (exists && userBlockMatches(buf, 0, nick, month, day, color)) continue; // already correct
        patchDsUserBlock(buf, 0, nick, month, day, color, !exists);
        writeAtomically(target, buf);
    }

    fs::path fwPath = systemDir / "firmware.bin";
    std::error_code ec;
    if (fs::exists(fwPath, ec) && fs::file_size(fwPath, ec) >= 0x40000) {
        std::vector<uint8_t> fw;
        if (!readAll(fwPath, fw) || fw.size() < 0x22) return;
        size_t off = (size_t)rd16(fw, 0x20) * 8;
        if (off > 0 && off + 0x200 <= fw.size() &&
            !(userBlockMatches(fw, off, nick, month, day, color) &&
              userBlockMatches(fw, off + 0x100, nick, month, day, color))) {
            patchDsUserBlock(fw, off, nick, month, day, color, false);
            patchDsUserBlock(fw, off + 0x100, nick, month, day, color, false);
            // The user's own firmware dump is patched in place: keep the untouched original once.
            fs::path orig = fwPath; orig += ".orig";
            if (!fs::exists(orig, ec)) copyFile(fwPath, orig);
            writeAtomically(fwPath, fw);
        }
    }
}

// ─────────────────────── Nintendo 3DS (Azahar / Citra) ───────────────────────

constexpr uint32_t BLOCK_USERNAME = 0x000A0000;
constexpr uint32_t BLOCK_BIRTHDAY = 0x000A0001;
constexpr size_t ENTRY_TABLE = 0x04;

std::vector<uint8_t> encode3dsUsername(const std::vector<uint8_t>& nick) {
    std::vector<uint8_t> out(0x1C, 0);
    std::memcpy(out.data(), nick.data(), std::min<size_t>(20, nick.size()));
    return out;
}

void upsert3dsBlock(std::vector<uint8_t>& buf, uint32_t blockId, const std::vector<uint8_t>& payload,
                    uint16_t flags) {
    if (buf.size() < ENTRY_TABLE) return;
    int totalEntries = rd16(buf, 0);
    int dataOffset = rd16(buf, 2);

    for (int i = 0; i < totalEntries; i++) {
        size_t pos = ENTRY_TABLE + (size_t)i * 12;
        if (pos + 12 > buf.size()) break;
        if (rd32(buf, pos) != blockId) continue;
        size_t size = rd16(buf, pos + 8);
        uint32_t offsetOrInline = rd32(buf, pos + 4);
        if (size <= 4) {
            for (int b = 0; b < 4; b++) buf[pos + 4 + b] = (size_t)b < payload.size() ? payload[b] : 0;
        } else if ((uint64_t)offsetOrInline + size <= buf.size()) {
            std::fill(buf.begin() + offsetOrInline, buf.begin() + offsetOrInline + size, 0);
            std::memcpy(&buf[offsetOrInline], payload.data(), std::min(size, payload.size()));
        }
        return;
    }

    size_t newEntryPos = ENTRY_TABLE + (size_t)totalEntries * 12;
    int needed = payload.size() <= 4 ? 0 : (int)payload.size();
    int newDataOffset = dataOffset - needed;
    if (newDataOffset < 0 || newEntryPos + 12 > (size_t)newDataOffset ||
        newEntryPos + 12 > buf.size() || (size_t)dataOffset > buf.size()) return; // config buffer full

    wr32(buf, newEntryPos, blockId);
    if (payload.size() <= 4) {
        for (int b = 0; b < 4; b++) buf[newEntryPos + 4 + b] = (size_t)b < payload.size() ? payload[b] : 0;
    } else {
        std::memcpy(&buf[newDataOffset], payload.data(), payload.size());
        wr32(buf, newEntryPos + 4, (uint32_t)newDataOffset);
    }
    wr16(buf, newEntryPos + 8, (uint16_t)payload.size());
    wr16(buf, newEntryPos + 10, flags);
    wr16(buf, 0, (uint16_t)(totalEntries + 1));
    wr16(buf, 2, (uint16_t)newDataOffset);
}

void write3dsProfile(const fs::path& savesDir, const std::vector<uint8_t>& nick, int month, int day) {
    for (const char* folder : { "Azahar", "Citra" }) {
        fs::path cfgFile = savesDir / folder / "nand/data/00000000000000000000000000000000/sysdata/00010017/00000000/config";
        std::error_code ec;
        // Never invent the file: the core builds a complete default config on first boot.
        if (!fs::exists(cfgFile, ec)) continue;
        std::vector<uint8_t> cfg;
        if (!readAll(cfgFile, cfg)) continue;
        const std::vector<uint8_t> original = cfg;
        upsert3dsBlock(cfg, BLOCK_USERNAME, encode3dsUsername(nick), 0x000E);
        upsert3dsBlock(cfg, BLOCK_BIRTHDAY, { (uint8_t)month, (uint8_t)day }, 0x000E);
        if (cfg != original) writeAtomically(cfgFile, cfg);
    }
}

} // namespace

uint16_t crc16Ds(const uint8_t* data, size_t len) {
    uint32_t crc = 0xFFFF;
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++) crc = (crc & 1) ? (crc >> 1) ^ 0xA001 : crc >> 1;
    }
    return (uint16_t)(crc & 0xFFFF);
}

std::u16string sanitizeNickname(const std::string& raw) {
    size_t a = 0, b = raw.size();
    while (a < b && (unsigned char)raw[a] <= ' ') a++;
    while (b > a && (unsigned char)raw[b - 1] <= ' ') b--;
    std::u16string u = utf8ToUtf16(raw.substr(a, b - a));
    if (u.empty()) return u"tonEMU";
    if (u.size() <= 10) return u;
    size_t end = 10;
    if (u[end - 1] >= 0xD800 && u[end - 1] <= 0xDBFF) end--; // keep emoji whole
    return u.substr(0, end);
}

void apply(const std::string& coreName, const fs::path& systemDir, const fs::path& savesDir,
           const std::string& rawNickname, int rawMonth, int rawDay, int favoriteColor) {
    if (coreName.empty()) return;
    int color = favoriteColor < 0 ? -1 : std::min(15, favoriteColor);
    std::vector<uint8_t> nick = utf16le(sanitizeNickname(rawNickname));
    int month = std::max(1, std::min(12, rawMonth));
    static const int dim[12] = { 31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    int day = std::max(1, std::min(dim[month - 1], rawDay));

    if (core_options::isMelonDs(coreName)) writeNdsProfile(systemDir, savesDir, nick, month, day, color);
    else if (core_options::is3ds(coreName)) write3dsProfile(savesDir, nick, month, day);
}

} // namespace system_profile
} // namespace tonemu