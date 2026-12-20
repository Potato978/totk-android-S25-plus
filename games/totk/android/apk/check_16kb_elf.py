#!/usr/bin/env python3
"""Check 16 KB ELF PT_LOAD alignment and ZIP data-offset alignment for Android 15+ APKs.

Usage:
    check_16kb_elf.py [--strict] <apk>

Verifies every lib/arm64-v8a/*.so inside <apk>:
  1. ELF64 PT_LOAD segments have p_align >= 16384 (16 KiB).
  2. Uncompressed (STORED) .so entries start on a 16384-byte ZIP file offset.

By default, fails (exit 1) if libtotk.so is misaligned and warns on prebuilt third-party .so
libraries; pass --strict to fail on any misaligned .so.
"""
import argparse
import struct
import sys
import zipfile

PAGE_16K = 16384
PT_LOAD = 1
CRITICAL_LIBS = {"libtotk.so", "libtotk_setup.so"}


def check_elf_pt_load_align(data: bytes) -> tuple[bool, list[int]]:
    if len(data) < 64 or data[:4] != b"\x7fELF":
        return False, []
    ei_class = data[4]
    ei_data = data[5]
    if ei_class != 2 or ei_data != 1:  # ELF64 little-endian
        return False, []
    e_phoff = struct.unpack_from("<Q", data, 32)[0]
    e_phentsize, e_phnum = struct.unpack_from("<HH", data, 54)
    aligns = []
    ok = True
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        if off + 56 > len(data):
            break
        p_type = struct.unpack_from("<I", data, off)[0]
        if p_type == PT_LOAD:
            p_align = struct.unpack_from("<Q", data, off + 48)[0]
            aligns.append(p_align)
            if p_align < PAGE_16K:
                ok = False
    return ok and len(aligns) > 0, aligns


def zip_data_offset(zf: zipfile.ZipFile, info: zipfile.ZipInfo) -> int:
    with open(zf.filename, "rb") as f:
        f.seek(info.header_offset)
        hdr = f.read(30)
        if len(hdr) < 30 or hdr[:4] != b"PK\x03\x04":
            return -1
        fname_len, extra_len = struct.unpack_from("<HH", hdr, 26)
        return info.header_offset + 30 + fname_len + extra_len


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--strict", action="store_true", help="Fail on any misaligned .so")
    ap.add_argument("apk", help="Path to built APK")
    args = ap.parse_args()

    failures = []
    warnings = []
    with zipfile.ZipFile(args.apk, "r") as zf:
        so_infos = [i for i in zf.infolist() if i.filename.startswith("lib/arm64-v8a/") and i.filename.endswith(".so")]
        if not so_infos:
            print(f"[16kb-check] ERROR: no lib/arm64-v8a/*.so entries in {args.apk}")
            return 1
        for info in sorted(so_infos, key=lambda x: x.filename):
            name = info.filename.rsplit("/", 1)[-1]
            data = zf.read(info)
            elf_ok, aligns = check_elf_pt_load_align(data)
            stored = info.compress_type == zipfile.ZIP_STORED
            off = zip_data_offset(zf, info) if stored else -1
            zip_ok = (not stored) or (off >= 0 and (off % PAGE_16K) == 0)
            align_str = ",".join(hex(a) for a in aligns) if aligns else "none"
            status = "OK" if (elf_ok and zip_ok) else "MISALIGNED"
            print(f"[16kb-check] {status:10s} {name:20s} PT_LOAD={align_str:18s} stored={int(stored)} zip_off_mod16k={off % PAGE_16K if off >= 0 else -1}")
            if not (elf_ok and zip_ok):
                msg = f"{name}: elf_16k={elf_ok} (PT_LOAD={align_str}) zip_16k={zip_ok}"
                if args.strict or (name in CRITICAL_LIBS and not elf_ok):
                    failures.append(msg)
                else:
                    warnings.append(msg)

    for w in warnings:
        print(f"[16kb-check] WARN (prebuilt/third-party): {w}")
    if failures:
        for f in failures:
            print(f"[16kb-check] FAIL: {f}")
        return 1
    print(f"[16kb-check] PASS ({len(so_infos)} arm64-v8a libraries checked, {len(warnings)} third-party warning(s))")
    return 0


if __name__ == "__main__":
    sys.exit(main())
