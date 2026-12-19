#!/usr/bin/env python3
"""Compile vk_sbs3d.vert and vk_sbs3d.frag into embedded Vulkan 1.3 SPIR-V C header."""
import argparse
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent


def find_glslc(ndk_dir: str | None) -> str:
    candidates = []
    if ndk_dir:
        for host in ("linux-x86_64", "darwin-x86_64", "darwin-arm64", "windows-x86_64"):
            candidates.append(Path(ndk_dir) / "shader-tools" / host / "glslc")
            candidates.append(Path(ndk_dir) / "shader-tools" / host / "glslc.exe")
    env_ndk = os.environ.get("ANDROID_NDK_HOME") or os.environ.get("NDK")
    if env_ndk:
        for host in ("linux-x86_64", "darwin-x86_64", "darwin-arm64"):
            candidates.append(Path(env_ndk) / "shader-tools" / host / "glslc")
    for p in candidates:
        if p.is_file() and os.access(p, os.X_OK):
            return str(p)
    found = shutil.which("glslc")
    if found:
        return found
    raise FileNotFoundError("Could not locate glslc in ANDROID_NDK_HOME or PATH")


def compile_stage(glslc: str, src: Path, tmpdir: Path) -> list[int]:
    out = tmpdir / (src.name + ".spv")
    cmd = [glslc, "--target-env=vulkan1.3", "-O", str(src), "-o", str(out)]
    subprocess.run(cmd, check=True)
    data = out.read_bytes()
    if len(data) % 4 != 0:
        raise ValueError(f"Invalid SPIR-V byte length {len(data)} for {src}")
    return list(struct.unpack(f"<{len(data)//4}I", data))


def fmt_array(name: str, words: list[int]) -> str:
    lines = [f"static const uint32_t {name}[] = {{"]
    for i in range(0, len(words), 8):
        chunk = ", ".join(f"0x{w:08x}" for w in words[i:i + 8])
        lines.append(f"    {chunk},")
    lines.append("};")
    return "\n".join(lines)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--ndk", default=None)
    ap.add_argument("-o", "--output", default=str(ROOT / "vk_sbs3d_spv.h"))
    args = ap.parse_args()

    glslc = find_glslc(args.ndk)
    with tempfile.TemporaryDirectory() as td:
        tmp = Path(td)
        vert_words = compile_stage(glslc, ROOT / "vk_sbs3d.vert", tmp)
        frag_words = compile_stage(glslc, ROOT / "vk_sbs3d.frag", tmp)

    header = (
        "/* Auto-generated from vk_sbs3d.vert and vk_sbs3d.frag by gen_sbs3d_spv.py */\n"
        "#pragma once\n"
        "#include <stdint.h>\n\n"
        + fmt_array("vk_sbs3d_vert_spv", vert_words)
        + "\n\n"
        + fmt_array("vk_sbs3d_frag_spv", frag_words)
        + "\n"
    )
    Path(args.output).write_text(header)
    print(f"Generated {args.output} ({len(vert_words)} vert words, {len(frag_words)} frag words)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
