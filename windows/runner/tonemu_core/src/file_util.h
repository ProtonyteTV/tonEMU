// Port of FileUtil.java (+ GameSession.writeAtomically). Pure C++17, no Android / Windows APIs
// except fsync, which is _commit on Windows. std::filesystem::rename replaces an existing target
// on both MSVC (MoveFileEx REPLACE_EXISTING) and POSIX, so replaceFile keeps the same semantics.
#pragma once
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

namespace tonemu {
namespace fs = std::filesystem;

inline bool endsWith(const std::string& s, const std::string& suffix) {
    return s.size() >= suffix.size() && s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

/** Half-written files of a running save / import: never shown, never copied. */
inline bool isTempName(const std::string& n) {
    return endsWith(n, ".tmp") || endsWith(n, ".part") || endsWith(n, ".cp");
}

/** Copies src to dst through a ".cp" side file, so a failed copy never leaves a half-written dst. */
inline bool copyFile(const fs::path& src, const fs::path& dst) {
    std::error_code ec;
    if (dst.has_parent_path()) fs::create_directories(dst.parent_path(), ec);
    fs::path part = dst; part += ".cp";
    fs::copy_file(src, part, fs::copy_options::overwrite_existing, ec);
    if (ec) { fs::remove(part, ec); return false; }
    fs::rename(part, dst, ec);
    if (ec) { std::error_code e2; fs::remove(part, e2); return false; }
    return true;
}

/** Moves tmp over dest, replacing it. Falls back to a copy if the rename is refused. */
inline bool replaceFile(const fs::path& tmp, const fs::path& dest) {
    std::error_code ec;
    fs::rename(tmp, dest, ec);
    if (!ec) return true;
    if (!copyFile(tmp, dest)) return false;
    fs::remove(tmp, ec);
    return true;
}

/** True if the volume holding dir (or its nearest existing parent) has at least `needed` bytes free. */
inline bool hasFreeSpace(const fs::path& dir, uint64_t needed) {
    std::error_code ec;
    fs::path d = dir;
    while (!d.empty() && !fs::exists(d, ec)) {
        fs::path p = d.parent_path();
        if (p == d) { d.clear(); break; }
        d = p;
    }
    if (d.empty()) return true; // cannot tell: do not block the user
    auto info = fs::space(d, ec);
    if (ec) return true;
    return info.available >= needed;
}

/** Deletes a file or a whole folder tree. Returns true if nothing is left. */
inline bool deleteTree(const fs::path& p) {
    std::error_code ec;
    if (!fs::exists(p, ec)) return true;
    fs::remove_all(p, ec);
    return !fs::exists(p, ec);
}

inline bool readAll(const fs::path& f, std::vector<uint8_t>& out) {
#ifdef _WIN32
    FILE* fp = _wfopen(f.c_str(), L"rb");   // wide path first: string() is the ANSI code page
#else
    FILE* fp = std::fopen(f.c_str(), "rb");
#endif
    if (!fp) return false;
    out.clear();
    bool ok = true;
    try {
        // Known size: one allocation and one read. Growing a vector 8 KB at a time made loading an
        // ISO / big ROM slow and briefly doubled its memory.
        std::error_code ec;
        const uintmax_t sz = fs::file_size(f, ec);
        if (!ec && sz > 0 && sz < ((uintmax_t)1 << 32)) {
            out.resize((size_t)sz);
            out.resize(std::fread(out.data(), 1, out.size(), fp));
        }
        uint8_t buf[8192];
        size_t n;
        while ((n = std::fread(buf, 1, sizeof buf, fp)) > 0) out.insert(out.end(), buf, buf + n); // unknown size / file grew
        ok = !std::ferror(fp);
    } catch (...) { ok = false; out.clear(); } // out of memory
    std::fclose(fp);
    return ok;
}

/**
 * Writes data to "<target>.tmp", fsyncs it, then renames it over target in one step. The old file
 * is never deleted first, so a failure at any point leaves the previous save intact.
 */
inline bool writeAtomically(const fs::path& target, const uint8_t* data, size_t len) {
    std::error_code ec;
    if (target.has_parent_path()) fs::create_directories(target.parent_path(), ec);
    fs::path tmp = target; tmp += ".tmp";
#ifdef _WIN32
    FILE* fp = _wfopen(tmp.c_str(), L"wb");
#else
    FILE* fp = std::fopen(tmp.c_str(), "wb");
#endif
    if (!fp) return false;
    bool ok = len == 0 || std::fwrite(data, 1, len, fp) == len;
    ok = ok && std::fflush(fp) == 0;
#ifdef _WIN32
    ok = ok && _commit(_fileno(fp)) == 0;
#else
    ok = ok && fsync(fileno(fp)) == 0;
#endif
    ok = (std::fclose(fp) == 0) && ok;
    if (!ok || !replaceFile(tmp, target)) { fs::remove(tmp, ec); return false; }
    return true;
}
inline bool writeAtomically(const fs::path& target, const std::vector<uint8_t>& d) {
    return writeAtomically(target, d.data(), d.size());
}

} // namespace tonemu