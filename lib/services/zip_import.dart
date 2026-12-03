// lib/services/zip_import.dart
//
// Desktop (Windows / macOS) replacement for the Android-only native calls `importBiosZip` and
// `extractPpssppZip`. Pure Dart: dart:io already ships a raw-deflate decoder, so no package and
// no native zip library are needed. Supports stored + deflated entries (what every BIOS / PPSSPP
// zip uses); encrypted entries and Zip64 archives are reported as errors instead of guessed at.
import 'dart:convert';
import 'dart:io';
import 'dart:typed_data';

class _Entry {
  _Entry(
    this.name,
    this.flags,
    this.method,
    this.compSize,
    this.size,
    this.offset,
  );
  final String name; // normalised: forward slashes, no leading slash
  final int flags, method, compSize, size, offset;
  bool get isDir => name.endsWith('/');
  bool get encrypted => flags & 0x1 != 0;
}

class _ZipFile {
  _ZipFile._(this._raf, this.entries);
  final RandomAccessFile _raf;
  final List<_Entry> entries;

  static const _maxEntryBytes = 512 * 1024 * 1024;

  static Future<_ZipFile> open(String path) async {
    final raf = await File(path).open();
    try {
      final len = await raf.length();
      if (len < 22) throw const FormatException('not a zip file');
      // The end-of-central-directory record sits in the last 22 + 65535 bytes.
      final tailLen = len < 65557 ? len : 65557;
      await raf.setPosition(len - tailLen);
      final tail = await raf.read(tailLen);
      var eocd = -1;
      for (var i = tail.length - 22; i >= 0; i--) {
        if (tail[i] == 0x50 &&
            tail[i + 1] == 0x4b &&
            tail[i + 2] == 5 &&
            tail[i + 3] == 6) {
          eocd = i;
          break;
        }
      }
      if (eocd < 0) throw const FormatException('not a zip file');
      final t = ByteData.sublistView(tail);
      final count = t.getUint16(eocd + 10, Endian.little);
      final cdSize = t.getUint32(eocd + 12, Endian.little);
      final cdOffset = t.getUint32(eocd + 16, Endian.little);
      if (count == 0xFFFF || cdSize == 0xFFFFFFFF || cdOffset == 0xFFFFFFFF) {
        throw const FormatException('Zip64 archives are not supported');
      }
      await raf.setPosition(cdOffset);
      final cd = await raf.read(cdSize);
      final b = ByteData.sublistView(cd);

      final entries = <_Entry>[];
      var p = 0;
      for (var i = 0; i < count; i++) {
        if (p + 46 > cd.length || b.getUint32(p, Endian.little) != 0x02014b50) {
          throw const FormatException('damaged zip directory');
        }
        final flags = b.getUint16(p + 8, Endian.little);
        final method = b.getUint16(p + 10, Endian.little);
        final comp = b.getUint32(p + 20, Endian.little);
        final size = b.getUint32(p + 24, Endian.little);
        final nameLen = b.getUint16(p + 28, Endian.little);
        final extraLen = b.getUint16(p + 30, Endian.little);
        final commentLen = b.getUint16(p + 32, Endian.little);
        final offset = b.getUint32(p + 42, Endian.little);
        if (p + 46 + nameLen > cd.length)
          throw const FormatException('damaged zip directory');
        final name = utf8
            .decode(cd.sublist(p + 46, p + 46 + nameLen), allowMalformed: true)
            .replaceAll('\\', '/')
            .replaceFirst(RegExp(r'^/+'), '');
        entries.add(_Entry(name, flags, method, comp, size, offset));
        p += 46 + nameLen + extraLen + commentLen;
      }
      return _ZipFile._(raf, entries);
    } catch (_) {
      await raf.close();
      rethrow;
    }
  }

  Future<void> close() => _raf.close();

  /// Uncompressed bytes of [e].
  Future<Uint8List> read(_Entry e) async {
    if (e.encrypted) throw FormatException('${e.name}: password-protected zip');
    if (e.compSize == 0xFFFFFFFF || e.size == 0xFFFFFFFF) {
      throw FormatException('${e.name}: Zip64 entry is not supported');
    }
    if (e.size > _maxEntryBytes)
      throw FormatException('${e.name}: file is too large');
    await _raf.setPosition(e.offset);
    final h = await _raf.read(30);
    if (h.length < 30) throw FormatException('${e.name}: damaged zip entry');
    final hd = ByteData.sublistView(h);
    if (hd.getUint32(0, Endian.little) != 0x04034b50) {
      throw FormatException('${e.name}: damaged zip entry');
    }
    final skip =
        hd.getUint16(26, Endian.little) + hd.getUint16(28, Endian.little);
    await _raf.setPosition(e.offset + 30 + skip);
    final raw = await _raf.read(e.compSize);
    if (raw.length != e.compSize)
      throw FormatException('${e.name}: zip is truncated');
    final Uint8List out;
    if (e.method == 0) {
      out = raw;
    } else if (e.method == 8) {
      out = Uint8List.fromList(ZLibCodec(raw: true).decode(raw));
    } else {
      throw FormatException(
        '${e.name}: unsupported compression method ${e.method}',
      );
    }
    if (out.length != e.size) throw FormatException('${e.name}: damaged data');
    return out;
  }
}

class ZipImport {
  /// Same contract as the Android `importBiosZip`: every entry whose file name (any folder, any
  /// case) is a key of [lookup] is written to `<systemDir>/<lookup[name]>`. Returns the relative
  /// destinations that were written.
  static Future<List<String>> importBios(
    String zipPath,
    String systemDir,
    Map<String, String> lookup,
  ) async {
    final zip = await _ZipFile.open(zipPath);
    final written = <String>[];
    try {
      for (final e in zip.entries) {
        if (e.isDir || _isJunk(e.name)) continue;
        final rel = lookup[_base(e.name).toLowerCase()];
        if (rel == null || !_safeRel(rel)) continue;
        await _write('$systemDir/$rel', await zip.read(e));
        if (!written.contains(rel)) written.add(rel);
      }
    } finally {
      await zip.close();
    }
    return written;
  }

  /// Same contract as the Android `extractPpssppZip`: unpacks the whole zip into
  /// `<systemDir>/PPSSPP/` (the folder the core reads flash0 / fonts from). A zip that already
  /// starts with a `PPSSPP/` folder keeps its layout. Returns how many files were written.
  static Future<int> extractPpsspp(String zipPath, String systemDir) async {
    final zip = await _ZipFile.open(zipPath);
    var count = 0;
    try {
      for (final e in zip.entries) {
        if (e.isDir || _isJunk(e.name)) continue;
        var rel = e.name;
        if (!_safeRel(rel)) continue;
        final first = rel.split('/').first.toLowerCase();
        rel = rel.contains('/') && first == 'ppsspp'
            ? 'PPSSPP/${rel.substring(first.length + 1)}'
            : 'PPSSPP/$rel';
        await _write('$systemDir/$rel', await zip.read(e));
        count++;
      }
    } finally {
      await zip.close();
    }
    return count;
  }

  static String _base(String path) => path.split('/').last;

  /// macOS resource-fork leftovers.
  static bool _isJunk(String name) =>
      name.startsWith('__MACOSX/') || _base(name).startsWith('._');

  /// No parent-folder escapes, drive letters or empty segments (zip-slip).
  static bool _safeRel(String rel) {
    if (rel.isEmpty || rel.contains(':')) return false;
    for (final s in rel.split('/')) {
      if (s.isEmpty || s == '.' || s == '..') return false;
    }
    return true;
  }

  /// Writes through a ".part" side file so a failed import never leaves a half-written BIOS.
  static Future<void> _write(String dest, Uint8List data) async {
    final f = File(dest);
    await f.parent.create(recursive: true);
    final part = File('$dest.part');
    await part.writeAsBytes(data, flush: true);
    await part.rename(dest); // replaces an existing file on Windows and POSIX
  }
}
