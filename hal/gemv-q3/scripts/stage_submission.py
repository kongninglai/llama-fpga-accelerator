#!/usr/bin/env python3
"""Stage a standalone llama repository and hashed course submission.json; never build or push."""
import argparse
import hashlib
import json
from pathlib import Path
import re
import shutil
import subprocess
import xml.etree.ElementTree as ET

REPO = Path(__file__).resolve().parents[3]
HAL = REPO / "hal/gemv-q3"
LLAMA = REPO / "hal/llama.cpp-master"
HLS = REPO / "hls/gemv-q3"
MODEL_URL = ("https://huggingface.co/mradermacher/LFM2.5-350M-i1-GGUF/resolve/"
             "3d5f8efdcd4bf36dd08689f3cfc9f47c40fdb78f/LFM2.5-350M.i1-Q3_K_S.gguf")
MODEL_SHA256 = "49e2e16e74ae6d69bbfda11badf9ed20c133d8b719351bb0a68afd3fdc6f4bb9"


def digest(path):
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


def copy_file(source, target):
    if source.is_symlink():
        raise ValueError("Source symlinks are not supported: " + str(source))
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(source, target)


def source_files(folder):
    # Include working-tree edits and new source files, but not ignored build outputs.
    paths = subprocess.check_output([
        "git", "ls-files", "-z", "--cached", "--others", "--exclude-standard", "--",
        str(folder.relative_to(REPO))], cwd=REPO).decode().split("\0")
    for name in sorted(set(filter(None, paths))):
        p = REPO / name
        rel = p.relative_to(folder)
        if any(part.startswith("build") or part in (".git", "__pycache__", "CMakeFiles")
               for part in rel.parts[:-1]):
            continue
        if p.name in (".DS_Store", "CMakeCache.txt") or p.suffix in (
                ".o", ".a", ".so", ".ko", ".pyc", ".gguf", ".bit", ".hwh", ".dtbo"):
            continue
        if p.is_file():
            yield p, rel


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("destination", type=Path, help="new directory; never overwrites an existing one")
    parser.add_argument("--hardware", type=Path, default=HLS / "impl-q6/200hls-at-250mhz-v31-retry")
    parser.add_argument("--module", type=Path, default=HAL / "q3_drv.ko")
    parser.add_argument("--dtbo", type=Path, default=HAL / "build/gemv-q3.dtbo")
    parser.add_argument("--model-url", default=MODEL_URL)
    parser.add_argument("--model-sha256", default=MODEL_SHA256)
    args = parser.parse_args()
    dest = args.destination.resolve()
    hardware = args.hardware.resolve()
    if dest.exists() or dest == REPO or REPO in dest.parents:
        parser.error("Use a new directory outside the development repository.")
    if not args.model_url.startswith("https://") or not re.fullmatch("[0-9a-f]{64}", args.model_sha256):
        parser.error("Expected HTTPS model URL and 64 lowercase hexadecimal SHA-256 digits.")
    artifacts = {
        "Ultra96_Design_wrapper.bit": hardware / "Ultra96_Design_wrapper.bit",
        "Ultra96_Design_wrapper.hwh": hardware / "Ultra96_Design_wrapper.hwh",
        "q3_drv.ko": args.module.resolve(),
        "gemv-q3.dtbo": args.dtbo.resolve(),
    }
    for p in artifacts.values():
        if not p.is_file() or not p.stat().st_size:
            parser.error("Missing or empty deployment artifact: " + str(p))
    module = args.module.read_bytes()
    if module[:6] != b"\x7fELF\x02\x01" or int.from_bytes(module[18:20], "little") != 183:
        parser.error("Kernel module must be little-endian ELF64 AArch64.")
    vermagic = re.search(rb"vermagic=([^\0]+)", module)
    if not vermagic or not vermagic[1].startswith(b"5.15.19-xilinx-v2022.1 "):
        parser.error("Module does not match the board's 5.15.19-xilinx-v2022.1 release.")
    if args.dtbo.read_bytes()[:4] != b"\xd0\x0d\xfe\xed":
        parser.error("Device-tree artifact is not a compiled FDT.")
    ET.parse(artifacts["Ultra96_Design_wrapper.hwh"])
    for name in ("q3_hal.c", "q3_hal.h", "q3_abi.h"):
        if (HAL / name).read_bytes() != (LLAMA / "ggml/src/ggml-cpu/gemv-q3-hal" / name).read_bytes():
            parser.error("Bundled llama HAL differs from driver-side HAL: " + name)

    dest.mkdir(parents=True)
    for p, rel in source_files(LLAMA):
        copy_file(p, dest / rel)
    # Source layout preserves HAL documentation links within accelerator/.
    for p, rel in source_files(HAL):
        copy_file(p, dest / "accelerator/hal/gemv-q3" / rel)
    for p in sorted((HLS / "src").rglob("*")):
        if p.is_file() and p.suffix in (".h", ".hpp", ".c", ".cpp"):
            copy_file(p, dest / "accelerator/hls/gemv-q3" / p.relative_to(HLS))
    for p in sorted(HLS.glob("*.tcl")):
        copy_file(p, dest / "accelerator/hls/gemv-q3" / p.name)
    for p in sorted(hardware.rglob("*")):
        if p.is_file() and p.suffix in (".rpt", ".txt", ".tcl", ".h"):
            copy_file(p, dest / "accelerator/hardware" / p.relative_to(hardware))
    for name, p in artifacts.items():
        copy_file(p, dest / name)
    bit, hwh, ko, dtbo = artifacts
    submission = {
        "schema_version": 1,
        "bitstream": {"bitstream_path": bit, "bitstream_sha256": digest(dest / bit),
                      "hwh_path": hwh, "hwh_sha256": digest(dest / hwh)},
        "model": {"url": args.model_url, "sha256": args.model_sha256},
        "kernel": {"module_path": ko, "module_sha256": digest(dest / ko),
                   "devicetree_path": dtbo, "devicetree_sha256": digest(dest / dtbo)},
    }
    (dest / "submission.json").write_text(json.dumps(submission, indent=2) + "\n")
    with (dest / ".gitignore").open("a") as f:
        f.write("\n# Course deployment artifacts must be committed.\n")
        for name in (*artifacts, "submission.json"):
            f.write("!/" + name + "\n")
    copy_file(LLAMA / "docs/backend/gemv-q3-submission.md", dest / "SUBMISSION-REVIEW.md")
    print("Staged standalone llama source and submission.json at", dest)
    print("Module:", vermagic[1].decode())
    print("Copied existing binaries; no build, module load, commit, or push was performed.")
    print("Validate with the official course schema and run the board suite before submitting.")


if __name__ == "__main__":
    main()
