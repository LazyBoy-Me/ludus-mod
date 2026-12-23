#!/usr/bin/env python3
"""String-pool-only patch for binary AndroidManifest.xml inside an APK.

apktool's manifest round-trip can add a leading space to numeric-looking
strings (e.g. the Google Play Games APP_ID meta-data). This rewrites just that
string inside the compiled AXML string pool, keeping the pool 4-byte aligned
and leaving every chunk offset, attribute and resource id untouched.

usage: patch_manifest.py app.apk "old string" "new string"
"""
import os
import shutil
import struct
import sys
import zipfile


def patch_axml_string(data: bytes, old: str, new: str) -> bytes:
    if data[:2] != b"\x03\x00":
        raise SystemExit("AndroidManifest.xml is not binary XML")
    sp = 8
    typ, hs, sz = struct.unpack_from("<HHI", data, sp)
    if typ != 1:
        raise SystemExit("string pool not found at offset 8")
    sc, styc, flags, str_start, sty_start = struct.unpack_from("<5I", data, sp + 8)
    if flags & 0x100:
        raise SystemExit("UTF-8 string pool is not supported")
    if sty_start:
        raise SystemExit("styled string pool is not supported")
    offs = [struct.unpack_from("<I", data, sp + hs + i * 4)[0] for i in range(sc)]
    base = sp + str_start
    strings = []
    for o in offs:
        p = base + o
        ln = struct.unpack_from("<H", data, p)[0]
        p += 2
        if ln & 0x8000:
            ln = ((ln & 0x7FFF) << 16) | struct.unpack_from("<H", data, p)[0]
            p += 2
        strings.append(data[p:p + ln * 2].decode("utf-16le"))

    hits = [i for i, s in enumerate(strings) if s == old]
    if not hits:
        print(f"manifest string {old!r} not found (nothing to patch)")
        return data
    for i in hits:
        strings[i] = new

    blob = bytearray()
    new_offs = []
    for s in strings:
        new_offs.append(len(blob))
        n = len(s)
        if n > 0x7FFF:
            blob += struct.pack("<HH", 0x8000 | (n >> 16), n & 0xFFFF)
        else:
            blob += struct.pack("<H", n)
        blob += s.encode("utf-16le") + b"\x00\x00"
    while len(blob) % 4:
        blob.append(0)

    new_str_start = hs + 4 * sc
    new_sz = new_str_start + len(blob)
    if new_sz != sz:
        raise SystemExit(f"unexpected string pool size change: {sz} -> {new_sz}")
    pool = struct.pack("<HHI5I", 1, hs, new_sz, sc, 0, flags, new_str_start, 0)
    pool += struct.pack("<%dI" % sc, *new_offs) + bytes(blob)
    out = data[:sp] + pool + data[sp + sz:]
    if len(out) != len(data):
        raise SystemExit("manifest length changed unexpectedly")
    print(f"patched manifest string {old!r} -> {new!r} ({len(hits)} entr{'y' if len(hits) == 1 else 'ies'})")
    return out


def main() -> None:
    if len(sys.argv) != 4:
        raise SystemExit(__doc__)
    apk, old, new = sys.argv[1:]
    tmp = apk + ".tmp"
    with zipfile.ZipFile(apk) as zin, zipfile.ZipFile(tmp, "w") as zout:
        for item in zin.infolist():
            zi = zipfile.ZipInfo(item.filename, item.date_time)
            zi.compress_type = item.compress_type
            zi.external_attr = item.external_attr
            zi.internal_attr = item.internal_attr
            zi.create_system = item.create_system
            if item.filename == "AndroidManifest.xml":
                zout.writestr(zi, patch_axml_string(zin.read(item.filename), old, new))
            else:
                with zin.open(item) as fi, zout.open(zi, "w") as fo:
                    shutil.copyfileobj(fi, fo, 1024 * 1024)
    os.replace(tmp, apk)


if __name__ == "__main__":
    main()
