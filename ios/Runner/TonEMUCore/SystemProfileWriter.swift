//
//  SystemProfileWriter.swift
//  Runner
//
//  Created by Kyle on 12/2/26.
//


import Foundation

/// Writes the player's nickname and birthday into the system files that melonDS (NDS) and Azahar / Citra
/// (3DS) read. Port of SystemProfileWriter.java: same layout, same checks, same "never invent the 3DS
/// config" rule, so the profile looks identical on every platform.
enum SystemProfileWriter {

    static func apply(core: String, systemDir: String, savesDir: String,
                      nickname rawNickname: String?, month rawMonth: Int, day rawDay: Int,
                      favoriteColor: Int = -1) {
        let color = favoriteColor < 0 ? -1 : min(15, favoriteColor)
        let nickname = sanitizeNickname(rawNickname)
        let month = max(1, min(12, rawMonth))
        let daysInMonth = [31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31]   // no Feb 31 / Apr 31
        let day = max(1, min(daysInMonth[month - 1], rawDay))

        if CoreOptionsIOS.isMelonDs(core) {
            writeNdsProfile(systemDir: systemDir, savesDir: savesDir, nickname: nickname, month: month, day: day, color: color)
        } else if CoreOptionsIOS.is3ds(core) {
            write3dsProfile(savesDir: savesDir, nickname: nickname, month: month, day: day)
        }
    }

    private static func sanitizeNickname(_ raw: String?) -> String {
        guard let raw = raw else { return "tonEMU" }
        let trimmed = raw.trimmingCharacters(in: .whitespacesAndNewlines)
        if trimmed.isEmpty { return "tonEMU" }
        var units = Array(trimmed.utf16)
        if units.count <= 10 { return trimmed }
        var end = 10
        if UTF16.isLeadSurrogate(units[end - 1]) { end -= 1 }       // keep emoji whole
        units = Array(units[0..<end])
        return String(decoding: units, as: UTF16.self)
    }

    private static func utf16le(_ s: String) -> [UInt8] {
        var out: [UInt8] = []
        for u in s.utf16 { out.append(UInt8(u & 0xFF)); out.append(UInt8(u >> 8)) }
        return out
    }

    private static func readAll(_ path: String) -> [UInt8]? {
        guard let d = FileManager.default.contents(atPath: path) else { return nil }
        return [UInt8](d)
    }

    /// Temp file + rename, so a killed app never leaves a half-written profile.
    private static func writeAtomically(_ path: String, _ bytes: [UInt8]) {
        let url = URL(fileURLWithPath: path)
        try? FileManager.default.createDirectory(at: url.deletingLastPathComponent(), withIntermediateDirectories: true)
        try? Data(bytes).write(to: url, options: .atomic)
    }

    // MARK: - Nintendo DS (melonDS)

    private static func writeNdsProfile(systemDir: String, savesDir: String,
                                        nickname: String, month: Int, day: Int, color: Int) {
        let fm = FileManager.default
        for target in [systemDir + "/wfcsettings.bin", savesDir + "/wfcsettings.bin"] {
            let existed = fm.fileExists(atPath: target)
            var buf = (existed ? readAll(target) : nil) ?? [UInt8](repeating: 0, count: 256)
            if buf.count < 256 { buf += [UInt8](repeating: 0, count: 256 - buf.count) }
            // Already correct: do not bump the update counter or rewrite the file on every launch.
            if existed && userBlockMatches(buf, 0, nickname, month, day, color) { continue }
            patchDsUserBlock(&buf, 0, nickname, month, day, color, defaultEnglish: !existed)
            writeAtomically(target, buf)
        }

        // A real firmware dump keeps two user slots; patch both.
        let fwPath = systemDir + "/firmware.bin"
        if let size = (try? fm.attributesOfItem(atPath: fwPath)[.size]) as? Int, size >= 0x40000,
           var fw = readAll(fwPath) {
            let off = (Int(fw[0x20]) | (Int(fw[0x21]) << 8)) * 8
            if off > 0 && off + 0x200 <= fw.count
                && !(userBlockMatches(fw, off, nickname, month, day, color)
                     && userBlockMatches(fw, off + 0x100, nickname, month, day, color)) {
                patchDsUserBlock(&fw, off, nickname, month, day, color, defaultEnglish: false)
                patchDsUserBlock(&fw, off + 0x100, nickname, month, day, color, defaultEnglish: false)
                writeAtomically(fwPath, fw)
            }
        }
    }

    private static func userBlockMatches(_ b: [UInt8], _ base: Int, _ nickname: String,
                                         _ month: Int, _ day: Int, _ color: Int) -> Bool {
        if base < 0 || base + 0x74 > b.count { return false }
        if b[base] != 5 || b[base + 1] != 0 { return false }
        if Int(b[base + 0x03]) != month || Int(b[base + 0x04]) != day { return false }
        if color >= 0 && Int(b[base + 0x02] & 0x0F) != color { return false }

        let utf = utf16le(nickname)
        let copyLen = min(20, utf.count)
        for i in 0..<20 {
            let want: UInt8 = i < copyLen ? utf[i] : 0
            if b[base + 0x06 + i] != want { return false }
        }
        let charCount = Int(b[base + 0x1A]) | (Int(b[base + 0x1B]) << 8)
        if charCount != copyLen / 2 { return false }

        let crc = crc16Ds(b, base, 0x70)
        let stored = Int(b[base + 0x72]) | (Int(b[base + 0x73]) << 8)
        return crc == stored
    }

    private static func patchDsUserBlock(_ b: inout [UInt8], _ base: Int, _ nickname: String,
                                         _ month: Int, _ day: Int, _ color: Int, defaultEnglish: Bool) {
        b[base] = 5; b[base + 1] = 0                                  // settings version 5
        if color >= 0 { b[base + 0x02] = UInt8(color) }               // favourite colour
        b[base + 0x03] = UInt8(month); b[base + 0x04] = UInt8(day)    // birthday

        for i in 0..<20 { b[base + 0x06 + i] = 0 }                    // nickname, UTF-16LE, 10 chars max
        let utf = utf16le(nickname)
        let copyLen = min(20, utf.count)
        for i in 0..<copyLen { b[base + 0x06 + i] = utf[i] }
        let charCount = copyLen / 2
        b[base + 0x1A] = UInt8(charCount & 0xFF); b[base + 0x1B] = UInt8((charCount >> 8) & 0xFF)

        if defaultEnglish && (b[base + 0x64] & 0x07) == 0 {           // English if the language is unset
            b[base + 0x64] = (b[base + 0x64] & ~0x07) | 1
        }

        var count = Int(b[base + 0x70]) | (Int(b[base + 0x71]) << 8)  // update counter + CRC16
        count = (count + 1) & 0xFFFF
        b[base + 0x70] = UInt8(count & 0xFF); b[base + 0x71] = UInt8((count >> 8) & 0xFF)
        let crc = crc16Ds(b, base, 0x70)
        b[base + 0x72] = UInt8(crc & 0xFF); b[base + 0x73] = UInt8((crc >> 8) & 0xFF)
    }

    private static func crc16Ds(_ d: [UInt8], _ offset: Int, _ length: Int) -> Int {
        var crc = 0xFFFF
        for i in 0..<length {
            crc ^= Int(d[offset + i])
            for _ in 0..<8 { crc = (crc & 1) != 0 ? (crc >> 1) ^ 0xA001 : crc >> 1 }
        }
        return crc & 0xFFFF
    }

    // MARK: - Nintendo 3DS (Azahar / Citra)

    private static let blockUsername: UInt32 = 0x000A0000
    private static let blockBirthday: UInt32 = 0x000A0001
    private static let entryTable = 0x04          // block entries follow the 4-byte config header

    private static func write3dsProfile(savesDir: String, nickname: String, month: Int, day: Int) {
        for folder in ["Azahar", "Citra"] {
            let path = savesDir + "/\(folder)/nand/data/00000000000000000000000000000000/sysdata/00010017/00000000/config"
            // Never invent the file: when it is missing the core builds a complete default config on
            // first boot, and a hand-made one would stop it. The profile applies from the next launch.
            guard FileManager.default.fileExists(atPath: path), let original = readAll(path) else { continue }
            var cfg = original
            upsert3dsBlock(&cfg, blockUsername, encode3dsUsername(nickname), flags: 0x000E)
            upsert3dsBlock(&cfg, blockBirthday, [UInt8(month), UInt8(day)], flags: 0x000E)
            if cfg != original { writeAtomically(path, cfg) }
        }
    }

    private static func encode3dsUsername(_ nickname: String) -> [UInt8] {
        var out = [UInt8](repeating: 0, count: 0x1C)          // 20 bytes UTF-16LE + terminator + flags
        let utf = utf16le(nickname)
        for i in 0..<min(20, utf.count) { out[i] = utf[i] }
        return out
    }

    private static func u16(_ b: [UInt8], _ o: Int) -> Int { Int(b[o]) | (Int(b[o + 1]) << 8) }
    private static func u32(_ b: [UInt8], _ o: Int) -> UInt32 {
        UInt32(b[o]) | (UInt32(b[o + 1]) << 8) | (UInt32(b[o + 2]) << 16) | (UInt32(b[o + 3]) << 24)
    }
    private static func put16(_ b: inout [UInt8], _ o: Int, _ v: Int) { b[o] = UInt8(v & 0xFF); b[o + 1] = UInt8((v >> 8) & 0xFF) }
    private static func put32(_ b: inout [UInt8], _ o: Int, _ v: UInt32) {
        for i in 0..<4 { b[o + i] = UInt8((v >> (8 * UInt32(i))) & 0xFF) }
    }

    /// Finds a block by id in the config table and updates its payload, or appends a new entry.
    private static func upsert3dsBlock(_ buf: inout [UInt8], _ blockId: UInt32, _ payload: [UInt8], flags: Int) {
        if buf.count < entryTable + 4 { return }
        let totalEntries = u16(buf, 0)
        let dataOffset = u16(buf, 2)

        for i in 0..<totalEntries {
            let pos = entryTable + i * 12
            if pos + 12 > buf.count { break }
            if u32(buf, pos) != blockId { continue }
            let size = u16(buf, pos + 8)
            let offsetOrInline = Int(u32(buf, pos + 4))
            if size <= 4 {                                    // inline payload in header bytes +4..+7
                for b in 0..<4 { buf[pos + 4 + b] = b < payload.count ? payload[b] : 0 }
            } else if offsetOrInline >= 0 && offsetOrInline + size <= buf.count {
                for b in 0..<size { buf[offsetOrInline + b] = 0 }
                for b in 0..<min(size, payload.count) { buf[offsetOrInline + b] = payload[b] }
            }
            return
        }

        let newEntryPos = entryTable + totalEntries * 12
        let needed = payload.count <= 4 ? 0 : payload.count
        let newDataOffset = dataOffset - needed
        // Full, or a header that points outside the file (corrupt / unexpected config): leave it alone.
        // dataOffset is where the new data ends, so it must lie inside the buffer or the writes below would trap.
        if newDataOffset < 0 || newEntryPos + 12 > newDataOffset || dataOffset > buf.count { return }

        put32(&buf, newEntryPos, blockId)
        if payload.count <= 4 {
            for b in 0..<4 { buf[newEntryPos + 4 + b] = b < payload.count ? payload[b] : 0 }
        } else {
            for b in 0..<payload.count { buf[newDataOffset + b] = payload[b] }
            put32(&buf, newEntryPos + 4, UInt32(newDataOffset))
        }
        put16(&buf, newEntryPos + 8, payload.count)
        put16(&buf, newEntryPos + 10, flags)
        put16(&buf, 0, totalEntries + 1)
        put16(&buf, 2, newDataOffset)
    }
}
