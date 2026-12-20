#!/usr/bin/env python3
"""CI gate: verify 16 KB ELF PT_LOAD alignment and uncompressed APK ZIP alignment."""
import struct, sys, zipfile
from pathlib import Path

PAGE_16K, PT_LOAD = 16384, 1
TARGET_ABIS = ("arm64-v8a", "x86_64")

def check_elf64_bytes(data: bytes, label: str) -> list[str]:
    if len(data) < 64 or data[:4] != b"\x7fELF":
        return [f"{label}: not a valid ELF file"]
    if data[4] != 2:
        return []
    endian = "<" if data[5] == 1 else ">"
    e_phoff, = struct.unpack_from(endian + "Q", data, 32)
    e_phentsize, e_phnum = struct.unpack_from(endian + "HH", data, 54)
    errs = []
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        if off + 56 > len(data):
            errs.append(f"{label}: truncated program header {i}")
            break
        p_type = struct.unpack_from(endian + "I", data, off)[0]
        p_align = struct.unpack_from(endian + "Q", data, off + 48)[0]
        if p_type == PT_LOAD and p_align < PAGE_16K:
            errs.append(f"{label}: PT_LOAD[{i}] p_align=0x{p_align:x} (< 0x4000 / 16 KB)")
    return errs

def zip_entry_data_offset(apk_bytes: bytes, info: zipfile.ZipInfo) -> int:
    hdr = info.header_offset
    if apk_bytes[hdr:hdr + 4] != b"PK\x03\x04":
        raise ValueError(f"Bad local file header at {hdr}")
    name_len, extra_len = struct.unpack_from("<HH", apk_bytes, hdr + 26)
    return hdr + 30 + name_len + extra_len

def audit_apk(apk_path: Path) -> list[str]:
    errs, apk_bytes = [], apk_path.read_bytes()
    with zipfile.ZipFile(apk_path, "r") as zf:
        for info in zf.infolist():
            parts = info.filename.split("/")
            if len(parts) < 3 or parts[0] != "lib" or not info.filename.endswith(".so"):
                continue
            if parts[1] not in TARGET_ABIS:
                continue
            if info.compress_type == zipfile.ZIP_STORED:
                off = zip_entry_data_offset(apk_bytes, info)
                if off % PAGE_16K != 0:
                    errs.append(f"{apk_path.name}:{info.filename}: ZIP offset 0x{off:x} not 16 KB aligned (run zipalign -P 16 -f 4)")
            errs.extend(check_elf64_bytes(zf.read(info.filename), f"{apk_path.name}:{info.filename}"))
    return errs

def main(argv: list[str]) -> int:
    if not argv:
        print("Usage: check_16kb_elf.py <app.apk | libfoo.so> [...]", file=sys.stderr)
        return 2
    errs = [e for a in argv for e in (audit_apk(Path(a)) if a.endswith(".apk") else check_elf64_bytes(Path(a).read_bytes(), a))]
    if errs:
        print("\n".join(f"FAIL: {e}" for e in errs), file=sys.stderr)
        return 1
    print(f"OK: {len(argv)} target(s) passed 16 KB ELF & ZIP alignment checks.")
    return 0

if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
